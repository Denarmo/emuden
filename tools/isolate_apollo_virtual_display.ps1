# SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
# SPDX-License-Identifier: GPL-3.0-or-later

<#
.SYNOPSIS
    Activates Apollo's SudoVDA virtual display and disables physical PC monitors.
.DESCRIPTION
    Intended to run as an elevated prep-cmd on Apollo's "Desktop" app.
    Polls Windows CCD (QueryDisplayConfig QDC_ALL_PATHS) for up to 4 seconds for an
    available SudoVDA target (monitorDevicePath matching SMKD1CE or adapterDevicePath
    matching SUDOVDA). If found and not already the sole active display, calls
    SetDisplayConfig to make the virtual display the only active monitor (with
    SDC_SAVE_TO_DATABASE fallback to non-persistent apply) so all physical monitors
    turn off and Windows remembers the virtual display active for future sessions.
    When SUNSHINE_CLIENT_WIDTH / HEIGHT / FPS are provided, also matches the active
    virtual display mode to the client's requested resolution and refresh rate.
#>

[CmdletBinding()]
param(
    [switch]$DryRun,
    [int]$TimeoutMs = 4000
)

$ErrorActionPreference = "Stop"

Add-Type -TypeDefinition @"
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

public static class EmuDenCcdHelper {
    public const uint QDC_ALL_PATHS = 1;
    public const uint DISPLAYCONFIG_PATH_ACTIVE = 0x00000001;
    public const uint DISPLAYCONFIG_MODE_INFO_IDX_INVALID = 0xFFFFFFFF;
    public const uint SDC_USE_SUPPLIED_DISPLAY_CONFIG = 0x00000020;
    public const uint SDC_APPLY = 0x00000080;
    public const uint SDC_SAVE_TO_DATABASE = 0x00000200;
    public const uint SDC_ALLOW_CHANGES = 0x00000400;

    public const int ENUM_CURRENT_SETTINGS = -1;
    public const int CDS_UPDATEREGISTRY = 0x00000001;
    public const int DM_PELSWIDTH = 0x00080000;
    public const int DM_PELSHEIGHT = 0x00100000;
    public const int DM_DISPLAYFREQUENCY = 0x00400000;

