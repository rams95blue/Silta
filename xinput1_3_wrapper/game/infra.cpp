#include "stdafx.h"
#include <base.h>
#include <strsafe.h>
#include <fstream>
#include <string>
#include <vector>
#include <cstdlib>
#include <cstdio>
#include <mutex>
#include <cctype>
#include "overlay.h"
#include "SimpleIni.h"
#include "infra.h"

#include "counters.h"
#include "functional_camera.h"
#include "inventory.h"

using namespace infra::structs;
using namespace infra::functions;

// Not static because other kids use it...
std::ofstream g_LogWriter = std::ofstream();

// ---- Verbose logging ([log] verbose) ----
// In verbose mode every line is timestamped and flushed immediately, so the tail
// of silta.log points at the crash site instead of dying in the stream buffer.
bool g_LogVerbose = false;
static std::mutex g_LogMx; // photo workers log from background threads
void LogLine(const char* level, const std::string& msg) {
	std::lock_guard<std::mutex> lk(g_LogMx);
	SYSTEMTIME st; GetLocalTime(&st);
	char head[48];
	sprintf_s(head, sizeof(head), "[%02d:%02d:%02d.%03d] [%s] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, level);
	g_LogWriter << head << msg << "\n";
	if (g_LogVerbose) g_LogWriter.flush();
}
void LogV(const std::string& msg) { if (g_LogVerbose) LogLine("dbg", msg); }
void LogI(const std::string& msg) { LogLine("inf", msg); }
void LogE(const std::string& msg) { LogLine("ERR", msg); g_LogWriter.flush(); }

// Thread-safe unprefixed line. The camera writes raw lines from the main thread
// while photo-encode workers log from background threads; both must take g_LogMx
// or the two interleave mid-line and leave stray NUL/garbage bytes in the file.
void LogRaw(const std::string& msg) {
	std::lock_guard<std::mutex> lk(g_LogMx);
	g_LogWriter << msg << "\n";
	g_LogWriter.flush();
}
// Same, taking a plain C string: callable from a function that contains __try
// (which may not create std::string temporaries - MSVC C2712).
void LogRawC(const char* msg) {
	std::lock_guard<std::mutex> lk(g_LogMx);
	g_LogWriter << (msg ? msg : "") << "\n";
	g_LogWriter.flush();
}

void ClearSiltaLog() {
	std::lock_guard<std::mutex> lk(g_LogMx);
	g_LogWriter.close();
	g_LogWriter.open("silta.log", std::ios_base::out | std::ios_base::trunc);
	if (g_LogWriter.is_open()) {
		g_LogWriter << overlay::kModName << " v" << overlay::kVersion << " - LOG CLEARED" << std::endl;
		g_LogWriter.flush();
	}
}

// Last-chance crash marker: notes the crash address/module in the log before the
// process dies, so "it crashed on Back" becomes "access violation at overlay.cpp
// code, address X". Registered once at startup.
static LONG WINAPI SiltaCrashFilter(EXCEPTION_POINTERS* ep) {
	char buf[160];
	const DWORD code = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionCode : 0;
	const void* addr = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionAddress : nullptr;
	HMODULE mod = nullptr;
	char modName[MAX_PATH] = "?";
	if (addr && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		static_cast<LPCSTR>(addr), &mod) && mod) {
		GetModuleFileNameA(mod, modName, sizeof(modName));
	}
	sprintf_s(buf, sizeof(buf), "CRASH exception 0x%08X at %p (module: %s)", code, addr, modName);
	LogE(buf); // LogE flushes under the log lock
	return EXCEPTION_CONTINUE_SEARCH; // let the game's own handler run too
}

// Engine interface factory captured in mod.cpp on plugin load.
extern void* (*g_EngineFactory)(const char* name, int* return_code);

// ----- [tweaks] console-command runner state (parsed in load_config) -----
static bool g_TweaksEnabled = false;
static std::vector<std::string> g_TweakCommands;
static std::string g_TweakEngineInterface; // "" = auto-try a list of versions
static int g_TweakClientCmdIndex = 7;      // IVEngineClient::ClientCmd vtable slot

#define HEX(X) std::hex << (X) << std::dec

BOOL CALLBACK EnumWindowsCallback(HWND handle, LPARAM lParam);
HWND GetProcessWindow();
bool GetD3D9Device(void** pTable, size_t Size);

/* Hooked functions begin */
typedef void(__thiscall* InitMapStats_t)(void*);
InitMapStats_t InitMapStats_orig;
void __fastcall InitMapStats(void* this_ptr);

typedef int(__thiscall* StatSuccess_t)(void* this_ptr, int event_type, int count, bool is_new);
StatSuccess_t StatSuccess_orig;
int __fastcall StatSuccess(void* this_ptr, int, int event_type, int count, bool is_new);

// I think this is actually CInfraCamera::OnCommand, but good enough.
// This gets called when we take a picture.
typedef int(__thiscall* CInfraCameraFreezeFrame__OnCommand_t)(void* thiz, void* lpKeyValues);
CInfraCameraFreezeFrame__OnCommand_t CInfraCameraFreezeFrame__OnCommand_orig;
int __fastcall CInfraCameraFreezeFrame__OnCommand(CInfraCameraFreezeFrame* thiz, int, void* lpKeyValues);


// DirectX EndScene()
HRESULT __stdcall EndScene(LPDIRECT3DDEVICE9 pDevice);
HRESULT (__stdcall *EndScene_orig)(LPDIRECT3DDEVICE9 pDevice);
void MaybeRenderOverlay(LPDIRECT3DDEVICE9 pDevice);

// Low-level keyboard hook (experimental) is defined below EndScene; declared
// here so load_config (above it) can start/stop it.
static bool g_UseLowLevelHook = false;
static void StartLowLevelHook();
static void StopLowLevelHook();

// DirectX Reset() - hooked so the overlay releases its D3DPOOL_DEFAULT objects
// before the game resets a lost device (exclusive-fullscreen alt-tab). Without
// this, Reset fails while ImGui's buffers are alive and the game can never
// restore the device - the classic "can't alt-tab back in fullscreen" hang.
HRESULT __stdcall DeviceReset(LPDIRECT3DDEVICE9 pDevice, D3DPRESENT_PARAMETERS* pPresentationParameters);
HRESULT (__stdcall *DeviceReset_orig)(LPDIRECT3DDEVICE9 pDevice, D3DPRESENT_PARAMETERS* pPresentationParameters);

// DirectX Present() - hooked only to support the EXPERIMENTAL present-render
// mode, which draws the overlay here (the very last step before the frame is
// shown) instead of in EndScene. Some render paths (e.g. Source with
// post-processing off) overwrite or discard whatever EndScene drew; Present is
// after all of that.
HRESULT __stdcall DevicePresent(LPDIRECT3DDEVICE9 pDevice, const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty);
HRESULT (__stdcall *DevicePresent_orig)(LPDIRECT3DDEVICE9 pDevice, const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty);
/* Hooked functions end */

// Handles to functions in the engine
static GetPlayerByIndex_t GetPlayerByIndex;

// Various state variables
static bool g_SuccessCountersEnabled = true;
static bool g_FunctionalCameraEnabled = true;
static bool g_InventoryOverlayEnabled = true;
static bool g_ReportEnabled = true;
static float g_ReportSeconds = 18.0f;
static std::vector<std::string> g_ReportTokens;   // map-name substrings that trigger the report
static std::vector<std::string> g_InvHideTokens;  // map-name substrings where the inventory hides
static std::string g_ReportLastMap;               // guard: generate once per ending-map load
static infra::InfraEngine* g_Engine;

static void* GetModuleAddress(const char* name) {
	void* addr;

	while (true) {
		addr = static_cast<void*>(GetModuleHandleA(name));
		if (addr) {
			break;
		}

		Sleep(500);
	}

	return addr;
}

namespace infra {
	InfraEngine::InfraEngine() {
		this->engine_base = GetModuleAddress("engine.dll");
		this->client_base = GetModuleAddress("client.dll");
		this->server_base = GetModuleAddress("server.dll");
		this->materialsystem_base = GetModuleAddress("MaterialSystem.dll");
		this->vguimatsurface_base = GetModuleAddress("vguimatsurface.dll");

		this->pGlobalEntityAddEntity = reinterpret_cast<GlobalEntity_AddEntity_t>(this->get_server_ptr(0x158A10));
		this->pGlobalEntitySetCounter = reinterpret_cast<GlobalEntity_SetCounter_t>(this->get_server_ptr(0x158420));
		this->pGlobalEntityGetCounter = reinterpret_cast<GlobalEntity_GetCounter_t>(this->get_server_ptr(0x1585C0));
		this->pGlobalEntityAddToCounter = reinterpret_cast<GlobalEntity_AddToCounter_t>(this->get_server_ptr(0x158450));
		this->pGlobalEntityGetState = reinterpret_cast<GlobalEntity_GetState_t>(this->get_server_ptr(0x158590));
		this->pGlobalEntitySetState = reinterpret_cast<GlobalEntity_SetState_t>(this->get_server_ptr(0x1583F0));

		this->pKeyValuesGetInt = reinterpret_cast<KeyValues__GetInt_t>(this->get_client_ptr(0x3A0840));
		// For some reason, this yields an "Access violation executing location" error - maybe this was true one day, but now it isn't?
		this->pFindEntityByName = reinterpret_cast<CGlobalEntityList__FindEntityByName_t>(this->get_server_ptr(0x10ED60));
	}

	InfraEngine::~InfraEngine() {
		for (void* const &hook : this->enabledHooks) {
			MH_DisableHook(hook);
			MH_RemoveHook(hook);
		}

		this->enabledHooks.clear();
	}

	// TODO: Maybe make the hooker print out an error message if the hook fails.
#define HOOKER(BASE) \
	template <typename T> \
	void InfraEngine::hook_##BASE(const int32_t offset, LPVOID pDetour, T** pOriginal) { \
		void* pTarget = PTR_ADD(this->BASE##_base, offset); \
		if (MH_CreateHook(pTarget, pDetour, reinterpret_cast<void **>(pOriginal)) == MH_OK) { \
			if (MH_EnableHook(pTarget) == MH_OK) { \
				this->enabledHooks.push_back(pTarget); \
			} \
		} \
	}
#define GETTER(BASE) \
	void* InfraEngine::get_##BASE##_ptr(const int32_t offset) const { \
		return PTR_ADD(this->BASE##_base, offset); \
	}

	HOOKER(client)
	HOOKER(server)

	GETTER(client)
	GETTER(server)
	GETTER(engine)
	GETTER(vguimatsurface)
	GETTER(materialsystem)

#undef HOOKER
#undef GETTER

	bool InfraEngine::is_in_main_menu() {
		return this->engine_base
			&& *(static_cast<bool*>(PTR_ADD(this->engine_base, 0x63FD86)));
	}

	bool InfraEngine::loading_screen_visible() {
		return this->engine_base
			&& *(static_cast<bool*>(PTR_ADD(this->engine_base, 0x5F9269)));
	}

	const char* InfraEngine::get_map_name() {
		if (!this->server_base) {
			return nullptr;
		}

		// 		uint32_t ptr = *(uint32_t*)((uint32_t)this->server_base + 0x78BD00) + 0x3c;

		void* ptr = *(static_cast<void**>(PTR_ADD(this->server_base, 0x78BD00)));

		return *(static_cast<char**>(PTR_ADD(ptr, 0x3C)));
	}

	int InfraEngine::GlobalEntity_AddEntity(const char* pGlobalname, const char* pMapName, const GLOBALESTATE state) const {
		return this->pGlobalEntityAddEntity(pGlobalname, pMapName, state);
	}

	void InfraEngine::GlobalEntity_SetCounter(const int globalIndex, const int counter) const {
		this->pGlobalEntitySetCounter(globalIndex, counter);
	}

	int InfraEngine::GlobalEntity_GetCounter(const int globalIndex) const {
		return this->pGlobalEntityGetCounter(globalIndex);
	}

	int InfraEngine::GlobalEntity_AddToCounter(const int globalIndex, const int count) const {
		return this->pGlobalEntityAddToCounter(globalIndex, count);
	}

	int InfraEngine::GlobalEntity_GetState(const int globalIndex) const {
		return this->pGlobalEntityGetState(globalIndex);
	}

	void InfraEngine::GlobalEntity_SetState(const int globalIndex, const GLOBALESTATE state) const {
		return this->pGlobalEntitySetState(globalIndex, state);
	}

	CMatSystemTexture* InfraEngine::MaterialSystem_GetTextureById(const int id) const {
		void* textureDictionary = this->get_vguimatsurface_ptr(0x1432D0);
		void* textureList = *((void**)PTR_ADD(textureDictionary, 4));

		return static_cast<CMatSystemTexture*>(PTR_ADD(textureList, id << 6));
	}

	CVGui *InfraEngine::VGui() const {
		// This is the g_Vgui in VGuiMaterialSurface, it was the best way I could find to get a ptr to it.
		return *static_cast<CVGui**>(PTR_ADD(this->vguimatsurface_base, 0x14E1DC));
	}

	CHud *InfraEngine::Hud() const {
		return static_cast<CHud*>(PTR_ADD(this->client_base, 0x6BB028));
	}

	int InfraEngine::KeyValues__GetInt(void* lpKeyValues, const char* name, const int defaultValue) const {
		return this->pKeyValuesGetInt(lpKeyValues, name, defaultValue);
	}

	CGlobalEntityList* InfraEngine::server_entity_list() const {
		return static_cast<CGlobalEntityList *>(this->get_server_ptr(0x725178));
	}

	CBaseEntity* InfraEngine::CGlobalEntityList__FindEntityByName(CBaseEntity* pStartEntity, const char* szName,
	                                                 CBaseEntity* pSearchingEntity, CBaseEntity* pActivator,
	                                                 CBaseEntity* pCaller, void* pFilter) const {
		return this->pFindEntityByName(this->server_entity_list(), pStartEntity, szName, pSearchingEntity, pActivator, pCaller, pFilter);
	}

	// Raw (char*) resolver - SEH-guarded, so it must hold NO C++ objects needing
	// unwinding. Returns a pointer into the entity-info table (valid while the
	// entity lives) or nullptr, and reports the raw handle in *outIndex so callers
	// can detect a *new* pickup (handle changed). The caller copies the name into
	// a std::string outside the __try.
	static const char* ResolveHandleName(const InfraEngine* eng, unsigned int handleOffset,
	                                     unsigned int* outIndex, const char** outModel,
	                                     const char** outClass) {
		if (outIndex != nullptr) *outIndex = 0xFFFFFFFF;
		if (outModel != nullptr) *outModel = nullptr;
		if (outClass != nullptr) *outClass = nullptr;
		__try {
			void* player = eng->CGlobalEntityList__FindEntityByName(nullptr, "!player");
			if (player == nullptr) return nullptr;

			const CBaseHandle* held = reinterpret_cast<const CBaseHandle*>(
				reinterpret_cast<const char*>(player) + handleOffset);
			if (outIndex != nullptr) *outIndex = held->m_Index;
			if (held->m_Index == 0xFFFFFFFF) return nullptr; // INVALID_EHANDLE

			CGlobalEntityList* list = eng->server_entity_list();
			if (list == nullptr) return nullptr;

			const int idx = held->GetEntryIndex();
			if (idx <= 0 || idx >= NUM_ENT_ENTRIES) return nullptr;

			const CEntInfo* info = &list->m_EntPtrArray[idx];
			if (info->m_pEntity == nullptr || info->m_SerialNumber != held->GetSerialNumber()) return nullptr;

			// m_ModelName @ entity+0xAC (string_t) - distinguishes generic props.
			if (outModel != nullptr) {
				*outModel = *reinterpret_cast<const char* const*>(
					reinterpret_cast<const char*>(info->m_pEntity) + 0xAC);
			}
			// m_iClassName @ CEntInfo - always reported (unlike the return value,
			// which prefers the targetname). Lets callers show class + name.
			if (outClass != nullptr) *outClass = info->m_iClassName;
			if (info->m_iName != nullptr && info->m_iName[0] != '\0') return info->m_iName;
			if (info->m_iClassName != nullptr) return info->m_iClassName;
			return nullptr;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return nullptr;
		}
	}

	std::string InfraEngine::GetHeldObjectName() const {
		const char* n = ResolveHandleName(this, 0x189C, nullptr, nullptr, nullptr);
		return (n != nullptr) ? std::string(n) : std::string();
	}

	std::string InfraEngine::GetHeldObjectInfo(unsigned int& outIndex, std::string& outModel, std::string& outClass) const {
		const char* mdl = nullptr;
		const char* cls = nullptr;
		const char* n = ResolveHandleName(this, 0x189C, &outIndex, &mdl, &cls);
		if (mdl != nullptr) {
			const char* slash = mdl;
			for (const char* p = mdl; *p != '\0'; ++p) if (*p == '/' || *p == '\\') slash = p + 1;
			outModel = slash;
		} else {
			outModel.clear();
		}
		// std::string built OUTSIDE the SEH helper (per the __try/unwinding rule).
		outClass = (cls != nullptr) ? std::string(cls) : std::string();
		return (n != nullptr) ? std::string(n) : std::string();
	}

	// currentDocument @ 0x1840 (DT_INFRA_Player) - the document entity being read.
	std::string InfraEngine::GetDocumentInfo(unsigned int& outIndex) const {
		const char* n = ResolveHandleName(this, 0x1840, &outIndex, nullptr, nullptr);
		return (n != nullptr) ? std::string(n) : std::string();
	}

	// Resolve the EHANDLE at player+offset to its entity classname (e.g.
	// "infra_phone"), or "" if empty/invalid. Used to detect the active tool -
	// e.g. whether the phone weapon is out, which currentPhoneCall @0x1844 (a
	// live CALL) does not cover.
	std::string InfraEngine::ClassAtOffset(unsigned int offset) const {
		const char* cls = nullptr;
		ResolveHandleName(this, offset, nullptr, nullptr, &cls);
		return (cls != nullptr) ? std::string(cls) : std::string();
	}

	// POD match record (no destructor) so it can be filled inside a __try.
	struct HandleMatch { unsigned int off; char cls[64]; };

	// Leaf SEH helper: sweep the player struct for EHANDLEs whose class contains
	// `classContains`, filling a POD array. Contains NO C++ object needing
	// unwinding, so the caller (which builds std::strings via LogRaw) stays
	// C2712-safe. The __try must live here alone, not in the logging function.
	static int CollectHandleMatches(const InfraEngine* eng, const char* classContains,
	                                HandleMatch* out, int maxOut) {
		int n = 0;
		__try {
			void* player = eng->CGlobalEntityList__FindEntityByName(nullptr, "!player");
			CGlobalEntityList* list = eng->server_entity_list();
			if (player != nullptr && list != nullptr) {
				const char* base = reinterpret_cast<const char*>(player);
				for (unsigned int off = 0; off + 4 <= 0x1800 && n < maxOut; off += 4) {
					const CBaseHandle* h = reinterpret_cast<const CBaseHandle*>(base + off);
					if (h->m_Index == 0xFFFFFFFF) continue;
					const int idx = h->GetEntryIndex();
					if (idx <= 0 || idx >= NUM_ENT_ENTRIES) continue;
					const CEntInfo* info = &list->m_EntPtrArray[idx];
					if (info->m_pEntity == nullptr || info->m_SerialNumber != h->GetSerialNumber()) continue;
					const char* cls = info->m_iClassName;
					if (cls == nullptr || cls[0] == '\0') continue;
					if (classContains == nullptr || classContains[0] == '\0' || strstr(cls, classContains) != nullptr) {
						out[n].off = off;
						strncpy_s(out[n].cls, sizeof(out[n].cls), cls, _TRUNCATE);
						n++;
					}
				}
			}
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			n = 0;
		}
		return n;
	}

	// Offset-finder for EHANDLE fields: logs the offset + classname of active
	// handles matching `classContains`. Lets the user find the active-weapon
	// handle offset (e.g. infra_phone) with the phone out - no Cheat Engine. No
	// __try here (LogRaw builds std::string temporaries), only in the leaf above.
	void InfraEngine::LogHandleOffsetsMatching(const char* classContains) const {
		HandleMatch matches[24];
		const int n = CollectHandleMatches(this, classContains, matches, 24);
		for (int i = 0; i < n; ++i) {
			char b[128];
			sprintf_s(b, sizeof(b), "SCAN handle @0x%X -> class=%s", matches[i].off, matches[i].cls);
			LogRaw(b);
		}
	}

	// flashlightEnabled @ 0x1848 (on/off) + hasUpgradedFlashlight @ 0x18A4, in one
	// SEH-guarded player read - for the cosmetic battery-days countdown.
	static bool ReadFlashlightState(const InfraEngine* eng, bool& upgraded, bool& on) {
		__try {
			void* player = eng->CGlobalEntityList__FindEntityByName(nullptr, "!player");
			if (player == nullptr) return false;
			const char* base = reinterpret_cast<const char*>(player);
			on       = (*reinterpret_cast<const int*>(base + 0x1848) != 0);
			upgraded = (*reinterpret_cast<const int*>(base + 0x18A4) != 0);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return false;
		}
	}

