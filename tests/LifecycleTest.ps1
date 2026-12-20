#requires -Version 5.1
# No elevation, registry hive, certificate store, audio device, COM DLL or CMake required.
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $PSScriptRoot
. (Join-Path $here 'scripts\MaximusAudio.ps1') -Action Test
# The expected messages are the English ones, whatever language the session selected.
$script:Catalog = $null
function Assert($Condition, $Message) { if (!$Condition) { throw $Message } }
function Assert-Fails([scriptblock]$Run, [string]$Pattern) {
    try { & $Run } catch {
        if ($_.Exception.Message -like $Pattern) { return }
        throw
    }
    throw "Expected failure: $Pattern"
}
# Catalog tag from the stored Language value (absent = $null), the Windows display language and the available catalogs.
$available = @('de','fr','pt-BR','zh-CN','zh-TW')
foreach ($case in @(@('en','fr-CA',''), @('EN','fr',''), @('fr','en-US','fr'), @('auto','fr-CA','fr'), @('auto','en-US',''),
    @($null,'fr-FR','fr'), @($null,'ja-JP',''), @('auto','fra',''), @('x','fr_CA','fr'), @('pt-br','en-US','pt-BR'),
    @('auto','pt-PT','pt-BR'), @('zh-CN','en','zh-CN'), @('de','fr-CA','de'), @('ja','fr','fr'), @('auto','de-AT','de'),
    @('auto','zh-TW','zh-TW'), @('auto','zh-HK','zh-TW'), @('auto','zh-MO','zh-TW'), @('auto','zh-Hant','zh-TW'),
    @('auto','zh_Hant_HK','zh-TW'), @('auto','zh-CN','zh-CN'), @('auto','zh-SG','zh-CN'), @('auto','zh-Hans-CN','zh-CN'),
    @('auto','zh-Hans-HK','zh-CN'), @('auto','zh','zh-CN'))) {
    $tag = Get-UiLanguage $case[0] $case[1] $available
    Assert ($tag -ceq $case[2]) "Language detected incorrectly: $($case -join ' / ') gave '$tag'."
}
Assert ((Get-UiLanguage 'auto' 'zh-HK' @('fr','zh-CN')) -ceq 'zh-CN') 'Without a Traditional Chinese catalog, Chinese falls back to the one that exists.'
Assert ((Get-Text 'English') -ceq 'English') 'Without a catalog the message is its English text.'
$paths = Get-BuildPaths 'build\MaximusValidation'
Assert ($paths.Build -eq (Join-Path $here 'build\MaximusValidation') -and
    $paths.Output -eq (Join-Path $here 'dist\Installation')) 'Cache and package destination are not properly separated.'
Assert-Fails { Get-BuildPaths 'dist\Installation\cache' } '*CMake cache must be separate*'
Assert-Fails { Get-BuildPaths 'dist' } '*CMake cache must be separate*'
Assert-Fails { Get-BuildPaths '.' } '*CMake cache must be separate*'
$store = [pscustomobject]@{ IdentityName = 'Test.Studio'; Publisher = 'CN=Maximus Audio (signature locale)'
    PublisherDisplayName = 'Test'; PrivacyPolicyUrl = '' }
$productVersion = Get-ProjectVersion
Assert ($productVersion -match '^\d+(\.\d+){3}$') 'The product version must be read from CMakeLists.txt.'
Assert-Fails { Get-StoreSettings $store $true 'policy' $productVersion } '*Partner Center*'
$store.Publisher = 'CN=Test'
Assert-Fails { Get-StoreSettings $store $true 'policy' $productVersion } '*privacy policy*'
$store.PrivacyPolicyUrl = 'https://example.org/privacy'
Assert-Fails { Get-StoreSettings $store $true 'Email: to be filled in.' $productVersion } '*privacy policy*'
Assert ((Get-StoreSettings $store $true 'policy' $productVersion).Version -eq $productVersion) 'The MSIX version is the product version.'
foreach ($bad in '0.1.2.0','1.0.0','1.0.0.1','1.65536.0.0','1.0.0.0\file') {
    Assert-Fails { Get-StoreSettings $store $false '' $bad } '*MSIX version*'
}
function New-Fixture($Flow, $Values, $HadKey = $true) {
    [pscustomobject]@{ Id = '{12345678-4321-1234-1234-123456789abc}'; Name = "Fixture $Flow"
        Flow = $Flow; Active = $true; InstanceId = 'PNP-fixture'; EffectsDisabled = $false; Values = $Values; HadKey = $HadKey }
}
function New-FakeRoot {
    $r = [pscustomobject]@{ Keys = @{} }
    $r | Add-Member ScriptMethod OpenSubKey { param($Path,$Permission,$Rights) $this.Keys[$Path] }
    $r | Add-Member ScriptMethod CreateSubKey { param($Path) New-FakeKey $this $Path @{} }
    $r | Add-Member ScriptMethod DeleteSubKey { param($Path,$Check) $this.Keys.Remove($Path) }
    $r | Add-Member ScriptMethod DeleteSubKeyTree { param($Path,$Check) $this.Keys.Remove($Path) }
    return $r
}
function New-FakeKey($Root, $Path, $Values) {
    $k = [pscustomobject]@{ Root = $Root; Path = $Path; Values = $Values; SubKeyCount = 0 }
    $k | Add-Member ScriptProperty ValueCount { $this.Values.Count }
    $k | Add-Member ScriptMethod Dispose {}
    $k | Add-Member ScriptMethod GetValueNames { return [string[]]@($this.Values.Keys) }
    $k | Add-Member ScriptMethod GetValue { param($Name,$Default,$Options) return ,$this.Values[$Name].Value }
    $k | Add-Member ScriptMethod GetValueKind { param($Name) return $this.Values[$Name].Kind }
    $k | Add-Member ScriptMethod SetValue { param($Name,$Value,$Kind) $this.Values[$Name] = New-Snapshot ([string]$Kind) $Value }
    $k | Add-Member ScriptMethod DeleteValue { param($Name,$Check) $this.Values.Remove($Name) }
    $k | Add-Member ScriptMethod CreateSubKey { param($Name) New-FakeKey $this.Root "$($this.Path)\$Name" @{} }
    $root.Keys[$path] = $k
    $k
}
$r = New-FakeRoot
$mic = New-Fixture 'Capture' @{} $false
$p = New-FxPlan $mic 'EFX'
Assert ($p.Slot -eq 'SFX') 'The microphone must use SFX, whatever the render slot.'
$path = Get-FxPath $p
$null = New-FakeKey $r ($path -replace '\\FxProperties$') @{}
Assert-FxAccess $r $p
Install-FxPlan $r $p
$fx = $r.Keys[$path].Values
Assert (Test-Snapshot $fx[$script:FxCapture] (New-Snapshot 'DWord' 1)) 'Incorrect VT_UI4 capture marker.'
Assert ($fx["${script:FxModes}5"].Value.Count -eq 2) 'Capture modes missing.'
Restore-FxPlan $r ($p | ConvertTo-Json -Depth 10 | ConvertFrom-Json)
Assert (!$r.Keys.ContainsKey($path)) 'A newly created FxProperties key must be deleted if empty.'

