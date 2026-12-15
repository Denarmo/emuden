# SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
# SPDX-License-Identifier: GPL-3.0-or-later

<#
.SYNOPSIS
    Configures Apollo (sunshine.conf and apps.json) for automatic virtual display isolation.
.DESCRIPTION
    Idempotently sets in C:\Program Files\Apollo\config\sunshine.conf:
      dd_configuration_option = ensure_only_display
      dd_config_revert_delay = 0
      dd_config_revert_on_disconnect = true
      dd_resolution_option = auto
      dd_refresh_rate_option = auto
    Removes the mistyped dd_configuration_revert_delay key if present, sets
    "virtual-display": true and "terminate-on-pause": true on the Desktop entry in
    apps.json, and restarts ApolloService so physical monitors auto-disable during an
    EmuDEN/Artemis Desktop stream and restore immediately on /cancel or disconnect.
    Self-elevates via UAC when needed.
#>

[CmdletBinding()]
param(
    [string]$ConfigPath = "C:\Program Files\Apollo\config\sunshine.conf",
    [string]$AppsPath = "",
    [string]$ScriptInstallPath = "",
    [string]$ServiceName = "ApolloService",
    [switch]$ForceRestart,
    [switch]$NoRestart
)

$ErrorActionPreference = "Stop"

$configDir = Split-Path -Parent $ConfigPath
if ([string]::IsNullOrWhiteSpace($AppsPath)) {
    $AppsPath = Join-Path $configDir "apps.json"
}
if ([string]::IsNullOrWhiteSpace($ScriptInstallPath)) {
    $apolloRoot = Split-Path -Parent $configDir
    $ScriptInstallPath = Join-Path (Join-Path $apolloRoot "scripts") "isolate_virtual_display.ps1"
}

function Test-DirectoryWritable {
    param([string]$DirPath)
    if ([string]::IsNullOrWhiteSpace($DirPath) -or -not (Test-Path -LiteralPath $DirPath)) {
        return $false
    }
    $probe = Join-Path $DirPath (".emuden-write-probe-" + [Guid]::NewGuid().ToString("N"))
    try {
        [System.IO.File]::WriteAllText($probe, "")
        Remove-Item -LiteralPath $probe -Force -ErrorAction SilentlyContinue
        return $true
    } catch {
        return $false
    }
}

