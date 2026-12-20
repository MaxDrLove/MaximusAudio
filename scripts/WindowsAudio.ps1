# Private backend of the manager, inlined into the shipped script (Windows PowerShell 5.1).
$script:Clsid = '{7D4A3F21-9B8E-4E2A-B41C-6E9F01A2C301}'
$script:FxClass = '{d04e05a6-594b-4fb6-a80d-01af5eed7d1d},'
$script:FxModes = '{d3993a3f-99c2-4402-b5ec-a92a0367664b},'
$script:FxId = $script:Clsid.ToLowerInvariant() + ',1'
$script:FxCapture = $script:Clsid.ToLowerInvariant() + ',2'
$script:Devices = 'SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\Audio'
$script:Settings = 'SOFTWARE\MaximusAudio'
$script:RunKey = 'SOFTWARE\Microsoft\Windows\CurrentVersion\Run'
$script:UninstallKeys = 'SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall'
$script:AppKey = "$script:UninstallKeys\MaximusAudio"
$script:ComKey = "SOFTWARE\Classes\CLSID\$script:Clsid"
$script:ApoKey = "SOFTWARE\Classes\AudioEngine\AudioProcessingObjects\$script:Clsid"
$script:EffectExtensionId = '{266D7395-3CDD-49AC-8791-B4A7749735A5}'
$script:EffectPackIds = '{9cb53ac3-bb2c-483c-bbb0-d06263e743bb}', '{182d1f8c-1ebb-44e8-a46c-eba1ba834fce}'
$script:EffectPackRegistry = 'SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\EffectsPacks'
$script:RebootRequired = $false

