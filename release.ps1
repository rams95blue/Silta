<#
  SILTA release script. Run from the repo folder, or double-click release.bat.

  What it does, in order (stops at the first problem, before anything is pushed):
    1. Reads the version from xinput1_3_wrapper\game\overlay.h (kVersion).
    2. Checks release-notes\<version>.md exists (creates a template and stops if not).
    3. Checks GitHub has no release for this version yet (catches a forgotten version bump).
    4. Builds Release|Win32 locally with MSBuild, so a broken build never gets tagged.
    5. Shows what will be committed and asks for confirmation.
    6. Commits (message built from the notes), tags the next SiltaN, pushes both.
    7. Waits for GitHub Actions to publish the pre-release and prints its link.

  GitHub then builds silta.dll, packs SILTA_<version>.7z and publishes the
  pre-release with the notes plus the list of merged pull requests and their authors.

  Options:
    -DryRun   do every check and the build, but commit / tag / push nothing
    -NoBuild  skip the local build check (step 4)
    -NoWait   don't wait for the release to appear (step 7)
    -Yes      don't ask for confirmation
#>
[CmdletBinding()]
param(
    [switch]$DryRun,
    [switch]$NoBuild,
    [switch]$NoWait,
    [switch]$Yes
)

$ErrorActionPreference = 'Stop'
Set-Location -LiteralPath $PSScriptRoot
$utf8 = New-Object System.Text.UTF8Encoding $false

