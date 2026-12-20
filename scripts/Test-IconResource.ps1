# Checks that a binary contains the icon group IDI_MAXIMUS_AUDIO and that it loads at the notification
# area sizes (16 to 32 px depending on DPI scaling).
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Path,
    [int]$ResourceId = 101
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'UiLanguage.ps1')

# -IgnoreWarnings: under MSBuild, LIB can contain a missing path (CS1668), which would otherwise make Add-Type fail.
Add-Type -IgnoreWarnings -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

public static class MaximusIconResourceCheck {
    const uint LOAD_LIBRARY_AS_DATAFILE = 0x00000002;
    const uint LOAD_LIBRARY_AS_IMAGE_RESOURCE = 0x00000020;
    static readonly IntPtr RT_ICON = (IntPtr)3;
    static readonly IntPtr RT_GROUP_ICON = (IntPtr)14;

    [DllImport("kernel32", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern IntPtr LoadLibraryExW(string path, IntPtr file, uint flags);
    [DllImport("kernel32")] static extern bool FreeLibrary(IntPtr module);
    [DllImport("kernel32", SetLastError = true)] static extern IntPtr FindResourceW(IntPtr module, IntPtr name, IntPtr type);
    [DllImport("kernel32")] static extern IntPtr LoadResource(IntPtr module, IntPtr resource);
    [DllImport("kernel32")] static extern IntPtr LockResource(IntPtr data);
    [DllImport("user32", SetLastError = true)]
    static extern IntPtr LoadImageW(IntPtr module, IntPtr name, uint type, int cx, int cy, uint flags);
    [DllImport("user32")] static extern bool DestroyIcon(IntPtr icon);

    public static List<string> Check(string path, int resourceId, System.Collections.IDictionary messages, out bool ok) {
        var lines = new List<string>();
        ok = false;
        IntPtr module = LoadLibraryExW(path, IntPtr.Zero, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
        if (module == IntPtr.Zero) {
            lines.Add(string.Format((string)messages["Open"], Marshal.GetLastWin32Error()));
            return lines;
        }
        try {
            IntPtr group = FindResourceW(module, (IntPtr)resourceId, RT_GROUP_ICON);
            if (group == IntPtr.Zero) {
                lines.Add(string.Format((string)messages["MissingGroup"], resourceId));
                return lines;
            }
            IntPtr data = LockResource(LoadResource(module, group));
            int count = Marshal.ReadInt16(data, 4);
            var frames = new List<string>();
            bool has16 = false, has32 = false;
            for (int i = 0; i < count; i++) {
                int offset = 6 + i * 14;
                int width = Marshal.ReadByte(data, offset);
                if (width == 0) width = 256;
                int bpp = Marshal.ReadInt16(data, offset + 6);
                int iconId = Marshal.ReadInt16(data, offset + 12);
                IntPtr frame = FindResourceW(module, (IntPtr)iconId, RT_ICON);
                if (frame == IntPtr.Zero) {
                    lines.Add(string.Format((string)messages["MissingFrame"], iconId, width));
                    return lines;
                }
                IntPtr bytes = LockResource(LoadResource(module, frame));
                bool png = Marshal.ReadByte(bytes, 0) == 0x89 && Marshal.ReadByte(bytes, 1) == 0x50;
                frames.Add(width + " px " + bpp + " bits " + (png ? "PNG" : "BMP"));
                has16 |= width == 16;
                has32 |= width == 32;
            }
            lines.Add(string.Format((string)messages["Group"], resourceId, string.Join(", ", frames.ToArray())));
            if (!has16 || !has32) {
                lines.Add((string)messages["Sizes"]);
                return lines;
            }
            foreach (int size in new[] { 16, 20, 24, 32 }) {
                IntPtr icon = LoadImageW(module, (IntPtr)resourceId, 1, size, size, 0);
                if (icon == IntPtr.Zero) {
                    lines.Add(string.Format((string)messages["Load"], size, Marshal.GetLastWin32Error()));
                    return lines;
                }
                DestroyIcon(icon);
            }
            lines.Add((string)messages["Loaded"]);
            ok = true;
        }
        finally {
            FreeLibrary(module);
        }
        return lines;
    }
}
'@

$fullPath = [System.IO.Path]::GetFullPath($Path)
if (-not (Test-Path -LiteralPath $fullPath -PathType Leaf)) {
    Write-Host ((Get-Text '[ERROR] Icon: file not found: {0}') -f $fullPath)
    exit 1
}

$ok = $false
$messages = @{
    Open = Get-Text 'Cannot open the file (Win32 {0}).'
    MissingGroup = Get-Text 'Icon group #{0} not found.'
    MissingFrame = Get-Text 'RT_ICON image #{0} ({1} px) not found.'
    Group = Get-Text 'Group #{0}: {1}'
    Sizes = Get-Text 'The 16 px and 32 px images are required.'
    Load = Get-Text 'LoadImage {0} px failed (Win32 {1}).'
    Loaded = Get-Text 'LoadImage 16, 20, 24 and 32 px: OK'
}
$lines = [MaximusIconResourceCheck]::Check($fullPath, $ResourceId, $messages, [ref]$ok)
$name = Split-Path -Leaf $fullPath
$format = if ($ok) { Get-Text 'Icon {0}: {1}' } else { Get-Text '[ERROR] Icon {0}: {1}' }
foreach ($line in $lines) { Write-Host ($format -f $name, $line) }
if (-not $ok) { exit 1 }
exit 0