    [StructLayout(LayoutKind.Sequential)]
    public struct LUID {
        public uint LowPart;
        public int HighPart;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct DISPLAYCONFIG_RATIONAL {
        public uint Numerator;
        public uint Denominator;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct DISPLAYCONFIG_PATH_SOURCE_INFO {
        public LUID adapterId;
        public uint id;
        public uint modeInfoIdx;
        public uint statusFlags;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct DISPLAYCONFIG_PATH_TARGET_INFO {
        public LUID adapterId;
        public uint id;
        public uint modeInfoIdx;
        public uint outputTechnology;
        public uint rotation;
        public uint scaling;
        public DISPLAYCONFIG_RATIONAL refreshRate;
        public uint scanLineOrdering;
        [MarshalAs(UnmanagedType.Bool)]
        public bool targetAvailable;
        public uint statusFlags;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct DISPLAYCONFIG_PATH_INFO {
        public DISPLAYCONFIG_PATH_SOURCE_INFO sourceInfo;
        public DISPLAYCONFIG_PATH_TARGET_INFO targetInfo;
        public uint flags;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct DISPLAYCONFIG_MODE_INFO {
        public uint infoType;
        public uint id;
        public LUID adapterId;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst = 48)]
        public byte[] data;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct DISPLAYCONFIG_DEVICE_INFO_HEADER {
        public uint type;
        public uint size;
        public LUID adapterId;
        public uint id;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct DISPLAYCONFIG_SOURCE_DEVICE_NAME {
        public DISPLAYCONFIG_DEVICE_INFO_HEADER header;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)]
        public string viewGdiDeviceName;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct DISPLAYCONFIG_TARGET_DEVICE_NAME {
        public DISPLAYCONFIG_DEVICE_INFO_HEADER header;
        public uint flags;
        public uint outputTechnology;
        public ushort edidManufactureId;
        public ushort edidProductCodeId;
        public uint connectorInstance;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 64)]
        public string monitorFriendlyDeviceName;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)]
        public string monitorDevicePath;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct DISPLAYCONFIG_ADAPTER_NAME {
        public DISPLAYCONFIG_DEVICE_INFO_HEADER header;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)]
        public string adapterDevicePath;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct DEVMODEW {
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)]
        public string dmDeviceName;
        public ushort dmSpecVersion;
        public ushort dmDriverVersion;
        public ushort dmSize;
        public ushort dmDriverExtra;
        public uint dmFields;
        public int dmPositionX;
        public int dmPositionY;
        public uint dmDisplayOrientation;
        public uint dmDisplayFixedOutput;
        public short dmColor;
        public short dmDuplex;
        public short dmYResolution;
        public short dmTTOption;
        public short dmCollate;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)]
        public string dmFormName;
        public ushort dmLogPixels;
        public uint dmBitsPerPel;
        public uint dmPelsWidth;
        public uint dmPelsHeight;
        public uint dmDisplayFlags;
        public uint dmDisplayFrequency;
        public uint dmICMMethod;
        public uint dmICMIntent;
        public uint dmMediaType;
        public uint dmDitherType;
        public uint dmReserved1;
        public uint dmReserved2;
        public uint dmPanningWidth;
        public uint dmPanningHeight;
    }

    public sealed class PathEntry {
        public DISPLAYCONFIG_PATH_INFO Path;
        public bool Active;
        public bool IsVirtualDisplay;
        public string FriendlyName;
        public string MonitorDevicePath;
        public string AdapterDevicePath;
        public string GdiDeviceName;
    }

    [DllImport("user32.dll")]
    public static extern int GetDisplayConfigBufferSizes(uint flags, out uint numPathArrayElements, out uint numModeInfoArrayElements);

    [DllImport("user32.dll")]
    public static extern int QueryDisplayConfig(uint flags, ref uint numPathArrayElements, [Out] DISPLAYCONFIG_PATH_INFO[] pathArray,
        ref uint numModeInfoArrayElements, [Out] DISPLAYCONFIG_MODE_INFO[] modeInfoArray, IntPtr currentTopologyId);

    [DllImport("user32.dll")]
    public static extern int SetDisplayConfig(uint numPathArrayElements, [In] DISPLAYCONFIG_PATH_INFO[] pathArray,
        uint numModeInfoArrayElements, IntPtr modeInfoArray, uint flags);

    [DllImport("user32.dll")]
    public static extern int DisplayConfigGetDeviceInfo(ref DISPLAYCONFIG_SOURCE_DEVICE_NAME requestPacket);

    [DllImport("user32.dll")]
    public static extern int DisplayConfigGetDeviceInfo(ref DISPLAYCONFIG_TARGET_DEVICE_NAME requestPacket);

    [DllImport("user32.dll")]
    public static extern int DisplayConfigGetDeviceInfo(ref DISPLAYCONFIG_ADAPTER_NAME requestPacket);

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    public static extern bool EnumDisplaySettingsW(string lpszDeviceName, int iModeNum, ref DEVMODEW lpDevMode);

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    public static extern int ChangeDisplaySettingsExW(string lpszDeviceName, ref DEVMODEW lpDevMode, IntPtr hwnd, uint dwflags, IntPtr lParam);

    public static List<PathEntry> QueryAvailablePaths() {
        var result = new List<PathEntry>();
        uint pc = 0, mc = 0;
        if (GetDisplayConfigBufferSizes(QDC_ALL_PATHS, out pc, out mc) != 0 || pc == 0) {
            return result;
        }
        var paths = new DISPLAYCONFIG_PATH_INFO[pc];
        var modes = new DISPLAYCONFIG_MODE_INFO[mc];
        if (QueryDisplayConfig(QDC_ALL_PATHS, ref pc, paths, ref mc, modes, IntPtr.Zero) != 0) {
            return result;
        }
        for (int i = 0; i < pc; i++) {
            var p = paths[i];
            if (!p.targetInfo.targetAvailable) {
                continue;
            }
            var tn = new DISPLAYCONFIG_TARGET_DEVICE_NAME();
            tn.header.type = 2; // DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME
            tn.header.size = (uint)Marshal.SizeOf(typeof(DISPLAYCONFIG_TARGET_DEVICE_NAME));
            tn.header.adapterId = p.targetInfo.adapterId;
            tn.header.id = p.targetInfo.id;
            DisplayConfigGetDeviceInfo(ref tn);

            var an = new DISPLAYCONFIG_ADAPTER_NAME();
            an.header.type = 4; // DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME
            an.header.size = (uint)Marshal.SizeOf(typeof(DISPLAYCONFIG_ADAPTER_NAME));
            an.header.adapterId = p.targetInfo.adapterId;
            DisplayConfigGetDeviceInfo(ref an);

            string gdi = "";
            bool active = (p.flags & DISPLAYCONFIG_PATH_ACTIVE) != 0;
            if (active) {
                var sn = new DISPLAYCONFIG_SOURCE_DEVICE_NAME();
                sn.header.type = 1; // DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME
                sn.header.size = (uint)Marshal.SizeOf(typeof(DISPLAYCONFIG_SOURCE_DEVICE_NAME));
                sn.header.adapterId = p.sourceInfo.adapterId;
                sn.header.id = p.sourceInfo.id;
                if (DisplayConfigGetDeviceInfo(ref sn) == 0 && sn.viewGdiDeviceName != null) {
                    gdi = sn.viewGdiDeviceName;
                }
            }

            string monPath = tn.monitorDevicePath ?? "";
            string adpPath = an.adapterDevicePath ?? "";
            bool isVda = monPath.IndexOf("SMKD1CE", StringComparison.OrdinalIgnoreCase) >= 0 ||
                         adpPath.IndexOf("SUDOVDA", StringComparison.OrdinalIgnoreCase) >= 0;

            var entry = new PathEntry();
            entry.Path = p;
            entry.Active = active;
            entry.IsVirtualDisplay = isVda;
            entry.FriendlyName = tn.monitorFriendlyDeviceName ?? "";
            entry.MonitorDevicePath = monPath;
            entry.AdapterDevicePath = adpPath;
            entry.GdiDeviceName = gdi;
            result.Add(entry);
        }
        return result;
    }

    public static int ActivateOnlyPath(DISPLAYCONFIG_PATH_INFO targetPath, bool saveToDatabase) {
        var single = new DISPLAYCONFIG_PATH_INFO[1];
        single[0] = targetPath;
        single[0].flags = DISPLAYCONFIG_PATH_ACTIVE;
        single[0].sourceInfo.modeInfoIdx = DISPLAYCONFIG_MODE_INFO_IDX_INVALID;
        single[0].targetInfo.modeInfoIdx = DISPLAYCONFIG_MODE_INFO_IDX_INVALID;
        single[0].targetInfo.refreshRate.Numerator = 0;
        single[0].targetInfo.refreshRate.Denominator = 0;

        uint flags = SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES;
        if (saveToDatabase) {
            flags |= SDC_SAVE_TO_DATABASE;
        }
        return SetDisplayConfig(1, single, 0, IntPtr.Zero, flags);
    }

    public static int EnsureDisplayMode(string gdiDeviceName, int width, int height, int fps) {
        if (string.IsNullOrEmpty(gdiDeviceName) || width <= 0 || height <= 0 || fps <= 0) {
            return -1;
        }
        var dm = new DEVMODEW();
        dm.dmSize = (ushort)Marshal.SizeOf(typeof(DEVMODEW));
        if (!EnumDisplaySettingsW(gdiDeviceName, ENUM_CURRENT_SETTINGS, ref dm)) {
            return -2;
        }
        if ((int)dm.dmPelsWidth == width && (int)dm.dmPelsHeight == height && (int)dm.dmDisplayFrequency == fps) {
            return 0;
        }
        dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
        dm.dmPelsWidth = (uint)width;
        dm.dmPelsHeight = (uint)height;
        dm.dmDisplayFrequency = (uint)fps;
        return ChangeDisplaySettingsExW(gdiDeviceName, ref dm, IntPtr.Zero, CDS_UPDATEREGISTRY, IntPtr.Zero);
    }
}
"@