function Get-WindowsBuild { [Environment]::OSVersion.Version.Build }
function Get-PackSpec {
    # Modeled on the Microsoft packs: the extension INF of the Computer node (COMPUTER\Generic) creates the SWC
    # software component, bound to the APO INF; the component is published before the extension that creates it.
    # An INF holds one class only: two INFs come from driver\MaximusAudioEffects.inx, with one signed catalog and one
    # journal entry. Uninstall follows the journal's oem*.inf names: packs published under older names are removed the same way.
    @{ Key='EffectPack'; Label='Maximus Audio Effects'; Folder='EffectPack'; Infs=@('MaximusAudioEffects','MaximusAudioEffectsExtension')
        Catalog='MaximusAudioEffects.cat'
        Binary='MaximusAPO.dll'; Hardware='SWC\VEN_MAXIMUS&AUDIO_EFFECTPACK'
        Instance="SWD\DRIVERENUM\$script:EffectExtensionId#MAXIMUSAUDIOEFFECTS&"; Class='AudioProcessingObject' }
}
function Get-PackNode($Spec = (Get-PackSpec)) {
    $nodes = @(Get-CimInstance Win32_PnPEntity -Filter "DeviceID LIKE '$($Spec.Instance.Replace('\','\\'))%'" -ErrorAction Stop)
    if (!$nodes.Count) { return }
    if ($nodes.Count -ne 1 -or $nodes[0].HardwareID -notcontains $Spec.Hardware) {
        throw ((Get-Text 'PnP instance used by another component: {0}.') -f $Spec.Instance)
    }
    $nodes[0]
}
# Pack folder: -PackDirectory, else the package folder (BuildEffectPack copies the pack files there, next to the studio
# DLL they were signed for), dist\EffectPack of the sources, EffectPack next to the manager and, for a shipped package
# (Installation folder), the neighbouring EffectPack. No other neighbour is explored.
function Find-PackDirectory($Spec) {
    $candidates = @(if ($PackDirectory) { $PackDirectory } else {
        Get-PayloadDirectory
        Join-Path $script:Project "dist\$($Spec.Folder)"
        Join-Path $script:Project $Spec.Folder
        if ((Split-Path -Leaf $script:Project) -ieq 'Installation') { Join-Path (Split-Path -Parent $script:Project) $Spec.Folder }
    })
    $required = @(foreach ($name in $Spec.Infs) { "$name.inf" }) + $Spec.Catalog + $Spec.Binary
    $searched = @(foreach ($dir in $candidates) {
        $exists = Test-Path -LiteralPath $dir -PathType Container
        $missing = @(if ($exists) { $required | Where-Object { !(Test-Path -LiteralPath (Join-Path $dir $_) -PathType Leaf) } })
        # A folder without any INF or catalog (such as a package folder that has no pack) is not an incomplete pack.
        $holdsPack = @($required | Where-Object { $_ -ne $Spec.Binary -and $missing -notcontains $_ }).Count -gt 0
        [pscustomobject]@{ Path = $dir; Exists = $exists; Missing = $missing
            Partial = $exists -and $missing.Count -gt 0 -and ($holdsPack -or [bool]$PackDirectory) }
    })
    $found = $searched | Where-Object { $_.Exists -and !$_.Missing.Count } | Select-Object -First 1
    $path = if ($found) { (Resolve-Path -LiteralPath $found.Path).ProviderPath }
    [pscustomobject]@{ Path = $path; Searched = $searched }
}
function Get-PackDirectory($Spec) {
    $result = Find-PackDirectory $Spec
    if ($result.Path) {
        Write-Host ((Get-Text 'Effect pack folder: {0}') -f $result.Path)
        return $result.Path
    }
    $partial = $result.Searched | Where-Object Partial | Select-Object -First 1
    if ($partial) {
        throw ((Get-Text 'Incomplete effect pack in {0}: missing {1}. Run BuildEffectPack from the sources.') -f $partial.Path, ($partial.Missing -join ', '))
    }
    throw ((Get-Text 'Effect pack not found (searched: {0}). Run BuildEffectPack from the sources or specify -PackDirectory.') -f ($result.Searched.Path -join '; '))
}
function Get-PackPublishedInf($Entry) {
    if ($Entry.Published -notmatch '^oem\d+\.inf$' -or $Entry.Hash -notmatch '^[a-f0-9]{64}$') {
        throw (Get-Text 'Unrecognized PnP package identity in the journal.')
    }
    $inf = Join-Path (Join-Path $env:SystemRoot 'INF') $Entry.Published
    if ([IO.File]::Exists($inf)) {
        if ((Get-FileHash -LiteralPath $inf).Hash -ine $Entry.Hash) {
            throw ((Get-Text 'The content of {0} changed: removal refused.') -f $inf)
        }
        $inf
    }
}
function Publish-DriverInf([string]$Inf) {
    if (!('MaximusAudio.DriverStore' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
namespace MaximusAudio {
    public static class DriverStore {
        [DllImport("setupapi.dll", CharSet=CharSet.Unicode, SetLastError=true)]
        private static extern bool SetupCopyOEMInf(string inf, string media, uint mediaType, uint flags,
            StringBuilder destination, uint capacity, out uint required, IntPtr component);
        public static string Publish(string inf) {
            var destination = new StringBuilder(32768);
            uint required;
            // SP_COPY_NOOVERWRITE: never take ownership of an already staged package.
            if (!SetupCopyOEMInf(inf, null, 1, 8, destination, (uint)destination.Capacity,
                                 out required, IntPtr.Zero))
                throw new Win32Exception(Marshal.GetLastWin32Error());
            return Path.GetFileName(destination.ToString());
        }
    }
}
'@
    }
    [MaximusAudio.DriverStore]::Publish($Inf)
}
function Invoke-Pnp([string[]]$Arguments) {
    & (Join-Path ([Environment]::SystemDirectory) 'pnputil.exe') @Arguments | Out-Host
    # ERROR_SUCCESS_REBOOT_REQUIRED: the operation succeeded, Windows requests a restart.
    if ($LASTEXITCODE -eq 3010) { $script:RebootRequired = $true; return }
    if ($LASTEXITCODE -ne 0) { throw ((Get-Text 'pnputil {0}: exit code {1}.') -f ($Arguments -join ' '), $LASTEXITCODE) }
}
function Get-RegisteredEffectPacks {
    $root = [Microsoft.Win32.RegistryKey]::OpenBaseKey('LocalMachine','Registry64')
    try {
        foreach ($id in $script:EffectPackIds) {
            $key = $root.OpenSubKey("$script:EffectPackRegistry\$id")
            if (!$key) { continue }
            try {
                [pscustomobject]@{ Id = $id; Device = $key.GetValue("$($script:FxClass)27"); State = $key.GetValue("$($script:FxClass)28") }
            } finally { $key.Dispose() }
        }
    } finally { $root.Dispose() }
}
function Remove-PnpPack($State) {
    $spec = Get-PackSpec
    $key = $spec.Key
    if (!$State.PSObject.Properties[$key] -or !$State.$key) { return }
    $packages = @($State.$key.Packages)
    $staged = @(foreach ($p in $packages) { if (Get-PackPublishedInf $p) { $p.Published } })
    $node = Get-PackNode $spec
    if ($node) {
        if (!$packages.Count -or $staged -notcontains $packages[0].Published) {
            throw (Get-Text 'PnP instance without the expected package. Automatic removal refused.')
        }
        $bound = @(Get-CimInstance Win32_PnPSignedDriver -Filter ("DeviceID='{0}'" -f $node.DeviceID.Replace('\','\\')) -ErrorAction Stop)
        if ($bound | Where-Object { $_.InfName -and $_.InfName -ine $packages[0].Published }) {
            throw (Get-Text 'Another driver now uses this instance: removal refused.')
        }
    }
    # Extensions first, so Windows no longer recreates the component; then the instance and the main package.
    for ($i = $packages.Count - 1; $i -ge 1; $i--) {
        if ($staged -contains $packages[$i].Published) { Invoke-Pnp @('/delete-driver',$packages[$i].Published,'/uninstall') }
    }
    $node = Get-PackNode $spec
    if ($node) { Invoke-Pnp @('/remove-device',$node.DeviceID) }
    if ($packages.Count -and $staged -contains $packages[0].Published) {
        Invoke-Pnp @('/delete-driver',$packages[0].Published,'/uninstall')
    }
    $State.$key = $null
    Save-State $State
}
function Wait-PackBinding($Spec, [string]$Published) {
    for ($i = 0; $i -lt 60; $i++) {
        $node = Get-PackNode $Spec
        if ($node -and $node.ConfigManagerErrorCode -eq 0 -and $node.PNPClass -ieq $Spec.Class) {
            $driver = Get-CimInstance Win32_PnPSignedDriver -Filter ("DeviceID='{0}'" -f $node.DeviceID.Replace('\','\\')) -ErrorAction Stop
            if ($driver -and $driver.InfName -ieq $Published) { return $true }
        }
        Start-Sleep -Milliseconds 500
    }
    $false
}
function Install-PnpPack($State, $Caller) {
    $spec = Get-PackSpec
    $key = $spec.Key
    if (!$State -or $State.Phase -ne 'Ready' -or @($State.Pending).Count) {
        throw (Get-Text 'Install the studio (Install -StudioOnly) before the PnP component.')
    }
    if (@($State.Records).Count) {
        throw (Get-Text 'A studio-only installation is required: Install -StudioOnly, with no APO attached to endpoints.')
    }
    if (($State.PSObject.Properties[$key] -and $State.$key) -or (Get-PackNode $spec)) {
        throw ((Get-Text '{0} already present. Nothing was changed.') -f $spec.Label)
    }
    if ((Get-WindowsBuild) -lt 26100) { throw (Get-Text 'Windows 11 24H2 (26100) x64 or later is required.') }
    $dir = Get-PackDirectory $spec
    $infs = @(foreach ($b in $spec.Infs) { (Get-Item -LiteralPath (Join-Path $dir "$b.inf")).FullName })
    $catalog = (Get-Item -LiteralPath (Join-Path $dir $spec.Catalog)).FullName
    $binary = (Get-Item -LiteralPath (Join-Path $dir $spec.Binary)).FullName
    Assert-InstalledFile ($State.Files | Where-Object File -eq 'MaximusAPO.dll')
    if ((Get-PayloadHash $binary) -ne (Get-PayloadHash $script:Dll)) {
        throw (Get-Text 'The pack DLL differs from the installed studio DLL: uninstall, then reinstall the studio from the same build.')
    }
    # Trust the local certificate only if it is exactly the signer of the installed studio.
    $trust = if ($State.Trust) { $null } else { Get-LocalTrustPlan $script:HomeDir }
    if (!$Caller.ShouldProcess($spec.Label, (Get-Text 'Install the PnP component'))) { return }
    $State | Add-Member NoteProperty $key ([pscustomobject]@{ Packages = @() }) -Force
    if ($trust) { $State.Trust = $trust }
    Save-State $State
    try {
        Approve-ApoSigner $trust
        $signer = (Get-AuthenticodeSignature -LiteralPath $script:Dll).SignerCertificate
        $sig = Get-AuthenticodeSignature -LiteralPath $catalog
        if ($sig.Status -ne 'Valid' -or !$signer -or $sig.SignerCertificate.Thumbprint -ne $signer.Thumbprint) {
            throw ((Get-Text 'Catalog not trusted or signed by a different signer than the studio: {0}.') -f $catalog)
        }
        foreach ($inf in $infs) {
            $hash = Get-PayloadHash $inf
            $entry = [pscustomobject]@{ Published = (Publish-DriverInf $inf); Hash = $hash }
            $State.$key.Packages = @($State.$key.Packages) + $entry
            Save-State $State
            if (!(Get-PackPublishedInf $entry)) { throw (Get-Text 'Published package not found.') }
        }
        $main = $State.$key.Packages[0].Published
        Invoke-Pnp @('/add-driver',$infs[-1],'/install')
        $bound = Wait-PackBinding $spec $main
        if (!$bound -and (Get-PackNode $spec)) {
            # Component created before its INF was indexed: bind explicitly.
            Invoke-Pnp @('/add-driver',$infs[0],'/install')
            $bound = Wait-PackBinding $spec $main
        }
        if (!$bound) { throw ((Get-Text 'Windows did not bind {0} to the Maximus component.') -f $main) }
    } catch {
        $failure = $_
        try {
            Remove-PnpPack $State
            if ($trust) { Set-LocalTrust $trust -Remove; $State.Trust = $null; Save-State $State }
        } catch {
            throw ((Get-Text '{0} Incomplete removal: {1} Keep the journal.') -f $failure.Exception.Message, $_.Exception.Message)
        }
        throw $failure
    }
    $registered = @()
    for ($i = 0; $i -lt 20 -and $registered.Count -lt $script:EffectPackIds.Count; $i++) {
        $registered = @(Get-RegisteredEffectPacks)
        if ($registered.Count -lt $script:EffectPackIds.Count) { Start-Sleep -Milliseconds 500 }
    }
    if ($registered.Count -lt $script:EffectPackIds.Count) {
        Write-Warning (Get-Text 'Component bound, but the audio service does not list both packs yet (playback and microphone).')
    }
    if ($script:RebootRequired) { Write-Warning (Get-Text 'Windows requires a restart to finish.') }
    Write-Host ((Get-Text '{0} installed: {1}.') -f $spec.Label, (($State.$key.Packages | ForEach-Object Published) -join ', '))
}

function New-Snapshot($Kind, $Value) { [pscustomobject]@{ Kind = $Kind; Value = $Value } }
function Read-Value($Key, $Name) {
    if ($null -eq $Key -or $Key.GetValueNames() -notcontains $Name) { return New-Snapshot 'Absent' $null }
    New-Snapshot ([string]$Key.GetValueKind($Name)) ($Key.GetValue(
        $Name, $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames))
}
function Read-PathValue($Root, $Path, $Name) {
    $key = $Root.OpenSubKey($Path)
    try { Read-Value $key $Name } finally { if ($key) { $key.Dispose() } }
}
function Test-Key($Root, $Path) {
    $key = $Root.OpenSubKey($Path)
    if (!$key) { return $false }
    $key.Dispose()
    return $true
}
function Test-Snapshot($Left, $Right) {
    if ($Left.Kind -ne $Right.Kind) { return $false }
    if ($Left.Kind -eq 'Absent') { return $true }
    $a = @($Left.Value); $b = @($Right.Value)
    if ($a.Count -ne $b.Count) { return $false }
    for ($i = 0; $i -lt $a.Count; $i++) { if ($a[$i] -cne $b[$i]) { return $false } }
    return $true
}
function Write-Value($Key, $Name, $Snapshot) {
    if ($Snapshot.Kind -eq 'Absent') { $Key.DeleteValue($Name, $false); return }
    $value = switch ($Snapshot.Kind) {
        MultiString { ,([string[]]$Snapshot.Value) }
        DWord { [int]$Snapshot.Value }
        String { [string]$Snapshot.Value }
        default { throw ((Get-Text 'Unexpected registry type: {0}.') -f $Snapshot.Kind) }
    }
    $Key.SetValue($Name, $value, [Microsoft.Win32.RegistryValueKind]$Snapshot.Kind)
}
function New-AppEntry([string]$Version) {
    if ($Version -notmatch '^\d+(?:\.\d+){1,3}$') { throw ((Get-Text "Missing or invalid product version: '{0}'.") -f $Version) }
    $tool = Join-Path $script:HomeDir 'MaximusAudio.ps1'
    $items = [ordered]@{
        InstallLocation = $script:HomeDir
        UninstallString = ('"{0}" -NoProfile -ExecutionPolicy RemoteSigned -File "{1}" -Action Uninstall -Pause' -f $script:PowerShell,$tool)
        DisplayName = 'Maximus Audio'
        DisplayVersion = $Version
        Publisher = 'Maximus Audio'
        DisplayIcon = ('"{0}",0' -f $script:Tray)
        NoModify = 1
        NoRepair = 1
    }
    foreach ($n in $items.Keys) {
        $kind = if ($items[$n] -is [int]) { 'DWord' } else { 'String' }
        New-Edit $n (New-Snapshot 'Absent' $null) (New-Snapshot $kind $items[$n])
    }
}
function Register-AppEntry($Root, $App) {
    if (Test-Key $Root $script:AppKey) { throw ((Get-Text 'Installed apps entry already present: HKLM\{0}.') -f $script:AppKey) }
    $key = $Root.CreateSubKey($script:AppKey)
    try { foreach ($e in $App) { Write-Value $key $e.Name $e.After } }
    finally { $key.Dispose() }
}
function Remove-AppEntry($Root, $App) {
    if (!$App) { return }
    $key = $Root.OpenSubKey($script:AppKey, $true)
    if (!$key) { return }
    try {
        foreach ($e in $App) {
            if (Test-Snapshot (Read-Value $key $e.Name) $e.After) { $key.DeleteValue($e.Name, $false) }
        }
        $empty = $key.ValueCount -eq 0 -and $key.SubKeyCount -eq 0
    } finally { $key.Dispose() }
    if ($empty) { $Root.DeleteSubKey($script:AppKey, $false) }
    else { Write-Warning ((Get-Text 'External values kept under HKLM\{0}.') -f $script:AppKey) }
}
function Get-AudioEndpoints($Root, [switch]$WithPnp) {
    $present = @{}
    if ($WithPnp) {
        foreach ($node in (Get-CimInstance -ClassName Win32_PnPEntity -Filter "PNPClass='AudioEndpoint' AND Present=TRUE" -Property PNPDeviceID,Name -ErrorAction Stop)) {
            $present[$node.PNPDeviceID] = $node
        }
    }
    foreach ($flow in 'Render', 'Capture') {
        $devicesKey = $Root.OpenSubKey("$script:Devices\$flow")
        if (!$devicesKey) { continue }
        try {
            foreach ($id in $devicesKey.GetSubKeyNames()) {
                if ($id -notmatch '^\{[a-fA-F0-9]{8}(?:-[a-fA-F0-9]{4}){3}-[a-fA-F0-9]{12}\}$') { continue }
                $path = "$script:Devices\$flow\$id"
                $state = (Read-PathValue $Root $path 'DeviceState').Value
                $name = (Read-PathValue $Root "$path\Properties" '{a45c254e-df1c-4efd-8020-67d146a850e0},2').Value
                if (!$name) { $name = (Read-PathValue $Root "$path\Properties" '{b3f8fa53-0004-438e-9003-51a46e139bfc},6').Value }
                $disabled = (Read-PathValue $Root "$path\Properties" '{1da5d803-d492-4edd-8c23-e0c0ffee7f0e},5').Value
                if ($null -eq $disabled) {
                    $disabled = (Read-PathValue $Root "$path\FxProperties" '{1da5d803-d492-4edd-8c23-e0c0ffee7f0e},5').Value
                }
                $fx = $Root.OpenSubKey("$path\FxProperties")
                $values = @{}
                try {
                    if ($fx) {
                        foreach ($n in $fx.GetValueNames()) {
                            if ($n -in $script:FxId,$script:FxCapture -or $n.StartsWith($script:FxClass, [StringComparison]::OrdinalIgnoreCase) -or
                                $n.StartsWith($script:FxModes, [StringComparison]::OrdinalIgnoreCase)) { $values[$n] = Read-Value $fx $n }
                        }
                    }
                } finally { if ($fx) { $fx.Dispose() } }
                $prefix = if ($flow -eq 'Render') { '{0.0.0.00000000}' } else { '{0.0.1.00000000}' }
                $node = $present["SWD\MMDEVAPI\$prefix.$id"]
                $instance = if ($node) { $name = $node.Name; $node.PNPDeviceID }
                [pscustomobject]@{ Id = $id; Name = $name; Flow = $flow; Active = $state -eq 1; InstanceId = $instance
                    EffectsDisabled = $disabled -eq 1; Values = $values; HadKey = $null -ne $fx }
            }
        } finally { $devicesKey.Dispose() }
    }
}
function Get-FxValue($Values, $Name) {
    if ($Values.ContainsKey($Name)) { return $Values[$Name] }
    New-Snapshot 'Absent' $null
}
function New-Edit($Name, $Before, $After) {
    [pscustomobject]@{ Name = $Name; Before = $Before; After = $After }
}
function New-FxPlan($Endpoint, $RenderSlot) {
    $capture = $Endpoint.Flow -eq 'Capture'
    $slots = if ($capture) { 'SFX' } elseif ($RenderSlot -eq 'Auto') { 'MFX', 'EFX', 'SFX' } else { $RenderSlot }
    $values = $Endpoint.Values
    $legacy = @(1,2 | Where-Object { (Get-FxValue $values "$script:FxClass$_").Kind -ne 'Absent' })
    $modern = @(5,6,7,13,14,15 | Where-Object { (Get-FxValue $values "$script:FxClass$_").Kind -ne 'Absent' })
    if ($legacy.Count -and !$modern.Count) {
        throw ((Get-Text 'Legacy LFX/GFX chain on {0}: not added, to avoid disabling the driver effects.') -f $Endpoint.Name)
    }
    foreach ($slot in $slots) {
        $n = @{ SFX = 5; MFX = 6; EFX = 7 }[$slot]
        $className = "$script:FxClass$($n+8)"
        $before = Get-FxValue $values $className
        if ($before.Kind -ne 'Absent') {
            if ($before.Kind -ne 'MultiString' -or $before.Value -contains $script:Clsid) { continue }
            $after = New-Snapshot 'MultiString' ([string[]](@($before.Value) + $script:Clsid))
        } else {
            $className = "$script:FxClass$n"
            $before = Get-FxValue $values $className
            if ($before.Kind -ne 'Absent') { continue }
            $after = New-Snapshot 'String' $script:Clsid
        }
        $edits = @()
        $wantedId = New-Snapshot 'String' $Endpoint.Id.ToLowerInvariant()
        $id = Get-FxValue $values $script:FxId
        if ($id.Kind -eq 'Absent') { $edits += New-Edit $script:FxId $id $wantedId }
        elseif ($id.Kind -ne 'String' -or $id.Value -ine $wantedId.Value) { throw ((Get-Text 'FxProperties identifier already in use: {0}.') -f $Endpoint.Id) }
        $marker = Get-FxValue $values $script:FxCapture
        if ($capture -and $marker.Kind -eq 'Absent') {
            $edits += New-Edit $script:FxCapture $marker (New-Snapshot 'DWord' 1)
        } elseif ($marker.Kind -ne 'Absent' -and ($marker.Kind -ne 'DWord' -or $marker.Value -ne [int]$capture)) {
            throw ((Get-Text 'Incompatible FxProperties capture marker: {0}.') -f $Endpoint.Id)
        }
        $modeName = "$script:FxModes$n"
        $modes = Get-FxValue $values $modeName
        if ($modes.Kind -notin 'Absent','MultiString') { continue }
        # A composite chain shares its mode list: never extend the driver's advertised modes.
        if ($modes.Kind -eq 'Absent' -and !($before.Kind -eq 'MultiString' -and
            (@($before.Value).Count -or (Get-FxValue $values "$script:FxClass$n").Kind -ne 'Absent'))) {
            $supported = @('{C18E2F7E-933D-4965-B7D1-1EEF228D2AF3}')
            if ($capture) { $supported += '{98951333-B9CD-48B1-A0A3-FF40682D73F7}' }
            $edits += New-Edit $modeName $modes (New-Snapshot 'MultiString' ([string[]]$supported))
        }
        $edits += New-Edit $className $before $after
        return [pscustomobject]@{ Id = $Endpoint.Id; Flow = $Endpoint.Flow; Name = $Endpoint.Name
            Slot = $slot; HadKey = $Endpoint.HadKey; Edits = $edits }
    }
    throw ((Get-Text 'No free slot or compatible composite chain ({0}) for {1}. No effect will be replaced.') -f ($slots -join '/'), $Endpoint.Name)
}
function Get-FxPath($Record) {
    if ($Record.Flow -notin 'Render','Capture') { throw (Get-Text 'Unknown flow in the backup.') }
    "$script:Devices\$($Record.Flow)\$(([guid]$Record.Id).ToString('B'))\FxProperties"
}
function Open-FxKey($Root, $Path, [switch]$Parent) {
    $rights = if ($Parent) { [Security.AccessControl.RegistryRights]::CreateSubKey }
        else { [Security.AccessControl.RegistryRights]'QueryValues, EnumerateSubKeys, SetValue' }
    $Root.OpenSubKey($Path, [Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree, $rights)
}
function Assert-FxAccess($Root, $Record) {
    $path = Get-FxPath $Record
    if ($Record.HadKey) { $probe = Open-FxKey $Root $path }
    else { $probe = Open-FxKey $Root ($path -replace '\\FxProperties$') -Parent }
    if (!$probe) { throw ((Get-Text 'Device not accessible: {0}') -f $path) }
    $probe.Dispose()
}
function Install-FxPlan($Root, $Record) {
    $path = Get-FxPath $Record
    $key = Open-FxKey $Root $path
    if (!$key) {
        if ($Record.HadKey) { throw ((Get-Text 'Key disappeared: {0}') -f $path) }
        $parent = Open-FxKey $Root ($path -replace '\\FxProperties$') -Parent
        if (!$parent) { throw ((Get-Text 'Device disconnected: {0}.') -f $Record.Id) }
        try { $key = $parent.CreateSubKey('FxProperties') } finally { $parent.Dispose() }
    }
    try {
        # Check the whole slot before the first write, then again at each write.
        $changed = Get-Text 'FxProperties changed since the selection: {0}, {1}.'
        foreach ($edit in $Record.Edits) {
            if (!(Test-Snapshot (Read-Value $key $edit.Name) $edit.Before)) {
                throw ($changed -f $Record.Id, $edit.Name)
            }
        }
        foreach ($edit in $Record.Edits) {
            if (!(Test-Snapshot (Read-Value $key $edit.Name) $edit.Before)) {
                throw ($changed -f $Record.Id, $edit.Name)
            }
            Write-Value $key $edit.Name $edit.After
        }
    } finally { $key.Dispose() }
}
function Get-RestoreValue($Edit, $Current) {
    if (Test-Snapshot $Current $Edit.Before) { return }
    if (Test-Snapshot $Current $Edit.After) { return $Edit.Before }
    # A driver may have appended or reordered other effects since installation.
    if ($Edit.Name.StartsWith($script:FxClass) -and $Current.Kind -eq 'MultiString' -and
        $Current.Value -contains $script:Clsid -and $Edit.Before.Value -notcontains $script:Clsid) {
        return New-Snapshot 'MultiString' ([string[]]@($Current.Value | Where-Object { $_ -ine $script:Clsid }))
    }
    # A different owner changed the property. Leave the live value alone.
}
function Restore-FxPlan($Root, $Record) {
    $path = Get-FxPath $Record
    $key = Open-FxKey $Root $path
    if (!$key) { return }
    try {
        $edits = @($Record.Edits)
        [array]::Reverse($edits)
        $class = Read-Value $key $edits[0].Name
        $changedChain = !(Test-Snapshot $class $edits[0].Before) -and !(Test-Snapshot $class $edits[0].After)
        $pidNumber = [int]($edits[0].Name.Split(',')[-1])
        $other = if ($pidNumber -gt 7) { $pidNumber-8 } else { $pidNumber+8 }
        if ((Read-Value $key "$script:FxClass$other").Kind -ne 'Absent') { $changedChain = $true }
        foreach ($edit in $edits) {
            if ($changedChain -and $edit.Name.StartsWith($script:FxModes)) { continue }
            $restore = Get-RestoreValue $edit (Read-Value $key $edit.Name)
            if ($null -ne $restore) { Write-Value $key $edit.Name $restore }
        }
        $empty = $key.ValueCount -eq 0 -and $key.SubKeyCount -eq 0
    } finally { $key.Dispose() }
    if (!$Record.HadKey -and $empty) { $Root.DeleteSubKey($path, $false) }
}

function Initialize-Settings($Root) {
    $Root.CreateSubKey($script:Settings).Dispose()
    $key = $Root.OpenSubKey($script:Settings, [Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree,
        [Security.AccessControl.RegistryRights]'ReadKey, SetValue, ChangePermissions')
    try {
        $security = $key.GetAccessControl()
        $users = [Security.Principal.SecurityIdentifier]::new('S-1-5-32-545')
        $rule = [Security.AccessControl.RegistryAccessRule]::new($users,
            [Security.AccessControl.RegistryRights]'ReadKey, SetValue', [Security.AccessControl.AccessControlType]::Allow)
        $security.AddAccessRule($rule)
        $key.SetAccessControl($security)
        $key.SetValue('OutputMode', 0, 'DWord')
        $key.SetValue('Profile', 1, 'DWord')
    } finally { $key.Dispose() }
}
function Invoke-Registration([switch]$Unregister) {
    $argsLine = if ($Unregister) { '/u /s ' } else { '/s ' }
    $p = Start-Process -FilePath (Join-Path ([Environment]::SystemDirectory) 'regsvr32.exe') `
        -ArgumentList ($argsLine + '"' + $script:Dll + '"') -Wait -PassThru
    if ($p.ExitCode -ne 0) { throw ((Get-Text 'regsvr32: exit code {0}.') -f $p.ExitCode) }
}
function Get-LocalTrustPlan($Package) {
    $dll = Join-Path $Package 'MaximusAPO.dll'
    $sig = Get-AuthenticodeSignature -LiteralPath $dll
    if ($sig.Status -eq 'Valid') { return }
    if ($sig.Status -eq 'NotSigned') { Write-Warning (Get-Text 'Unsigned APO: Windows may refuse to load it.'); return }
    $cer = Join-Path $Package 'MaximusAudio.cer'
    if ($sig.Status -notin 'UnknownError','NotTrusted' -or !$sig.SignerCertificate -or !(Test-Path -LiteralPath $cer -PathType Leaf)) {
        throw ((Get-Text 'Invalid APO signature: {0}.') -f (Get-SignatureText $sig.Status))
    }
    $cert = [Security.Cryptography.X509Certificates.X509Certificate2]::new($cer)
    $usage = @($cert.Extensions | Where-Object Oid -ne $null | Where-Object { $_.Oid.Value -eq '2.5.29.37' } |
        ForEach-Object { $_.EnhancedKeyUsages } | ForEach-Object { $_.Value })
    $constraints = $cert.Extensions | Where-Object { $_.Oid.Value -eq '2.5.29.19' }
    if ($sig.SignerCertificate.Thumbprint -ne $cert.Thumbprint -or $cert.Subject -ne $cert.Issuer -or
        $usage.Count -ne 1 -or $usage[0] -ne '1.3.6.1.5.5.7.3.3' -or !$constraints -or $constraints.CertificateAuthority) {
        throw (Get-Text 'Local certificate does not match the package signature.')
    }
    $stores = @(foreach ($name in 'Root','TrustedPublisher') {
        $store = [Security.Cryptography.X509Certificates.X509Store]::new($name, 'LocalMachine')
        try {
            $store.Open('ReadOnly')
            if (!$store.Certificates.Find('FindByThumbprint', $cert.Thumbprint, $false).Count) { $name }
        } finally { $store.Close() }
    })
    Write-Host ((Get-Text 'Local certificate {0} to trust in LocalMachine: {1}.') -f $cert.Thumbprint, ($stores -join ', '))
    [pscustomobject]@{ Thumbprint = $cert.Thumbprint; Stores = $stores }
}
function Set-LocalTrust($Trust, [switch]$Remove) {
    if (!$Trust) { return }
    foreach ($name in $Trust.Stores) {
        if ($name -notin 'Root','TrustedPublisher') { throw (Get-Text 'Unrecognized certificate store.') }
        $store = [Security.Cryptography.X509Certificates.X509Store]::new($name, 'LocalMachine')
        try {
            $store.Open('ReadWrite')
            if ($Remove) {
                foreach ($cert in $store.Certificates.Find('FindByThumbprint', $Trust.Thumbprint, $false)) { $store.Remove($cert) }
            } else {
                $cert = [Security.Cryptography.X509Certificates.X509Certificate2]::new((Join-Path $script:HomeDir 'MaximusAudio.cer'))
                if ($cert.Thumbprint -ne $Trust.Thumbprint) { throw (Get-Text 'The certificate changed.') }
                $store.Add($cert)
            }
        } finally { $store.Close() }
    }
}

function Get-AudioServiceState {
    $running = @(foreach ($n in 'AudioEndpointBuilder','Audiosrv') {
        $s = Get-Service -Name $n
        if ($s.Status -eq 'Running') { $s.Name }
        $s.DependentServices | Where-Object Status -eq Running | ForEach-Object Name
    })
    return @($running | Select-Object -Unique)
}
function Stop-AudioStack($Running) {
    foreach ($n in 'Audiosrv','AudioEndpointBuilder') {
        if ($Running -contains $n) { Stop-Service -Name $n -Force }
    }
}
function Start-AudioStack($Running) {
    $errors = @(foreach ($n in (@('AudioEndpointBuilder','Audiosrv') + @($Running) | Select-Object -Unique)) {
        try {
            if ($Running -contains $n -and (Get-Service -Name $n).Status -ne 'Running') { Start-Service -Name $n }
        } catch { "${n}: $($_.Exception.Message)" }
    })
    if ($errors.Count) {
        throw ((Get-Text 'Some previously running services did not restart: {0}') -f ($errors -join '; '))
    }
}
function Invoke-SpatialSnapshot($Requests) {
    if (!@($Requests).Count) { return }
    # WinRT caches endpoints per process; use a fresh process after a service restart.
    $program = @'
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Runtime.WindowsRuntime
$type = [Windows.Media.Audio.SpatialAudioDeviceConfiguration,Windows.Media.Audio,ContentType=WindowsRuntime]
$resultType = [Windows.Media.Audio.SetDefaultSpatialAudioFormatResult,Windows.Media.Audio,ContentType=WindowsRuntime]
$asTask = [System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object {
    $_.Name -eq 'AsTask' -and $_.IsGenericMethod -and $_.GetParameters().Count -eq 1 -and
    $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncOperation`1'
} | Select-Object -First 1
$asTask = $asTask.MakeGenericMethod($resultType)
$results = foreach ($r in (ConvertFrom-Json '__JSON__')) {
    $device = '\\?\SWD#MMDEVAPI#{0.0.0.00000000}.' + $r.Id + '#{e6327cad-dcec-4949-ae8a-991e976a79d2}'
    $until = [DateTime]::UtcNow.AddSeconds($(if ($r.Format) { 12 } else { 3 }))
    do {
        try {
            $cfg = $type::GetForDeviceId($device)
            if (!$cfg.IsSpatialAudioSupported) { break }
            $format = [string]$cfg.DefaultSpatialAudioFormat
            if (!$format) { $format = [guid]::Empty.ToString('B') }
            if (!$r.Format) { @{ Id = $r.Id; Format = $format }; break }
            if ([guid]$format -eq [guid]$r.Format) { break }
            $task = $asTask.Invoke($null, @($cfg.SetDefaultSpatialAudioFormatAsync(([guid]$r.Format).ToString('B'))))
            if ($task.Wait(5000) -and $task.Result.Status -eq 'Succeeded') { break }
        } catch { }
        Start-Sleep -Milliseconds 400
        if ([DateTime]::UtcNow -ge $until) { [Console]::Error.WriteLine(('__FAILED__' -f $r.Id)) }
    } while ([DateTime]::UtcNow -lt $until)
}
ConvertTo-Json -InputObject @($results) -Compress
'@
    # The child process has no Get-Text: its message is injected already translated.
    $failed = Get-Text 'Spatial format not read/restored: {0}'
    $json = ConvertTo-Json -InputObject @($Requests) -Compress
    $program = $program.Replace('__FAILED__', $failed.Replace("'", "''")).Replace('__JSON__', $json.Replace("'", "''"))
    try {
        $encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($program))
        $text = & $script:PowerShell -NoProfile -NonInteractive -EncodedCommand $encoded
        if ($LASTEXITCODE -ne 0) { throw ((Get-Text 'PowerShell: exit code {0}') -f $LASTEXITCODE) }
        foreach ($item in (ConvertFrom-Json ($text -join ''))) { if ($item) { $item } }
    } catch { Write-Warning ($failed -f $_.Exception.Message) }
}