$mic.Values["${script:FxClass}5"] = New-Snapshot 'String' 'driver'
Assert-Fails { New-FxPlan $mic 'Auto' } '*No free slot*'
Assert-Fails { New-FxPlan (New-Fixture Render @{ "${script:FxClass}1" = New-Snapshot 'String' 'old-driver' }) 'Auto' } '*LFX/GFX*'
$mic.Values["${script:FxClass}13"] = New-Snapshot 'MultiString' ([string[]]@('driver-A','driver-B'))
$mic.Values["${script:FxModes}5"] = New-Snapshot 'MultiString' ([string[]]@('driver-mode'))
$mic.Values[$script:FxId] = New-Snapshot 'String' $mic.Id.ToUpperInvariant()
$mic.Values[$script:FxCapture] = New-Snapshot 'DWord' 1
$mic.HadKey = $true
$p = New-FxPlan $mic 'Auto'
Assert ($p.Edits.Count -eq 1) 'Pre-existing modes and markers must not be rewritten.'
$null = New-FakeKey $r $path $mic.Values
Install-FxPlan $r $p
Assert (($mic.Values["${script:FxClass}13"].Value -join ',') -eq "driver-A,driver-B,$script:Clsid") 'Invalid composite order.'
$mic.Values["${script:FxClass}13"].Value += 'new-driver'
Restore-FxPlan $r $p
Assert (($mic.Values["${script:FxClass}13"].Value -join ',') -eq 'driver-A,driver-B,new-driver') 'Effect added afterwards was lost.'
Assert ($mic.Values["${script:FxClass}5"].Value -eq 'driver') 'The coexisting plain string was modified.'
Assert ($mic.Values[$script:FxId].Value -ceq $mic.Id.ToUpperInvariant()) 'Pre-existing private identifier lost.'
Assert ($mic.Values[$script:FxCapture].Value -eq 1) 'Pre-existing marker lost.'

$render = New-Fixture 'Render' @{ "${script:FxClass}6" = New-Snapshot 'String' 'driver' }
$p = New-FxPlan $render 'Auto'
Assert ($p.Slot -eq 'EFX' -and $p.Edits.Name -notcontains $script:FxCapture) 'Render must not overwrite MFX or set the capture marker.'
$rp = Get-FxPath $p
$null = New-FakeKey $r $rp $render.Values
Install-FxPlan $r $p
$render.Values["${script:FxClass}7"] = New-Snapshot 'String' 'replacement'
$render.Values[$script:FxId] = New-Snapshot 'String' 'changed'
Restore-FxPlan $r $p
Assert ($render.Values["${script:FxClass}7"].Value -eq 'replacement') 'Restore overwrites an effect replaced since.'
Assert ($render.Values[$script:FxId].Value -eq 'changed') 'Restore overwrites a property modified since.'

$p = New-FxPlan (New-Fixture 'Render' @{}) 'SFX'
$values = @{}
$null = New-FakeKey $r (Get-FxPath $p) $values
$values["${script:FxClass}5"] = New-Snapshot 'String' 'concurrent-driver'
Assert-Fails { Install-FxPlan $r $p } '*FxProperties changed since the selection*'
Restore-FxPlan $r $p
Assert ($values["${script:FxClass}5"].Value -eq 'concurrent-driver' -and !$values.ContainsKey($script:FxId)) 'Incorrect partial rollback.'

$Device = ''; $CaptureDevice = $mic.Id
$both = @($render,$mic)
$chosen = @(Select-Targets $both)
Assert ($chosen.Count -eq 1 -and $chosen[0].Flow -eq 'Capture') 'Capture alone must not touch render.'
$All = $true; $CaptureDevice = ''
$chosen = @(Select-Targets $both)
Assert ($chosen.Count -eq 1 -and $chosen[0].Flow -eq 'Render') '-All must never include microphones.'
$orphan = New-Fixture 'Render' @{}
$orphan.InstanceId = $null
Assert-Fails { Select-Targets @($orphan) } '*No active output*'
Assert-Fails { Select-OneEndpoint @($mic,$mic) 'Microphone' 'Fixture' } '*2 active matches*'
& {
    $script:qualityReads = 0
    function Read-QualityCode($Package,$Id) {
        Assert ($Id -eq "{0.0.1.00000000}.$($mic.Id)") 'Incorrect quality target.'
        ++$script:qualityReads
        $probeCode
    }
    $probeCode = 3
    Assert-Fails { Confirm-TargetQuality 'fixture' $mic } '*Installation not performed*'
    $probeCode = 1
    Assert-Fails { Confirm-TargetQuality 'fixture' $mic } '*Driver capabilities not confirmed*'
    Assert-Fails { Confirm-TargetQuality 'fixture' $mic -Installed } '*Package installed and journaled*'
    $probeCode = 0
    Confirm-TargetQuality 'fixture' $mic
    $KeepFormat = $true
    Confirm-TargetQuality 'fixture' $mic
    Assert ($script:qualityReads -eq 4) 'Explicit format bypass ignored.'
}

# A failure while audio is stopped must still restore services and render spatial formats.
$script:calls = [Collections.Generic.List[string]]::new()
function Invoke-SpatialSnapshot($Requests) {
    Assert (@($Requests).Count -eq 1 -and $Requests[0].Id -eq $render.Id) 'The spatial snapshot must target active outputs only.'
    if (!$Requests[0].Format) { $script:calls.Add('read'); @{ Id=$render.Id; Format='original' } }
    else { $script:calls.Add('restore') }
}
function Get-AudioServiceState { 'Audiosrv' }
function Stop-AudioStack($Running) { $script:calls.Add('stop') }
function Start-AudioStack($Running) { $script:calls.Add('start') }
Assert-Fails { Invoke-WithAudioStopped $both { throw 'injected' } } 'injected'
Assert (($script:calls -join ',') -eq 'read,stop,start,restore') 'Services or spatial format not restored after failure.'

$app = @(New-AppEntry '1.0.0.0')
Register-AppEntry $r $app
$entry = $r.Keys[$script:AppKey].Values
Assert ($entry['DisplayName'].Value -eq 'Maximus Audio' -and $entry['DisplayVersion'].Value -eq '1.0.0.0') 'Application not identifiable.'
$cmd = '"{0}" -NoProfile -ExecutionPolicy RemoteSigned -File "{1}\MaximusAudio.ps1" -Action Uninstall -Pause' -f $script:PowerShell,$script:HomeDir
Assert ($entry['UninstallString'].Value -ceq $cmd -and $entry['InstallLocation'].Value -eq $script:HomeDir) 'ARP command not durable.'
Assert ($entry['NoModify'].Kind -eq 'DWord' -and $entry['NoRepair'].Value -eq 1) 'Incorrect ARP options.'
Assert-Fails { Register-AppEntry $r $app } '*entry already present*'
Remove-AppEntry $r $app
Assert (!$r.Keys.ContainsKey($script:AppKey)) 'Installed apps entry not removed.'
$partial = $app[0..1]
Register-AppEntry $r $partial
Remove-AppEntry $r $app
Assert (!$r.Keys.ContainsKey($script:AppKey)) 'Incomplete ARP rollback.'