function Find-VirtualDisplayCandidate {
    param([System.Collections.Generic.List[EmuDenCcdHelper+PathEntry]]$Paths)
    $activeVda = $Paths | Where-Object { $_.IsVirtualDisplay -and $_.Active } | Select-Object -First 1
    if ($null -ne $activeVda) {
        return $activeVda
    }
    return ($Paths | Where-Object { $_.IsVirtualDisplay } | Select-Object -First 1)
}

$deadline = [DateTime]::UtcNow.AddMilliseconds([Math]::Max(200, $TimeoutMs))
$paths = [EmuDenCcdHelper]::QueryAvailablePaths()
$vda = Find-VirtualDisplayCandidate $paths

while ($null -eq $vda -and -not $DryRun -and [DateTime]::UtcNow -lt $deadline) {
    Start-Sleep -Milliseconds 200
    $paths = [EmuDenCcdHelper]::QueryAvailablePaths()
    $vda = Find-VirtualDisplayCandidate $paths
}

if ($DryRun) {
    Write-Output ("Available display paths ({0}):" -f $paths.Count)
    foreach ($p in $paths) {
        Write-Output ("  active={0} vda={1} gdi='{2}' name='{3}' mon='{4}' adapter='{5}'" -f `
            $p.Active, $p.IsVirtualDisplay, $p.GdiDeviceName, $p.FriendlyName, $p.MonitorDevicePath, $p.AdapterDevicePath)
    }
}

if ($null -eq $vda) {
    Write-Output "No SudoVDA virtual display target attached; leaving current display layout untouched."
    exit 0
}

$activePaths = @($paths | Where-Object { $_.Active })
$alreadySoleActive = ($activePaths.Count -eq 1 -and $vda.Active)

if ($DryRun) {
    Write-Output ("DryRun: candidate SudoVDA='{0}' active={1} soleActive={2}" -f $vda.FriendlyName, $vda.Active, $alreadySoleActive)
    exit 0
}

if (-not $alreadySoleActive) {
    $rc = [EmuDenCcdHelper]::ActivateOnlyPath($vda.Path, $true)
    if ($rc -ne 0) {
        Write-Output "SetDisplayConfig with SDC_SAVE_TO_DATABASE returned $rc; retrying without database save..."
        $rc = [EmuDenCcdHelper]::ActivateOnlyPath($vda.Path, $false)
    }
    if ($rc -ne 0) {
        Write-Warning "SetDisplayConfig failed to isolate SudoVDA virtual display (rc=$rc)."
        exit 0
    }
    Write-Output ("Isolated virtual display '{0}' as sole active monitor." -f $vda.FriendlyName)
    Start-Sleep -Milliseconds 250
    $paths = [EmuDenCcdHelper]::QueryAvailablePaths()
    $vda = Find-VirtualDisplayCandidate $paths
}

$reqW = 0
$reqH = 0
$reqFps = 0
[void][int]::TryParse($env:SUNSHINE_CLIENT_WIDTH, [ref]$reqW)
[void][int]::TryParse($env:SUNSHINE_CLIENT_HEIGHT, [ref]$reqH)
[void][int]::TryParse($env:SUNSHINE_CLIENT_FPS, [ref]$reqFps)

if ($null -ne $vda -and -not [string]::IsNullOrEmpty($vda.GdiDeviceName) -and $reqW -gt 0 -and $reqH -gt 0 -and $reqFps -gt 0) {
    $modeRc = [EmuDenCcdHelper]::EnsureDisplayMode($vda.GdiDeviceName, $reqW, $reqH, $reqFps)
    Write-Output ("Virtual display '{0}' mode check ({1}x{2}@{3}): rc={4}" -f $vda.GdiDeviceName, $reqW, $reqH, $reqFps, $modeRc)
}
exit 0
