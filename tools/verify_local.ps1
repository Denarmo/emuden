# Zero-cost local pre-release verification script (never triggers GitHub Actions).
param(
    [switch]$Android,
    [switch]$Plugins
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot

Write-Host "==> Checking localization strings..." -ForegroundColor Cyan
python "$RepoRoot\tools\check_strings.py"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "==> Building & testing Windows..." -ForegroundColor Cyan
powershell -ExecutionPolicy Bypass -File "$RepoRoot\tools\build.ps1" -Preset win -Test
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

if ($Android) {
    Write-Host "==> Building Android debug APK..." -ForegroundColor Cyan
    Push-Location "$RepoRoot\shells\android"
    try {
        .\gradlew.bat :app:assembleDebug -PemudenBuild=android --console=plain
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } finally {
        Pop-Location
    }
}

if ($Plugins) {
    $PluginsRepo = Join-Path (Split-Path -Parent $RepoRoot) "emuden-plugins"
    if (Test-Path "$PluginsRepo\tools\plugin_tool.py") {
        Write-Host "==> Validating emuden-plugins..." -ForegroundColor Cyan
        Push-Location $PluginsRepo
        try {
            python -I tools\plugin_tool.py validate --all --trust bundled
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        } finally {
            Pop-Location
        }
    }
}

Write-Host "==> Local verification passed." -ForegroundColor Green