	bool InfraEngine::GetFlashlightState(bool& upgraded, bool& on) const {
		upgraded = false; on = false;
		return ReadFlashlightState(this, upgraded, on);
	}

	// SEH-guarded read of the player's hasUpgradedFlashlight flag (@0x18A4).
	static bool ReadUpgradedFlashlight(const InfraEngine* eng, bool& out) {
		__try {
			CINFRA_Player* player = reinterpret_cast<CINFRA_Player*>(
				eng->CGlobalEntityList__FindEntityByName(nullptr, "!player"));
			if (player == nullptr) return false;
			out = (player->m_hasUpgradedFlashlight != 0);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return false;
		}
	}

	bool InfraEngine::HasUpgradedFlashlight() const {
		bool v = false;
		return ReadUpgradedFlashlight(this, v) ? v : false;
	}

	// currentPhoneCall @ 0x1844 (DT_INFRA_Player): non-zero/valid handle while a
	// call is up. Used to hide the binocular when the phone is out.
	static bool ReadPhoneOut(const InfraEngine* eng, bool& out) {
		__try {
			void* player = eng->CGlobalEntityList__FindEntityByName(nullptr, "!player");
			if (player == nullptr) return false;
			const unsigned int v = *reinterpret_cast<const unsigned int*>(
				reinterpret_cast<const char*>(player) + 0x1844);
			out = (v != 0 && v != 0xFFFFFFFF);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return false;
		}
	}

	bool InfraEngine::IsPhoneOut() const {
		bool v = false;
		return ReadPhoneOut(this, v) ? v : false;
	}


	InfraEngine* Engine() {
		return g_Engine;
	}
}


// Parse a hex colour string ("RRGGBB" or "RRGGBBAA", optional leading '#') into
// an ImVec4. Returns `fallback` if the string is malformed.
// Parse a hotkey value: key names ("F5", "INSERT", "A"), hex ("0x74") and
// decimal virtual-key codes ("116") are all accepted. Unknown -> fallback.
static int ParseKeyValue(const std::string& in, int fallback) {
	std::string v = in;
	const size_t a = v.find_first_not_of(" \t");
	const size_t b = v.find_last_not_of(" \t");
	if (a == std::string::npos) return fallback;
	v = v.substr(a, b - a + 1);
	std::string u = v;
	for (char& c : u) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));

	// Explicit unbind: 0 / none / off (documented; previously "0" wrongly bound
	// the number-0 key).
	if (u == "0" || u == "NONE" || u == "OFF") return 0;

	// hex / decimal. Clamped to the real VK range (1..255) so a typo like
	// 0xFFFFFF can't travel into the key-name formatting as a huge number.
	if (u.size() > 2 && u[0] == '0' && u[1] == 'X') {
		const unsigned long h = strtoul(u.c_str() + 2, nullptr, 16);
		return (h <= 255) ? static_cast<int>(h) : fallback;
	}
	bool digits = !u.empty();
	for (char c : u) if (!isdigit(static_cast<unsigned char>(c))) { digits = false; break; }
	// A single digit means the keyboard key '0'..'9' (VK 0x30..0x39) - decimal
	// virtual-key codes 0..9 are not bindable keys anyway.
	if (digits && u.size() > 1) { const int d = atoi(u.c_str()); return (d >= 0 && d <= 255) ? d : fallback; }

	// F1..F24
	if (u.size() >= 2 && u[0] == 'F') {
		bool num = true;
		for (size_t i = 1; i < u.size(); ++i) if (!isdigit(static_cast<unsigned char>(u[i]))) { num = false; break; }
		if (num) {
			const int n = atoi(u.c_str() + 1);
			if (n >= 1 && n <= 24) return VK_F1 + (n - 1);
		}
	}
	// named keys
	struct KV { const char* n; int vk; };
	static const KV kNames[] = {
		{ "INSERT", VK_INSERT }, { "INS", VK_INSERT }, { "DELETE", VK_DELETE }, { "DEL", VK_DELETE },
		{ "HOME", VK_HOME }, { "END", VK_END }, { "PAGEUP", VK_PRIOR }, { "PGUP", VK_PRIOR },
		{ "PAGEDOWN", VK_NEXT }, { "PGDN", VK_NEXT }, { "UP", VK_UP }, { "DOWN", VK_DOWN },
		{ "LEFT", VK_LEFT }, { "RIGHT", VK_RIGHT }, { "SPACE", VK_SPACE }, { "TAB", VK_TAB },
		{ "BACKSPACE", VK_BACK }, { "PAUSE", VK_PAUSE }, { "SCROLLLOCK", VK_SCROLL },
		{ "NUMPAD0", VK_NUMPAD0 }, { "NUMPAD1", VK_NUMPAD1 }, { "NUMPAD2", VK_NUMPAD2 },
		{ "NUMPAD3", VK_NUMPAD3 }, { "NUMPAD4", VK_NUMPAD4 }, { "NUMPAD5", VK_NUMPAD5 },
		{ "NUMPAD6", VK_NUMPAD6 }, { "NUMPAD7", VK_NUMPAD7 }, { "NUMPAD8", VK_NUMPAD8 },
		{ "NUMPAD9", VK_NUMPAD9 },
	};
	for (const KV& kv : kNames) {
		if (u == kv.n) return kv.vk;
	}
	// single character A-Z / 0-9
	if (u.size() == 1 && (isalnum(static_cast<unsigned char>(u[0])))) {
		return static_cast<int>(u[0]); // VK codes for A-Z/0-9 match ASCII uppercase
	}
	LogE("hotkeys: unrecognized key value '" + v + "' - keeping default");
	return fallback;
}

static ImVec4 ParseHexColor(const std::string& in, const ImVec4& fallback) {
	std::string s = in;
	const size_t a = s.find_first_not_of(" \t");
	const size_t b = s.find_last_not_of(" \t");
	if (a == std::string::npos) {
		return fallback;
	}
	s = s.substr(a, b - a + 1);
	if (!s.empty() && s[0] == '#') {
		s = s.substr(1);
	}
	if (s.size() != 6 && s.size() != 8) {
		return fallback;
	}

	char* end = nullptr;
	const unsigned long v = strtoul(s.c_str(), &end, 16);
	if (end == s.c_str() || *end != '\0') {
		return fallback;
	}

	if (s.size() == 8) {
		return ImVec4(
			((v >> 24) & 0xFF) / 255.0f,
			((v >> 16) & 0xFF) / 255.0f,
			((v >> 8) & 0xFF) / 255.0f,
			(v & 0xFF) / 255.0f);
	}
	return ImVec4(
		((v >> 16) & 0xFF) / 255.0f,
		((v >> 8) & 0xFF) / 255.0f,
		(v & 0xFF) / 255.0f,
		1.0f);
}

static overlay::Corner ParseCorner(const std::string& in, overlay::Corner fallback) {
	std::string t;
	for (char c : in) {
		if (c != ' ' && c != '-' && c != '_' && c != '\t') {
			t += static_cast<char>(tolower(static_cast<unsigned char>(c)));
		}
	}
	if (t == "topleft" || t == "tl") return overlay::Corner::TopLeft;
	if (t == "topright" || t == "tr") return overlay::Corner::TopRight;
	if (t == "bottomleft" || t == "bl") return overlay::Corner::BottomLeft;
	if (t == "bottomright" || t == "br") return overlay::Corner::BottomRight;
	return fallback;
}

static std::string ToLower(std::string s) {
	for (char& c : s) {
		c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
	}
	return s;
}

// ----- [tweaks] console-command runner -----
// NOTE: this reaches into the Source engine's IVEngineClient to run console
// commands. The interface version string and the ClientCmd vtable index vary by
// engine build and could NOT be verified against INFRA here, so the feature is
// OFF by default and both values are configurable in the ini. If the interface
// can't be resolved it logs and does nothing (no crash). Calling the wrong
// vtable index, however, can crash — only enable after confirming the index.
static void* ResolveEngineClient() {
	static void* cached = nullptr;
	static bool tried = false;
	if (tried) {
		return cached;
	}
	tried = true;

	if (g_EngineFactory == nullptr) {
		LogI("tweaks: no engine factory captured");
		return nullptr;
	}

	std::vector<std::string> versions;
	if (!g_TweakEngineInterface.empty()) {
		versions.push_back(g_TweakEngineInterface);
	} else {
		versions = { "VEngineClient015", "VEngineClient014", "VEngineClient013", "VEngineClient012" };
	}

	for (const std::string& v : versions) {
		int ret = 0;
		void* p = g_EngineFactory(v.c_str(), &ret);
		if (p != nullptr) {
			LogI("tweaks: resolved engine interface " + v);
			cached = p;
			return cached;
		}
	}

	LogI("tweaks: could not resolve IVEngineClient");
	return nullptr;
}

static void EngineClientCmd(void* engineClient, int vtableIndex, const char* cmd) {
	void** vtable = *reinterpret_cast<void***>(engineClient);
	using ClientCmdFn = void(__thiscall*)(void*, const char*);
	ClientCmdFn fn = reinterpret_cast<ClientCmdFn>(vtable[vtableIndex]);
	fn(engineClient, cmd);
}

// Debug key -> console-command binds ([tweaks] bindN_key/bindN_cmd). Pressing a
// bound key runs its console command via IVEngineClient::ClientCmd. Keydowns are
// caught on the window thread but the engine call is deferred to the render
// thread (drained in EndScene), matching the photo-save pattern.
struct TweakBind { int vk; std::string cmd; };
static std::vector<TweakBind> g_TweakKeyBinds;
static std::mutex g_PendingCmdMx;
static std::vector<std::string> g_PendingTweakCmds;

void overlay::RunTweakKey(int vk) {
	if (vk == 0) return;
	bool matched = false;
	if (g_TweaksEnabled) {
		for (const TweakBind& b : g_TweakKeyBinds) {
			if (b.vk == vk) {
				std::lock_guard<std::mutex> lk(g_PendingCmdMx);
				g_PendingTweakCmds.push_back(b.cmd);
				matched = true;
			}
		}
	}
	// Only trace tweak key-binds when tweaks is actually enabled - otherwise this
	// fired for every keystroke (e.g. Insert=0x2D, the overlay toggle) and looked
	// like tweaks was doing something when it wasn't.
	if (g_LogVerbose && g_TweaksEnabled) {
		char line[96];
		sprintf_s(line, sizeof(line), "tweaks: keydown 0x%02X (%s)", vk,
			matched ? "matched -> queued" : "no bind for this key");
		LogV(line);
	}
}

void overlay::QueueEngineCommand(const std::string& cmd) {
	if (cmd.empty()) return;
	std::lock_guard<std::mutex> lk(g_PendingCmdMx);
	g_PendingTweakCmds.push_back(cmd);
}

static void DrainTweakKeyCommands() {
	std::vector<std::string> pending;
	{
		std::lock_guard<std::mutex> lk(g_PendingCmdMx);
		if (g_PendingTweakCmds.empty()) return;
		pending.swap(g_PendingTweakCmds);
	}
	void* ec = ResolveEngineClient();
	if (ec == nullptr) {
		LogE("tweaks: engine client unresolved - bind command(s) dropped (check engine_interface / clientcmd_index)");
		return;
	}
	for (const std::string& cmd : pending) {
		EngineClientCmd(ec, g_TweakClientCmdIndex, cmd.c_str());
		LogI("tweaks: key-bind ran '" + cmd + "'");
	}
}

// Run all configured console commands. Called on each map load so cvars that the
// engine resets between maps get re-applied.
// Write the calculator's live custom-skin colors (and skin=custom) back into
// silta.ini, preserving the rest of the file. Called from the Style tab.
static std::string HexOfColor(const ImVec4& c) {
	auto C = [](float v) { int i = static_cast<int>(v * 255.0f + 0.5f); return i < 0 ? 0 : (i > 255 ? 255 : i); };
	char b[16];
	sprintf_s(b, sizeof(b), "%02X%02X%02X", C(c.x), C(c.y), C(c.z));
	return b;
}
// Append the keyboard reference + SILTA banner footer to silta.ini, but only if
// it isn't already there. CSimpleIni rewrites the whole file on save (dropping any
// trailing free-text), so this is called after every silta.ini save to keep the
// footer present without ever duplicating it.
static void EnsureIniFooter() {
	{
		std::ifstream in("silta.ini", std::ios::binary);
		if (in.is_open()) {
			std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
			if (content.find("SILTA keyboard / VK reference") != std::string::npos) return; // already present
		}
	}
	std::ofstream foot("silta.ini", std::ios::app);
	if (!foot.is_open()) return;
	foot << "\n"
		<< "; ============================================================\n"
		<< "; SILTA keyboard / VK reference\n"
		<< "; Hotkeys above use Win32 Virtual-Key codes (decimal).\n"
		<< "; Full list of codes:\n"
		<< ";   https://learn.microsoft.com/en-us/windows/win32/inputdev/virtual-key-codes\n"
		<< "; Quick reference: F1=112 F2=113 F3=114 F4=115 F5=116 F6=117\n"
		<< ";   F7=118 F8=119 F9=120 F10=121 F11=122 F12=123\n"
		<< ";   INS=45 DEL=46 HOME=36 END=35 PGUP=33 PGDN=34\n"
		<< ";   A-Z=65..90  0-9=48..57  SPACE=32  TAB=9  0=disabled\n"
		<< "; (Easier: use the on-screen 'SILTA: Bind keys' button on the main menu.)\n"
		<< "; ============================================================\n"
		<< ";\n"
		<< ";                                                                                             ###\n"
		<< ";                                                                               ###         ######\n"
		<< ";                                                                              #####        #######\n"
		<< ";                                                                              ######        ######\n"
		<< ";                                                                                            ######                          #########\n"
		<< ";                                                                                  #####     ######                          ##############\n"
		<< ";                                                                         ######   ######     ######                         #################\n"
		<< ";                                                                     ###########   #####     ######                               ##############\n"
		<< ";                                                                 ###############   ######     #####                                     ############\n"
		<< ";                                                               ###########          #####     #####                                     #############\n"
		<< ";                                                             ########               #####     #####      ##################             #####   ######\n"
		<< ";                                                           #######                  #####      ################################         #####    ######\n"
		<< ";                                                          ######                    #####      ################        ###########    #######      #######\n"
		<< ";                                                          ############              #####       ########                   #######   #######        ######\n"
		<< ";                                                          #################         #####                                     ###    ######           ##\n"
		<< ";                                                            #################      ######                                             ###\n"
		<< ";                                                                      #######        ##                                                        #############\n"
		<< ";                                                                        #####                                                                  ####################\n"
		<< ";                                                                      ######                                                                   ######################\n"
		<< ";                                                                     ######                                                                                     ######\n"
		<< ";                                                                   #######                                                                             ####       #####\n"
		<< ";                                                                 #######                                                                              #######     #####\n"
		<< ";                                                              #########                                                                                #######    #####\n"
		<< ";                                                           ##########                                                                                    #######  #####\n"
		<< ";                                                         ##########                                                                                       ####### #####\n"
		<< ";                                                     ###########                                                                                            ###   #####\n"
		<< ";                                                  ###########                                                                                                     #####\n"
		<< ";                                              ###########                                                                                                         #####\n"
		<< ";                                         #############                                                                                                            #####\n"
		<< ";                                      ############                                                                                                                #####\n"
		<< ";                                 #############                                                                                                                     ####\n"
		<< ";                             #############\n"
		<< ";                         ##############\n"
		<< ";                     #############\n"
		<< ";                ##############\n"
		<< ";           #############\n"
		<< ";       #############\n"
		<< "; ##############\n"
		<< "; ##########\n"
		<< ";  #####\n"
		<< ";\n"
		<< ";        ___  __          ___  __   __           __   ___ ___           __   __\n"
		<< "; | |\\ | |__  |__)  /\\      |  /  \\ /  \\ |    __ /__` |__   |      |\\/| /  \\ |  \\\n"
		<< "; | | \\| |    |  \\ /~~\\     |  \\__/ \\__/ |___    .__/ |___  |      |  | \\__/ |__/ .\n";
}
void overlay::SaveGaugePos() {
	CSimpleIniA ini;
	if (ini.LoadFile("silta.ini") != SI_OK) return;
	ini.SetLongValue("inventory", "gauge_x", static_cast<long>(overlay::gaugeX));
	ini.SetLongValue("inventory", "gauge_y", static_cast<long>(overlay::gaugeY));
	ini.SaveFile("silta.ini");
	EnsureIniFooter();
	LogI("gauge: position saved to silta.ini");
}

void overlay::SaveCalcCustomColors() {
	CSimpleIniA ini;
	if (ini.LoadFile("silta.ini") != SI_OK) return;
	static const char* kCkeys[7] = { "custom_window", "custom_button", "custom_button_hover",
		"custom_button_active", "custom_accent", "custom_display", "custom_display_bg" };
	for (int i = 0; i < 7; ++i) {
		ini.SetValue("calculator", kCkeys[i], HexOfColor(overlay::calcCustom[i]).c_str());
	}
	ini.SetValue("calculator", "skin", "custom");
	ini.SaveFile("silta.ini");
	EnsureIniFooter();
	LogI("calculator: custom skin saved to silta.ini");
}

// Flip a boolean in silta.ini and reload, so a toggle made from the on-screen
// menus persists between sessions instead of being lost on restart.
void overlay::SetConfigBool(const char* section, const char* key, bool value, bool reload) {
	if (section == nullptr || key == nullptr) return;
	CSimpleIniA ini;
	if (ini.LoadFile("silta.ini") != SI_OK) {
		LogE("config: could not open silta.ini to save a setting");
		return;
	}
	ini.SetBoolValue(section, key, value);
	ini.SaveFile("silta.ini");
	EnsureIniFooter();
	char m[128];
	sprintf_s(m, sizeof(m), "config: [%s] %s = %s (saved)", section, key, value ? "true" : "false");
	LogI(m);
	if (reload) overlay::reloadRequested = true; // applies it immediately
}

// Same, for text/number settings (CSimpleIni stores everything as text, so this
// covers strings, ints and floats alike).
void overlay::SetConfigValue(const char* section, const char* key, const char* value) {
	if (section == nullptr || key == nullptr || value == nullptr) return;
	CSimpleIniA ini;
	if (ini.LoadFile("silta.ini") != SI_OK) {
		LogE("config: could not open silta.ini to save a setting");
		return;
	}
	ini.SetValue(section, key, value);
	ini.SaveFile("silta.ini");
	EnsureIniFooter();
	char m[160];
	sprintf_s(m, sizeof(m), "config: [%s] %s = %s (saved)", section, key, value);
	LogI(m);
	overlay::reloadRequested = true;
}

static void apply_tweaks() {
	if (!g_TweaksEnabled || g_TweakCommands.empty()) {
		return;
	}
	void* ec = ResolveEngineClient();
	if (ec == nullptr) {
		return;
	}
	for (const std::string& cmd : g_TweakCommands) {
		EngineClientCmd(ec, g_TweakClientCmdIndex, cmd.c_str());
		LogI("tweaks: ran '" + cmd + "'");
	}
}