$scriptDir = Split-Path -Parent $ScriptInstallPath
$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
$isAdmin = $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
$needsConfigElevation = (-not (Test-DirectoryWritable $configDir)) -or ((Test-Path -LiteralPath $scriptDir) -and -not (Test-DirectoryWritable $scriptDir))
if (-not $isAdmin -and ($needsConfigElevation -or (-not $NoRestart))) {
    $argList = @(
        "-NoProfile",
        "-ExecutionPolicy", "Bypass",
        "-File", "`"$PSCommandPath`"",
        "-ConfigPath", "`"$ConfigPath`"",
        "-AppsPath", "`"$AppsPath`"",
        "-ScriptInstallPath", "`"$ScriptInstallPath`"",
        "-ServiceName", "`"$ServiceName`""
    )
    if ($ForceRestart) {
        $argList += "-ForceRestart"
    }
    if ($NoRestart) {
        $argList += "-NoRestart"
    }
    Write-Host "Requesting Administrator privileges (UAC) to configure Apollo..."
    try {
        $proc = Start-Process -FilePath "powershell.exe" -ArgumentList $argList -Verb RunAs -Wait -PassThru
        if ($null -eq $proc) {
            exit 1
        }
        exit $proc.ExitCode
    } catch {
        Write-Error "Elevation cancelled or failed: $_"
        exit 1
    }
}

if (-not (Test-Path -LiteralPath $configDir)) {
    Write-Error "Apollo config directory not found: $configDir"
    exit 1
}

$desired = [ordered]@{
    "dd_configuration_option"        = "ensure_only_display"
    "dd_config_revert_delay"         = "0"
    "dd_config_revert_on_disconnect" = "true"
    "dd_resolution_option"           = "auto"
    "dd_refresh_rate_option"         = "auto"
}

$lines = New-Object System.Collections.Generic.List[string]
if (Test-Path -LiteralPath $ConfigPath) {
    foreach ($line in (Get-Content -LiteralPath $ConfigPath)) {
        $lines.Add($line)
    }
}

$confChanged = $false
# Remove stale/mistyped key from older helper versions.
for ($i = 0; $i -lt $lines.Count; $i++) {
    if ($lines[$i] -match "^\s*dd_configuration_revert_delay\s*=") {
        $lines.RemoveAt($i)
        $i--
        $confChanged = $true
    }
}

foreach ($key in $desired.Keys) {
    $value = $desired[$key]
    $targetLine = "$key = $value"
    $pattern = "^\s*$([regex]::Escape($key))\s*="
    $foundIndex = -1

    for ($i = 0; $i -lt $lines.Count; $i++) {
        if ($lines[$i] -match $pattern) {
            if ($foundIndex -lt 0) {
                $foundIndex = $i
                if ($lines[$i].Trim() -ne $targetLine) {
                    $lines[$i] = $targetLine
                    $confChanged = $true
                }
            } else {
                # Remove duplicate key entries
                $lines.RemoveAt($i)
                $i--
                $confChanged = $true
            }
        }
    }

    if ($foundIndex -lt 0) {
        $lines.Add($targetLine)
        $confChanged = $true
    }
}

$utf8NoBom = New-Object System.Text.UTF8Encoding($false)
if ($confChanged -or -not (Test-Path -LiteralPath $ConfigPath)) {
    if ((Test-Path -LiteralPath $ConfigPath) -and -not (Test-Path -LiteralPath "$ConfigPath.bak")) {
        Copy-Item -LiteralPath $ConfigPath -Destination "$ConfigPath.bak"
    }
    $confText = ($lines -join "`n") + "`n"
    [System.IO.File]::WriteAllText($ConfigPath, $confText, $utf8NoBom)
    Write-Host "Updated $ConfigPath with virtual display isolation settings."
} else {
    Write-Host "$ConfigPath is already configured for virtual display isolation."
}

$helperSource = Join-Path $PSScriptRoot "isolate_apollo_virtual_display.ps1"
if (-not (Test-Path -LiteralPath $helperSource)) {
    Write-Error "Virtual display helper script not found: $helperSource"
    exit 1
}
$helperContent = (Get-Content -LiteralPath $helperSource -Raw -Encoding UTF8) -replace "`r`n", "`n"
$helperDir = Split-Path -Parent $ScriptInstallPath
if (-not (Test-Path -LiteralPath $helperDir)) {
    New-Item -ItemType Directory -Force -Path $helperDir | Out-Null
}
$helperChanged = $false
if (Test-Path -LiteralPath $ScriptInstallPath) {
    $existingHelper = (Get-Content -LiteralPath $ScriptInstallPath -Raw -Encoding UTF8) -replace "`r`n", "`n"
    if ($existingHelper -ne $helperContent) {
        [System.IO.File]::WriteAllText($ScriptInstallPath, $helperContent, $utf8NoBom)
        $helperChanged = $true
    }
} else {
    [System.IO.File]::WriteAllText($ScriptInstallPath, $helperContent, $utf8NoBom)
    $helperChanged = $true
}
if ($helperChanged) {
    Write-Host "Installed $ScriptInstallPath."
} else {
    Write-Host "$ScriptInstallPath is already up to date."
}

$prepDo = "powershell.exe -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File `"$ScriptInstallPath`""
$appsChanged = $false
if (Test-Path -LiteralPath $AppsPath) {
    $rawApps = Get-Content -LiteralPath $AppsPath -Raw -Encoding UTF8
    $appsDoc = $rawApps | ConvertFrom-Json
    if ($null -ne $appsDoc -and $null -ne $appsDoc.apps) {
        foreach ($entry in $appsDoc.apps) {
            if ($null -ne $entry -and ($entry.name -ieq "Desktop")) {
                foreach ($propName in @("virtual-display", "terminate-on-pause")) {
                    $existing = $entry.PSObject.Properties[$propName]
                    if ($null -eq $existing) {
                        $entry | Add-Member -NotePropertyName $propName -NotePropertyValue $true -Force
                        $appsChanged = $true
                    } elseif ($existing.Value -ne $true) {
                        $existing.Value = $true
                        $appsChanged = $true
                    }
                }

                $prepList = New-Object System.Collections.Generic.List[object]
                $prepProp = $entry.PSObject.Properties["prep-cmd"]
                if ($null -ne $prepProp -and $null -ne $prepProp.Value) {
                    foreach ($item in $prepProp.Value) {
                        $prepList.Add($item)
                    }
                }
                $foundPrep = $false
                foreach ($item in $prepList) {
                    if ($null -ne $item -and ($item.do -match "isolate_virtual_display\.ps1")) {
                        $foundPrep = $true
                        if ($item.do -ne $prepDo) {
                            $item.do = $prepDo
                            $appsChanged = $true
                        }
                        $elevProp = $item.PSObject.Properties["elevated"]
                        if ($null -eq $elevProp) {
                            $item | Add-Member -NotePropertyName "elevated" -NotePropertyValue $true -Force
                            $appsChanged = $true
                        } elseif ($elevProp.Value -ne $true) {
                            $elevProp.Value = $true
                            $appsChanged = $true
                        }
                        $undoProp = $item.PSObject.Properties["undo"]
                        if ($null -eq $undoProp) {
                            $item | Add-Member -NotePropertyName "undo" -NotePropertyValue "" -Force
                            $appsChanged = $true
                        }
                    }
                }
                if (-not $foundPrep) {
                    $prepList.Add([PSCustomObject]@{
                        do       = $prepDo
                        elevated = $true
                        undo     = ""
                    })
                    $appsChanged = $true
                }
                $prepArr = [object[]]$prepList.ToArray()
                $entry | Add-Member -NotePropertyName "prep-cmd" -NotePropertyValue $prepArr -Force
            }
        }
    }
    if ($appsChanged) {
        if (-not (Test-Path -LiteralPath "$AppsPath.bak")) {
            Copy-Item -LiteralPath $AppsPath -Destination "$AppsPath.bak"
        }
        $jsonText = (($appsDoc | ConvertTo-Json -Depth 16) -replace "`r`n", "`n") + "`n"
        [System.IO.File]::WriteAllText($AppsPath, $jsonText, $utf8NoBom)
        Write-Host "Updated $AppsPath (Desktop: virtual-display=true, terminate-on-pause=true, prep-cmd)."
    } else {
        Write-Host "$AppsPath Desktop entry is already configured for virtual display isolation."
    }
}

$svcStatus = if ($NoRestart) { "Skipped (NoRestart)" } else { "NotInstalled" }
if (-not $NoRestart) {
    $svc = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
    if ($null -ne $svc) {
        if ($confChanged -or $appsChanged -or $helperChanged -or $ForceRestart -or $svc.Status -ne 'Running') {
            Write-Host "Restarting $ServiceName..."
            Restart-Service -Name $ServiceName -Force
        }
        $svcStatus = (Get-Service -Name $ServiceName).Status
        Write-Host "$ServiceName is $svcStatus."
    } else {
        Write-Warning "Service '$ServiceName' was not found; restart Apollo manually to apply changes."
    }
}

Write-Host ""
Write-Host "Apollo Virtual Display Isolation Summary:"
Write-Host "  Config: $ConfigPath"
Write-Host "  Apps:   $AppsPath"
Write-Host "  Helper: $ScriptInstallPath"
foreach ($key in $desired.Keys) {
    Write-Host "  $key = $($desired[$key])"
}
Write-Host "  Service ($ServiceName): $svcStatus"
exit 0