# The only disk operations in this test are inside the source tree, never in Program Files.
$testDir = Join-Path $PSScriptRoot ("fixture-" + [guid]::NewGuid().ToString('N'))
try {
    $null = [IO.Directory]::CreateDirectory($testDir)
    $script:Backup = Join-Path $testDir 'backup.json'
    # Cleanup is preview-first, limited to stale package staging paths, and does not follow reparse points.
    & {
        $cleanProject = Join-Path $testDir 'cleanup-project'
        $dist = Join-Path $cleanProject 'dist'
        $store = Join-Path $dist 'Store'
        $null = [IO.Directory]::CreateDirectory($store)
        [IO.File]::WriteAllText((Join-Path $cleanProject 'CMakeLists.txt'), 'fixture')
        $oldStage = Join-Path $dist ("Installation.stage-" + [guid]::NewGuid().ToString('N'))
        $freshStage = Join-Path $dist ("Installation.stage-" + [guid]::NewGuid().ToString('N'))
        $unknownStage = Join-Path $dist ("Installation.stage-" + [guid]::NewGuid().ToString('N'))
        $previous = Join-Path $dist ("Installation.previous-" + [guid]::NewGuid().ToString('N'))
        $invalid = Join-Path $dist 'Installation.stage-not-a-guid'
        $storeStage = Join-Path $store 'stage'
        $storeConfig = Join-Path $store 'priconfig.xml'
        foreach ($path in $oldStage,$freshStage,$unknownStage,$previous,$invalid,$storeStage) {
            $null = [IO.Directory]::CreateDirectory($path)
        }
        foreach ($path in $oldStage,$freshStage) {
            [IO.File]::WriteAllText((Join-Path $path 'MaximusAudio.exe'), 'fixture')
        }
        [IO.File]::WriteAllText((Join-Path $unknownStage 'my-file.txt'), 'user data')
        [IO.File]::WriteAllText((Join-Path $storeStage 'MaximusAudio.exe'), 'fixture')
        [IO.File]::WriteAllText($storeConfig, 'fixture')
        $stale = [DateTime]::UtcNow.AddDays(-2)
        foreach ($path in $oldStage,$storeStage,$storeConfig) {
            if ([IO.Directory]::Exists($path)) {
                [IO.File]::SetLastWriteTimeUtc((Join-Path $path 'MaximusAudio.exe'), $stale)
                [IO.Directory]::SetLastWriteTimeUtc($path, $stale)
            } else { [IO.File]::SetLastWriteTimeUtc($path, $stale) }
        }
        [IO.File]::SetLastWriteTimeUtc((Join-Path $unknownStage 'my-file.txt'), $stale)
        [IO.Directory]::SetLastWriteTimeUtc($unknownStage, $stale)
        [IO.Directory]::SetLastWriteTimeUtc($previous, $stale)
        [IO.Directory]::SetLastWriteTimeUtc($invalid, $stale)
        [IO.Directory]::SetLastWriteTimeUtc($freshStage, $stale)
        [IO.File]::SetLastWriteTimeUtc((Join-Path $freshStage 'MaximusAudio.exe'), [DateTime]::UtcNow)
        $projectBefore = $script:Project
        $script:Project = $cleanProject
        $caller = [pscustomobject]@{}
        $caller | Add-Member ScriptMethod ShouldProcess {
            param($target,$action)
            !$script:denyCleanup
        }
        try {
            $targets = @(Get-CleanupTargets)
            Assert ($targets.Count -eq 3) "Cleanup target selection was too broad or missed stale paths: $($targets.Path -join ', ')."
            $script:denyCleanup = $true
            $preview = (Invoke-Cleanup $false $caller *>&1 | ForEach-Object { "$_" }) -join "`n"
            Assert ($preview -like '*Cleanup preview only*' -and [IO.Directory]::Exists($oldStage)) 'Default cleanup must preview without deleting.'
            Invoke-Cleanup $true $caller
            Assert ([IO.Directory]::Exists($oldStage)) 'Declined cleanup must leave targets untouched.'
            $script:denyCleanup = $false
            Assert-Fails { Remove-CleanupTarget ([pscustomobject]@{ Path = $unknownStage }) } '*not a recognized staging path*'
            [IO.File]::Delete($storeConfig)
            $null = [IO.Directory]::CreateDirectory($storeConfig)
            [IO.File]::WriteAllText((Join-Path $storeConfig 'personal.txt'), 'user data')
            [IO.File]::SetLastWriteTimeUtc((Join-Path $storeConfig 'personal.txt'), $stale)
            [IO.Directory]::SetLastWriteTimeUtc($storeConfig, $stale)
            Assert (@(Get-CleanupTargets).Count -eq 2) 'A directory named priconfig.xml must not be a cleanup target.'
            Assert-Fails { Remove-CleanupTarget ([pscustomobject]@{ Path = $storeConfig }) } '*not a recognized staging path*'
            [IO.File]::Delete((Join-Path $storeConfig 'personal.txt'))
            [IO.Directory]::Delete($storeConfig)
            [IO.File]::WriteAllText($storeConfig, 'fixture')
            [IO.File]::SetLastWriteTimeUtc($storeConfig, $stale)
            Invoke-Cleanup $true $caller
            Assert (![IO.Directory]::Exists($oldStage) -and ![IO.Directory]::Exists($storeStage) -and ![IO.File]::Exists($storeConfig)) 'Approved cleanup did not remove the stale staging output.'
            Assert ([IO.Directory]::Exists($freshStage) -and [IO.Directory]::Exists($unknownStage) -and
                [IO.Directory]::Exists($previous) -and [IO.Directory]::Exists($invalid)) 'Cleanup removed fresh, user, previous-package or unrecognized output.'
            Assert ([IO.File]::Exists((Join-Path $unknownStage 'my-file.txt'))) 'Cleanup removed unknown user data.'
            Assert-Fails { Remove-CleanupTarget ([pscustomobject]@{ Path = (Join-Path $testDir 'outside') }) } '*outside the approved dist folder*'
            Assert-Fails { Remove-CleanupTarget ([pscustomobject]@{ Path = (Join-Path $dist 'unrecognized') }) } '*not a recognized staging path*'
        } finally {
            $script:Project = $projectBefore
            $script:denyCleanup = $false
        }
    }
    # Catalogs: gettext parsing (escapes, continuation lines, fuzzy and untranslated entries) and choice of the language.
    & {
        $before = $script:Project
        $sources = Join-Path $testDir 'catalogs'
        $locales = Join-Path $sources 'locales'
        $null = [IO.Directory]::CreateDirectory($locales)
        $utf8 = [Text.UTF8Encoding]::new($false)
        $french = @'
msgid ""
msgstr ""
"Language: fr\n"

# translator comment
msgid "Hello"
msgstr "Bonjour"

msgid "Listen"
msgstr "{E}coute"

msgid "Line one\nLine two"
msgstr "Ligne un\nLigne deux"

msgid "Quote \"x\" and \\ slash"
msgstr "Guillemet \"x\" et \\ barre"

msgid "Split "
"id"
msgstr "Coupe "
"valeur"

msgid "Count: {0}"
msgstr "Nombre: {0}"

#, fuzzy
msgid "Fuzzy"
msgstr "Flou"

msgid "Untranslated"
msgstr ""

msgid "Last"
msgstr "Dernier"
'@
        [IO.File]::WriteAllText((Join-Path $locales 'fr.po'), $french.Replace('{E}', [string][char]0xC9), $utf8)
        $catalog = Read-Catalog (Join-Path $locales 'fr.po')
        Assert ($catalog.Count -eq 7) "Catalog entries: $($catalog.Count)."
        Assert ($catalog['Hello'] -ceq 'Bonjour' -and $catalog['Listen'] -ceq "$([char]0xC9)coute") 'Catalog text or UTF-8 read incorrectly.'
        Assert ($catalog["Line one`nLine two"] -ceq "Ligne un`nLigne deux") 'Line breaks of a catalog entry lost.'
        Assert ($catalog['Quote "x" and \ slash'] -ceq 'Guillemet "x" et \ barre') 'Escaped quotes and backslashes of a catalog entry lost.'
        Assert ($catalog['Split id'] -ceq 'Coupe valeur' -and $catalog['Last'] -ceq 'Dernier') 'Continuation lines or the last entry lost.'
        Assert (!$catalog.ContainsKey('Fuzzy') -and !$catalog.ContainsKey('Untranslated') -and !$catalog.ContainsKey('')) 'Fuzzy, untranslated and header entries must be ignored.'
        $script:Catalog = $catalog
        Assert (((Get-Text 'Count: {0}') -f 3) -ceq 'Nombre: 3' -and (Get-Text 'Missing text') -ceq 'Missing text') 'Get-Text must translate known texts only.'
        [IO.File]::WriteAllText((Join-Path $locales 'de.po'), "msgid `"Hello`"`nmsgstr `"Hallo`"`n", $utf8)
        [IO.File]::WriteAllText((Join-Path $locales 'notes.txt'), 'not a catalog', $utf8)
        $script:Project = $sources
        try {
            Initialize-UiLanguage 'auto' 'fr-CA'
            Assert ((Get-Text 'Hello') -ceq 'Bonjour') 'The catalog of the display language was not loaded.'
            Initialize-UiLanguage 'de' 'fr-CA'
            Assert ((Get-Text 'Hello') -ceq 'Hallo') 'The stored language must win over the display language.'
            Initialize-UiLanguage 'en' 'fr-CA'
            Assert (!$script:Catalog -and (Get-Text 'Hello') -ceq 'Hello') 'The stored language en must force English.'
            Initialize-UiLanguage '' 'ja-JP'
            Assert (!$script:Catalog) 'A language without a catalog must stay in English.'
            $lock = [IO.File]::Open((Join-Path $locales 'de.po'), 'Open', 'Read', 'None')
            try { Initialize-UiLanguage 'de' 'en-US' } finally { $lock.Dispose() }
            Assert (!$script:Catalog) 'A catalog that cannot be read must not stop the manager.'
            [IO.Directory]::Delete($locales, $true)
            Initialize-UiLanguage 'auto' 'fr-CA'
            Assert (!$script:Catalog) 'Without a locales folder the manager must stay in English.'
        } finally { $script:Project = $before; $script:Catalog = $null }
    }
    $state = [pscustomobject]@{ Version = 1; Phase = 'Installing'; Files = @(); Records = @(); Pending = @($p); Trust = $null }
    Save-State $state
    $initial = Read-State
    Assert ($initial.Pending.Count -eq 1 -and $initial.Pending[0].Flow -eq 'Render') 'Initial journal lost.'
    $state.Records = $state.Pending; $state.Pending = @(); $state.Phase = 'Ready'
    Save-State $state
    $loaded = Read-State
    Assert ($loaded.Records.Count -eq 1 -and !$loaded.Pending.Count -and $loaded.Phase -eq 'Ready') 'Incorrect atomic replacement.'
    $loaded.Trust = [pscustomobject]@{}
    Save-State $loaded
    Assert ($null -eq (Read-State).Trust) 'An old empty trust journal entry must be removable.'
    Assert-Fails { Get-Payload $testDir } '*Incomplete package*'

    $oldLaunchers = @('install.bat','uninstall.bat')
    foreach ($rel in $script:Required + $oldLaunchers) {
        [IO.File]::WriteAllText((Join-Path $testDir $rel), 'fixture')
    }
    $payload = @(Get-Payload $testDir)
    & {
        $WhatIfPreference = $true
        $preview = @(Get-Payload $testDir)
        Assert ($preview.Count -eq $payload.Count -and $preview[0].Hash -eq $payload[0].Hash) 'Incomplete inventory under -WhatIf.'
    }
    Assert ($payload.Count -eq $script:Required.Count -and !($payload.File -like '*.bat')) 'Old launcher included in a new installation.'
    # Catalogs travel with the package: only well-named .po files are inventoried, journaled, deployed and removed.
    & {
        $source = Join-Path $testDir 'locales'
        $null = [IO.Directory]::CreateDirectory($source)
        foreach ($name in 'fr.po','pt-BR.po','notes.txt','bad name.po','x_y.po') { [IO.File]::WriteAllText((Join-Path $source $name), "fixture $name") }
        $backup = [IO.File]::ReadAllBytes($script:Backup)
        $homeBefore = $script:HomeDir
        $script:HomeDir = Join-Path $testDir 'deployed'
        function Invoke-Registration([switch]$Unregister) {}
        function Initialize-Settings($Root) {}
        function Set-Startup($Root, [switch]$Remove) {}
        try {
            $full = @(Get-Payload $testDir)
            $catalogs = @($full | Where-Object File -like 'locales\*')
            Assert (($catalogs.File -join ',') -ceq 'locales\fr.po,locales\pt-BR.po' -and $full.Count -eq $payload.Count + 2) "Only well-named catalogs belong to the package: $($catalogs.File -join ', ')"
            $journal = [pscustomobject]@{ Version = 1; Phase = 'Ready'; Files = $full; Records = @(); Pending = @(); Trust = $null }
            Save-State $journal
            Assert ((Read-State).Files.Count -eq $full.Count) 'The journal must accept the catalogs.'
            foreach ($bad in 'locales\..\evil.po','locales\x.dll','locales\sub\fr.po','locales\fr.po.exe') {
                $journal.Files = @($full[0], [pscustomobject]@{ File = $bad; Hash = ('A' * 64) })
                Save-State $journal
                Assert-Fails { Read-State } '*Unrecognized package inventory*'
            }
            $deploy = [pscustomobject]@{ Files = $catalogs; Trust = $null }
            Install-Payload $r $testDir $deploy
            foreach ($entry in $catalogs) {
                Assert ((Get-PayloadHash (Join-Path $script:HomeDir $entry.File)) -eq $entry.Hash) "Catalog not deployed intact: $($entry.File)"
            }
            $owner = New-FakeRoot
            Remove-OwnedPayload $owner $deploy
            Assert (![IO.Directory]::Exists((Join-Path $script:HomeDir 'locales'))) 'The empty catalog folder must go with the catalogs.'
            Install-Payload $r $testDir $deploy
            [IO.File]::WriteAllText((Join-Path $script:HomeDir 'locales\mine.txt'), 'foreign')
            Remove-OwnedPayload $owner $deploy
            Assert ([IO.File]::Exists((Join-Path $script:HomeDir 'locales\mine.txt')) -and ![IO.File]::Exists((Join-Path $script:HomeDir 'locales\fr.po'))) 'Only the journaled catalogs may be removed.'
        } finally {
            $script:HomeDir = $homeBefore
            [IO.File]::WriteAllBytes($script:Backup, $backup)
            [IO.Directory]::Delete($source, $true)
        }
    }
    foreach ($mode in 'Studio','Pack') {
        & {
            $script:flow = [Collections.Generic.List[string]]::new()
            $script:summaries = [Collections.Generic.List[string]]::new()
            $homeBefore = $script:HomeDir
            $script:HomeDir = $testDir
            function Get-LocalTrustPlan($Package) { throw 'Installing the studio must not offer a trusted publisher.' }
            function Get-PackNode($Spec) { throw 'The PnP state must not be queried to install the studio.' }
            function New-AppEntry($Version) { 'fixture' }
            function Save-State($State) {
                $persisted = $State | ConvertTo-Json -Depth 12 | ConvertFrom-Json
                Assert ($null -eq $persisted.Trust) 'The studio journal must contain Trust=null.'
                $script:flow.Add($State.Phase)
            }
            function Install-Payload($Root,$Package,$State) { $script:flow.Add('payload') }
            function Register-AppEntry($Root,$App) { $script:flow.Add('register') }
            function Start-InstalledTray { $script:flow.Add('tray') }
            $caller = [pscustomobject]@{}
            $caller | Add-Member ScriptMethod ShouldProcess { param($target,$action) $script:summaries.Add($target); $true }
            try {
                $output = (Install-Audio $r $testDir $null @() $caller $mode *>&1 | ForEach-Object { "$_" }) -join "`n"
                Assert (($script:flow -join ',') -eq 'Installing,payload,register,Ready,tray') "Installation reported without deploying the package ($mode)."
                $expected = if ($mode -eq 'Studio') { 'studio only, no audio device attachment' } else { 'studio and effect pack' }
                Assert (($script:summaries -join '|') -eq $expected) "Incorrect installation summary ($mode): $($script:summaries -join '|')"
                # The pack mode announces its result once the pack is in place, not when only the studio is.
                Assert (($mode -eq 'Studio') -eq ($output -like "*Maximus Audio installed: $expected*")) "Incorrect installation message ($mode): $output"
            } finally { $script:HomeDir = $homeBefore }
        }
    }
    # An installed studio: Studio and Pack leave it untouched, and attachments and the pack never combine.
    & {
        $All = $false; $Device = ''; $CaptureDevice = ''; $KeepFormat = $false
        $script:flow = [Collections.Generic.List[string]]::new()
        $script:node = $null
        $homeBefore = $script:HomeDir
        $script:HomeDir = $testDir
        $com = New-FakeRoot
        $null = New-FakeKey $com "$script:ComKey\InprocServer32" @{ '' = (New-Snapshot 'String' $script:Dll) }
        $null = New-FakeKey $com $script:ApoKey @{}
        $null = New-FakeKey $com $script:AppKey @{}
        $ready = [pscustomobject]@{ Version = 1; Phase = 'Ready'; Files = @(Get-Payload $testDir); Records = @(); Pending = @(); Trust = $null; App = @('fixture') }
        function Get-PackNode($Spec) { $script:node }
        function Save-State($State) { $script:flow.Add('saved') }
        $caller = [pscustomobject]@{}
        $caller | Add-Member ScriptMethod ShouldProcess { param($target,$action) $script:flow.Add('confirmed'); $true }
        try {
            $text = (Install-Audio $com $testDir $ready @() $caller 'Studio' *>&1 | ForEach-Object { "$_" }) -join "`n"
            Assert ($text -like '*already installed; nothing to change*' -and !$script:flow.Count) 'Installing the studio twice must change nothing.'
            $text = (Install-Audio $com $testDir $ready @() $caller 'Pack' *>&1 | ForEach-Object { "$_" }) -join "`n"
            Assert (!$text -and !$script:flow.Count) 'Pack mode must leave an installed studio untouched, for the pack to be added next.'
            Assert-Fails { Install-Audio $com $testDir $ready @() $caller 'Attach' } '*No device selected*'
            $script:node = [pscustomobject]@{ DeviceID = 'SWD\fixture' }
            Assert-Fails { Install-Audio $com $testDir $ready @() $caller 'Attach' } '*PnP pack already configured*'
            $script:node = $null
            $ready | Add-Member NoteProperty EffectPack ([pscustomobject]@{ Packages = @() })
            Assert-Fails { Install-Audio $com $testDir $ready @() $caller 'Attach' } '*PnP pack already configured*'
            $ready.PSObject.Properties.Remove('EffectPack')
            $ready.Records = @([pscustomobject]@{ Flow = 'Render'; Id = 'fixture' })
            Assert-Fails { Install-Audio $com $testDir $ready @() $caller 'Studio' } '*Uninstall the existing attachments*'
            $ready.Records = @(); $ready.Phase = 'Changing'
            Assert-Fails { Install-Audio $com $testDir $ready @() $caller 'Studio' } '*Interrupted installation*'
            Assert (!$script:flow.Count) 'A refusal must not journal anything.'
        } finally { $script:HomeDir = $homeBefore }
    }
    # Plain Install adds the effect pack; a selector, an existing attachment, an old Windows or a missing pack choose the attachment.
    & {
        $script:build = 26100
        $script:found = $true
        function Get-WindowsBuild { $script:build }
        function Find-PackDirectory($Spec) {
            [pscustomobject]@{ Path = $(if ($script:found) { 'C:\fixture\EffectPack' }); Searched = @([pscustomobject]@{ Path = 'C:\fixture\EffectPack' }) }
        }
        function Assert-Mode($Label, $Expected, $Warning, [hashtable]$Set = @{}, $State = $null, [hashtable]$Params = @{}) {
            $StudioOnly = $false; $All = $false; $Device = ''; $CaptureDevice = ''; $KeepFormat = $false
            foreach ($name in $Set.Keys) { Set-Variable -Name $name -Value $Set[$name] }
            $out = @(Get-InstallMode $Params $State 3>&1)
            $mode = "$($out | Where-Object { $_ -is [string] })"
            $warnings = "$($out | Where-Object { $_ -is [Management.Automation.WarningRecord] })"
            Assert ($mode -ceq $Expected) "Install mode ($Label): expected $Expected, got '$mode'."
            if ($Warning) { Assert ($warnings -like $Warning) "Install mode ($Label): warning '$warnings' does not match $Warning." }
            else { Assert (!$warnings) "Install mode ($Label): unexpected warning '$warnings'." }
        }
        $ready = [pscustomobject]@{ Phase = 'Ready'; Records = @() }
        $packed = [pscustomobject]@{ Phase = 'Ready'; Records = @(); EffectPack = [pscustomobject]@{ Packages = @() } }
        $attached = [pscustomobject]@{ Phase = 'Ready'; Records = @([pscustomobject]@{ Flow = 'Render' }) }
        Assert-Mode 'defaults' 'Pack' $null
        Assert-Mode 'studio already installed' 'Pack' $null -State $ready
        Assert-Mode 'studio only' 'Studio' $null @{ StudioOnly = $true }
        Assert-Mode 'studio only wins' 'Studio' $null @{ StudioOnly = $true; All = $true }
        foreach ($selector in @{ All = $true }, @{ Device = 'Headphones' }, @{ CaptureDevice = 'Mic' }, @{ KeepFormat = $true }) {
            Assert-Mode "selector $($selector.Keys)" 'Attach' $null $selector
        }
        Assert-Mode 'slot' 'Attach' $null -Params @{ Slot = 'EFX' }
        Assert-Mode 'attachments already journaled' 'Attach' $null -State $attached
        $script:build = 22631
        Assert-Mode 'Windows before 24H2' 'Attach' '*24H2*compatibility attachment*'
        Assert-Mode 'pack installed on an old Windows' 'Pack' $null -State $packed
        $script:build = 26100
        $script:found = $false
        Assert-Mode 'pack not built' 'Attach' '*Effect pack not found*compatibility attachment*BuildEffectPack*'
        Assert-Mode 'pack installed, files gone' 'Pack' $null -State $packed
    }
    # The pack follows the studio: it is skipped without a journal, never installed twice, and its failure leaves the studio in place.
    & {
        $script:reads = [Collections.Generic.Queue[object]]::new()
        $script:installs = 0
        $script:fail = $false
        function Read-State { $script:reads.Dequeue() }
        function Install-PnpPack($State, $Caller) { ++$script:installs; if ($script:fail) { throw 'boom' } }
        $bare = [pscustomobject]@{ Phase = 'Ready'; Records = @() }
        $packed = [pscustomobject]@{ Phase = 'Ready'; Records = @(); EffectPack = [pscustomobject]@{ Packages = @() } }
        $caller = [pscustomobject]@{}
        $script:reads.Enqueue($null)
        $text = (Install-EffectPack $caller *>&1 | ForEach-Object { "$_" }) -join "`n"
        Assert (!$text -and !$script:installs) 'Without an installed studio there is nothing to add the pack to.'
        $script:reads.Enqueue($packed)
        $text = (Install-EffectPack $caller *>&1 | ForEach-Object { "$_" }) -join "`n"
        Assert ($text -like '*already installed; nothing to change*' -and !$script:installs) 'The pack must not be installed twice.'
        $script:reads.Enqueue($bare); $script:reads.Enqueue($packed)
        $text = (Install-EffectPack $caller *>&1 | ForEach-Object { "$_" }) -join "`n"
        Assert ($text -like '*Maximus Audio installed: studio and effect pack*' -and $script:installs -eq 1) "Incorrect effect pack result: $text"
        $script:fail = $true
        $script:reads.Enqueue($bare)
        Assert-Fails { Install-EffectPack $caller } '*The studio is installed but the effect pack is not: boom Run Install again once the cause is fixed.'
    }
    # Combinations refused before anything is read from the machine.
    & {
        $caller = [pscustomobject]@{}
        $caller | Add-Member ScriptMethod ShouldProcess { param($target,$action) $true }
        function Assert-Refused($Pattern, [hashtable]$Set, [hashtable]$Params = @{}) {
            $All = $false; $Device = ''; $CaptureDevice = ''; $KeepFormat = $false; $StudioOnly = $false; $PackDirectory = ''
            foreach ($name in $Set.Keys) { Set-Variable -Name $name -Value $Set[$name] }
            Assert-Fails { Invoke-Lifecycle $Params $caller } $Pattern
        }
        Assert-Refused '*-PackDirectory applies only to Install and InstallEffectPack*' @{ Action = 'Uninstall'; PackDirectory = 'x' }
        Assert-Refused '*-PackDirectory applies only to Install and InstallEffectPack*' @{ Action = 'Status'; PackDirectory = 'x' }
        Assert-Refused '*Use Install -StudioOnly without a device selector*' @{ Action = 'Install'; StudioOnly = $true; All = $true }
        Assert-Refused '*Use Install -StudioOnly without a device selector*' @{ Action = 'Install'; StudioOnly = $true } @{ Slot = 'EFX' }
        Assert-Refused '*-KeepFormat applies only to Install audio targets*' @{ Action = 'Install'; StudioOnly = $true; KeepFormat = $true }
        Assert-Refused '*-KeepFormat applies only to Install audio targets*' @{ Action = 'Uninstall'; KeepFormat = $true }
        Assert-Refused '*Device selectors apply only to Install*' @{ Action = 'Uninstall'; All = $true }
        Assert-Refused '*Device selectors apply only to Install*' @{ Action = 'Status' } @{ Slot = 'EFX' }
        Assert-Refused '*Choose -Device or -All, not both*' @{ Action = 'Install'; All = $true; Device = 'Headphones' }
        Assert-Refused '*-BuildDirectory applies only to development actions*' @{ Action = 'Install' } @{ BuildDirectory = 'build' }
    }
    & {
        Assert-Fails { Get-PackPublishedInf @{ Published='..\foreign.inf'; Hash=('0' * 64) } } '*Unrecognized PnP package identity*'
        $managed = [pscustomobject]@{ Phase='Ready'; Records=@($p); Pending=@(); Trust=$null; Files=$payload }
        Assert-Fails { Install-PnpPack $managed $null } '*A studio-only installation is required*'
        $managed.Records = @()
        $PackDirectory = Join-Path $testDir 'pack'
        $null = [IO.Directory]::CreateDirectory($PackDirectory)
        foreach ($file in 'MaximusAudioEffects.inf','MaximusAudioEffects.cat','MaximusAudioEffectsExtension.inf') {
            [IO.File]::WriteAllText((Join-Path $PackDirectory $file), "fixture $file")
        }
        $packDll = Join-Path $PackDirectory 'MaximusAPO.dll'
        [IO.File]::WriteAllText($packDll, 'other build')
        $originalDll = $script:Dll
        $originalHome = $script:HomeDir
        $script:HomeDir = $testDir
        $script:Dll = Join-Path $testDir 'MaximusAPO.dll'
        $script:calls = [Collections.Generic.List[string]]::new()
        $script:staged = @{}
        $script:node = $false
        $script:foreign = $false
        $script:fail = $false
        $script:trusted = $false
        $caller = [pscustomobject]@{}
        $caller | Add-Member ScriptMethod ShouldProcess { param($target,$action) $true }
        function Get-AuthenticodeSignature { @{ Status='Valid'; SignerCertificate=@{ Thumbprint='fixture' } } }
        function Get-LocalTrustPlan($Package) { [pscustomobject]@{ Thumbprint='fixture'; Stores=@('Root','TrustedPublisher') } }
        function Set-LocalTrust($Trust, [switch]$Remove) { if ($Trust) { $script:trusted = !$Remove } }
        function Get-PackNode($Spec) {
            if ($script:node) { @{ ConfigManagerErrorCode=0; PNPClass=$Spec.Class; DeviceID="$($Spec.Instance)1" } }
        }
        function Get-RegisteredEffectPacks { foreach ($id in $script:EffectPackIds) { @{ Id=$id } } }
        function Start-Sleep { param($Milliseconds) }
        function Get-PackPublishedInf($Entry) { if ($script:staged.ContainsKey($Entry.Published)) { $script:staged[$Entry.Published] } }
        function Get-CimInstance { if ($script:foreign) { @{InfName='oem7.inf'} } else { @{InfName='oem42.inf'} } }
        function Publish-DriverInf($Inf) {
            $name = "oem$(42 + $script:staged.Count).inf"
            $script:staged[$name] = $Inf
            $name
        }
        function Save-State($State) {}
        function Invoke-Pnp([string[]]$Arguments) {
            $target = if ($Arguments[0] -eq '/add-driver') { [IO.Path]::GetFileName($Arguments[1]) } else { $Arguments[1] }
            $script:calls.Add("$($Arguments[0]) $target")
            switch ($Arguments[0]) {
                '/add-driver' {
                    if ($script:fail) { throw 'injected pnputil failure' }
                    Assert ($Arguments[2] -eq '/install') 'Extension only published.'
                    $script:node = $true
                }
                '/remove-device' { $script:node = $false }
                '/delete-driver' {
                    Assert ($Arguments[2] -eq '/uninstall' -and $script:staged.ContainsKey($Arguments[1])) 'Third-party package targeted.'
                    $script:staged.Remove($Arguments[1])
                }
            }
        }
        try {
            if ([Environment]::OSVersion.Version.Build -ge 26100) {
                Assert-Fails { Install-PnpPack $managed $caller } '*pack DLL differs*'
                Assert (!$managed.PSObject.Properties['EffectPack'] -and !$script:trusted) 'Partial pack after refusal.'
                [IO.File]::Copy($script:Dll, $packDll, $true)
                Install-PnpPack $managed $caller
                Assert (($managed.EffectPack.Packages.Published -join ',') -eq 'oem42.inf,oem43.inf') 'Component and extension not journaled.'
                Assert ($script:node -and $script:trusted -and $managed.Trust.Thumbprint -eq 'fixture') 'Local trust not journaled.'
                Assert ($script:staged['oem43.inf'] -like '*MaximusAudioEffectsExtension.inf') 'The extension must be published after the component.'
                $script:foreign = $true
                Assert-Fails { Remove-PnpPack $managed } '*Another driver now uses*'
                Assert ($script:node -and $script:staged.Count -eq 2) 'A third-party binding was removed.'
                $script:foreign = $false
                Remove-PnpPack $managed
                Assert (($script:calls -join ',') -eq
                    '/add-driver MaximusAudioEffectsExtension.inf,/delete-driver oem43.inf,/remove-device SWD\DRIVERENUM\{266D7395-3CDD-49AC-8791-B4A7749735A5}#MAXIMUSAUDIOEFFECTS&1,/delete-driver oem42.inf') `
                    "Incorrect pack cycle: $($script:calls -join ',')"
                Assert (!$managed.EffectPack -and !$script:staged.Count -and !$script:node) 'Pack not removed.'
                $managed.Trust = $null; $script:trusted = $false
                $script:fail = $true
                Assert-Fails { Install-PnpPack $managed $caller } '*injected pnputil failure*'
                Assert (!$managed.EffectPack -and !$script:staged.Count -and !$script:trusted -and !$managed.Trust) 'Orphaned package or trust after failure.'
                $script:fail = $false
            }
        } finally { $script:Dll=$originalDll; $script:HomeDir=$originalHome }
    }
    $state.Files = @(foreach ($rel in $oldLaunchers) {
        @{ File = $rel; Hash = (Get-FileHash -LiteralPath (Join-Path $testDir $rel)).Hash }
    })
    Save-State $state
    Assert ((Read-State).Files.Count -eq 2) 'The historical journal must stay readable for uninstallation.'
    # Journal from a previous version: a virtual audio device still installed blocks, an empty entry is dropped.
    $state | Add-Member NoteProperty VirtualOutput $null
    Save-State $state
    Assert (!(Read-State).PSObject.Properties['VirtualOutput']) 'Empty virtual device entry kept.'
    $state.VirtualOutput = [pscustomobject]@{ Packages = @([pscustomobject]@{ Published = 'oem42.inf'; Hash = ('0' * 64) }) }
    Save-State $state
    Assert-Fails { Read-State } '*Virtual audio device from a previous version*'
    $state.PSObject.Properties.Remove('VirtualOutput')
    $state.Files[0].File = 'unknown.bat'
    Save-State $state
    Assert-Fails { Read-State } '*Unrecognized package inventory*'

    & {
        $before = $script:Project
        try {
            $empty = Join-Path $testDir 'empty-package'
            $null = [IO.Directory]::CreateDirectory($empty)
            Assert-Fails { Get-Payload $empty } '*MaximusAPO.dll, MaximusAudio.exe, MaximusAudio.ps1 missing in*folder.'
            $script:Project = Join-Path $testDir 'sources'
            $built = Join-Path $script:Project 'dist\Installation'
            $null = [IO.Directory]::CreateDirectory($built)
            [IO.File]::WriteAllText((Join-Path $script:Project 'CMakeLists.txt'), 'fixture')
            Assert ((Get-PayloadDirectory) -eq $built) 'From the sources, the package is dist\Installation.'
            Assert-Fails { Get-Payload $built } '*MaximusAudio.ps1 Package'
            $script:Project = Join-Path $testDir 'shipped'
            $null = [IO.Directory]::CreateDirectory($script:Project)
            Assert ((Get-PayloadDirectory) -eq $script:Project) 'A shipped package installs from its own folder.'
        } finally { $script:Project = $before }
    }
    & {
        $cmake = [IO.File]::ReadAllText((Join-Path $here 'CMakeLists.txt'))
        $spec = Get-PackSpec
        foreach ($name in @($script:Required) + $script:Optional + @($spec.Infs | ForEach-Object { "$_.inf" }) + $spec.Catalog + $spec.Binary) {
            Assert $cmake.Contains($name) "CMakeLists.txt no longer produces $name, expected by the installer."
        }
    }
    # Effect pack lookup: dist\EffectPack, EffectPack next to the manager, then the neighbor of dist\Installation, never another folder.
    & {
        $spec = Get-PackSpec
        $before = $script:Project
        function New-PackFolder($Path, $Skip) {
            $null = [IO.Directory]::CreateDirectory($Path)
            foreach ($file in 'MaximusAudioEffects.inf','MaximusAudioEffectsExtension.inf','MaximusAudioEffects.cat','MaximusAPO.dll') {
                if ($file -ne $Skip) { [IO.File]::WriteAllText((Join-Path $Path $file), 'fixture') }
            }
        }
        try {
            $repo = Join-Path $testDir 'repo'
            $complete = Join-Path $repo 'dist\EffectPack'
            New-PackFolder $complete
            $script:Project = $repo
            Assert ((Find-PackDirectory $spec).Path -ieq $complete) 'Source pack not found.'
            $package = Join-Path $testDir 'partial-package'
            $null = [IO.Directory]::CreateDirectory($package)
            foreach ($name in 'MaximusAPO.dll','MaximusAudio.exe','README.md') { [IO.File]::WriteAllText((Join-Path $package $name), 'fixture') }
            $report = (Write-Components $package *>&1 | ForEach-Object { "$_" }) -join "`n"
            Assert ($report -like '*missing: MaximusAudio.ps1; optional files: README.md*' -and $report -like '*Languages: none*' -and
                $report -like '*Effect pack: *dist\EffectPack; complete*') "Incorrect component report: $report"
            $null = [IO.Directory]::CreateDirectory((Join-Path $package 'locales'))
            foreach ($name in 'fr.po','de.po','notes.txt') { [IO.File]::WriteAllText((Join-Path $package "locales\$name"), 'fixture') }
            $report = (Write-Components $package *>&1 | ForEach-Object { "$_" }) -join "`n"
            Assert ($report -like '*Languages: de, fr*') "Languages missing from the component report: $report"
            $script:Project = Join-Path $repo 'dist\Installation'
            Assert ((Find-PackDirectory $spec).Path -ieq $complete) 'Pack next to dist\Installation not found.'
            New-PackFolder (Join-Path $script:Project 'EffectPack') 'MaximusAudioEffects.cat'
            $result = Find-PackDirectory $spec
            $incomplete = $result.Searched | Where-Object { $_.Path -ieq (Join-Path $script:Project 'EffectPack') }
            Assert ($result.Path -ieq $complete -and $incomplete.Missing -contains 'MaximusAudioEffects.cat') 'An incomplete folder must not hide a complete pack.'
            $script:Project = Join-Path $repo 'dist\Other'
            Assert (!(Find-PackDirectory $spec).Path) 'The neighbor of any other folder must not be explored.'
            Assert-Fails { Get-PackDirectory $spec } '*Effect pack not found*dist\Other\EffectPack*'
            $PackDirectory = Join-Path $repo 'dist\Installation\EffectPack'
            Assert-Fails { Get-PackDirectory $spec } '*Incomplete effect pack*MaximusAudioEffects.cat*'
            $PackDirectory = Join-Path $testDir 'nonexistent'
            Assert-Fails { Get-PackDirectory $spec } '*Effect pack not found*nonexistent*'
            $PackDirectory = $complete
            Assert ((Get-PackDirectory $spec) -ieq $complete) 'Explicit -PackDirectory ignored.'
            $PackDirectory = ''
            # The package folder comes first: BuildEffectPack copies the pack next to the studio DLL it was signed for.
            $sources = Join-Path $testDir 'built'
            $packaged = Join-Path $sources 'dist\Installation'
            $separate = Join-Path $sources 'dist\EffectPack'
            New-PackFolder $packaged
            New-PackFolder $separate
            [IO.File]::WriteAllText((Join-Path $sources 'CMakeLists.txt'), 'fixture')
            $script:Project = $sources
            Assert ((Find-PackDirectory $spec).Path -ieq $packaged) 'The pack copied next to the studio DLL must come first.'
            [IO.File]::Delete((Join-Path $packaged 'MaximusAudioEffects.inf'))
            Assert ((Find-PackDirectory $spec).Path -ieq $separate) 'A broken pack in the package folder must not hide dist\EffectPack.'
            foreach ($file in 'MaximusAudioEffectsExtension.inf','MaximusAudioEffects.cat') { [IO.File]::Delete((Join-Path $packaged $file)) }
            [IO.Directory]::Delete($separate, $true)
            $result = Find-PackDirectory $spec
            Assert (!$result.Path -and !@($result.Searched | Where-Object Partial).Count) 'A package folder without a pack is not an incomplete pack.'
            Assert-Fails { Get-PackDirectory $spec } '*Effect pack not found*'
        } finally { $script:Project = $before }
    }
    & {
        $Action = 'Install'
        $line = Get-ElevationArguments @{ StudioOnly = [switch]$true } $false
        Assert ($line -like '*"-Action" "Install" "-StudioOnly"') "Incorrect elevated session arguments: $line"
        Assert ((Get-ElevationArguments @{ StudioOnly = [switch]$true } $true) -like '*"-StudioOnly" "-Pause"') 'The elevated window must stay open when started from a console.'
        Assert ((Get-ElevationArguments @{ Pause = [switch]$false } $true) -notlike '*-Pause*') '-Pause explicitly declined but forwarded.'
        $line = Get-ElevationArguments @{ Device = 'Blue Headphones'; Slot = 'EFX'; All = [switch]$false } $false
        Assert ($line -like '*"-Device" "Blue Headphones" "-Slot" "EFX"' -and $line -notlike '*-All*') "Selectors forwarded incorrectly: $line"
        $PackDirectory = $testDir
        $line = Get-ElevationArguments @{} $false
        Assert ($line -like "*`"-PackDirectory`" `"$testDir`"") "The pack folder must reach the elevated session: $line"
        $PackDirectory = ''
        $script:exit = 5
        function Start-Process { param($FilePath, $Verb, $ArgumentList, [switch]$Wait, [switch]$PassThru) [pscustomobject]@{ ExitCode = $script:exit } }
        $result = @(Invoke-Elevated @{ StudioOnly = [switch]$true } 3>&1)
        Assert (($result | Where-Object { $_ -is [int] }) -eq 5 -and $script:HandedOff -and
            "$($result | Where-Object { $_ -is [Management.Automation.WarningRecord] })" -like '*code 5*') 'Exit code of the elevated session lost.'
        $script:HandedOff = $false
        function Start-Process { param($FilePath, $Verb, $ArgumentList, [switch]$Wait, [switch]$PassThru)
            throw [InvalidOperationException]::new('cancelled', [ComponentModel.Win32Exception]::new(1223)) }
        Assert-Fails { Invoke-Elevated @{} } '*Administrator approval declined*Nothing was changed*'
        Assert (!$script:HandedOff) 'A declined elevation must not hand off.'
    }
    # Audio devices: the PnP state (WMI) is queried only to choose attachment targets or to display the state, and its failure degrades gracefully.
    & {
        $script:queries = [Collections.Generic.List[string]]::new()
        $script:wmi = $true
        function Get-AudioEndpoints($Root, [switch]$WithPnp) {
            $script:queries.Add([string][bool]$WithPnp)
            if ($WithPnp -and !$script:wmi) { throw 'WMI unavailable' }
            [pscustomobject]@{ Id = 'fixture' }
        }
        try {
            $null = Get-ActionEndpoints $null
            Assert (($script:queries -join ',') -eq 'False') 'WMI queried although the registry is enough.'
            $null = Get-ActionEndpoints $null -Select
            $null = Get-ActionEndpoints $null -Display
            Assert (($script:queries -join ',') -eq 'False,True,True') 'WMI not queried to choose targets or display.'
            $script:wmi = $false
            Assert-Fails { Get-ActionEndpoints $null -Select } '*Audio devices cannot be listed (WMI: WMI unavailable)*StudioOnly*'
            $out = @(Get-ActionEndpoints $null -Display 3>&1)
            Assert (@($out | Where-Object { $_ -is [Management.Automation.WarningRecord] -and $_.Message -like '*showing the registry only*WMI unavailable*' }).Count -eq 1 -and
                @($out | Where-Object { $_.PSObject.Properties['Id'] }).Count -eq 1 -and $script:PnpError -eq 'WMI unavailable') 'Status must degrade to the registry with a warning.'
        } finally { $script:PnpError = $null }
    }
    # Status: WMI being unavailable does not prevent the display, and WMI is not queried again after a failure.
    & {
        $script:Tray = Join-Path $testDir 'absent.exe'
        $script:Dll = Join-Path $testDir 'absent.dll'
        $script:packQueries = 0
        function Get-RegisteredEffectPacks { }
        function Get-PackNode($Spec) { $script:packQueries++; throw 'CIM unavailable' }
        $pack = [pscustomobject]@{ Packages = @([pscustomobject]@{ Published = 'oem1.inf'; Hash = ('0' * 64) }) }
        $ready = [pscustomobject]@{ Phase = 'Ready'; Records = @(); Pending = @(); Files = @(); Trust = $null; App = @(); EffectPack = $pack }
        try {
            $text = (Write-Status (New-FakeRoot) $ready @() @() $null *>&1 | ForEach-Object { "$_" }) -join "`n"
            Assert ($text -like '*PnP state of the effect pack unavailable: CIM unavailable*instance: unknown*' -and $script:packQueries -eq 1) "Status must survive a WMI failure: $text"
            $script:PnpError = 'WMI unavailable'
            $text = (Write-Status (New-FakeRoot) $ready @() @() $null *>&1 | ForEach-Object { "$_" }) -join "`n"
            Assert ($text -like '*instance: unknown*' -and $script:packQueries -eq 1) 'WMI queried again after a failure.'
            $endpoint = New-Fixture 'Render' @{}
            Initialize-UiLanguage 'auto' 'fr-CA'
            $text = (Write-Status (New-FakeRoot) $ready @($endpoint) @() $null *>&1 | ForEach-Object { "$_" }) -join "`n"
            Assert ($text -like '*Maximus Audio : pret*present=non*Lecture | Fixture Render*actif=oui*APO rattache=non*') "Incomplete French status: $text"
            Assert ($ready.Phase -ceq 'Ready' -and $endpoint.Flow -ceq 'Render') 'Translations must not change journal or device values.'
        } finally { $script:PnpError = $null; $script:Catalog = $null }
    }

    $legacy = New-FakeRoot
    $null = New-FakeKey $legacy 'SOFTWARE\MaximumSpatialAudio' @{}
    $null = New-FakeKey $legacy "$script:UninstallKeys\MaximumSpatialAudio" @{}
    $null = New-FakeKey $legacy $script:AppKey @{}
    # No queries outside the fixture (e.g. even if an old version is really installed).
    function Test-Path { param($LiteralPath,$PathType) return $false }
    $conflicts = @(Get-Conflicts $legacy @() $null)
    Assert ($conflicts -contains 'HKLM\SOFTWARE\MaximumSpatialAudio') 'Previous installation not detected.'
    Assert ($conflicts -contains "HKLM\$script:UninstallKeys\MaximumSpatialAudio" -and
        ($conflicts -like "*without backup*Uninstall\MaximusAudio")) 'Installed apps conflicts not detected.'
    $z = New-Fixture 'Capture' @{ "${script:FxClass}13" = New-Snapshot 'MultiString' ([string[]]@('other',$script:Clsid)) }
    Assert (@(Get-Conflicts (New-FakeRoot) @($z) $null).Count -eq 1) 'Orphaned attachment not detected.'
} finally { if ([IO.Directory]::Exists($testDir)) { [IO.Directory]::Delete($testDir, $true) } }
Write-Host 'OK: catalogs, install modes (studio, effect pack, attachment), selection, capture SFX, conflicts, journal, installed Applications entry and restore simulated.'