static void load_config() {
	CSimpleIniA config;

	// If there's no config yet, write a fully-documented default file.
	if (config.LoadFile("silta.ini") != SI_OK) {
		config.SetBoolValue("features", "success_counters", true,
			"; ===== Core feature toggles =====\n"
			"; These three are the original merged modules. Every OTHER feature\n"
			"; (notes, sketchbook, calculator, study outlook, contact sheet, report,\n"
			"; gauge, watermark, log...) has its own 'enabled' key in its own section\n"
			"; below.\n"
			"; Bottom-right success-counters overlay.");
		config.SetBoolValue("features", "functional_camera", true,
			"; Save photos taken with the in-game camera to the DCIM folder.");
		config.SetBoolValue("features", "inventory_overlay", true,
			"; Flashlight/camera battery + OS-coin overlay.");

		config.SetLongValue("overlay", "font_size", 0,
			"; ===== Overlay style =====\n; 0 = auto-size by resolution, otherwise a pixel font size.");
		config.SetValue("overlay", "text_color", "FFFFFF",
			"; Hex RRGGBB. Normal counter text.");
		config.SetValue("overlay", "complete_color", "27CE27",
			"; Hex RRGGBB. Counter text once a category is fully complete.");
		config.SetValue("overlay", "title_color", "666666",
			"; Hex RRGGBB. Map-name title and inventory labels.");
		config.SetDoubleValue("overlay", "background_alpha", 0.30,
			"; Window background opacity: 0.0 (clear) .. 1.0 (opaque).");
		config.SetLongValue("overlay", "margin", 10,
			"; Gap in px between the overlays and the screen edges.");
		config.SetValue("overlay", "counters_corner", "bottom-right",
			"; Anchor corner: top-left | top-right | bottom-left | bottom-right");
		config.SetValue("overlay", "inventory_corner", "top-left",
			"; Anchor corner: top-left | top-right | bottom-left | bottom-right");
		config.SetValue("overlay", "theme", "native",
			"; native = squared/bordered HUD style; debug = plain ImGui look.");
		config.SetBoolValue("overlay", "hotkey_tips", true,
			"; Show a hotkey tip bar at the top when the cursor is out (phone/menu).");
		config.SetBoolValue("overlay", "tip_fade", true,
			"; Fade the hotkey tip bar out after tip_fade_seconds (off = stays while cursor is out).");
		config.SetDoubleValue("overlay", "tip_fade_seconds", 8.0,
			"; Seconds the tip bar stays before fading (when tip_fade = true).");
		config.SetBoolValue("overlay", "focus_fade_counters", false,
			"; ===== Focus fade (immersion) =====\n"
			"; When on, the counters overlay rests nearly transparent and 'wakes up'\n"
			"; to full visibility for a few seconds whenever a tally changes (a\n"
			"; successful photo, a repair...) or the mouse hovers it, then sinks back.");
		config.SetBoolValue("overlay", "focus_fade_inventory", false,
			"; Same for the inventory overlay (wakes on battery/coin pickups).");
		config.SetLongValue("overlay", "focus_transparency", 90,
			"; Idle transparency percent while resting (90 = faint ghost, 0 = opaque).");
		config.SetDoubleValue("overlay", "focus_seconds", 2.5,
			"; How long the overlay stays fully visible after an event.");
		config.SetDoubleValue("overlay", "focus_ramp", 0.35,
			"; Fade in/out time (seconds) between resting and visible.");
		// ----- Experimental (obsolete) toggles, grouped into [experimental] -----
		config.SetBoolValue("experimental", "backbuffer_capture", false,
			"; ===== Experimental (obsolete) =====\n"
			"; Attempts at fixing specific edge cases that did NOT pan out in testing.\n"
			"; Kept for reference only - leave them all false; none is a real fix.\n"
			";\n"
			"; backbuffer_capture: capture photos from the back buffer instead of the\n"
			"; game's freeze-frame texture. Saves after a save-load, but captures the\n"
			"; composited screen (camera model/hand visible) - NOT the clean photo.");
		config.SetBoolValue("experimental", "force_backbuffer_render", false,
			"; force_backbuffer_render: draw the overlay onto the real back buffer.\n"
			"; Aimed to keep the overlay visible with post-processing off; did not fix it.");
		config.SetBoolValue("experimental", "present_render", false,
			"; present_render: draw the overlay in Present() instead of EndScene().\n"
			"; Same goal as above; also did not fix the post-processing case.");
		config.SetBoolValue("experimental", "engine_counter_probe", false,
			"; *** EXPERIMENTAL / READ-ONLY debug *** Log a value at engine.dll+offset\n"
			"; on every photo (verbose log only), for reverse-engineering the load\n"
			"; counter <-> photo failure correlation. Reads nothing if the offset is\n"
			"; out of range; never writes. The offset is build-specific and means\n"
			"; nothing on another INFRA version - this is a probe, not a fix.");
		config.SetValue("experimental", "engine_counter_offset", "",
			"; Hex offset into engine.dll for the probe above, e.g. 0x120D91. Empty = off.");
		config.SetBoolValue("overlay", "save_layout", true,
			"; Remember dragged overlay/notes/sketch window positions across game restarts.");
		config.SetValue("overlay", "border_color", "",
			"; Counters/inventory window border as R,G,B,A (0-255 each). Empty = theme\n"
			"; default. Examples: 255,140,0,255 (orange) - ,,,0 (alpha only: no border).");
		config.SetValue("overlay", "edit_autoclose", "10",
			"; Auto-close edit mode (unlock via F11) after this many seconds without\n"
			"; dragging, so you can't get stuck in placement mode. Blank or 0 = never.");
		config.SetBoolValue("overlay", "auto_align", false,
			"; Re-snap the counters and inventory to their corners on every map load,\n"
			"; re-measured at their current size (they auto-adjust as values change).");
		config.SetValue("overlay", "palette", "default",
			"; Colour palette preset: default | osmo (amber) | ncg (navy) | corruption (red).");
		config.SetBoolValue("overlay", "location_names", true,
			"; Title the counters with the real in-world location (e.g. 'Bergmann Tunnels').");

		config.SetLongValue("camera", "photo_width", 640,
			"; ===== Camera photos =====\n"
			"; Saved photo resolution. Default 640x480 = the IMAGE-IN Crystal-shot's\n"
			"; in-lore 480p. Presets you might want:\n"
			";   640  x 480   Crystal-shot 480p (lore-accurate, default)\n"
			";   1280 x 720   720p\n"
			";   1920 x 1080  1080p\n"
			";   0    x 0     native capture (full engine resolution)\n"
			"; photo_height 0 with a width set = height follows the game aspect.");
		config.SetLongValue("camera", "photo_height", 480);
		config.SetValue("camera", "aspect", "crop",
			"; When the target aspect differs from the capture: crop (a real camera\n"
			"; crops its sensor - centered window, default) or stretch (distorts).");
		config.SetValue("camera", "exif_make", "IMAGE-IN",
			"; EXIF camera identity written into every JPEG (the in-lore camera is the\n"
			"; IMAGE-IN Crystal-shot). Change to anything you like.");
		config.SetValue("camera", "exif_model", "Crystal-shot");
		config.SetValue("camera", "exif_software", "",
			"; EXIF Software tag. Empty = 'SILTA v<version>' automatically.");
		config.SetValue("camera", "format", "jpg",
			"; jpg (smaller files) or png (lossless).");
		config.SetValue("camera", "upscale_filter", "linear",
			"; Scaling filter when resizing: linear (smoother) or point (sharp).");
		config.SetValue("camera", "naming", "camera",
			"; Photo file names: camera (DSC00001.jpg, digital-camera style)\n; or timestamp (<map>_<datetime>, the original scheme).");
		config.SetBoolValue("camera", "save_toast", true,
			"; Show a brief toast when a photo is saved.");
		config.SetDoubleValue("camera", "toast_seconds", 0.5,
			"; How long the save toast stays, in seconds (0 = disable the toast).");
		config.SetValue("camera", "toast_label", "saved to microSD\\DCIM\\",
			"; Cosmetic text shown before the photo name in the save toast.");
		config.SetBoolValue("camera", "burn_in", true,
			"; Stamp a visible N.C.G. survey caption (location, date, surveyor) onto the photo.");
		config.SetBoolValue("camera", "exif", true,
			"; Embed EXIF metadata (camera make/model, date, location) into JPEG photos.");
		config.SetValue("camera", "exif_datetime", "2016:08:08 12:00:00",
			"; EXIF capture timestamp, format YYYY:MM:DD HH:MM:SS. The date is also the\n"
			"; base date used when exif_datetime_auto is on.");
		config.SetBoolValue("camera", "exif_datetime_auto", true,
			"; Approximate the photo's time-of-day from the map's chapter (INFRA runs\n"
			"; across one day, ~08:00 in c1 to ~23:00 in c10). The epilogue is canonically\n"
			"; a different day; set this false to use a fixed exif_datetime instead.");
		config.SetValue("camera", "calibrate", "",
			"; *** DEBUG ONLY *** - normally NOT needed (the origin offset is built in).\n"
			"; If a game patch ever moves it: console (developer 1), getpos, paste the\n"
			"; three numbers after 'setpos' here (trailing ;setang is harmless), press\n"
			"; F6 and stand still ~1 s - SILTA locks the new offset (toast + log).");
		config.SetValue("camera", "burn_in_accent_color", "FFEB96",
			"; Caption top-line colour (hex RRGGBB).");
		config.SetValue("camera", "burn_in_text_color", "E6E6E6",
			"; Caption bottom-line colour (hex RRGGBB).");
		config.SetValue("camera", "burn_in_style", "band",
			"; Caption look: 'band' = classic dark strip with two lines; 'plain' = the\n"
			"; same two lines with a drop shadow, no strip; 'minimal' = one small quiet\n"
			"; line (name + date) with a shadow.");
		config.SetBoolValue("camera", "burn_in_top", false,
			"; Put the caption along the top edge instead of the bottom.");
		config.SetDoubleValue("camera", "burn_in_band", 0.35,
			"; Caption band darkness: 0 = solid black strip, 1 = no strip (text only).");
		config.SetBoolValue("camera", "subfolders", true,
			"; Sort photos into per-site subfolders, e.g. DCIM\\HammerValleyReservoir\\.");
		config.SetBoolValue("camera", "survey_log", true,
			"; Append every photo (file, site, time, coords) to DCIM\\survey_log.txt.");
		config.SetBoolValue("camera", "asset_tag", true,
			"; Include an N.C.G. asset tag (site + filename) in the EXIF description.");
		config.SetLongValue("camera", "player_origin_offset", 0,
			"; *** DEBUG ONLY *** Player-origin source for EXIF coordinates. Leave at 0\n"
			"; = built-in (offset 0x2C). Set a positive byte offset to override it if a\n"
			"; future patch moves the struct, or -1 to disable coordinates entirely.");
		config.SetBoolValue("camera", "exif_gps", true,
			"; Map coordinates to EXIF GPS tags. Cosmetic mapping: the world origin is\n"
			"; anchored where Stolland canonically sits - the open Baltic Sea between\n"
			"; Sweden (NE) and Denmark (S), per the Stalburg wiki - so photo viewers\n"
			"; drop your survey pins on Stolland's waters.");
		config.SetDoubleValue("camera", "gps_lat0", 57.0, "; GPS latitude at world origin (default: Stolland, Baltic Sea).");
		config.SetDoubleValue("camera", "gps_lon0", 19.0, "; GPS longitude at world origin (default: Stolland, Baltic Sea).");
		config.SetDoubleValue("camera", "gps_units_per_degree", 100000.0,
			"; World units per degree of latitude/longitude (for exif_gps).");

		config.SetValue("counters", "defects_color", "E0E0E0",
			"; ===== Per-category counter rows =====\n; *_color: hex RRGGBB for that row (rows still turn complete_color when done).\n; *_show: set false to hide that row entirely.");
		config.SetBoolValue("counters", "defects_show", true);
		config.SetValue("counters", "corruption_color", "FF6E6E");
		config.SetBoolValue("counters", "corruption_show", true);
		config.SetValue("counters", "repairs_color", "6ED1FF");
		config.SetBoolValue("counters", "repairs_show", true);
		config.SetValue("counters", "geocaches_color", "FFD96E");
		config.SetBoolValue("counters", "geocaches_show", true);
		config.SetValue("counters", "flowmeters_color", "B58CFF");
		config.SetBoolValue("counters", "flowmeters_show", true);
		config.SetValue("counters", "complete_style", "color",
			"; How a finished category is shown: color (flip to complete_color),\n; check (append a checkmark), or dim (fade the row).");
		config.SetBoolValue("counters", "show_total", true,
			"; Show an overall completion line (Total: cur / max (pct%)).");
		config.SetBoolValue("counters", "canon_labels", false,
			"; Use the game's own wording for the rows (Photo spots / Corruption docs / etc.).");
		config.SetBoolValue("counters", "show_progress", true,
			"; Show a brief progress popup (per-category %, next achievement) when the cursor is out.");
		config.SetDoubleValue("counters", "progress_seconds", 5.0,
			"; Seconds the progress popup stays before fading.");

		config.SetValue("inventory", "flashlight_color", "FFE08A",
			"; ===== Battery overlay colours (hex RRGGBB) =====");
		config.SetValue("inventory", "camera_color", "8AD0FF");
		config.SetValue("inventory", "oscoins_color", "FFD96E");
		config.SetBoolValue("inventory", "battery_icons", true,
			"; Draw a small battery glyph next to the flashlight and camera lines.");
		config.SetBoolValue("inventory", "show_held", false,
			"; Show what you're holding with E (the held object's name), read from the\n"
			"; player's networked heldObject field. Off by default.");
		config.SetBoolValue("inventory", "show_flashlight_upgrade", false,
			"; Show a Flashlight: upgraded line once you have the flashlight upgrade.");
		config.SetValue("inventory", "pickup_watch", "",
			"; Novelty tally: counts each object you pick up (hold with E) whose\n"
			"; name contains this text, case-insensitive. e.g. osmo counts beers.\n"
			"; Empty = off.");
		config.SetValue("inventory", "pickup_label", "Picked up",
			"; Label shown before the pickup tally, e.g. Osmo olut.");
		config.SetBoolValue("binocular", "enabled", true,
			"; Binocular zoom mask: two-circle viewport drawn over the game while the\n"
			"; zoom key is held (default middle mouse, like INFRA/Portal 2).");
		config.SetValue("binocular", "key", "0x04",
			"; Activation key (vk hex/dec). 0x04 = middle mouse.");
		config.SetBoolValue("binocular", "hide_on_phone", true,
			"; Hide the scope while the phone/call is out (also fixes ESC state-flip).");
		config.SetBoolValue("binocular", "hide_on_flashlight", false,
			"; Hide the scope while the flashlight is ON (flashlightEnabled @0x1848).");
		config.SetValue("binocular", "camera_offset", "",
			"; OPTIONAL player-struct offset (hex/dec) of a 'camera is out' flag; when\n"
			"; that int is non-zero the scope hides. Empty = disabled. There is no\n"
			"; verified offset yet - find one in Cheat Engine and put it here to enable.");
		config.SetBoolValue("binocular", "toggle", true,
			"; false = hold to look, true = press to toggle.");
		config.SetLongValue("binocular", "opacity", 255,
			"; 0-255 darkness of the mask outside the circles (255 = solid black).");
		config.SetLongValue("binocular", "softness", 24,
			"; Edge feather in pixels (higher = softer circle edge).");
		config.SetDoubleValue("binocular", "radius", 0.46,
			"; Circle radius as a fraction of screen height.");
		config.SetDoubleValue("binocular", "separation", 0.13,
			"; Half-distance between the two eyes as a fraction of screen width.");
		config.SetValue("binocular", "color", "0,0,0",
			"; Mask colour R,G,B (0-255). Default black.");
		config.SetLongValue("binocular", "fade_ms", 120,
			"; Fade in/out duration in milliseconds.");
		config.SetBoolValue("binocular", "sound", false,
			"; Play the phone deploy/holster jacket sound on zoom in/out. OFF: the\n"
			"; playgamesound route isn't firing reliably on the current build, so it's\n"
			"; disabled until fixed - the sound_deploy/sound_holster names below are\n"
			"; kept for when it works again.");
		config.SetValue("binocular", "sound_deploy", "Item.Deploy",
			"; Soundscript played on zoom in (playgamesound <name>).");
		config.SetValue("binocular", "sound_holster", "Item.Holster",
			"; Soundscript played on zoom out.");
		config.SetValue("binocular", "phone_weapon_offset", "0x890",
			"; EHANDLE offset (hex/dec) of the active weapon. When it resolves to phone_class the scope hides. Find it with [speedrun] scan_offsets while the phone is out - look for 'SCAN handle @0x... -> class=infra_phone'. Empty = off.");
		config.SetValue("binocular", "phone_class", "infra_phone",
			"; Classname that counts as 'phone out' for phone_weapon_offset.");
		config.SetBoolValue("binocular", "fov_gate", false,
			"; EXPERIMENTAL, off. Would drive the scope off m_iFOV instead of the key\n"
			"; toggle, but INFRA doesn't route its zoom through this field on the tested\n"
			"; build, so it's disabled. Leave false; the scope uses the key toggle.");
		config.SetValue("binocular", "fov_offset", "0xC10",
			"; Player-struct offset (hex/dec) of m_iFOV (int). 0xC10 on this build.");
		config.SetLongValue("binocular", "fov_zoom_max", 60,
			"; FOV at or below which counts as 'zoomed' (scope shown). The default FOV\n"
			"; is wider than this; the binocular zoom is much narrower.");
		config.SetBoolValue("inventory", "coin_icon", true,
			"; Draw a coin glyph next to OS Coins (appears once you have at least 1).");
		config.SetBoolValue("inventory", "flashlight_gauge", true,
			"; Digital battery gauge near the bottom of the screen. Without a charge\n"
			"; offset (below) it can only show the battery COUNT, appearing briefly\n"
			"; when it changes. With the offset set it tracks the real charge live.");
		config.SetLongValue("inventory", "flashlight_charge_offset", 0,
			"; *** DEBUG ONLY *** LIVE flashlight charge source. Leave at 0 = built-in\n"
			"; (offset 0x184C, percent of\n"
			"; the current battery, found via SILTA autoscan - works on the current\n"
			"; game build). Set a positive byte offset to override it if a future\n"
			"; game patch moves the struct (re-run charge_autoscan to find it), or\n"
			"; -1 to disable the live gauge (falls back to battery count).");
		config.SetLongValue("inventory", "flashlight_gauge_max", 0,
			"; Full-gauge value. 0 = auto (1000 with charge offset, 10 for count).");
		config.SetBoolValue("inventory", "charge_autoscan", false,
			"; *** DEBUG ONLY *** - normally NOT needed (the charge offset is built in).\n"
			"; If a game patch ever moves it: turn this on, flashlight ON ~15 s, and\n"
			"; SILTA finds the new offset (toast + silta.log); put it in\n"
			"; flashlight_charge_offset and turn this back off.");
		config.SetDoubleValue("inventory", "flashlight_gauge_seconds", 3.0,
			"; How long the gauge lingers after the last charge drop. The flashlight\n"
			"; drains 1 unit every ~2 s, so values under ~2.5 make the gauge blink\n"
			"; between ticks instead of staying up.");
		config.SetDoubleValue("inventory", "flashlight_gauge_fade", 0.4,
			"; Smooth fade-out duration (seconds) at the end of the linger.");
		config.SetBoolValue("inventory", "flashlight_gauge_numbers", false,
			"; Show the % text (and the spare-battery count) on the gauge.");
		config.SetDoubleValue("inventory", "upgraded_days", 60.0,
			"; Cosmetic 'days remaining' shown under the gauge for the UPGRADED flashlight\n"
			"; (the late-game one, which is effectively infinite) - pure flavour, counts\n"
			"; down slowly with flashlight-on time. 0 = off. The NORMAL flashlight instead\n"
			"; shows its real time-to-empty, estimated live. Both only appear on the\n"
			"; 'default' or 'custom' gauge skin (the 'subtle' default stays clean).");
		config.SetValue("inventory", "flashlight_gauge_skin", "subtle",
			"; Gauge skin: default (instrument panel), subtle (slim transparent bar),\n"
			"; or custom (panel layout with the colors below).");
		config.SetLongValue("inventory", "gauge_x", -1,
			"; Gauge screen position (top-left corner, pixels). -1 -1 = automatic\n"
			"; bottom-center. Easiest way to set it: unlock overlays (F11) and drag\n"
			"; the gauge with the mouse - the position saves here automatically.");
		config.SetLongValue("inventory", "gauge_y", -1);
		config.SetValue("inventory", "gauge_custom_bg", "0C0E12",
			"; Custom gauge colors (hex RRGGBB), used when flashlight_gauge_skin = custom.");
		config.SetValue("inventory", "gauge_custom_frame", "46546E");
		config.SetValue("inventory", "gauge_custom_label", "96AAC8");
		config.SetValue("inventory", "gauge_custom_fill_high", "78DC78");
		config.SetValue("inventory", "gauge_custom_fill_mid", "EBC85A");
		config.SetValue("inventory", "gauge_custom_fill_low", "EB5A50");
		config.SetValue("inventory", "hidden_maps", "",
			"; Comma-separated map-name fragments where the inventory overlay is hidden\n"
			"; entirely (maps that never use it - the office prologue has no flashlight\n"
			"; or camera). Add more fragments if other maps follow the same logic.");

		config.SetBoolValue("notes", "enabled", true,
			"; ===== Notes scratchpad =====\n; A resizable/movable window to jot puzzle/secret/ARG notes; text is saved to\n; silta_notes.txt. Toggle with the notes hotkey.");
		config.SetValue("notes", "text_color", "EBEBDC", "; Hex RRGGBB for the notes text.");
		config.SetValue("notes", "skin", "ncg",
			"; Notes skin: ncg (memo letterhead) | pad (yellow legal pad) | plain |\n"
			"; geolog (geocache log) | custom (colors below).");
		config.SetValue("notes", "custom_paper", "F5F5ED",
			"; Custom-skin colors (hex RRGGBB / RRGGBBAA), used when skin = custom.\n"
			"; rule/margin with alpha 00 = no ruled lines / no margin line.");
		config.SetValue("notes", "custom_ink", "1A1F33");
		config.SetValue("notes", "custom_rule", "7896CC00");
		config.SetValue("notes", "custom_margin", "D25A5A00");
		config.SetBoolValue("notes", "open_with_phone", false,
			"; Auto-open the notes window whenever the cursor is out (phone/menu).");
		config.SetDoubleValue("notes", "font_scale", 1.0,
			"; Text size multiplier for the notes window (1.0 = default).");

		config.SetBoolValue("sketch", "enabled", true,
			"; ===== Sketchbook (NCG survey sketch sheet) =====\n; A paintable canvas; export saved to sketches\\NCG_SURVEY_#####.png.");
		config.SetLongValue("sketch", "size", 1000,
			"; Square canvas resolution in pixels (used when width/height are 0).");
		config.SetLongValue("sketch", "width", 0,
			"; Canvas width in pixels (0 = use 'size'). Set width AND height for a\n"
			"; rectangular page. The canvas keeps this exact shape in-game: you can\n"
			"; only resize/enlarge the window (it letterboxes), never distort the page.");
		config.SetLongValue("sketch", "height", 0,
			"; Canvas height in pixels (0 = use 'size').");
		config.SetBoolValue("sketch", "survey_sheet", true,
			"; Draw a faint survey grid + an N.C.G. title block on the page.");
		config.SetBoolValue("sketch", "transparent", false,
			"; Transparent page so you can trace over the in-game scenery.");
		config.SetBoolValue("sketch", "smooth", true,
			"; Canvas display: false = crisp (point sampling, no edge fringe),\n; true = smooth (bilinear, softer but can fringe stroke edges).");
		config.SetLongValue("sketch", "default_brush", 4, "; Starting brush size (1-40).");
		config.SetLongValue("sketch", "default_brush_type", 0,
			"; Starting brush: 0 Pen, 1 Marker (soft), 2 Spray, 3 Chalk, 4 Square,\n"
			"; 5 Pencil, 6 Highlighter (translucent), 7 Splatter.");
		config.SetValue("sketch", "paper_color", "F7F5EB",
			"; Sketchbook colors (hex RRGGBB, or RRGGBBAA where alpha matters).\n"
			"; paper_color = window background; ink_color = toolbar text;\n"
			"; grid_color = survey grid (supports alpha); letterhead_color = the\n"
			"; N.C.G. header, rule and title block. Grid/letterhead apply on the\n"
			"; next Clear / new sheet.");
		config.SetValue("sketch", "ink_color", "141A29");
		config.SetValue("sketch", "grid_color", "6E7D966E");
		config.SetValue("sketch", "letterhead_color", "141E4B");
		config.SetValue("sketch", "default_ink", "1A1F66", "; Starting ink colour (hex RRGGBB).");

		config.SetValue("survey", "surveyor", "M. SILTANEN",
			"; ===== Survey identity (sketch title block + photo caption) =====\n; Surveyor name stamped on sketches and burned into photos.");
		config.SetValue("survey", "date", "08.08.2016",
			"; In-world survey base date (day 1) stamped on sketches and photos, DD.MM.YYYY.");
		config.SetBoolValue("survey", "date_auto", true,
			"; Advance the date/time per map to match INFRA's canon timeline: the game\n"
			"; starts the morning of the base date and crosses midnight into the next day\n"
			"; at officeblackout (so the reactor/endings read 09.08.2016). Also drives the\n"
			"; EXIF time when exif_datetime_auto is on. Off = use the fixed date above.");

		config.SetBoolValue("calculator", "enabled", true,
			"; ===== N.C.G. field calculator =====\n; Calculator with scientific, programmer (bases/bitwise) and text/cipher\n; (hex<->ASCII, Caesar) modes, plus structural-analyst helpers.");
		config.SetValue("calculator", "mode", "basic",
			"; Startup mode: basic | scientific | programmer | text.");
		config.SetValue("calculator", "custom_window", "1C1F21",
			"; Custom-skin colors (hex RRGGBB), used when skin = custom. Easiest way\n"
			"; to edit them: the calculator's in-game Style tab + 'Save to silta.ini'.");
		config.SetValue("calculator", "custom_button", "333840");
		config.SetValue("calculator", "custom_button_hover", "4D545E");
		config.SetValue("calculator", "custom_button_active", "66571F");
		config.SetValue("calculator", "custom_accent", "8C9EBF");
		config.SetValue("calculator", "custom_display", "FFBD33");
		config.SetValue("calculator", "custom_display_bg", "0D0F0D");
		config.SetValue("calculator", "skin", "ncg",
			"; Calculator skin: ncg (default instrument) or osmo (Osmo Olut beer theme).");

		config.SetBoolValue("ending", "enabled", true,
			"; ===== N.C.G. study outlook =====\n; Panel turning your photo/corruption tallies into the game's ending thresholds.");

		config.SetBoolValue("contact_sheet", "enabled", true,
			"; ===== Photo contact sheet =====\n; Thumbnail grid of this session's photos with a click-to-isolate zoom view.");
		config.SetValue("contact_sheet", "sort", "name",
			"; Contact sheet order: name | date_new (newest first) | date_old. Pinned\n"
			"; photos (star in the viewer) always sort first.");

		config.SetBoolValue("speedrun", "show_timer", false,
			"; Show an on-screen run timer (accumulates during gameplay, pauses in\n"
			"; menus). For speedrunning.");
		config.SetBoolValue("speedrun", "show_velocity", false,
			"; Draw horizontal speed in Hammer units/sec, themed to the overlay (like a\n"
			"; styled cl_showpos). Needs velocity_offset set to actually read a number.");
		config.SetBoolValue("speedrun", "position_axis", false,
			"; Label the position readout as 'X: Y: Z:' instead of three bare numbers.");
		config.SetBoolValue("speedrun", "show_position", false,
			"; Draw player position X Y Z (like cl_showpos). Needs position_offset.");
		config.SetValue("speedrun", "position_offset", "0x2C",
			"; Player-struct offset (hex/dec) of m_vecOrigin (3 floats). Empty = off. Find it in Cheat Engine like velocity; logged so you can confirm it's sane.");
		config.SetValue("speedrun", "probe_offset", "",
			"; OFFSET FINDER: dumps probe_count floats from here to silta.log once/sec. Sweep near health (0x210) while moving to spot velocity (changes) or position (big coords). Empty = off.");
		config.SetLongValue("speedrun", "probe_count", 8,
			"; How many consecutive floats the probe dumps (1-24).");
		config.SetValue("camera", "radiation_offset", "0xDE4",
			"; Player-struct offset (hex/dec) of m_flgeigerRange - the geiger/radiation\n"
			"; intensity (smaller = closer to a source). 0xDE4 from this build's\n"
			"; UpdateGeigerCounter. Feeds the (planned) proportional photo grain. 0 = off.");
		config.SetBoolValue("inventory", "flashlight_subtle_timer", false,
			"; Show the time-left readout on the SUBTLE gauge skin too (it's hidden there\n"
			"; by default). Normal flashlight = real battery time; upgraded = the cosmetic\n"
			"; days countdown. Only affects the subtle skin.");
		config.SetBoolValue("inventory", "flashlight_debug", false,
			"; Log the flashlight state ~1/s (even with verbose off): upgraded flag\n"
			"; @0x18A4, on/off, and whether the charge/battery counters were found. Use\n"
			"; it to see why the gauge is (not) showing for the upgraded flashlight.");
		config.SetBoolValue("camera", "photo_radiation_noise", true,
			"; Add radiation 'grain' (speckle) to photos taken in radiation. Binary: it\n"
			"; keys off the geiger (m_flgeigerRange), so it works on maps that use it\n"
			"; (e.g. infra_ee_wasteland). On name-matched maps with no live geiger (the\n"
			"; reactor) it fires on ~half your shots at random. Radiation maps only.");
		config.SetDoubleValue("camera", "radiation_noise_strength", 0.5,
			"; Grain amount, 0 (none) .. 1 (heavy).");
		config.SetValue("camera", "radiation_noise_color", "rgb",
			"; Speckle look: 'rgb' = saturated red/green/blue hot pixels with some\n"
			"; white/cyan/magenta - what a real sensor does under radiation; 'bw' =\n"
			"; black/white film fog; 'white' = white-only.");
		config.SetValue("camera", "radiation_noise_pattern", "clusters",
			"; 'speckle' = single pixels; 'clusters' = some hits bloom into 2x2-ish\n"
			"; blobs (closest to real sensor damage); 'streaks' = some become short\n"
			"; 3-6px tracks (cosmic-ray style).");
		config.SetBoolValue("camera", "radiation_exif_corruption", true,
			"; Immersion: photos taken in radiation have a chance (scaled by dose) of the\n"
			"; saved file's METADATA being corrupted - garbled EXIF text, an impossible\n"
			"; or wiped timestamp, scrambled GPS. The image and file always open fine;\n"
			"; only the recorded data is damaged, as if the sensor/clock took hits. Very\n"
			"; rarely (heavy dose) the burned-in date on the photo itself glitches too.");
		config.SetDoubleValue("camera", "radiation_exif_chance", 1.0,
			"; Multiplier on the corruption probability (0 = never, 1 = default, >1 more).");
		config.SetBoolValue("camera", "radiation_noise_over_caption", false,
			"; Also grain the burned-in caption (radiation doesn't respect the stamp).\n"
			"; false keeps the caption clean and readable.");
		config.SetValue("radiation_zones", "zone1", "reactor box -540 -395 -135 710 400 545 0.7 300",
			"; ============================ RADIATION ZONES ============================\n"
			"; Hand-placed radiation volumes for maps where the game's geiger can't tell\n"
			"; SILTA where the radiation is (the reactor reads a flat value). Inside a\n"
			"; zone, photos get radiation grain (needs photo_radiation_noise = true);\n"
			"; outside every zone they're clean. Any map that defines at least one zone\n"
			"; turns OFF the '~random on name-matched maps' fallback - your zones become\n"
			"; the authority for that map.\n"
			";\n"
			"; Add up to 64 zones: keys zone1, zone2, ... zone64. Each is either a\n"
			"; SPHERE or a BOX, keyed to a map by a fragment of its name.\n"
			";\n"
			";   SPHERE:  zoneN = <map> <x> <y> <z> <radius> [strength] [ramp_sec]\n"
			";   BOX:     zoneN = <map> box <x1> <y1> <z1> <x2> <y2> <z2> [strength] [ramp_sec]\n"
			";\n"
			"; Values:\n"
			";   <map>      part of the map file name, e.g. 'reactor' matches\n"
			";              infra_c10_m2_reactor. Longest match wins if several apply.\n"
			";   x y z      world coordinates of the sphere CENTER (Source units).\n"
			";   radius     sphere radius in units (a big room is ~500-1000).\n"
			";   x1..z2     the two opposite CORNERS of a box (any order; normalized).\n"
			";   strength   optional 0..1 grain amount for this zone; overrides the\n"
			";              global radiation_noise_strength. Omit = use the global.\n"
			";   ramp_sec   optional. If > 0 the exposure BUILDS over cumulative time\n"
			";              spent in the zone: ~20% strength on entry, full after this\n"
			";              many seconds inside (like the game's dose). The clock pauses\n"
			";              when you leave and resets when the map changes. Omit = instant.\n"
			";\n"
			"; Optional companion key, one per zone:\n"
			";   zoneN_trigger = <x> <y> <z> <radius>\n"
			";     The zone stays ASLEEP (no grain) until the player first enters this\n"
			";     small trigger sphere; then it arms for the rest of the map. Use it so\n"
			";     a room only 'goes hot' after you reach the point where it should.\n"
			";\n"
			"; Collecting coordinates: bind [hotkeys] mark_position, stand where you want\n"
			"; a center/corner, press it - a ZONE-MARK line with map + x y z is written\n"
			"; to silta.log (and shown on screen). Mark a couple of corners for a box, or\n"
			"; center + a wall for a sphere radius.\n"
			";\n"
			"; Examples:\n"
			";   zone1 = npp 512 -256 64 700 1.0            ; sphere, full strength\n"
			";   zone7 = reactor box -540 -395 -135 710 400 545 0.7 300  ; box, ramps 5 min\n"
			";   zone7_trigger = -136 527 34 120            ; ...but only after you reach here\n"
			";\n"
			"; Defaults below are the reactor (turbine hall box that ramps after a trigger,\n"
			"; + the chamber beneath it) and the bunker (lab / demon core / uranium hangar),\n"
			"; all surveyed in-game.");
		config.SetValue("radiation_ambient", "roof", "0.35 0.3",
			"; =========================== AMBIENT RADIATION ==========================\n"
			"; A map-wide random radiation baseline, applied everywhere the player is\n"
			"; NOT standing inside a [radiation_zones] volume. Use it for maps that are\n"
			"; radioactive all over rather than in one spot.\n"
			";\n"
			";   <map_fragment> = <base 0..1> [variance 0..1]\n"
			";\n"
			";   <map_fragment>  part of the map name, like the zones above.\n"
			";   base            center grain amount for every photo on the map.\n"
			";   variance        optional random swing: each photo picks a value in\n"
			";                   base +/- variance (clamped 0..1). Omit = steady 'base'.\n"
			";\n"
			"; Precedence: inside a zone -> the zone wins; outside -> this ambient value;\n"
			"; a zone-map with no ambient entry -> clean outside its zones.\n"
			"; Add any number of maps. Defaults:\n"
			"; roof - mild, with wide random lows and highs.");
		config.SetValue("radiation_ambient", "wasteland", "0.8 0.2",
			"; wasteland: fixed-high with some random.");
		config.SetValue("radiation_ambient", "bunker", "0.2 0.15",
			"; bunker: low background everywhere; the lab/hangar/demon-core zones spike it.");
		config.SetValue("radiation_zones", "zone1_trigger", "-136 527 34 120",
			"; zone1 sleeps until this small sphere is touched (per map) - the spot where\n"
			"; the reactor radiation actually starts ramping. Format: x y z radius.");
		config.SetValue("radiation_zones", "zone2", "reactor 7 -3 -1080 250 1.0",
			"; The lower reactor chamber (surveyed) - deadlier, full grain immediately.");
		config.SetValue("radiation_zones", "zone3", "bunker box -7443 -3414 -104 -6820 -2997 52 0.85",
			"; Bunker LABORATORY (surveyed) - 'above-average radiation', demon core room.");
		config.SetValue("radiation_zones", "zone4", "bunker -6927 -3295 -43 90 1.0",
			"; The demon core itself - small, maximum radiation.");
		config.SetValue("radiation_zones", "zone5", "bunker box -6676 -4437 -435 -6057 -2863 -181 0.8",
			"; Bunker URANIUM HANGAR (surveyed) - the cylinder storage room.");
		config.SetBoolValue("camera", "radiation_readout", false,
			"; [DEBUG] Log the live geiger value ~1/s (even with verbose off) so you can\n"
			"; confirm it drops near a radiation area. Turn off once verified.");
		config.SetBoolValue("speedrun", "scan_offsets", false,
			"; AUTO-FINDER (no Cheat Engine needed). Sweeps the whole player struct and reports likely velocity/position offsets to silta.log every 2s. Turn on, then WALK for a few seconds and STAND STILL a few times; look for 'SCAN vel?' / 'SCAN pos?' lines, copy the offsets into velocity_offset / position_offset, then turn this back off.");
		config.SetBoolValue("speedrun", "death_toast", false,
			"; Pop a 'Death #n' toast when you die (the death counter still increments either way).");
		config.SetLongValue("speedrun", "panel_x", 12,
			"; Speedrun panel starting position, pixels from the top-left. It's still");
		config.SetLongValue("speedrun", "panel_y", 12,
			"; draggable when overlays are unlocked (F11); this sets where it first appears.");
		config.SetDoubleValue("speedrun", "bg_alpha", 0.35,
			"; Panel background opacity, 0 (invisible) .. 1 (solid).");
		config.SetDoubleValue("speedrun", "scale", 1.0,
			"; Panel text/size scale (1.0 = normal, 1.5 = bigger, 0.8 = smaller).");
		config.SetValue("speedrun", "velocity_offset", "0x168",
			"; Player-struct offset (hex/dec) of m_vecVelocity (3 floats). 0x168 was found\n"
			"; via scan_offsets on this INFRA build (0 standing, ground speed moving); the\n"
			"; value self-logs so you can confirm. Empty/0 = off.");
		config.SetBoolValue("speedrun", "count_deaths", false,
			"; Count deaths next to the timer / in the end report. Requires\n"
			"; health_offset below (found via Cheat Engine). Off by default.");
		config.SetValue("speedrun", "health_offset", "0x210",
			"; Hex offset of the player's m_iHealth within the server entity. 0x210 was\n"
			"; read from server.dll's datadesc for this INFRA build; verify in the log\n"
			"; (enable count_deaths - it prints 'player health = N' on change). Empty =\n"
			"; death counter disabled.");
		config.SetBoolValue("speedrun", "timer_in_report", true,
			"; Include run time (and deaths, if counted) in the end-of-game report.");
		config.SetBoolValue("health", "show_bar", false,
			"; Max Payne-style silhouette health bar (debug). Fills green->red with\n"
			"; the player's health, read at [speedrun] health_offset. Off by default.");
		config.SetLongValue("health", "max", 100,
			"; Health value treated as 100%% full for the bar.");
		config.SetBoolValue("health", "fill_gradient", true,
			"; true = vertical gradient inside the fill (liquid look), false = flat.");
		config.SetLongValue("health", "bar_px", 110,
			"; Silhouette height in pixels when the SVG art loads. A loose 'health.svg' next to the game exe overrides the embedded art (edit + reload to iterate).");
		config.SetBoolValue("health", "no_background", false,
			"; true = no window background panel behind the silhouette.");
		config.SetBoolValue("health", "show_hp", true,
			"; Draw the HP number under the silhouette.");
		config.SetValue("health", "fill_full", "95,225,110",
			"; Fill colour R,G,B (0-255) at full health. Default = INFRA mushroom green.");
		config.SetValue("health", "fill_low", "220,60,55",
			"; Fill colour R,G,B at low health (the fill lerps full->low as HP drops).");
		config.SetValue("health", "empty_color", "38,40,46",
			"; Colour R,G,B of the drained (unfilled) part of the silhouette.");
		config.SetBoolValue("log", "verbose", false,
			"; ===== Logging =====\n; Verbose silta.log: timestamps every line, flushes immediately (so a crash\n; leaves the last action in the log), and adds debug breadcrumbs. Turn on when\n; hunting a bug or filing a report.");

		config.SetBoolValue("watermark", "enabled", true,
			"; ===== Version watermark =====\n; Small white 'SILTA v1.0' tag, shown ONLY in the main menu.");
		config.SetLongValue("watermark", "corner", 3,
			"; Corner: 0 top-left, 1 top-right, 2 bottom-left, 3 bottom-right.");
		config.SetValue("watermark", "text", "",
			"; Main-menu watermark text. Empty = \"SILTA v<version>\" automatically.\n"
			"; Set to any string to override it.");

		config.SetBoolValue("report", "enabled", true,
			"; ===== End-of-game survey report =====\n; On reaching an ending map, write NCG_Survey_Report.txt to the game folder\n; and show a themed in-game popup with the verdict.");
		config.SetValue("report", "ending_maps", "infra_c11_ending_1,infra_c11_ending_2,infra_c11_ending_3",
			"; Comma-separated map-name fragments that count as 'the end'; the report\n"
			"; fires when the current map name contains any of them.");
		config.SetDoubleValue("report", "popup_seconds", 12.0,
			"; How long the report popup stays on screen.");
		config.SetValue("report", "debug_trigger", "",
			"; *** DEBUG ONLY *** Press this key to force the end-of-game report (file\n"
			"; + popup) from the current counters, for testing. Empty = disabled.\n"
			"; Accepts names/hex/decimal like [hotkeys], e.g. X.");
		config.SetBoolValue("report", "show_reading", true,
			"; Add 'Reading M:SS' to the report - total wall time spent with a document\n"
			"; open (currentDocument valid). Hidden if under a second.");
		config.SetBoolValue("report", "show_pickups", true,
			"; Add 'Pickups N' + 'Favorite <name> xM' to the report - every held-object\n"
			"; grab, and the most-grabbed one (friendly label / targetname / model).");
		config.SetValue("report", "start_map", "infra_c1_m1_office",
			"; The map that counts as 'the beginning'. A run that starts here plants a\n"
			"; marker in the save, so the report stays valid across save/load; a\n"
			"; chapter-select / mid-game start is stamped PARTIAL.");
		config.SetBoolValue("report", "reset_on_start", true,
			"; When the start map loads fresh, reset the session timer / deaths / pickups\n"
			"; so a full run measures only that run.");

		config.SetBoolValue("ui", "button_nav", false,
			"; ===== Button navigation (hotkey-free mode) =====\n"
			"; ON: an on-screen toolbar (top-center) with a button per feature - Counters,\n"
			"; Batteries, Study, Contact, Notes, Sketch, Calc, Edit, Reload, Hide all - is\n"
			"; the primary way to open things, so hotkeys become optional. It shows while\n"
			"; the cursor is up (main menu / pause / a SILTA window open), captures the\n"
			"; mouse only while hovered, and hides the bind wizard + hotkey tip bar.\n"
			"; Switch on the fly with the toggle_button_nav hotkey (default End) or the\n"
			"; toolbar's 'Keys mode' button. OFF = conventional hotkeys.");
		config.SetDoubleValue("ui", "button_nav_idle_alpha", 0.35,
			"; How visible the toolbar is while the mouse ISN'T on it: 1 = solid,\n"
			"; 0.35 = faded (default), 0.05 = nearly invisible. It always goes fully\n"
			"; opaque when you hover it.");
		config.SetBoolValue("ui", "button_nav_keys_fallback", true,
			"; In button mode, keep hotkeys working as a secondary path (true) or turn\n"
			"; them off entirely so only the buttons act (false). The toggle_button_nav\n"
			"; key always works either way.");
		config.SetValue("hotkeys", "toggle_button_nav", "End",
			"; Switch between conventional hotkeys and the on-screen button toolbar.");
		config.SetValue("hotkeys", "toggle_menu", "Insert",
			"; ===== Hotkeys =====\n"
			"; Show / hide ALL overlays. This is the main key and IS rebindable (it used\n"
			"; to be locked to Insert). Key format for every hotkey below: a name like\n"
			"; Insert / Home / End / Space / Delete / PgUp, an F-key like F5, a single\n"
			"; letter or digit like K or 5, or a raw virtual-key code in hex like 0x2D.\n"
			"; Leave a key blank to keep its built-in default; set it to 0 to unbind it.");
		config.SetBoolValue("hotkeys", "bind_wizard_button_menu", true,
			"; Show the 'SILTA - Bind keys' button on the MAIN MENU. Opens a press-to-\n"
			"; capture rebinding wizard that records the real key you press - the fix for\n"
			"; binds not working on non-US keyboard layouts. Saves to silta_binds.ini.");
		config.SetBoolValue("hotkeys", "bind_wizard_button_ingame", false,
			"; Also show that button IN-GAME at the pause menu (ESC). Off by default so it\n"
			"; only appears on the main menu.");
		config.SetDoubleValue("hotkeys", "bind_wizard_button_x", -1.0,
			"; Button position on the menu in pixels. -1 = auto (bottom-left, over the\n"
			"; INFRA version). Set both x and y to place it yourself (top-left origin).");
		config.SetDoubleValue("hotkeys", "bind_wizard_button_y", -1.0);
		config.SetValue("hotkeys", "mark_position", "",
			"; Log the current map + player position (ZONE-MARK line in silta.log) and\n"
			"; toast it - for collecting coordinates, e.g. to define [radiation_zones].\n"
			"; Blank = unbound.");
		config.SetValue("hotkeys", "reload_config", "F6",
			"; ===== Hotkeys =====\n"
			"; Keys accept names (F1..F12, INSERT, HOME, A..Z, NUMPAD0..9...), hex\n"
			"; (0x74) or decimal virtual-key codes (116).\n"
			"; ===== Hotkeys (Win32 virtual-key codes; 0 = disabled) =====\n; F6=0x75 F7=0x76 F8=0x77 F9=0x78 F10=0x79 F11=0x7A F12=0x7B. INS still toggles all.\n; Reload this ini live (colors/corners/sizes) without restarting.");
		config.SetValue("hotkeys", "toggle_counters", "F7", "; Show/hide the counters overlay.");
		config.SetValue("hotkeys", "toggle_inventory", "F8", "; Show/hide the battery overlay.");
		config.SetValue("hotkeys", "cycle_counters_corner", "F9", "; Move counters to the next screen corner.");
		config.SetValue("hotkeys", "cycle_inventory_corner", "F10", "; Move inventory to the next screen corner.");
		config.SetValue("hotkeys", "toggle_lock", "F11", "; Unlock to drag overlays with the mouse; lock snaps them back.");
		config.SetValue("hotkeys", "reset_position", "F12", "; Snap both overlays back to their configured corners.");
		config.SetValue("hotkeys", "toggle_notes", "F4", "; Show/hide the notes scratchpad.");
		config.SetValue("hotkeys", "toggle_sketch", "F3", "; Show/hide the NCG sketchbook.");
		config.SetValue("hotkeys", "toggle_calculator", "F2", "; Show/hide the field calculator (incl. cipher/programmer tools).");
		config.SetValue("hotkeys", "toggle_ending", "F1", "; Show/hide the study-outlook (ending predictor) panel.");
		config.SetValue("hotkeys", "toggle_contact", "F5", "; Show/hide the photo contact sheet.");
		config.SetValue("hotkeys", "clear_log", "0xBF",
			"; Truncate silta.log (0xBF = the / key). Handy before reproducing a bug.");
		config.SetValue("hotkeys", "dump_held", "",
			"; Log the FULL identity of the object you're holding (class + targetname +\n"
			"; model + handle) to silta.log, plus a toast. Grab a prop with E, press this,\n"
			"; then copy a distinctive token into [pickup_names]. Empty = disabled.");
		config.SetValue("hotkeys", "key_color", "",
			"; Hotkey tip bar styling (hex RRGGBB). Empty = follow the overlay theme\n"
			"; colors (complete_color for keys, text_color for descriptions).");
		config.SetValue("hotkeys", "text_color", "");
		config.SetBoolValue("hotkeys", "use_polling", false,
			"; *** EXPERIMENTAL *** Input fallback. If hotkeys do nothing on a machine\n"
			"; (verbose silta.log shows NO 'hotkey: keydown' lines), the window isn't\n"
			"; delivering key messages to the overlay. Set true to poll the keys each\n"
			"; frame instead (only while the game window is focused). Set [log] verbose\n"
			"; = true to see 'hotkey: poll fired' lines confirming it works.");
		config.SetBoolValue("hotkeys", "low_level_hook", false,
			"; *** EXPERIMENTAL *** Strongest input fallback: a system-wide low-level\n"
			"; keyboard hook (WH_KEYBOARD_LL) that catches keys at the OS level, before\n"
			"; the game, independent of window messages / raw input / fullscreen. Use\n"
			"; if BOTH the normal hotkeys and use_polling do nothing. Verbose logs\n"
			"; 'lowlevel: key vk=..' for every key so you can confirm it receives input.\n"
			"; Single-player only; a global keyboard hook may trip anti-cheat elsewhere.");

		config.SetBoolValue("tweaks", "enabled", false,
			"; ===== Engine tweaks (ADVANCED, off by default) =====\n; Runs console commands on each map load via IVEngineClient.\n; engine_interface: leave blank to auto-try common versions, or set one.\n; clientcmd_index: IVEngineClient::ClientCmd vtable slot - VERIFY before enabling,\n; a wrong index can crash. Any other key here is treated as a command to run,\n; e.g.  captions = closecaption 1");
		config.SetValue("tweaks", "engine_interface", "");
		config.SetLongValue("tweaks", "clientcmd_index", 7);
		config.SetValue("tweaks", "bind1_key", "",
			"; *** DEBUG ONLY *** Key -> console-command binds. Press the key in-game\n"
			"; to run the command (works during normal play, no need to open the\n"
			"; overlay). Keys accept names/hex/decimal like [hotkeys]. All empty by\n"
			"; default. Requires enabled = true above. Examples:\n"
			";   bind1_key = 0     bind1_cmd = ent_fire !picker unlock\n"
			";   bind2_key = 9     bind2_cmd = ent_fire !picker lock\n"
			";   bind3_key = HOME  bind3_cmd = incrementvar mat_postprocess_enable 0 1 1\n"
			";   bind4_key = END   bind4_cmd = incrementvar developer 0 1 1");
		config.SetValue("tweaks", "bind1_cmd", "");
		config.SetValue("tweaks", "bind2_key", "");
		config.SetValue("tweaks", "bind2_cmd", "");
		config.SetValue("tweaks", "bind3_key", "");
		config.SetValue("tweaks", "bind3_cmd", "");
		config.SetValue("tweaks", "bind4_key", "");
		config.SetValue("tweaks", "bind4_cmd", "");
		config.SetValue("tweaks", "bind5_key", "");
		config.SetValue("tweaks", "bind5_cmd", "");
		config.SetValue("tweaks", "bind6_key", "");
		config.SetValue("tweaks", "bind6_cmd", "");

		config.SaveFile("silta.ini");
		EnsureIniFooter();
	}

	// Read first: the rest of the parse logs verbose diagnostics (e.g. the resolved
	// hotkeys), which were skipped on the first load when this was read last.
	g_LogVerbose = config.GetBoolValue("log", "verbose", false);

	// ----- Features -----
	g_SuccessCountersEnabled = config.GetBoolValue("features", "success_counters", true);
	g_FunctionalCameraEnabled = config.GetBoolValue("features", "functional_camera", true);
	g_InventoryOverlayEnabled = config.GetBoolValue("features", "inventory_overlay", true);

	// ----- Overlay style -----
	overlay::fontSize = config.GetLongValue("overlay", "font_size", 0);
	overlay::fontColor = ParseHexColor(config.GetValue("overlay", "text_color", "FFFFFF"), ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
	overlay::fontColorMax = ParseHexColor(config.GetValue("overlay", "complete_color", "27CE27"), ImVec4(39.0f/255.0f, 206.0f/255.0f, 39.0f/255.0f, 1.0f));
	overlay::tipKeyColor = ParseHexColor(config.GetValue("hotkeys", "key_color", ""), overlay::fontColorMax);
	overlay::tipTextColor = ParseHexColor(config.GetValue("hotkeys", "text_color", ""), overlay::fontColor);
	overlay::useHotkeyPolling = config.GetBoolValue("hotkeys", "use_polling", false);
	g_UseLowLevelHook = config.GetBoolValue("hotkeys", "low_level_hook", false);
	if (g_UseLowLevelHook) StartLowLevelHook(); else StopLowLevelHook();
	overlay::titleColor = ParseHexColor(config.GetValue("overlay", "title_color", "666666"), ImVec4(0.40f, 0.40f, 0.40f, 1.0f));
	overlay::backgroundAlpha = static_cast<float>(config.GetDoubleValue("overlay", "background_alpha", 0.30));
	overlay::margin = config.GetLongValue("overlay", "margin", 10);
	overlay::countersCorner = ParseCorner(config.GetValue("overlay", "counters_corner", "bottom-right"), overlay::Corner::BottomRight);
	overlay::inventoryCorner = ParseCorner(config.GetValue("overlay", "inventory_corner", "top-left"), overlay::Corner::TopLeft);

	if (overlay::backgroundAlpha < 0.0f) overlay::backgroundAlpha = 0.0f;
	if (overlay::backgroundAlpha > 1.0f) overlay::backgroundAlpha = 1.0f;

	// ----- Camera -----
	// photo_width falls back to the legacy output_width key so old configs keep
	// their chosen resolution (with height following the aspect, as before).
	mod::functional_camera::outputWidth = static_cast<int>(config.GetLongValue("camera", "photo_width",
		config.GetLongValue("camera", "output_width", 640)));
	mod::functional_camera::outputHeight = static_cast<int>(config.GetLongValue("camera", "photo_height",
		config.KeyExists("camera", "photo_width") || !config.KeyExists("camera", "output_width") ? 480 : 0));
	// 32-bit game: an 8K+ photo buffer can fail to allocate mid-capture. Clamp.
	if (mod::functional_camera::outputWidth > 8192) mod::functional_camera::outputWidth = 8192;
	if (mod::functional_camera::outputHeight > 8192) mod::functional_camera::outputHeight = 8192;
	mod::functional_camera::aspectCrop = (ToLower(config.GetValue("camera", "aspect", "crop")) != "stretch");
	mod::functional_camera::backbufferCapture = config.GetBoolValue("experimental", "backbuffer_capture", false);
	mod::functional_camera::exifMake = config.GetValue("camera", "exif_make", "IMAGE-IN");
	mod::functional_camera::exifModel = config.GetValue("camera", "exif_model", "Crystal-shot");
	mod::functional_camera::exifSoftware = config.GetValue("camera", "exif_software", "");
	mod::functional_camera::savePng = (ToLower(config.GetValue("camera", "format", "jpg")) == "png");
	const std::string filter = ToLower(config.GetValue("camera", "upscale_filter", "linear"));
	mod::functional_camera::linearFilter = (filter != "point" && filter != "none" && filter != "nearest");
	mod::functional_camera::cameraNaming = (ToLower(config.GetValue("camera", "naming", "camera")) != "timestamp");

	// ----- Per-category counter style -----
	{
		struct CatKeys { const char* color; const char* show; };
		static const CatKeys catKeys[overlay::CategoryCount] = {
			{ "defects_color",    "defects_show" },
			{ "corruption_color", "corruption_show" },
			{ "repairs_color",    "repairs_show" },
			{ "geocaches_color",  "geocaches_show" },
			{ "flowmeters_color", "flowmeters_show" },
		};
		for (int i = 0; i < overlay::CategoryCount; ++i) {
			// Empty default -> ParseHexColor falls back to the compiled-in colour.
			overlay::categoryColor[i] = ParseHexColor(
				config.GetValue("counters", catKeys[i].color, ""), overlay::categoryColor[i]);
			overlay::categoryVisible[i] = config.GetBoolValue("counters", catKeys[i].show, true);
		}
	}

	// ----- Theme -----
	overlay::theme = (ToLower(config.GetValue("overlay", "theme", "native")) == "debug")
		? overlay::Theme::Debug : overlay::Theme::Native;

	// ----- Complete-row style + totals -----
	{
		const std::string cs = ToLower(config.GetValue("counters", "complete_style", "color"));
		if (cs == "check")    overlay::completeStyle = overlay::CompleteStyle::Check;
		else if (cs == "dim") overlay::completeStyle = overlay::CompleteStyle::Dim;
		else                  overlay::completeStyle = overlay::CompleteStyle::Color;
	}
	overlay::showTotal = config.GetBoolValue("counters", "show_total", true);
	overlay::canonLabels = config.GetBoolValue("counters", "canon_labels", false);
	overlay::showProgress = config.GetBoolValue("counters", "show_progress", true);
	overlay::progressSeconds = static_cast<float>(config.GetDoubleValue("counters", "progress_seconds", 5.0));

	// ----- Hotkeys -----
	overlay::hotkeys.toggleMenu = ParseKeyValue(config.GetValue("hotkeys", "toggle_menu", "Insert"), overlay::hotkeys.toggleMenu);
	overlay::hotkeys.markPosition = ParseKeyValue(config.GetValue("hotkeys", "mark_position", ""), overlay::hotkeys.markPosition);
	overlay::hotkeys.toggleButtonNav = ParseKeyValue(config.GetValue("hotkeys", "toggle_button_nav", "End"), overlay::hotkeys.toggleButtonNav);
	overlay::buttonNav = config.GetBoolValue("ui", "button_nav", false);
	overlay::buttonNavKeysFallback = config.GetBoolValue("ui", "button_nav_keys_fallback", true);
	overlay::buttonNavIdleAlpha = static_cast<float>(config.GetDoubleValue("ui", "button_nav_idle_alpha", 0.35));
	overlay::bindWizardButtonMenu = config.GetBoolValue("hotkeys", "bind_wizard_button_menu", true);
	overlay::bindWizardButtonIngame = config.GetBoolValue("hotkeys", "bind_wizard_button_ingame", false);
	overlay::bindWizardButtonX = static_cast<float>(config.GetDoubleValue("hotkeys", "bind_wizard_button_x", -1.0));
	overlay::bindWizardButtonY = static_cast<float>(config.GetDoubleValue("hotkeys", "bind_wizard_button_y", -1.0));
	overlay::hotkeys.reloadConfig = ParseKeyValue(config.GetValue("hotkeys", "reload_config", ""), overlay::hotkeys.reloadConfig);
	overlay::hotkeys.clearLog = ParseKeyValue(config.GetValue("hotkeys", "clear_log", "0xBF"), 0xBF);
	overlay::hotkeys.toggleCounters = ParseKeyValue(config.GetValue("hotkeys", "toggle_counters", ""), overlay::hotkeys.toggleCounters);
	overlay::hotkeys.toggleInventory = ParseKeyValue(config.GetValue("hotkeys", "toggle_inventory", ""), overlay::hotkeys.toggleInventory);
	overlay::hotkeys.cycleCountersCorner = ParseKeyValue(config.GetValue("hotkeys", "cycle_counters_corner", ""), overlay::hotkeys.cycleCountersCorner);
	overlay::hotkeys.cycleInventoryCorner = ParseKeyValue(config.GetValue("hotkeys", "cycle_inventory_corner", ""), overlay::hotkeys.cycleInventoryCorner);
	overlay::hotkeys.toggleLock = ParseKeyValue(config.GetValue("hotkeys", "toggle_lock", ""), overlay::hotkeys.toggleLock);
	overlay::hotkeys.resetPosition = ParseKeyValue(config.GetValue("hotkeys", "reset_position", ""), overlay::hotkeys.resetPosition);
	overlay::hotkeys.toggleNotes = ParseKeyValue(config.GetValue("hotkeys", "toggle_notes", ""), overlay::hotkeys.toggleNotes);
	overlay::hotkeys.toggleSketch = ParseKeyValue(config.GetValue("hotkeys", "toggle_sketch", ""), overlay::hotkeys.toggleSketch);
	overlay::hotkeys.toggleCalculator = ParseKeyValue(config.GetValue("hotkeys", "toggle_calculator", ""), overlay::hotkeys.toggleCalculator);
	overlay::hotkeys.toggleEnding = ParseKeyValue(config.GetValue("hotkeys", "toggle_ending", ""), overlay::hotkeys.toggleEnding);
	overlay::hotkeys.toggleContact = ParseKeyValue(config.GetValue("hotkeys", "toggle_contact", ""), overlay::hotkeys.toggleContact);
	overlay::hotkeys.dumpHeld = ParseKeyValue(config.GetValue("hotkeys", "dump_held", ""), overlay::hotkeys.dumpHeld);
	overlay::LoadBindsFile(); // press-to-capture binds override [hotkeys]
	// Checked after silta_binds.ini is applied, so collisions made in the wizard
	// (the main way to bind now) are caught too.
	{
		// Duplicate-bind check: two actions on one key silently shadow each other
		// (only the first in the dispatch chain fires), which reads as "my hotkey
		// doesn't work". Warn loudly so the collision is visible in silta.log.
		struct NB { const char* name; int vk; };
		const NB nb[] = {
			{ "toggle_menu", overlay::hotkeys.toggleMenu }, { "reload_config", overlay::hotkeys.reloadConfig },
			{ "toggle_counters", overlay::hotkeys.toggleCounters }, { "toggle_inventory", overlay::hotkeys.toggleInventory },
			{ "cycle_counters_corner", overlay::hotkeys.cycleCountersCorner }, { "cycle_inventory_corner", overlay::hotkeys.cycleInventoryCorner },
			{ "toggle_lock", overlay::hotkeys.toggleLock }, { "reset_position", overlay::hotkeys.resetPosition },
			{ "toggle_notes", overlay::hotkeys.toggleNotes }, { "toggle_sketch", overlay::hotkeys.toggleSketch },
			{ "toggle_calculator", overlay::hotkeys.toggleCalculator }, { "toggle_ending", overlay::hotkeys.toggleEnding },
			{ "toggle_contact", overlay::hotkeys.toggleContact }, { "clear_log", overlay::hotkeys.clearLog },
			{ "dump_held", overlay::hotkeys.dumpHeld }, { "mark_position", overlay::hotkeys.markPosition },
			{ "toggle_button_nav", overlay::hotkeys.toggleButtonNav },
		};
		const int n = static_cast<int>(sizeof(nb) / sizeof(nb[0]));
		for (int i = 0; i < n; ++i) {
			if (nb[i].vk == 0) continue;
			for (int j = i + 1; j < n; ++j) {
				if (nb[j].vk == nb[i].vk) {
					char db[144];
					sprintf_s(db, sizeof(db), "hotkeys: DUPLICATE BIND 0x%02X used by both '%s' and '%s' - only one will fire",
						nb[i].vk, nb[i].name, nb[j].name);
					LogE(db);
				}
			}
		}
	}

	// Verbose diagnostic: dump the resolved hotkey codes so a "binds don't work"
	// report can be checked against what actually parsed. Toggle-menu (Insert by
	// default) hides ALL overlays, a common cause of "hotkeys stopped working".
	if (g_LogVerbose) {
		char hb[512];
		sprintf_s(hb, sizeof(hb),
			"hotkeys resolved: toggle_menu(show/hide all)=0x%02X reload=0x%02X counters=0x%02X "
			"inventory=0x%02X notes=0x%02X sketch=0x%02X calc=0x%02X ending=0x%02X contact=0x%02X "
			"lock=0x%02X reset=0x%02X cornerC=0x%02X cornerI=0x%02X clearLog=0x%02X dumpHeld=0x%02X",
			overlay::hotkeys.toggleMenu, overlay::hotkeys.reloadConfig, overlay::hotkeys.toggleCounters,
			overlay::hotkeys.toggleInventory, overlay::hotkeys.toggleNotes, overlay::hotkeys.toggleSketch,
			overlay::hotkeys.toggleCalculator, overlay::hotkeys.toggleEnding, overlay::hotkeys.toggleContact,
			overlay::hotkeys.toggleLock, overlay::hotkeys.resetPosition,
			overlay::hotkeys.cycleCountersCorner, overlay::hotkeys.cycleInventoryCorner,
			overlay::hotkeys.clearLog, overlay::hotkeys.dumpHeld);
		LogV(hb);
	}

	// ----- Tweaks (console commands) -----
	g_TweaksEnabled = config.GetBoolValue("tweaks", "enabled", false);
	g_TweakEngineInterface = config.GetValue("tweaks", "engine_interface", "");
	g_TweakClientCmdIndex = config.GetLongValue("tweaks", "clientcmd_index", 7);
	if (g_TweakClientCmdIndex < 0 || g_TweakClientCmdIndex > 256) {
		LogE("tweaks: clientcmd_index out of range - using 7");
		g_TweakClientCmdIndex = 7;
	}
	g_TweakCommands.clear();
	{
		CSimpleIniA::TNamesDepend keys;
		config.GetAllKeys("tweaks", keys);
		for (const auto& entry : keys) {
			const std::string kl = ToLower(entry.pItem);
			if (kl == "enabled" || kl == "engine_interface" || kl == "clientcmd_index" ||
				kl.compare(0, 4, "bind") == 0) {
				continue; // bind*_key/bind*_cmd handled separately below
			}
			const char* cmd = config.GetValue("tweaks", entry.pItem, "");
			if (cmd != nullptr && *cmd != '\0') {
				g_TweakCommands.emplace_back(cmd);
			}
		}
	}
	g_TweakKeyBinds.clear();
	for (int i = 1; i <= 6; ++i) {
		char kk[16], ck[16];
		sprintf_s(kk, sizeof(kk), "bind%d_key", i);
		sprintf_s(ck, sizeof(ck), "bind%d_cmd", i);
		const std::string rawKey = config.GetValue("tweaks", kk, "");
		const int vk = ParseKeyValue(rawKey, 0);
		const char* cmd = config.GetValue("tweaks", ck, "");
		const bool hasCmd = (cmd != nullptr && *cmd != '\0');
		if (vk != 0 && hasCmd) {
			g_TweakKeyBinds.push_back({ vk, cmd });
		} else if (!rawKey.empty() || hasCmd) {
			// Half-configured bind (key without command or vice-versa) - flag it.
			char w[192];
			sprintf_s(w, sizeof(w), "tweaks: bind%d ignored (key='%s' cmd='%s') - both are required",
				i, rawKey.c_str(), hasCmd ? cmd : "");
			LogI(w);
		}
	}
	// Diagnostics: make bind setup visible in silta.log. "Binds don't work" is
	// almost always enabled=false or a mistyped key; this makes which one obvious.
	if (!g_TweakKeyBinds.empty()) {
		for (const TweakBind& b : g_TweakKeyBinds) {
			char line[160];
			sprintf_s(line, sizeof(line), "tweaks: bind key=0x%02X -> '%s'", b.vk, b.cmd.c_str());
			LogI(line);
		}
		if (!g_TweaksEnabled) {
			LogI("tweaks: bind(s) configured but [tweaks] enabled=false - binds are INACTIVE (set enabled = true)");
		} else {
			LogI("tweaks: binds active; press a bound key and watch for \"key-bind ran\" (enable [log] verbose for keydown traces)");
		}
	} else if (g_TweaksEnabled) {
		LogI("tweaks: enabled, but no valid key-binds parsed - check bindN_key / bindN_cmd");
	}

	// ----- Inventory (battery) colours -----
	overlay::inventoryColor[0] = ParseHexColor(config.GetValue("inventory", "flashlight_color", ""), overlay::inventoryColor[0]);
	overlay::inventoryColor[1] = ParseHexColor(config.GetValue("inventory", "camera_color", ""), overlay::inventoryColor[1]);
	overlay::inventoryColor[2] = ParseHexColor(config.GetValue("inventory", "oscoins_color", ""), overlay::inventoryColor[2]);
	overlay::invBatteryIcons = config.GetBoolValue("inventory", "battery_icons", true);
	overlay::invShowHeld = config.GetBoolValue("inventory", "show_held", false);
	overlay::invShowFlashlightUpgrade = config.GetBoolValue("inventory", "show_flashlight_upgrade", false);
	overlay::invPickupWatch = config.GetValue("inventory", "pickup_watch", "");
	overlay::invPickupLabel = config.GetValue("inventory", "pickup_label", "Picked up");
	mod::inventory::ClearPickupNames();
	{
		CSimpleIniA::TNamesDepend pnKeys;
		if (config.GetAllKeys("pickup_names", pnKeys)) {
			for (CSimpleIniA::TNamesDepend::const_iterator it = pnKeys.begin(); it != pnKeys.end(); ++it) {
				mod::inventory::AddPickupName(it->pItem, config.GetValue("pickup_names", it->pItem, ""));
			}
		}
	}
	overlay::binoEnabled = config.GetBoolValue("binocular", "enabled", true);
	overlay::binoKey = static_cast<int>(strtol(config.GetValue("binocular", "key", "0x04"), nullptr, 0));
	overlay::binoToggle = config.GetBoolValue("binocular", "toggle", true);
	overlay::binoHidePhone = config.GetBoolValue("binocular", "hide_on_phone", true);
	overlay::binoHideFlash = config.GetBoolValue("binocular", "hide_on_flashlight", false);
	overlay::binoCamOffset = static_cast<unsigned int>(strtoul(config.GetValue("binocular", "camera_offset", ""), nullptr, 0));
	overlay::binoOpacity = static_cast<int>(config.GetLongValue("binocular", "opacity", 255));
	overlay::binoSoftness = static_cast<int>(config.GetLongValue("binocular", "softness", 24));
	overlay::binoRadius = static_cast<float>(config.GetDoubleValue("binocular", "radius", 0.46));
	overlay::binoSeparation = static_cast<float>(config.GetDoubleValue("binocular", "separation", 0.13));
	{
		int br = 0, bg = 0, bb = 0;
		sscanf_s(config.GetValue("binocular", "color", "0,0,0"), " %d , %d , %d", &br, &bg, &bb);
		overlay::binoColor[0] = br / 255.0f; overlay::binoColor[1] = bg / 255.0f; overlay::binoColor[2] = bb / 255.0f;
	}
	overlay::binoFadeMs = static_cast<int>(config.GetLongValue("binocular", "fade_ms", 120));
	overlay::binoSound = config.GetBoolValue("binocular", "sound", false);
	overlay::binoSoundDeploy = config.GetValue("binocular", "sound_deploy", "Item.Deploy");
	overlay::binoSoundHolster = config.GetValue("binocular", "sound_holster", "Item.Holster");
	overlay::binoPhoneWeaponOffset = static_cast<unsigned int>(strtoul(config.GetValue("binocular", "phone_weapon_offset", "0x890"), nullptr, 0));
	overlay::binoPhoneClass = config.GetValue("binocular", "phone_class", "infra_phone");
	overlay::binoFovGate = config.GetBoolValue("binocular", "fov_gate", false);
	overlay::binoFovOffset = static_cast<unsigned int>(strtoul(config.GetValue("binocular", "fov_offset", "0xC10"), nullptr, 0));
	overlay::binoFovZoomMax = static_cast<int>(config.GetLongValue("binocular", "fov_zoom_max", 60));
	overlay::invCoinIcon = config.GetBoolValue("inventory", "coin_icon", true);
	overlay::flashGauge = config.GetBoolValue("inventory", "flashlight_gauge", true);
	overlay::flashGaugeMax = static_cast<int>(config.GetLongValue("inventory", "flashlight_gauge_max", 0));
	mod::inventory::flashlightChargeOffset = static_cast<int>(config.GetLongValue("inventory", "flashlight_charge_offset", 0));
	mod::inventory::chargeAutoscan = config.GetBoolValue("inventory", "charge_autoscan", false);
	overlay::flashGaugeSeconds = static_cast<float>(config.GetDoubleValue("inventory", "flashlight_gauge_seconds", 3.0));
	overlay::flashGaugeFade = static_cast<float>(config.GetDoubleValue("inventory", "flashlight_gauge_fade", 0.4));
	overlay::gaugeX = static_cast<float>(config.GetLongValue("inventory", "gauge_x", -1));
	overlay::gaugeY = static_cast<float>(config.GetLongValue("inventory", "gauge_y", -1));
	if (overlay::flashGaugeFade < 0.0f) overlay::flashGaugeFade = 0.0f;
	if (overlay::flashGaugeFade > overlay::flashGaugeSeconds) overlay::flashGaugeFade = overlay::flashGaugeSeconds;
	overlay::flashGaugeNumbers = config.GetBoolValue("inventory", "flashlight_gauge_numbers", false);
	overlay::flashUpgradedDays = static_cast<float>(config.GetDoubleValue("inventory", "upgraded_days", 60.0));
	{
		const std::string gsk = ToLower(config.GetValue("inventory", "flashlight_gauge_skin", "subtle"));
		overlay::flashGaugeSkin = (gsk == "subtle") ? 1 : (gsk == "custom") ? 2 : 0;
		static const char* kGkeys[6] = { "gauge_custom_bg", "gauge_custom_frame", "gauge_custom_label",
			"gauge_custom_fill_high", "gauge_custom_fill_mid", "gauge_custom_fill_low" };
		for (int i = 0; i < 6; ++i) {
			overlay::gaugeCustom[i] = ParseHexColor(config.GetValue("inventory", kGkeys[i], ""), overlay::gaugeCustom[i]);
		}
	}
	{
		g_InvHideTokens.clear();
		std::string list = config.GetValue("inventory", "hidden_maps", "");
		size_t start = 0;
		while (start <= list.size()) {
			size_t comma = list.find(',', start);
			std::string tok = list.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
			size_t a = tok.find_first_not_of(" \t");
			size_t b = tok.find_last_not_of(" \t");
			if (a != std::string::npos) g_InvHideTokens.push_back(ToLower(tok.substr(a, b - a + 1)));
			if (comma == std::string::npos) break;
			start = comma + 1;
		}
	}
	// Re-evaluate for the current map (F6 reload); at startup g_Engine isn't up yet
	// and the InitMapStats hook does this on the first map load instead.
	if (g_Engine != nullptr) {
		const char* mn = g_Engine->get_map_name();
		std::string lm = mn ? ToLower(mn) : std::string();
		overlay::inventoryHiddenByMap = false;
		for (const std::string& tok : g_InvHideTokens) {
			if (!tok.empty() && lm.find(tok) != std::string::npos) { overlay::inventoryHiddenByMap = true; break; }
		}
	}

	// ----- Notes scratchpad -----
	overlay::notesEnabled = config.GetBoolValue("notes", "enabled", true);
	overlay::notesColor = ParseHexColor(config.GetValue("notes", "text_color", ""), overlay::notesColor);
	{
		// Canonical key is "skin"; the legacy "style" key from older configs is
		// still honored as a fallback.
		const std::string ns = ToLower(config.GetValue("notes", "skin",
			config.GetValue("notes", "style", "ncg")));
		if (ns == "pad")         overlay::notesSkin = overlay::NotesSkin::Pad;
		else if (ns == "plain")  overlay::notesSkin = overlay::NotesSkin::Plain;
		else if (ns == "geolog") overlay::notesSkin = overlay::NotesSkin::Geolog;
		else if (ns == "custom") overlay::notesSkin = overlay::NotesSkin::Custom;
		else                     overlay::notesSkin = overlay::NotesSkin::Ncg;
		static const char* kNkeys[4] = { "custom_paper", "custom_ink", "custom_rule", "custom_margin" };
		for (int i = 0; i < 4; ++i) {
			overlay::notesCustom[i] = ParseHexColor(config.GetValue("notes", kNkeys[i], ""), overlay::notesCustom[i]);
		}
	}
	overlay::notesAutoOpen = config.GetBoolValue("notes", "open_with_phone", false);
	overlay::notesFontScale = static_cast<float>(config.GetDoubleValue("notes", "font_scale", 1.0));
	overlay::hintsEnabled = config.GetBoolValue("overlay", "hotkey_tips", true);
	overlay::tipFade = config.GetBoolValue("overlay", "tip_fade", true);
	overlay::tipFadeSeconds = static_cast<float>(config.GetDoubleValue("overlay", "tip_fade_seconds", 8.0));
	overlay::saveLayout = config.GetBoolValue("overlay", "save_layout", true);
	{
		const char* bc = config.GetValue("overlay", "border_color", "");
		float r = -1, g = -1, b = -1, a = -1;
		if (bc != nullptr && bc[0] != '\0') {
			int ri = -1, gi = -1, bi = -1, ai = -1;
			sscanf_s(bc, " %d , %d , %d , %d", &ri, &gi, &bi, &ai);
			if (ri >= 0 && gi >= 0 && bi >= 0) { r = ri / 255.0f; g = gi / 255.0f; b = bi / 255.0f; }
			if (ai >= 0) a = ai / 255.0f;
			if (ri < 0) { int aOnly = -1; if (sscanf_s(bc, " , , , %d", &aOnly) == 1 && aOnly >= 0) a = aOnly / 255.0f; }
		}
		overlay::borderColor[0] = r; overlay::borderColor[1] = g;
		overlay::borderColor[2] = b; overlay::borderColor[3] = a;
	}
	{
		const char* ac = config.GetValue("overlay", "edit_autoclose", "10");
		overlay::editAutoCloseSecs = (ac != nullptr && ac[0] != '\0') ? atoi(ac) : 0;
		if (overlay::editAutoCloseSecs < 0) overlay::editAutoCloseSecs = 0;
	}
	overlay::autoAlignCorners = config.GetBoolValue("overlay", "auto_align", false);
	overlay::forceBackbuffer = config.GetBoolValue("experimental", "force_backbuffer_render", false);
	overlay::usePresentRender = config.GetBoolValue("experimental", "present_render", false);
	mod::functional_camera::engineCounterProbe = config.GetBoolValue("experimental", "engine_counter_probe", false);
	mod::functional_camera::engineCounterOffset = static_cast<unsigned int>(
		strtoul(config.GetValue("experimental", "engine_counter_offset", ""), nullptr, 0));
	overlay::watermarkText = config.GetValue("watermark", "text", "");
	overlay::countersFocusFade = config.GetBoolValue("overlay", "focus_fade_counters", false);
	overlay::invFocusFade = config.GetBoolValue("overlay", "focus_fade_inventory", false);
	overlay::focusTransparency = static_cast<int>(config.GetLongValue("overlay", "focus_transparency", 90));
	if (overlay::focusTransparency < 0) overlay::focusTransparency = 0;
	if (overlay::focusTransparency > 100) overlay::focusTransparency = 100;
	overlay::focusSeconds = static_cast<float>(config.GetDoubleValue("overlay", "focus_seconds", 2.5));
	overlay::focusRamp = static_cast<float>(config.GetDoubleValue("overlay", "focus_ramp", 0.35));
	overlay::locationNames = config.GetBoolValue("overlay", "location_names", true);

	// ----- Sketchbook -----
	overlay::sketchEnabled = config.GetBoolValue("sketch", "enabled", true);
	overlay::sketchSize = static_cast<int>(config.GetLongValue("sketch", "size", 1000));
	if (overlay::sketchSize < 256)  overlay::sketchSize = 256;
	if (overlay::sketchSize > 4096) overlay::sketchSize = 4096;
	{
		int w = static_cast<int>(config.GetLongValue("sketch", "width", 0));
		int h = static_cast<int>(config.GetLongValue("sketch", "height", 0));
		if (w <= 0) w = overlay::sketchSize;   // fall back to the square size
		if (h <= 0) h = overlay::sketchSize;
		if (w < 256) w = 256; if (w > 4096) w = 4096;
		if (h < 256) h = 256; if (h > 4096) h = 4096;
		overlay::sketchW = w;
		overlay::sketchH = h;
	}
	overlay::sketchSurvey = config.GetBoolValue("sketch", "survey_sheet", true);
	overlay::sketchTransparent = config.GetBoolValue("sketch", "transparent", false);
	overlay::sketchSmooth = config.GetBoolValue("sketch", "smooth", true);
	overlay::sketchDefaultBrush = static_cast<int>(config.GetLongValue("sketch", "default_brush", 4));
	overlay::sketchDefaultBrushType = static_cast<int>(config.GetLongValue("sketch", "default_brush_type", 0));
	if (overlay::sketchDefaultBrushType < 0 || overlay::sketchDefaultBrushType > 7) overlay::sketchDefaultBrushType = 0;
	overlay::sketchPaper = ParseHexColor(config.GetValue("sketch", "paper_color", ""), overlay::sketchPaper);
	overlay::sketchToolInk = ParseHexColor(config.GetValue("sketch", "ink_color", ""), overlay::sketchToolInk);
	overlay::sketchGrid = ParseHexColor(config.GetValue("sketch", "grid_color", ""), overlay::sketchGrid);
	overlay::sketchHead = ParseHexColor(config.GetValue("sketch", "letterhead_color", ""), overlay::sketchHead);
	if (overlay::sketchDefaultBrush < 1)  overlay::sketchDefaultBrush = 1;
	if (overlay::sketchDefaultBrush > 40) overlay::sketchDefaultBrush = 40;
	{
		ImVec4 ink = ParseHexColor(config.GetValue("sketch", "default_ink", "1A1F66"), ImVec4(0.10f, 0.12f, 0.40f, 1.0f));
		overlay::sketchDefaultInk[0] = ink.x;
		overlay::sketchDefaultInk[1] = ink.y;
		overlay::sketchDefaultInk[2] = ink.z;
	}

	// ----- Survey identity (shared by sketch + camera) -----
	overlay::surveyorName = config.GetValue("survey", "surveyor", "M. SILTANEN");
	overlay::surveyDate = config.GetValue("survey", "date", "08.08.2016");
	overlay::inLoreDateAuto = config.GetBoolValue("survey", "date_auto", true);

	// ----- Field calculator -----
	overlay::calcEnabled = config.GetBoolValue("calculator", "enabled", true);
	overlay::endingEnabled = config.GetBoolValue("ending", "enabled", true);
	overlay::contactEnabled = config.GetBoolValue("contact_sheet", "enabled", true);
	{
		const char* cs = config.GetValue("contact_sheet", "sort", "name");
		overlay::csSort = (_stricmp(cs, "date_new") == 0 || _stricmp(cs, "newest") == 0) ? 1
			: (_stricmp(cs, "date_old") == 0 || _stricmp(cs, "oldest") == 0) ? 2 : 0;
	}
	overlay::srShowTimer = config.GetBoolValue("speedrun", "show_timer", false);
	overlay::srCountDeaths = config.GetBoolValue("speedrun", "count_deaths", false);
	overlay::srShowVelocity = config.GetBoolValue("speedrun", "show_velocity", false);
	overlay::srVelOffset = static_cast<unsigned int>(strtoul(config.GetValue("speedrun", "velocity_offset", "0x168"), nullptr, 0));
	overlay::srShowPos = config.GetBoolValue("speedrun", "show_position", false);
	overlay::srPosAxis = config.GetBoolValue("speedrun", "position_axis", false);
	overlay::srPosOffset = static_cast<unsigned int>(strtoul(config.GetValue("speedrun", "position_offset", "0x2C"), nullptr, 0));
	overlay::srProbeOffset = static_cast<unsigned int>(strtoul(config.GetValue("speedrun", "probe_offset", ""), nullptr, 0));
	overlay::srProbeCount = static_cast<int>(config.GetLongValue("speedrun", "probe_count", 8));
	overlay::radiationOffset = static_cast<unsigned int>(strtoul(config.GetValue("camera", "radiation_offset", "0xDE4"), nullptr, 0));
	overlay::photoRadiationNoise = config.GetBoolValue("camera", "photo_radiation_noise", true);
	overlay::radiationNoiseStrength = static_cast<float>(config.GetDoubleValue("camera", "radiation_noise_strength", 0.5));
	{
		const std::string nc = ToLower(config.GetValue("camera", "radiation_noise_color", "rgb"));
		mod::functional_camera::radNoiseColor = (nc == "bw") ? 0 : (nc == "white" ? 2 : 1);
		const std::string np = ToLower(config.GetValue("camera", "radiation_noise_pattern", "clusters"));
		mod::functional_camera::radNoisePattern = (np == "speckle") ? 0 : (np == "streaks" ? 2 : 1);
		mod::functional_camera::radNoiseOverCaption = config.GetBoolValue("camera", "radiation_noise_over_caption", false);
		mod::functional_camera::radExifCorrupt = config.GetBoolValue("camera", "radiation_exif_corruption", true);
		mod::functional_camera::radExifChance = static_cast<float>(config.GetDoubleValue("camera", "radiation_exif_chance", 1.0));
	}
	overlay::radiationReadout = config.GetBoolValue("camera", "radiation_readout", false);
	overlay::radZones.clear();
	for (int zi = 1; zi <= 64; ++zi) {
		char zkey[16];
		sprintf_s(zkey, sizeof(zkey), "zone%d", zi);
		std::string zv = config.GetValue("radiation_zones", zkey, "");
		if (zv.empty()) continue;
		for (char& c : zv) if (c == ',') c = ' ';
		char zfrag[64] = { 0 }, zkind[8] = { 0 };
		overlay::RadZone zn;
		bool zok = false;
		if (sscanf_s(zv.c_str(), "%63s %7s", zfrag, static_cast<unsigned>(sizeof(zfrag)), zkind, static_cast<unsigned>(sizeof(zkind))) == 2 &&
			_stricmp(zkind, "box") == 0) {
			// Box: <map> box <x1> <y1> <z1> <x2> <y2> <z2> [strength] [ramp_sec]
			float x1 = 0, y1 = 0, z1 = 0, bx2 = 0, by2 = 0, bz2 = 0, zs = -1.0f, zrs = 0.0f;
			const int zn_n = sscanf_s(zv.c_str(), "%*s %*s %f %f %f %f %f %f %f %f", &x1, &y1, &z1, &bx2, &by2, &bz2, &zs, &zrs);
			if (zn_n >= 6) {
				zn.isBox = true; zn.mapFrag = zfrag;
				zn.x = (x1 < bx2) ? x1 : bx2;  zn.x2 = (x1 < bx2) ? bx2 : x1;
				zn.y = (y1 < by2) ? y1 : by2;  zn.y2 = (y1 < by2) ? by2 : y1;
				zn.z = (z1 < bz2) ? z1 : bz2;  zn.z2 = (z1 < bz2) ? bz2 : z1;
				zn.strength = (zn_n >= 7) ? zs : -1.0f;
				zn.rampSec = (zn_n >= 8) ? zrs : 0.0f;
				zok = true;
			}
		} else {
			// Sphere: <map> <x> <y> <z> <radius> [strength] [ramp_sec]
			float zx = 0, zy = 0, zz = 0, zr = 0, zs = -1.0f, zrs = 0.0f;
			const int zn_n = sscanf_s(zv.c_str(), "%63s %f %f %f %f %f %f", zfrag, static_cast<unsigned>(sizeof(zfrag)), &zx, &zy, &zz, &zr, &zs, &zrs);
			if (zn_n >= 5 && zr > 0.0f) {
				zn.mapFrag = zfrag; zn.x = zx; zn.y = zy; zn.z = zz; zn.r = zr;
				zn.strength = (zn_n >= 6) ? zs : -1.0f;
				zn.rampSec = (zn_n >= 7) ? zrs : 0.0f;
				zok = true;
			}
		}
		if (zok) {
			// Optional companion trigger: zoneN_trigger = <x> <y> <z> <radius>. The
			// zone stays inert until the player touches this sphere (per map).
			char tkey[24];
			sprintf_s(tkey, sizeof(tkey), "zone%d_trigger", zi);
			std::string tv = config.GetValue("radiation_zones", tkey, "");
			if (!tv.empty()) {
				for (char& c : tv) if (c == ',') c = ' ';
				float ttx = 0, tty = 0, ttz = 0, ttr = 0;
				if (sscanf_s(tv.c_str(), "%f %f %f %f", &ttx, &tty, &ttz, &ttr) == 4 && ttr > 0.0f) {
					zn.hasTrigger = true; zn.tx = ttx; zn.ty = tty; zn.tz = ttz; zn.tr = ttr;
				} else {
					LogE(std::string("radiation_zones: bad ") + tkey + " (want: x y z radius)");
				}
			}
			overlay::radZones.push_back(zn);
		} else {
			LogE(std::string("radiation_zones: bad ") + zkey + " (sphere: map x y z r | box: map box x1 y1 z1 x2 y2 z2)");
		}
	}
	if (!overlay::radZones.empty()) {
		char zc[64];
		sprintf_s(zc, sizeof(zc), "radiation_zones: %d zone(s) loaded", static_cast<int>(overlay::radZones.size()));
		LogI(zc);
	}
	// [radiation_ambient]: <map_fragment> = <base 0..1> [variance 0..1]. Any key in
	// the section is a map fragment; the whole section is enumerated so users can
	// add their own maps freely.
	overlay::radAmbients.clear();
	{
		CSimpleIniA::TNamesDepend keys;
		config.GetAllKeys("radiation_ambient", keys);
		for (CSimpleIniA::TNamesDepend::const_iterator it = keys.begin(); it != keys.end(); ++it) {
			std::string av = config.GetValue("radiation_ambient", it->pItem, "");
			if (av.empty()) continue;
			for (char& c : av) if (c == ',') c = ' ';
			float base = 0.0f, var = 0.0f;
			const int nn = sscanf_s(av.c_str(), "%f %f", &base, &var);
			if (nn >= 1 && base >= 0.0f) {
				overlay::RadAmbient a; a.mapFrag = it->pItem; a.base = base; a.variance = (nn >= 2) ? var : 0.0f;
				overlay::radAmbients.push_back(a);
			} else {
				LogE(std::string("radiation_ambient: bad '") + it->pItem + "' (want: base [variance])");
			}
		}
		if (!overlay::radAmbients.empty()) {
			char ac[64];
			sprintf_s(ac, sizeof(ac), "radiation_ambient: %d map(s) loaded", static_cast<int>(overlay::radAmbients.size()));
			LogI(ac);
		}
	}
	overlay::flashSubtleTimer = config.GetBoolValue("inventory", "flashlight_subtle_timer", false);
	overlay::flashlightDebug = config.GetBoolValue("inventory", "flashlight_debug", false);
	overlay::srScanOffsets = config.GetBoolValue("speedrun", "scan_offsets", false);
	overlay::ResetOffsetScan(); // fresh min/max tracking each reload
	overlay::srDeathToast = config.GetBoolValue("speedrun", "death_toast", false);
	overlay::srPanelX = static_cast<int>(config.GetLongValue("speedrun", "panel_x", 12));
	overlay::srPanelY = static_cast<int>(config.GetLongValue("speedrun", "panel_y", 12));
	overlay::srBgAlpha = static_cast<float>(config.GetDoubleValue("speedrun", "bg_alpha", 0.35));
	overlay::srScale = static_cast<float>(config.GetDoubleValue("speedrun", "scale", 1.0));
	if (overlay::srScale < 0.25f) overlay::srScale = 0.25f;
	if (overlay::srScale > 4.0f) overlay::srScale = 4.0f;
	overlay::srHealthOffset = static_cast<unsigned int>(strtoul(config.GetValue("speedrun", "health_offset", "0x210"), nullptr, 0));
	overlay::srInReport = config.GetBoolValue("speedrun", "timer_in_report", true);
	overlay::showHealthBar = config.GetBoolValue("health", "show_bar", false);
	overlay::healthMax = static_cast<int>(config.GetLongValue("health", "max", 100));
	overlay::healthFillGradient = config.GetBoolValue("health", "fill_gradient", true);
	overlay::healthBarPx = static_cast<int>(config.GetLongValue("health", "bar_px", 110));
	overlay::healthNoBg = config.GetBoolValue("health", "no_background", false);
	overlay::healthShowHp = config.GetBoolValue("health", "show_hp", true);
	{
		int cr, cg, cb;
		cr = 95; cg = 225; cb = 110; sscanf_s(config.GetValue("health", "fill_full", "95,225,110"), " %d , %d , %d", &cr, &cg, &cb);
		overlay::healthFillFull[0] = cr / 255.0f; overlay::healthFillFull[1] = cg / 255.0f; overlay::healthFillFull[2] = cb / 255.0f;
		cr = 220; cg = 60; cb = 55; sscanf_s(config.GetValue("health", "fill_low", "220,60,55"), " %d , %d , %d", &cr, &cg, &cb);
		overlay::healthFillLow[0] = cr / 255.0f; overlay::healthFillLow[1] = cg / 255.0f; overlay::healthFillLow[2] = cb / 255.0f;
		cr = 38; cg = 40; cb = 46; sscanf_s(config.GetValue("health", "empty_color", "38,40,46"), " %d , %d , %d", &cr, &cg, &cb);
		overlay::healthEmpty[0] = cr / 255.0f; overlay::healthEmpty[1] = cg / 255.0f; overlay::healthEmpty[2] = cb / 255.0f;
	}
	// Drop the cached silhouette so a reload re-reads a swapped health.svg / bar_px.
	overlay::ReleaseHealthTexture();
	overlay::watermark = config.GetBoolValue("watermark", "enabled", true);
	overlay::watermarkCorner = static_cast<int>(config.GetLongValue("watermark", "corner", 3));
	if (overlay::watermarkCorner < 0 || overlay::watermarkCorner > 3) overlay::watermarkCorner = 3;
	g_ReportEnabled = config.GetBoolValue("report", "enabled", true);
	g_ReportSeconds = static_cast<float>(config.GetDoubleValue("report", "popup_seconds", 12.0));
	overlay::debugReportKey = ParseKeyValue(config.GetValue("report", "debug_trigger", ""), 0);
	overlay::rpShowReading = config.GetBoolValue("report", "show_reading", true);
	overlay::rpShowPickups = config.GetBoolValue("report", "show_pickups", true);
	overlay::startMapToken = ToLower(config.GetValue("report", "start_map", "infra_c1_m1_office"));
	overlay::rpResetOnStart = config.GetBoolValue("report", "reset_on_start", true);
	{
		g_ReportTokens.clear();
		std::string list = config.GetValue("report", "ending_maps", "infra_c11_ending_1,infra_c11_ending_2,infra_c11_ending_3");
		size_t start = 0;
		while (start <= list.size()) {
			size_t comma = list.find(',', start);
			std::string tok = list.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
			// trim spaces
			size_t a = tok.find_first_not_of(" \t");
			size_t b = tok.find_last_not_of(" \t");
			if (a != std::string::npos) g_ReportTokens.push_back(ToLower(tok.substr(a, b - a + 1)));
			if (comma == std::string::npos) break;
			start = comma + 1;
		}
	}
	{
		const std::string sk = ToLower(config.GetValue("calculator", "skin", "ncg"));
		overlay::calcSkin = (sk == "osmo" || sk == "osmo_olut") ? 1 : (sk == "custom") ? 2 : 0; // ncg/default -> 0
		static const char* kCkeys[7] = { "custom_window", "custom_button", "custom_button_hover",
			"custom_button_active", "custom_accent", "custom_display", "custom_display_bg" };
		for (int i = 0; i < 7; ++i) {
			overlay::calcCustom[i] = ParseHexColor(config.GetValue("calculator", kCkeys[i], ""), overlay::calcCustom[i]);
		}
	}
	{
		const std::string cm = ToLower(config.GetValue("calculator", "mode", "basic"));
		if (cm == "scientific")      overlay::calcMode = overlay::CalcMode::Scientific;
		else if (cm == "programmer") overlay::calcMode = overlay::CalcMode::Programmer;
		else if (cm == "text")       overlay::calcMode = overlay::CalcMode::Text;
		else                         overlay::calcMode = overlay::CalcMode::Basic;
	}

	// ----- Camera save toast -----
	mod::functional_camera::saveToast = config.GetBoolValue("camera", "save_toast", true);
	mod::functional_camera::toastSeconds = static_cast<float>(config.GetDoubleValue("camera", "toast_seconds", 0.5));
	mod::functional_camera::toastLabel = config.GetValue("camera", "toast_label", "saved to microSD\\DCIM\\");
	mod::functional_camera::burnIn = config.GetBoolValue("camera", "burn_in", true);
	mod::functional_camera::writeExif = config.GetBoolValue("camera", "exif", true);
	mod::functional_camera::exifDateTime = config.GetValue("camera", "exif_datetime", "2016:08:08 12:00:00");
	mod::functional_camera::exifDateTimeAuto = config.GetBoolValue("camera", "exif_datetime_auto", true);
	{
		const char* cal = config.GetValue("camera", "calibrate", "");
		float cx = 0.0f, cy = 0.0f, cz = 0.0f;
		if (cal && sscanf_s(cal, "%f %f %f", &cx, &cy, &cz) >= 2) {
			mod::functional_camera::originCalibX = cx;
			mod::functional_camera::originCalibY = cy;
			mod::functional_camera::originCalibValid = true;
		} else {
			mod::functional_camera::originCalibValid = false;
		}
		ImVec4 ac = ParseHexColor(config.GetValue("camera", "burn_in_accent_color", "FFEB96"), ImVec4(1.0f, 0.92f, 0.59f, 1.0f));
		ImVec4 tc = ParseHexColor(config.GetValue("camera", "burn_in_text_color", "E6E6E6"), ImVec4(0.90f, 0.90f, 0.90f, 1.0f));
		mod::functional_camera::burnAccent[0] = static_cast<unsigned char>(ac.x * 255.0f);
		mod::functional_camera::burnAccent[1] = static_cast<unsigned char>(ac.y * 255.0f);
		mod::functional_camera::burnAccent[2] = static_cast<unsigned char>(ac.z * 255.0f);
		mod::functional_camera::burnText[0] = static_cast<unsigned char>(tc.x * 255.0f);
		mod::functional_camera::burnText[1] = static_cast<unsigned char>(tc.y * 255.0f);
		mod::functional_camera::burnText[2] = static_cast<unsigned char>(tc.z * 255.0f);
		mod::functional_camera::burnBandAlpha = static_cast<float>(config.GetDoubleValue("camera", "burn_in_band", 0.35));
	{
		const std::string bs = ToLower(config.GetValue("camera", "burn_in_style", "band"));
		mod::functional_camera::burnStyle = (bs == "minimal") ? 2 : (bs == "plain" ? 1 : 0);
		mod::functional_camera::burnTop = config.GetBoolValue("camera", "burn_in_top", false);
	}
	}
	mod::functional_camera::subfolders = config.GetBoolValue("camera", "subfolders", true);
	mod::functional_camera::surveyLog = config.GetBoolValue("camera", "survey_log", true);
	mod::functional_camera::assetTag = config.GetBoolValue("camera", "asset_tag", true);
	mod::functional_camera::originOffset = static_cast<int>(config.GetLongValue("camera", "player_origin_offset", 0));
	mod::functional_camera::exifGps = config.GetBoolValue("camera", "exif_gps", true);
	mod::functional_camera::gpsLat0 = config.GetDoubleValue("camera", "gps_lat0", 57.0);
	mod::functional_camera::gpsLon0 = config.GetDoubleValue("camera", "gps_lon0", 19.0);
	mod::functional_camera::gpsUnitsPerDeg = config.GetDoubleValue("camera", "gps_units_per_degree", 100000.0);

	// ----- Colour palette preset -----
	{
		const std::string pal = ToLower(config.GetValue("overlay", "palette", "default"));
		auto setPalette = [](ImVec4 text, ImVec4 complete, ImVec4 title) {
			overlay::fontColor = text;
			overlay::fontColorMax = complete;
			overlay::titleColor = title;
		};
		if (pal == "osmo" || pal == "osmo_olut") {
			setPalette(ImVec4(1.0f, 0.85f, 0.55f, 1.0f), ImVec4(1.0f, 0.72f, 0.20f, 1.0f), ImVec4(0.70f, 0.55f, 0.30f, 1.0f));
		} else if (pal == "ncg") {
			setPalette(ImVec4(0.78f, 0.86f, 1.0f, 1.0f), ImVec4(0.55f, 0.78f, 1.0f, 1.0f), ImVec4(0.45f, 0.55f, 0.75f, 1.0f));
		} else if (pal == "corruption") {
			setPalette(ImVec4(1.0f, 0.72f, 0.72f, 1.0f), ImVec4(1.0f, 0.35f, 0.35f, 1.0f), ImVec4(0.70f, 0.40f, 0.40f, 1.0f));
		}
		// "default" leaves the individually-configured colours untouched.
	}

	// Propagate feature toggles to the overlay so each window draws independently.
	overlay::countersEnabled = g_SuccessCountersEnabled;
	overlay::inventoryEnabled = g_InventoryOverlayEnabled;
}

static void hook_game_functions() {
	g_LogWriter.open("silta.log", std::ios_base::out);
	g_LogWriter << overlay::kModName << " v" << overlay::kVersion << " - LOG BEGIN" << std::endl;
	SetUnhandledExceptionFilter(SiltaCrashFilter);

	load_config();
	overlay::LoadNotes();

	// Set this up here so that hopefully our structures are all ready.
	g_Engine = new infra::InfraEngine();

	g_Engine->hook_server(0x297100, &InitMapStats, &InitMapStats_orig);
	g_Engine->hook_server(0x2974E0, &StatSuccess, &StatSuccess_orig);
	g_Engine->hook_client(0x1CCA30, &CInfraCameraFreezeFrame__OnCommand, &CInfraCameraFreezeFrame__OnCommand_orig);

	GetPlayerByIndex = reinterpret_cast<GetPlayerByIndex_t>(g_Engine->get_client_ptr(0x51DD0));
}

static int(__thiscall* Weapon_Equip_orig)(void*, void*);

static int __fastcall Weapon_Equip_hook(void *thiz, int, void *wep) {
	return Weapon_Equip_orig(thiz, wep);
}

static const char* const kSiltaBanner[] = {
	"                                                                                             \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                                               \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""         \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                                              \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""        \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                                              \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""        \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                                                            \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                          \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                                                  \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""     \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                          \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                                         \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""   \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""     \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                         \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                                     \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""   \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""     \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                               \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                                 \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""   \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""     \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                                     \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                               \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""          \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""     \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                                     \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                             \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""               \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""     \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""      \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""             \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""   \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                           \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                  \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""      \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""         \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""    \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                          \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                    \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""      \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""        \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""    \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""      \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                          \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""              \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""       \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                   \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""   \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""        \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                          \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""         \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                                     \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""    \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""           \xE2\x96\x88""\xE2\x96\x88",
	"                                                            \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""      \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                                             \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                                      \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""        \xE2\x96\x88""\xE2\x96\x88""                                                        \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                                        \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                                                                  \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                                      \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                                                                   \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                                     \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                                                                                     \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                                   \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                                                                             \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""       \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                                 \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                                                                              \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""     \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                              \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                                                                                \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""    \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                           \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                                                                                    \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""  \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                         \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                                                                                       \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88"" \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                     \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                                                                                            \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""   \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                                  \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                                                                                                     \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                              \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                                                                                                         \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                         \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                                                                                                            \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                      \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                                                                                                                \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                                 \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""                                                                                                                     \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                             \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                         \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                     \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"                \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"           \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"       \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	" \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	" \xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88""\xE2\x96\x88",
	"",
	"                                                   ___  __          ___  __   __           __   ___ ___           __   __",
	"                                           | |\\ | |__  |__)  /\\      |  /  \\ /  \\ |    __ /__` |__   |      |\\/| /  \\ |  \\",
	"                                           | | \\| |    |  \\ /~~\\     |  \\__/ \\__/ |___    .__/ |___  |      |  | \\__/ |__/ .",
};

// Build the end-of-game N.C.G. survey report from the live counters, write it to
// the game folder, and pop a themed summary card. Fires once per ending-map load.
static void DoGenerateSurveyReport(const char* map_name);

static void MaybeGenerateSurveyReport(const char* map_name) {
	if (!g_ReportEnabled || map_name == nullptr) return;
	std::string mn = ToLower(map_name);
	bool match = false;
	for (const std::string& tok : g_ReportTokens) {
		if (!tok.empty() && mn.find(tok) != std::string::npos) { match = true; break; }
	}
	if (!match) return;
	if (g_ReportLastMap == map_name) return; // already done for this load
	g_ReportLastMap = map_name;
	DoGenerateSurveyReport(map_name);
}

static void DoGenerateSurveyReport(const char* map_name) {
	static const char* const kNames[overlay::CategoryCount] = {
		"Photographs", "Corruption ", "Repairs    ", "Geocaches  ", "Flow meters" };
	int totCur = 0, totMax = 0;
	std::string rows;
	int pct[overlay::CategoryCount] = { 0 };
	// Whole-campaign totals (summed from persisted global-state), so the report is
	// precise across the entire run rather than just the ending map.
	int camp_cur[overlay::CategoryCount] = { 0 };
	int camp_max[overlay::CategoryCount] = { 0 };
	mod::counters::ComputeCampaignTotals(camp_cur, camp_max);
	for (int i = 0; i < overlay::CategoryCount; ++i) {
		const int cur = camp_cur[i];
		const int mx = camp_max[i];
		pct[i] = mx > 0 ? (cur * 100 / mx) : 0;
		totCur += cur; totMax += mx;
		char line[96];
		sprintf_s(line, sizeof(line), "%s : %4d / %-4d (%d%%)\r\n", kNames[i], cur, mx, pct[i]);
		rows += line;
	}
	const int totPct = totMax > 0 ? (totCur * 100 / totMax) : 0;

	const bool study = (pct[0] >= 50 && pct[1] >= 50);
	const bool raven = (pct[1] >= 90);
	std::string verdict = study ? "Study published (good ending)" : "Insufficient documentation (bad ending)";
	if (raven) verdict += " + Raven Research contact";

	// Write the report file to the game folder.
	std::string site = overlay::locationName.empty() ? std::string("Stalburg") : overlay::locationName;
	FILE* f = nullptr;
	if (fopen_s(&f, "NCG_Survey_Report.txt", "wb") == 0 && f) {
		// SILTA stylized ASCII logo (user artwork; UTF-8 block characters).
		for (const char* bl : kSiltaBanner) {
			fprintf(f, "%s\r\n", bl);
		}
		fprintf(f, "\r\n");
		fprintf(f, "N.C.G. STRUCTURAL SURVEY - FIELD REPORT\r\n");
		fprintf(f, "=======================================\r\n");
		fprintf(f, "Surveyor : %s\r\n", overlay::surveyorName.c_str());
		fprintf(f, "Date     : %s\r\n", overlay::InLoreSurveyDate().c_str());
		fprintf(f, "Site     : %s\r\n", site.c_str());
		fprintf(f, "Map      : %s\r\n\r\n", map_name);
		fprintf(f, "Run type : %s\r\n", overlay::runFromStart
			? "Full run (from start)"
			: "PARTIAL - started mid-game (chapter select / loaded save)");
		if (!overlay::runFromStart && !overlay::runOriginMap.empty()) {
			fprintf(f, "Started  : %s\r\n", overlay::runOriginMap.c_str());
		}
		fprintf(f, "\r\n");
		fprintf(f, "%s\r\n", rows.c_str());
		fprintf(f, "Overall  : %d / %d (%d%%)\r\n\r\n", totCur, totMax, totPct);
		fprintf(f, "Outlook  : %s\r\n", verdict.c_str());
		if (overlay::rpShowReading) {
			const unsigned long long rs = mod::inventory::ReadingElapsedMs() / 1000;
			fprintf(f, "Reading  : %llu:%02llu (m:ss)\r\n", rs / 60, rs % 60);
		}
		if (overlay::rpShowPickups) {
			int favN = 0;
			const std::string fav = mod::inventory::FavoritePickup(favN);
			fprintf(f, "Pickups  : %d\r\n", mod::inventory::TotalPickups());
			if (!fav.empty()) fprintf(f, "Favorite : %s x%d\r\n", fav.c_str(), favN);
		}
		fprintf(f, "\r\nNote: totals are summed across the whole campaign from saved\r\n");
		fprintf(f, "progress (per-map global-state), not just this map.\r\n");
		if (!overlay::runFromStart) {
			fprintf(f, "This run is PARTIAL - totals cover only the chapters actually\r\n");
			fprintf(f, "played in this save; it did not begin at the office.\r\n");
		}
		fclose(f);
	}

	// Popup summary.
	char body[256];
	sprintf_s(body, sizeof(body), "Photographs  %d%%\nCorruption   %d%%\nOverall      %d%%\n\n%s",
		pct[0], pct[1], totPct, verdict.c_str());
	overlay::ShowReport("N.C.G. SURVEY REPORT - FILED", body, g_ReportSeconds);
}

void __fastcall InitMapStats(void* this_ptr) {
	// [overlay] auto_align: re-snap counters + inventory to their corners on every
	// map load, re-measured at their current size.
	if (overlay::autoAlignCorners) {
		overlay::forceReposition = true;
	}

	InitMapStats_orig(this_ptr);
	// A save/level load rebuilds the texture cache; drop any latched photo so it
	// can't fire against a stale freeze-frame.
	mod::functional_camera::ResetPendingCapture();
	{
		// Diagnostic: if counters "reset on minimize" for someone, this line in
		// their silta.log shows whether the game re-ran per-map stat init.
		const char* dmn = g_Engine ? g_Engine->get_map_name() : nullptr;
		LogI(std::string("map: InitMapStats (") + (dmn ? dmn : "?") + ")");
	}

	if (g_SuccessCountersEnabled) {
		// Guarded: a C++ exception escaping into the game's own frame (e.g. from a
		// hand-edited mapdata.txt with a missing/mistyped field) would terminate
		// the game. Log it and carry on instead.
		try { mod::counters::InitMapStats(); }
		catch (const std::exception& e) { LogE(std::string("counters: map init failed (") + e.what() + ") - check mapdata.txt"); }
	}

	// ----- Run-origin detection (report validity), persisted in the save -----
	// Validity rides on Source global-state: the office plants a marker, every
	// load reads it back. Global-state is serialized into the save and reset on
	// New Game, so an office-started run stays valid across quit/reload and
	// multiple sittings; a chapter-select / mid-game load has no marker.
	{
		const char* rmn = g_Engine ? g_Engine->get_map_name() : nullptr;
		const std::string rlm = rmn ? ToLower(rmn) : std::string();
		const bool inMenu = (g_Engine != nullptr) && g_Engine->is_in_main_menu();
		if (inMenu) {
			overlay::runOriginMap.clear(); // between runs; next gameplay map re-reads
		} else if (rlm.rfind("infra_c", 0) == 0) {
			const bool freshOffice = (rlm == overlay::startMapToken) && overlay::runOriginMap.empty();
			if (freshOffice) {
				mod::counters::MarkRunOrigin(); // persists in the save's global-state
				if (overlay::rpResetOnStart) {
					overlay::ResetRun();
					mod::inventory::ResetPickups();
				}
				LogI("run: office start - marked origin + reset session stats");
			}
			const bool wasValid = overlay::runFromStart;
			overlay::runFromStart = mod::counters::IsRunOriginMarked();
			if (overlay::runOriginMap.empty()) {
				overlay::runOriginMap = rlm;
				LogI(std::string("run: first map = ") + rlm +
					(overlay::runFromStart ? "  (valid: office-origin marker present in save)"
					                       : "  (PARTIAL: no marker - chapter select / mid-game load)"));
			} else if (wasValid != overlay::runFromStart) {
				LogI(std::string("run: validity now ") + (overlay::runFromStart ? "FULL" : "PARTIAL"));
			}
		}
	}

	mod::inventory::MapLoaded(g_Engine->get_map_name());

	// Hide the inventory overlay on maps that never use it.
	{
		const char* mn = g_Engine->get_map_name();
		std::string lm = mn ? ToLower(mn) : std::string();
		overlay::inventoryHiddenByMap = false;
		for (const std::string& tok : g_InvHideTokens) {
			if (!tok.empty() && lm.find(tok) != std::string::npos) { overlay::inventoryHiddenByMap = true; break; }
		}
	}

	// End-of-game survey report (fires on the configured ending map).
	try { MaybeGenerateSurveyReport(g_Engine->get_map_name()); }
	catch (const std::exception& e) { LogE(std::string("report: generation failed (") + e.what() + ") - check mapdata.txt"); }

	// Re-apply engine tweaks (cvars/commands the engine may reset between maps).
	apply_tweaks();

	// Run any debug key-bind console commands queued from the window thread.
	DrainTweakKeyCommands();
}

int __fastcall StatSuccess(void* this_ptr, int, const int event_type, const int count, const bool is_new) {
	const int r = StatSuccess_orig(this_ptr, event_type, count, is_new);

	if (g_SuccessCountersEnabled) {
		try { mod::counters::StatSuccess(event_type, count, is_new); }
		catch (const std::exception& e) { LogE(std::string("counters: stat update failed (") + e.what() + ")"); }
	}
	return r;
}


// Purpose: Determine when the CInfraCameraFreezeFrame receives a command.
int __fastcall CInfraCameraFreezeFrame__OnCommand(CInfraCameraFreezeFrame* thiz, int, void* lpKeyValues) {
	int ret;

	ret = CInfraCameraFreezeFrame__OnCommand_orig(thiz, lpKeyValues);

	// It's not a DoFlash command, don't care!
	if (g_Engine->KeyValues__GetInt(lpKeyValues, "DoFlash", 0) != 1) {
		return ret;
	}

	if (g_FunctionalCameraEnabled) {
		mod::functional_camera::OnTakePicture(thiz);
	}

	return ret;
}

// ===== EXPERIMENTAL: low-level keyboard hook input path =====
// Some systems never deliver key messages to the overlay's subclassed WndProc
// (raw input, exclusive fullscreen, focus/driver quirks), and GetAsyncKeyState
// polling can be gated out too. A WH_KEYBOARD_LL hook captures key-downs at the
// OS level, before the game sees them, on a dedicated thread with its own
// message pump. Keys are latched and dispatched on the render thread (EndScene)
// for thread-safety, and gated to our own process so it never fires while you're
// in another app. Verbose logs EVERY key it sees, so a tester can confirm the
// hook is receiving input at all (press anything and watch for "lowlevel: key").
static HHOOK  g_LLHook = nullptr;
static HANDLE g_LLThread = nullptr;
static DWORD  g_LLThreadId = 0;
static std::mutex g_LLMx;
static std::vector<int> g_LLPending;

static LRESULT CALLBACK LowLevelKbProc(int code, WPARAM wParam, LPARAM lParam) {
	if (code == HC_ACTION && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
		const KBDLLHOOKSTRUCT* k = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
		DWORD fgPid = 0;
		GetWindowThreadProcessId(GetForegroundWindow(), &fgPid);
		const bool ours = (fgPid == GetCurrentProcessId());
		if (g_LogVerbose) {
			char b[64];
			sprintf_s(b, sizeof(b), "lowlevel: key vk=0x%02X (%s)", static_cast<int>(k->vkCode), ours ? "ours" : "other-app");
			LogV(b);
		}
		if (ours) {
			std::lock_guard<std::mutex> lk(g_LLMx);
			g_LLPending.push_back(static_cast<int>(k->vkCode));
		}
	}
	return CallNextHookEx(nullptr, code, wParam, lParam);
}

static DWORD WINAPI LowLevelHookThread(LPVOID) {
	g_LLHook = SetWindowsHookExA(WH_KEYBOARD_LL, LowLevelKbProc, GetModuleHandleA(nullptr), 0);
	if (g_LLHook == nullptr) {
		LogE("lowlevel: SetWindowsHookEx(WH_KEYBOARD_LL) failed");
		return 0;
	}
	LogI("lowlevel: keyboard hook installed");
	MSG msg;
	while (GetMessage(&msg, nullptr, 0, 0) > 0) { /* pump so the LL hook fires */ }
	UnhookWindowsHookEx(g_LLHook);
	g_LLHook = nullptr;
	LogI("lowlevel: keyboard hook removed");
	return 0;
}

static void StartLowLevelHook() {
	if (g_LLThread != nullptr) return;
	g_LLThread = CreateThread(nullptr, 0, LowLevelHookThread, nullptr, 0, &g_LLThreadId);
}

static void StopLowLevelHook() {
	if (g_LLThreadId != 0) PostThreadMessageA(g_LLThreadId, WM_QUIT, 0, 0);
	if (g_LLThread != nullptr) {
		WaitForSingleObject(g_LLThread, 1000);
		CloseHandle(g_LLThread);
		g_LLThread = nullptr;
	}
	g_LLThreadId = 0;
}

static void DrainLowLevelKeys() {
	std::vector<int> keys;
	{
		std::lock_guard<std::mutex> lk(g_LLMx);
		if (g_LLPending.empty()) return;
		keys.swap(g_LLPending);
	}
	for (int vk : keys) overlay::DispatchHotkey(vk);
}

HRESULT __stdcall EndScene(const LPDIRECT3DDEVICE9 pDevice) {
	// Live ini reload requested via hotkey (handled here, on the render thread).
	if (overlay::reloadRequested) {
		overlay::reloadRequested = false;
		load_config();
		// Re-read the counters from the current game state too. This also covers
		// loading a save: the counters live in Source's saved global entities, so
		// re-running the read syncs the overlay to the loaded progress.
		if (g_SuccessCountersEnabled) {
			try { mod::counters::InitMapStats(); }
			catch (const std::exception& e) { LogE(std::string("counters: re-read failed (") + e.what() + ") - check mapdata.txt"); }
		}
		LogI("config reloaded via hotkey");
	}

	if (g_FunctionalCameraEnabled) {
		mod::functional_camera::EndScene(pDevice);
	}

	// Flashlight-charge autoscan (no-op unless [inventory] charge_autoscan is on).
	mod::inventory::ChargeAutoscanTick();

	// Re-resolve inventory counters if the map loaded before the player existed
	// (fixes empty inventory + dead gauge after chapter loads).
	mod::inventory::RetryTick();
	mod::inventory::PickupTick();
	overlay::TickFlashlightBattery();

	// Experimental input fallback: poll hotkeys when window messages don't reach
	// the overlay on some systems.
	if (overlay::useHotkeyPolling) {
		overlay::PollHotkeys();
	}
	// Drain any keys captured by the experimental low-level keyboard hook.
	if (g_UseLowLevelHook) DrainLowLevelKeys();
	overlay::TickSpeedrun();
	overlay::TickRadiation();

	// *** DEBUG ONLY *** force the end-of-game report via the [report]
	// debug_trigger key. Serviced here (per frame) so it fires immediately, not
	// on the next map load.
	if (overlay::forceReportRequested) {
		overlay::forceReportRequested = false;
		const char* mn = g_Engine->get_map_name();
		try {
			DoGenerateSurveyReport(mn ? mn : "DEBUG");
			LogI("report: forced via debug_trigger key");
		} catch (const std::exception& e) { LogE(std::string("report: generation failed (") + e.what() + ")"); }
	}

	// Origin calibration hunt (no-op unless [camera] calibrate is set and unfound).
	mod::functional_camera::CalibrationTick();

	// Default: draw the overlay here in EndScene. In present-render mode, skip it
	// here and draw it in the Present hook instead (see MaybeRenderOverlay).
	if (!overlay::usePresentRender) {
		MaybeRenderOverlay(pDevice);
	}

	return EndScene_orig(pDevice);
}

// The overlay render decision, shared by the EndScene and Present hooks.
void MaybeRenderOverlay(LPDIRECT3DDEVICE9 pDevice) {
	const bool anyOverlay = g_SuccessCountersEnabled || g_InventoryOverlayEnabled || overlay::notesEnabled || overlay::sketchEnabled || overlay::calcEnabled || overlay::endingEnabled || overlay::contactEnabled;

	// The version watermark shows ONLY in the main menu, where the gameplay
	// overlays are suppressed - so overlay::Render must still run there (its
	// in-menu path draws nothing but the watermark).
	overlay::inMenu = g_Engine->is_in_main_menu() && !g_Engine->loading_screen_visible();

	const bool binoWants = overlay::binoEnabled && !g_Engine->is_in_main_menu() && !g_Engine->loading_screen_visible();
	// The button toolbar must stay reachable while the HUD is hidden, or "Hide all
	// overlays" clicked from it could not be undone the same way.
	const bool navWants = overlay::buttonNav && !g_Engine->is_in_main_menu() && !g_Engine->loading_screen_visible();
	// The main-menu bind-keys button needs a frame even with the watermark off.
	const bool menuWants = overlay::inMenu && (overlay::watermark || overlay::bindWizardButtonMenu || overlay::BindWizardActive());
	if ((anyOverlay && overlay::shown && !g_Engine->is_in_main_menu() && !g_Engine->loading_screen_visible())
		|| menuWants || binoWants || navWants) {
		overlay::Render(Base::Data::hWindow, pDevice);
	}
}

HRESULT __stdcall DevicePresent(LPDIRECT3DDEVICE9 pDevice, const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty) {
	// EXPERIMENTAL present-render: draw the overlay in its own scene here, at the
	// last possible moment. Do NOT gate on imGuiInitialized - overlay::Render
	// performs the lazy init itself, and gating here would deadlock (EndScene
	// skips the render in this mode, so init would never happen). Render even if
	// BeginScene fails (a scene may already be active); only close a scene we
	// actually opened, via EndScene_orig so the per-frame ticks don't re-run.
	if (overlay::usePresentRender && pDevice != nullptr) {
		const bool began = (pDevice->BeginScene() == D3D_OK);
		MaybeRenderOverlay(pDevice);
		if (began) EndScene_orig(pDevice);
	}
	return DevicePresent_orig(pDevice, src, dst, wnd, dirty);
}

LRESULT CALLBACK WndProc(const HWND hWnd, const UINT uMsg, const WPARAM wParam, const LPARAM lParam) {
	// Always dispatch to the overlay so hotkeys work regardless of which features
	// are enabled. Previously this was gated on a feature being on, so a user with
	// everything toggled off couldn't use ANY hotkey - including the show/hide and
	// reload keys - which read as "can't change hotkeys".
	overlay::WndProc(hWnd, uMsg, wParam, lParam);

	// When the notes box is open and focused, keep keyboard/mouse out of the game.
	if (overlay::WantsToCapture(uMsg)) {
		return 0;
	}

	// (A leftover debug block used to run here on every Delete keypress: it looked
	// up the player and dereferenced it without a null check, so pressing Delete in
	// the main menu / a loading screen - or binding Delete in the wizard there -
	// crashed the game. Removed.)

	return CallWindowProc(Base::Data::oWndProc, hWnd, uMsg, wParam, lParam);
}

HRESULT __stdcall DeviceReset(LPDIRECT3DDEVICE9 pDevice, D3DPRESENT_PARAMETERS* pPresentationParameters) {
	if (overlay::imGuiInitialized) {
		LogI("d3d: device reset - releasing overlay objects");
		ImGui_ImplDX9_InvalidateDeviceObjects();
	}
	const HRESULT hr = DeviceReset_orig(pDevice, pPresentationParameters);
	if (overlay::imGuiInitialized) {
		if (SUCCEEDED(hr)) {
			ImGui_ImplDX9_CreateDeviceObjects();
			LogI("d3d: device reset OK - overlay objects recreated");
		} else {
			LogE("d3d: device Reset FAILED");
		}
	}
	// A device reset (alt-tab in fullscreen) loses D3DPOOL_DEFAULT resources - the
	// game's freeze-frame texture included - and recreates them lazily. Drop any
	// latched photo so it can't fire against the not-yet-recreated freeze-frame,
	// same as we do on a map/save load.
	mod::functional_camera::ResetPendingCapture();
	return hr;
}

bool Base::Hooks::Init() {
	if (MH_Initialize() != MH_OK) {
		MessageBoxA(nullptr, "Failed to initialize MinHook!", "Error!", MB_OK);
		return false;
	}

	if (GetD3D9Device((void**)Data::pDeviceTable, D3DDEV9_LEN)) {
		void* pEndScene = Data::pDeviceTable[42];
		void* pReset = Data::pDeviceTable[16];
		void* pPresent = Data::pDeviceTable[17];

		MH_CreateHook(pEndScene, &EndScene, reinterpret_cast<LPVOID*>(&EndScene_orig));
		MH_EnableHook(pEndScene);
		MH_CreateHook(pReset, &DeviceReset, reinterpret_cast<LPVOID*>(&DeviceReset_orig));
		MH_EnableHook(pReset);
		MH_CreateHook(pPresent, &DevicePresent, reinterpret_cast<LPVOID*>(&DevicePresent_orig));
		MH_EnableHook(pPresent);

		Data::oWndProc  = (WndProc_t)SetWindowLongPtr(Data::hWindow, WNDPROC_INDEX, (LONG_PTR)WndProc);
		hook_game_functions();	

		return true;
	}

	return false;
}

bool Base::Hooks::Shutdown() {
	void* pEndScene = Data::pDeviceTable[42];
	void* pReset = Data::pDeviceTable[16];
	void* pPresent = Data::pDeviceTable[17];
	MH_DisableHook(pPresent);
	MH_DisableHook(pReset);

	if (overlay::imGuiInitialized) {
		ImGui_ImplDX9_Shutdown();
		ImGui_ImplWin32_Shutdown();
		ImGui::DestroyContext();
	}

	delete g_Engine;

	MH_DisableHook(pEndScene);
	MH_RemoveHook(pEndScene);

	SetWindowLongPtr(Data::hWindow, WNDPROC_INDEX, (LONG_PTR)Data::oWndProc);

	StopLowLevelHook();

	MH_Uninitialize();
	return true;
}

BOOL CALLBACK EnumWindowsCallback(const HWND handle, LPARAM lParam) {
	DWORD wndProcId = 0;
	GetWindowThreadProcessId(handle, &wndProcId);

	if (GetCurrentProcessId() != wndProcId)
		return TRUE;

	Base::Data::hWindow = handle;
	return FALSE;
}

HWND GetProcessWindow() {
	Base::Data::hWindow = (HWND)nullptr;
	EnumWindows(EnumWindowsCallback, NULL);
	return Base::Data::hWindow;
}

bool GetD3D9Device(void** pTable, const size_t Size) {
	while (true) {
		void *base = GetModuleAddress("shaderapidx9.dll");

		IDirect3DDevice9* dev = *reinterpret_cast<IDirect3DDevice9**>(PTR_ADD(base, 0x17E70C));

		if (!dev) {
			Sleep(500);
			continue;
		}

		memcpy(pTable, *reinterpret_cast<void***>(dev), Size * sizeof(void*));

		// Find the D3D window rather than rely on EnumWindows which may provide an
		// overlay (like Steam) rather than the game window
		D3DDEVICE_CREATION_PARAMETERS cp = {};
		if (SUCCEEDED(dev->GetCreationParameters(&cp)) && cp.hFocusWindow != nullptr) {
			Base::Data::hWindow = cp.hFocusWindow;
		} else {
			// Fall back to the original detection if the game window isn't detected
			GetProcessWindow();
		}
		break;
	}

	return Base::Data::hWindow != nullptr;
}