function Step($msg) { Write-Host ''; Write-Host "== $msg" -ForegroundColor Cyan }
function Fail($msg) { Write-Host ''; Write-Host "[!] $msg" -ForegroundColor Red; exit 1 }
# Named RunGit, not Git: PowerShell names are case-insensitive, so a "Git" function would
# shadow git.exe. stderr is folded into text with errors relaxed, because Windows
# PowerShell 5.1 otherwise turns git's normal progress output into a terminating error.
function RunGit {
    $prev = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    $out = & git @args 2>&1 | ForEach-Object { "$_" }
    $code = $LASTEXITCODE
    $ErrorActionPreference = $prev
    if ($code -ne 0) { Fail "git $($args -join ' ') failed:`n$($out -join "`n")" }
    return $out
}

if (-not (Get-Command git -ErrorAction SilentlyContinue)) { Fail 'git is not installed or not on PATH.' }
if (-not (Test-Path -LiteralPath '.git')) { Fail "This folder is not a git clone: $PSScriptRoot" }

# 1. version ---------------------------------------------------------------
Step 'Version'
$header = Join-Path (Join-Path 'xinput1_3_wrapper' 'game') 'overlay.h'
$m = Select-String -LiteralPath $header -Pattern 'kVersion\s*=\s*"([^"]+)"'
if (-not $m) { Fail "kVersion not found in $header" }
$version = $m.Matches[0].Groups[1].Value
Write-Host "SILTA $version"

# 2. release notes ---------------------------------------------------------
Step 'Release notes'
$notesPath = Join-Path 'release-notes' "$version.md"
if (-not (Test-Path -LiteralPath $notesPath)) {
    New-Item -ItemType Directory -Force 'release-notes' | Out-Null
    $template = @"
> Added:
> Fixed:
> Changed:

Thanks to @someone for their contribution!
"@
    [IO.File]::WriteAllText((Join-Path $PSScriptRoot $notesPath), $template, $utf8)
    try { Start-Process notepad.exe -ArgumentList (Join-Path $PSScriptRoot $notesPath) } catch { }
    Fail "Created $notesPath from a template. Fill it in, save, and run this again.`n    Lines starting with '> ' become the commit message; the whole file becomes the release text."
}
$notes = [IO.File]::ReadAllText((Join-Path $PSScriptRoot $notesPath), $utf8)
if ($notes -match '(?m)^>\s*(Added|Fixed|Changed):\s*$' -or $notes -match '@someone') {
    Fail "$notesPath still has empty template lines. Fill them in or delete them."
}
Write-Host "Using $notesPath"

# 3. remote and existing releases ------------------------------------------
Step 'GitHub'
$branch = (RunGit rev-parse --abbrev-ref HEAD | Select-Object -First 1).ToString().Trim()
if ($branch -eq 'HEAD') { Fail 'Not on a branch (detached HEAD). Check out master first.' }
$remoteUrl = (RunGit remote get-url origin | Select-Object -First 1).ToString().Trim()
$repoSlug = $null
if ($remoteUrl -match 'github\.com[:/]+([^/]+)/([^/]+?)(\.git)?/?$') { $repoSlug = "$($Matches[1])/$($Matches[2])" }
if (-not $repoSlug -and $env:SILTA_RELEASE_SLUG) { $repoSlug = $env:SILTA_RELEASE_SLUG } # testing against a local remote
if (-not $repoSlug) { Fail "origin is not a GitHub URL: $remoteUrl" }
Write-Host "Repo $repoSlug, branch $branch"

RunGit fetch --tags --force origin | Out-Null
$aheadBehind = (RunGit rev-list --left-right --count "HEAD...origin/$branch" | Select-Object -First 1).ToString().Trim() -split '\s+'
$behind = [int]$aheadBehind[1]
if ($behind -gt 0) {
    # Usually pull requests merged on GitHub. Bring them in before committing, so
    # the release contains them and the push isn't rejected.
    Write-Host "GitHub has $behind commit(s) you don't have yet (merged pull requests?):"
    RunGit log --oneline "HEAD..origin/$branch" | ForEach-Object { Write-Host "  $_" }
    if ($DryRun) {
        Write-Host 'Dry run: would pull them in now (git pull --ff-only).' -ForegroundColor Yellow
    } else {
        if (-not $Yes) {
            $pa = Read-Host 'Pull them in now? [Y/n]'
            if ($pa -match '^(n|no|nao)$') { Fail "Not pulled. Run 'git pull' yourself, then run this again." }
        }
        # Files changed on GitHub that also differ in this folder block the pull.
        # GitHub's merged version wins; the local copies are backed up first.
        $upstreamChanged = @(RunGit diff --name-only "HEAD..origin/$branch")
        $localChanged = @(RunGit diff --name-only HEAD)
        $clash = @($localChanged | Where-Object { $_ -and ($upstreamChanged -contains $_) })
        if ($clash.Count -gt 0) {
            Write-Host 'These files were changed on GitHub and also differ in your folder:'
            $clash | ForEach-Object { Write-Host "  $_" }
            Write-Host "GitHub's version will replace them. Your copies are backed up first."
            if (-not $Yes) {
                $ca = Read-Host 'Continue? [Y/n]'
                if ($ca -match '^(n|no|nao)$') { Fail 'Stopped. Nothing was changed.' }
            }
            $backup = Join-Path (Split-Path $PSScriptRoot -Parent) ('silta_backup_' + (Get-Date -Format 'yyyyMMdd_HHmmss'))
            foreach ($f in $clash) {
                $dst = Join-Path $backup $f
                New-Item -ItemType Directory -Force (Split-Path $dst -Parent) | Out-Null
                Copy-Item -LiteralPath $f -Destination $dst
            }
            RunGit restore --source=HEAD --staged --worktree $clash | Out-Null
            Write-Host "Backed up to $backup" -ForegroundColor Green
        }
        $prevEap = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        $pullOut = & git pull --ff-only origin $branch 2>&1 | ForEach-Object { "$_" }
        $pullCode = $LASTEXITCODE
        $ErrorActionPreference = $prevEap
        if ($pullCode -ne 0) {
            Fail ("Couldn't pull automatically:`n" + ($pullOut -join "`n") + "`nUsually a file you changed was also changed on GitHub - nothing was committed or pushed.")
        }
        Write-Host "Pulled $behind commit(s)." -ForegroundColor Green
    }
}

try {
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    $releases = Invoke-RestMethod -UseBasicParsing -Headers @{ 'User-Agent' = 'silta-release' } `
        -Uri "https://api.github.com/repos/$repoSlug/releases?per_page=100"
    $dupe = $releases | Where-Object { $_.name -eq "Silta $version" } | Select-Object -First 1
    if ($dupe) { Fail "GitHub already has a release named 'Silta $version' ($($dupe.tag_name)). Bump kVersion in $header first." }
    Write-Host "No release for $version yet."
} catch {
    Write-Host "Couldn't reach the GitHub API to check releases ($($_.Exception.Message)); continuing." -ForegroundColor Yellow
}

# a tag whose message (or commit subject) is already 'Silta <version>' means this version shipped
foreach ($r in (RunGit for-each-ref refs/tags --format '%(refname:short)|%(contents:subject)')) {
    $parts = "$r" -split '\|', 2
    if ($parts.Count -eq 2 -and $parts[1].Trim() -eq "Silta $version") {
        Fail "Tag $($parts[0]) is already 'Silta $version'. Bump kVersion in $header first."
    }
}

# next SiltaN: bare 'Silta' counts as -1, so Silta0..Silta5 -> Silta6
$max = -1
foreach ($t in (RunGit tag)) {   # filtered here, not with a git pattern, so no shell ever globs it
    $s = "$t".Trim()
    if ($s -match '^Silta(\d+)$') { $n = [int]$Matches[1]; if ($n -gt $max) { $max = $n } }
}
$tag = "Silta$($max + 1)"
Write-Host "Next tag: $tag"

# 4. local build -----------------------------------------------------------
if (-not $NoBuild) {
    Step 'Build check (Release|Win32)'
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path -LiteralPath $vswhere)) { Fail "vswhere.exe not found - is Visual Studio 2022 installed? (or use -NoBuild)" }
    $msbuild = & $vswhere -latest -requires Microsoft.Component.MSBuild -find 'MSBuild\**\Bin\MSBuild.exe' | Select-Object -First 1
    if (-not $msbuild) { Fail 'MSBuild not found through vswhere (or use -NoBuild).' }
    if (-not $env:DXSDK_DIR) { Fail 'DXSDK_DIR is not set - install the DirectX SDK (June 2010), see BUILD.md (or use -NoBuild).' }
    & $msbuild 'FloorbInfraMod.sln' /p:Configuration=Release /p:Platform=Win32 /m /nologo /verbosity:minimal
    if ($LASTEXITCODE -ne 0) { Fail 'Build failed - nothing was committed or pushed.' }
    if (-not (Test-Path -LiteralPath 'Bin\Win32\Release\silta.dll')) { Fail 'Build finished but Bin\Win32\Release\silta.dll is missing.' }
    Write-Host 'Build OK.' -ForegroundColor Green
}

# 5. what will be committed ------------------------------------------------
Step 'Changes'
RunGit add -A | Out-Null
$staged = @(RunGit diff --cached --name-status)
if ($staged.Count -eq 0) {
    Write-Host 'Nothing new to commit; tagging the current commit.'
} else {
    $staged | ForEach-Object { Write-Host "  $_" }
}
$outgoing = (RunGit rev-list --count "origin/$branch..HEAD" | Select-Object -First 1).ToString().Trim()
if ([int]$outgoing -gt 0) { Write-Host "  (+ $outgoing earlier commit(s) not yet on GitHub)" }

# commit message: title + the '> ' lines and the Thanks line(s) of the notes, markdown stripped
$body = foreach ($line in ($notes -split "`r?`n")) {
    $l = $line.Trim()
    if ($l -match '^>\s?(.*)$')  { $l = $Matches[1] }
    elseif ($l -notmatch '^Thanks') { continue }
    ($l -replace '\*\*', '' -replace '`', '').Trim()
}
$commitMsg = "Silta $version`n`n" + (($body | Where-Object { $_ }) -join "`n") + "`n"

Write-Host ''
Write-Host "Commit '$("Silta $version")', tag $tag, push to $repoSlug ($branch)."
if ($DryRun) {
    RunGit reset -q | Out-Null
    Write-Host ''; Write-Host '--- commit message ---'; Write-Host $commitMsg
    Write-Host 'Dry run: nothing committed, tagged or pushed.' -ForegroundColor Yellow
    exit 0
}
if (-not $Yes) {
    $answer = Read-Host 'Go ahead? [y/N]'
    if ($answer -notmatch '^(y|yes|s|sim)$') { RunGit reset -q | Out-Null; Write-Host 'Cancelled. Nothing changed.'; exit 0 }
}

# 6. commit, tag, push -----------------------------------------------------
Step 'Commit, tag, push'
if ($staged.Count -gt 0) {
    $msgFile = Join-Path $env:TEMP 'silta_commit_msg.txt'
    [IO.File]::WriteAllText($msgFile, $commitMsg, $utf8)
    RunGit commit -q -F $msgFile | Out-Null
    Remove-Item -LiteralPath $msgFile -ErrorAction SilentlyContinue
}
RunGit tag -a $tag -m "Silta $version" | Out-Null
& git push origin $branch
if ($LASTEXITCODE -ne 0) { Fail "Push of $branch failed. The tag $tag exists only locally; fix the push and run: git push origin $branch; git push origin $tag" }
& git push origin $tag
if ($LASTEXITCODE -ne 0) { Fail "Push of tag $tag failed. Run: git push origin $tag" }
Write-Host "Pushed $branch and $tag." -ForegroundColor Green

# 7. wait for the release --------------------------------------------------
$actionsUrl = "https://github.com/$repoSlug/actions"
$releaseUrl = "https://github.com/$repoSlug/releases/tag/$tag"
if ($NoWait) {
    Write-Host "GitHub is building it now: $actionsUrl"
    Write-Host "Release will appear at: $releaseUrl"
    exit 0
}
Step 'Waiting for GitHub to build and publish (usually 5-10 min; Ctrl+C is safe)'
Write-Host "Progress: $actionsUrl"
$deadline = (Get-Date).AddMinutes(25)
while ((Get-Date) -lt $deadline) {
    Start-Sleep -Seconds 30
    try {
        $rel = Invoke-RestMethod -UseBasicParsing -Headers @{ 'User-Agent' = 'silta-release' } `
            -Uri "https://api.github.com/repos/$repoSlug/releases/tags/$tag"
        if ($rel.assets.Count -gt 0) {
            Write-Host ''
            Write-Host "Published: $releaseUrl" -ForegroundColor Green
            $rel.assets | ForEach-Object { Write-Host "  $($_.name)  ($([math]::Round($_.size / 1KB)) KB)" }
            Start-Process $releaseUrl
            exit 0
        }
    } catch { }
    Write-Host -NoNewline '.'
}
Write-Host ''
Write-Host "Not published after 25 minutes - check $actionsUrl for a failed run." -ForegroundColor Yellow
exit 1
