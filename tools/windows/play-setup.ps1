# Builds the game on Windows and gets it ready to play, after tools/windows/prepare-from-wsl.sh has filled this folder.
#
#   powershell -ExecutionPolicy Bypass -File tools\windows\play-setup.ps1 [-Jobs N] [-SkipBuild]
#
# 1. Builds dw5xl.exe with tools\windows\build.ps1 (the first build takes a long time; later ones only rebuild changes).
# 2. Writes "Play DW5XL.cmd" in this folder, which starts the game from the right folder.
# 3. Prints the Steam settings that turn a Steam Controller (or any controller Steam supports) into the gamepad
#    the game reads, and copies the launch options to the clipboard.
param(
    [int]$Jobs = 0,
    [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
$Root = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
Set-Location $Root

function Fail([string]$Message) {
    Write-Host "error: $Message" -ForegroundColor Red
    exit 1
}

$game = Join-Path $Root "game\dw5xl"
$discExe = $null
foreach ($name in @("SLUS_212.99", "SLES_538.60")) {
    if (Test-Path (Join-Path $game $name)) { $discExe = $name; break }
}
if (-not $discExe) {
    Fail "game\dw5xl has no SLUS_212.99 or SLES_538.60. Run tools/windows/prepare-from-wsl.sh in WSL first."
}

# 1. Build
if (-not $SkipBuild) {
    $buildArgs = @("-ExecutionPolicy", "Bypass", "-File", (Join-Path $PSScriptRoot "build.ps1"))
    if ($Jobs -gt 0) { $buildArgs += @("-Jobs", "$Jobs") }
    & powershell @buildArgs
    if ($LASTEXITCODE -ne 0) { Fail "the build failed. Keep the whole output above when asking for help." }
}
$exe = Join-Path $Root "app\build-windows\dw5xl.exe"
if (-not (Test-Path $exe)) { Fail "$exe was not built." }

# 2. Launcher
$launcher = Join-Path $Root "Play DW5XL.cmd"
$lines = @(
    "@echo off",
    "rem Starts DW5XL from its game folder (saves: game\dw5xl\mc0, settings: game\dw5xl\dw5xl.ini).",
    "cd /d ""%~dp0game\dw5xl""",
    """%~dp0app\build-windows\dw5xl.exe"" .\$discExe",
    "if errorlevel 1 pause"
)
Set-Content -Path $launcher -Value $lines -Encoding ASCII
Write-Host "Wrote $launcher" -ForegroundColor Green

# What the game will find
$isos = @(Get-ChildItem -Path @($game, (Join-Path $Root "game"), (Join-Path $Root "game\dw5")) -Filter *.iso -File -ErrorAction SilentlyContinue)
if ($discExe -eq "SLUS_212.99") {
    if ($isos.Count -gt 0) {
        Write-Host "Load Original: will check $($isos[0].FullName) (and any other .iso there) at start."
    } else {
        Write-Host "Load Original: no DW5 disc image found. Put your US Dynasty Warriors 5 .iso in game\ to unlock it automatically."
    }
}
$serial = if ($discExe -eq "SLUS_212.99") { "SLUS-21299" } else { "SLES-53860" }
$replacements = Join-Path $game "textures\$serial\replacements"
if (Test-Path $replacements) {
    $count = @(Get-ChildItem -Path $replacements -Recurse -File -Filter *.png -ErrorAction SilentlyContinue).Count
    Write-Host "Texture pack: $count PNG files in $replacements"
}

# 3. Steam
$launchOptions = ".\$discExe"
try { Set-Clipboard -Value $launchOptions } catch { }
Write-Host ""
Write-Host "Steam Controller (any controller Steam supports):" -ForegroundColor Cyan
Write-Host "  1. Steam > Games > Add a Non-Steam Game to My Library > Browse, pick:"
Write-Host "       $exe"
Write-Host "  2. Right-click it in the library > Properties > Shortcut, and set:"
Write-Host "       Name:           Dynasty Warriors 5 Xtreme Legends"
Write-Host "       Start in:       ""$game"""
Write-Host "       Launch options: $launchOptions   (copied to the clipboard)"
Write-Host "  3. Properties > Controller: Enable Steam Input, layout 'Gamepad'."
Write-Host "Steam then presents your controller to the game as an Xbox gamepad. Hold Back/View for a moment"
Write-Host "to open PC SETTINGS; a short press is Select."
Write-Host ""
Write-Host "Or just double-click ""Play DW5XL.cmd"" (without Steam, an Xbox-style controller works directly)."
