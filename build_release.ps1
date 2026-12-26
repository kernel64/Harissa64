<#
.SYNOPSIS
    Builds Harissa64 and packages a release zip ready for an RGH/JTAG Xbox 360.

.DESCRIPTION
    1. Rebuilds the Release | Xbox 360 configuration with Visual Studio 2010
       and the Xbox 360 SDK (skip with -NoBuild), and the PC texture pack
       converter h64hdconv.exe with Visual Studio 2026 (static runtime: it
       runs on any 64-bit Windows without the Visual C++ package).
    2. Checks the output (a fresh harissa64v2.xex with the title data).
    3. Assembles release\Harissa64\ and zips it to
       release\Harissa64-<version>.zip, where <version> comes from VERSION.

    The zip holds one folder, Harissa64\, to extract and copy as-is to the
    console (for example to Hdd1:\Emulators\):

      Harissa64\
        default.xex           the emulator (dashboards scan for default.xex)
        roms\                 put your games here
        art\                  cover, background and icon for the dashboard
                              (art\games\ is made on the console: box art)
        cheats\               mupencheat.txt (cheat codes for most games)
        tools\                fetch_game_art.py (box art from a PC),
                              hd_textures.py + h64hdconv.exe (HD texture
                              packs converted on a PC)
        README.md, LICENSE, THIRD_PARTY.md, INSTALL.txt

    Saves and settings are created by the emulator on the console. No ROMs,
    saves, logs or local settings are ever packaged.

    release\silverdash-app.json describes the zip for the Silverdash360 store
    (GitHub issue #39), which reads it from the latest GitHub release.

    The zip is never committed: with -Publish both are attached to a new GitHub
    release v<version> (gh CLI), made on master's commit on GitHub, so push
    master first.

.PARAMETER NoBuild
    Package the existing build instead of rebuilding.

.PARAMETER Publish
    Create the GitHub release v<version> with the zip (needs -NotesFile).

.PARAMETER NotesFile
    The release notes (Markdown); a line on how to install is added.

.EXAMPLE
    .\build_release.ps1
    .\build_release.ps1 -NoBuild
    .\build_release.ps1 -NoBuild -Publish -NotesFile notes.md
#>
[CmdletBinding()]
param(
    [switch] $NoBuild,
    [switch] $Publish,
    [string] $NotesFile
)

$ErrorActionPreference = 'Stop'
$repo = $PSScriptRoot
$version = (Get-Content (Join-Path $repo 'VERSION') -TotalCount 1).Trim()
if ($version -notmatch '^\d+\.\d+\.\d+$') { throw "VERSION must look like 1.2.3 (got '$version')." }

$build = Join-Path $repo 'platform\xbox360\Release'
$xex = Join-Path $build 'harissa64v2.xex'
$art = Join-Path $repo 'platform\xbox360\title\art'
$releaseDir = Join-Path $repo 'release'
$stage = Join-Path $releaseDir 'Harissa64'
$zip = Join-Path $releaseDir "Harissa64-$version.zip"

function Step($text) { Write-Host "==> $text" -ForegroundColor Cyan }

# ---------------------------------------------------------------- build --
if (-not $NoBuild) {
    Step "Building Release | Xbox 360"
    $vcvars = 'E:\tools\Visual Studio 10.0\VC\vcvarsall.bat'
    if (-not (Test-Path $vcvars)) {
        $vsTools = [Environment]::GetEnvironmentVariable('VS100COMNTOOLS', 'Machine')
        if (-not $vsTools) { $vsTools = $env:VS100COMNTOOLS }
        if ($vsTools) { $vcvars = Join-Path $vsTools '..\..\VC\vcvarsall.bat' }
    }
    if (-not (Test-Path $vcvars)) { throw "Visual Studio 2010 (vcvarsall.bat) not found." }
    $msbuild = Join-Path $env:WINDIR 'Microsoft.NET\Framework\v4.0.30319\MSBuild.exe'
    $sln = Join-Path $repo 'platform\xbox360\harissa64v2.sln'
    $log = Join-Path $env:TEMP 'harissa64_release_build.log'
    $started = Get-Date
    # The XEX packaging step does not always run again on its own: start from no xex.
    if (Test-Path $xex) { Remove-Item -LiteralPath $xex -Force }
    cmd /c "`"$vcvars`" x86 >nul && `"$msbuild`" `"$sln`" /t:Rebuild /p:Configuration=Release /p:Platform=`"Xbox 360`" /m /nologo /v:minimal /fl /flp:logfile=`"$log`";verbosity=normal"
    if ($LASTEXITCODE -ne 0) { throw "Build failed (see $log)." }
    if (-not (Test-Path $xex) -or (Get-Item $xex).LastWriteTime -lt $started) {
        throw "Build finished but $xex was not regenerated (see $log)."
    }
}

# ------------------------------------------------------- PC converter --
# h64hdconv.exe turns a texture pack into the console's .h64hd file
# (tools\hd_textures.py runs it). Built in its own folder with the static
# runtime, so players need nothing but the exe.
$toolsBuild = Join-Path $repo 'build-release-tools'
$conv = Join-Path $toolsBuild 'h64hdconv.exe'
if (-not $NoBuild -or -not (Test-Path $conv)) {
    Step "Building h64hdconv.exe (PC texture pack converter)"
    $vcvars64 = 'E:\tools\Microsoft Visual Studio\2026\VC\Auxiliary\Build\vcvars64.bat'
    if (-not (Test-Path $vcvars64)) { throw "Visual Studio 2026 (vcvars64.bat) not found." }
    if (Test-Path $toolsBuild) { Remove-Item -LiteralPath $toolsBuild -Recurse -Force }
    cmd /c "`"$vcvars64`" >nul 2>&1 && cmake -S `"$repo`" -B `"$toolsBuild`" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_POLICY_DEFAULT_CMP0091=NEW -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded >nul && cmake --build `"$toolsBuild`" --target h64hdconv"
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path $conv)) { throw "h64hdconv.exe build failed." }
}
# The exe must not need the Visual C++ runtime DLLs.
$dumpbin = Get-ChildItem 'E:\tools\Microsoft Visual Studio\2026\VC\Tools\MSVC' -Recurse -Filter dumpbin.exe -ErrorAction SilentlyContinue |
    Where-Object { $_.FullName -match 'Hostx64\\x64' } | Select-Object -First 1
if ($dumpbin) {
    $deps = & $dumpbin.FullName /dependents $conv | Out-String
    if ($deps -match '(?i)(vcruntime|msvcp)\d*\.dll') { throw "h64hdconv.exe depends on the Visual C++ runtime: $($Matches[0])" }
}

# ---------------------------------------------------------------- checks --
Step "Checking build output"
if (-not (Test-Path $xex)) { throw "Missing $xex. Build first or drop -NoBuild." }
foreach ($f in 'cover.png', 'background.png', 'icon.png') {
    if (-not (Test-Path (Join-Path $art $f))) { throw "Missing $(Join-Path $art $f)." }
}

# ---------------------------------------------------------------- stage --
Step "Staging release\Harissa64"
if (Test-Path $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
New-Item -ItemType Directory -Force $stage | Out-Null
Copy-Item $xex (Join-Path $stage 'default.xex')
Copy-Item (Join-Path $repo 'README.md'), (Join-Path $repo 'LICENSE'), (Join-Path $repo 'THIRD_PARTY.md') $stage
New-Item -ItemType Directory -Force (Join-Path $stage 'roms') | Out-Null
New-Item -ItemType Directory -Force (Join-Path $stage 'art') | Out-Null
foreach ($f in 'cover.png', 'background.png', 'icon.png') { Copy-Item (Join-Path $art $f) (Join-Path $stage 'art') }
# The PC script that fills art\games\ (box art, game information) for consoles without internet.
New-Item -ItemType Directory -Force (Join-Path $stage 'tools') | Out-Null
Copy-Item (Join-Path $repo 'tools\fetch_game_art.py') (Join-Path $stage 'tools')
# The cheat codes (mupen64plus's database).
New-Item -ItemType Directory -Force (Join-Path $stage 'cheats') | Out-Null
Copy-Item (Join-Path $repo 'third_party\mupen64plus\mupencheat.txt') (Join-Path $stage 'cheats')
# The HD texture pack script and its converter (packs the console cannot download).
Copy-Item (Join-Path $repo 'tools\hd_textures.py') (Join-Path $stage 'tools')
Copy-Item $conv (Join-Path $stage 'tools')

$install = @"
Harissa64 $version - Nintendo 64 emulator for Xbox 360 (RGH/JTAG)
==================================================================

1. Copy the whole Harissa64 folder to your console,
   for example to Hdd1:\Emulators\Harissa64\

2. Put your own games (.z64, .n64, .v64 or .zip) in Harissa64\roms\
   File names must be at most 42 characters, without commas, '+', ';', '='
   or accents (limits of the Xbox 360 file system).

3. In Aurora, add the parent folder (e.g. Hdd1:\Emulators\) to the scan
   paths, or browse to Harissa64 and launch default.xex. It shows up as
   "Harissa64". The art folder has a cover and a background you can load
   from the game's asset menu in Aurora.

Box art: when the console is online, the game list downloads the box art
and information of the games you select into Harissa64\art\games\. Without
internet, run tools\fetch_game_art.py on a PC (Python 3) and copy the
art\games folder it makes into Harissa64\.

HD textures: in the game list, select a game and press RT to install an HD
texture pack from the list (needs internet). Other packs: convert them on a
Windows PC with Python 3. Open a command prompt in the tools folder and run
    python hd_textures.py convert "C:\path\to\pack.zip" "SUPER MARIO 64"
(the second name is how the pack's PNG files start). Copy the .h64hd file
it makes to Harissa64\hd_textures\ on the console, then turn on HD textures
in the game's Settings > Effects. More in README.md.

Cheats: in a game, open the menu (short press on BACK) and pick Cheats.
Your own codes go in Harissa64\cheats\ (see README.md).

In a game: a short press on BACK opens the menu (save and load states,
settings, back to the game list). BACK + RB saves a state, BACK + LB loads it.
Your saves go to Harissa64\saves\.

Games we tested and their speed: docs/games.md on the project page.
Source code: https://github.com/kernel64/Harissa64
Licence: GNU GPL v2 (see LICENSE).
"@
[IO.File]::WriteAllText((Join-Path $stage 'INSTALL.txt'), $install.Replace("`r`n", "`n").Replace("`n", "`r`n"))

# ---------------------------------------------------------------- zip --
Step "Creating $zip"
Add-Type -AssemblyName System.IO.Compression.FileSystem
if (Test-Path $zip) { Remove-Item -LiteralPath $zip -Force }
# CreateFromDirectory keeps the empty roms\ folder.
[IO.Compression.ZipFile]::CreateFromDirectory($stage, $zip, [IO.Compression.CompressionLevel]::Optimal, $true)

# Sanity check: no ROMs or local files slipped in.
$zipFile = [IO.Compression.ZipFile]::OpenRead($zip)
try {
    $bad = $zipFile.Entries | Where-Object { $_.FullName -match '(?i)\.(z64|n64|v64|log|ini|h64s|bin|bmp)$' }
    if ($bad) { throw "Unexpected files in the zip: $($bad.FullName -join ', ')" }
    $count = $zipFile.Entries.Count
}
finally { $zipFile.Dispose() }

$size = [math]::Round((Get-Item $zip).Length / 1MB, 2)
Step "Done: release\Harissa64-$version.zip ($size MB, $count entries)"

# ----------------------------------------------------- store manifest --
# Read by the Silverdash360 store (format: FORMAT.md in Digiex/Silverdash360-Store).
$manifest = Join-Path $releaseDir 'silverdash-app.json'
$json = [ordered]@{
    schema = 1
    name = 'Harissa64'
    version = $version
    category = 'apps'
    format = 'xex'
    package = "Harissa64-$version.zip"
    summary = 'Nintendo 64 emulator for the Xbox 360.'
    license = 'GPL-2.0-only'
    needs = 'Your own game dumps'
} | ConvertTo-Json
[IO.File]::WriteAllText($manifest, $json.Replace("`r`n", "`n") + "`n", (New-Object System.Text.UTF8Encoding($false)))
Step "Wrote release\silverdash-app.json"

# -------------------------------------------------------------- publish --
if ($Publish) {
    if (-not $NotesFile -or -not (Test-Path $NotesFile)) { throw "-Publish needs -NotesFile with the release notes." }
    $tag = "v$version"
    # gh writes to stderr; Windows PowerShell turns that into errors under 'Stop'.
    $ErrorActionPreference = 'Continue'
    & gh release view $tag 2>&1 | Out-Null
    $exists = $LASTEXITCODE -eq 0
    if ($exists) { throw "Release $tag already exists." }
    $notes = Join-Path $env:TEMP "harissa64_notes_$version.md"
    $text = (Get-Content $NotesFile -Raw).TrimEnd()
    $text += "`n`nDownload ``Harissa64-$version.zip``, extract it and copy the ``Harissa64`` folder to the console (see INSTALL.txt in the zip).`n"
    [System.IO.File]::WriteAllText($notes, $text, (New-Object System.Text.UTF8Encoding($false)))
    Step "Publishing GitHub release $tag"
    & gh release create $tag $zip $manifest --target master --title "Harissa64 $version" --notes-file $notes 2>&1 | Write-Host
    if ($LASTEXITCODE -ne 0) { throw "gh release create failed." }
    $ErrorActionPreference = 'Stop'
    Step "Published: $tag"
}
