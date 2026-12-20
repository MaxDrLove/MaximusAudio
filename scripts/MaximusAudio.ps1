#requires -Version 5.1
[CmdletBinding(SupportsShouldProcess, ConfirmImpact='Medium')]
param(
    [Parameter(Mandatory, Position=0)]
    [ValidateSet('Build','Test','Package','Release','BuildEffectPack','StorePackage','Cleanup','InstallEffectPack','Status','Install','Uninstall')]
    [string]$Action,
    [string]$BuildDirectory,
    [string]$Device,
    [string]$CaptureDevice,
    [switch]$All,
    [switch]$StudioOnly,
    [switch]$KeepFormat,
    [string]$PackDirectory,
    [ValidateSet('Auto','MFX','EFX','SFX')][string]$Slot = 'Auto',
    [switch]$NoRestart,
    [switch]$ApplyCleanup,
    [switch]$ForSubmission,
    [switch]$Pause,
    [switch]$Status   # Compatibility with old -Action Install -Status calls.
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
if ($PSVersionTable.PSEdition -eq 'Desktop') {
    # A parent process may pass PowerShell 7 modules down to Windows PowerShell 5.1;
    # the manager only uses the system modules of the interpreter that runs it.
    $env:PSModulePath = Join-Path $PSHOME 'Modules'
}
. (Join-Path $PSScriptRoot 'UiLanguage.ps1')
$script:Tool = $PSCommandPath
$script:Required = @('MaximusAPO.dll','MaximusAudio.exe','MaximusAudio.ps1')
$script:Notices = @('THIRD-PARTY-NOTICES.txt','TagLib-source.tar.gz','TagLib-MPL.txt')
$script:Optional = @('MaximusAudio.cer','README.md') + $script:Notices
# Translation catalogs shipped next to the manager: locales\<tag>.po.
$script:LocalePattern = '^locales\\[A-Za-z0-9-]+\.po$'
# Previous generation of the product, still detected so that its installation is never overwritten.
$script:LegacyProductName = 'MaximumSpatialAudio'
# Legacy journals only; these files are no longer installed.
$script:JournalFiles = $script:Required + $script:Optional + @('install.bat','uninstall.bat','install\WindowsAudio.ps1','MaximusAudio.ico','MaximusAudio.txt','readme.txt','msa_wasapi_live.exe')
$script:PowerShell = Join-Path ([Environment]::SystemDirectory) 'WindowsPowerShell\v1.0\powershell.exe'
$script:HomeDir = Join-Path ([Environment]::GetFolderPath('ProgramFiles')) 'MaximusAudio'
$script:Dll = Join-Path $script:HomeDir 'MaximusAPO.dll'
$script:Tray = Join-Path $script:HomeDir 'MaximusAudio.exe'
$script:Backup = Join-Path $script:HomeDir 'backup.json'
$script:HandedOff = $false
$script:PnpError = $null

function Get-BuildPaths([string]$Cache) {
    if (!$Cache) { $Cache = 'build\cache' }
    $build = [IO.Path]::GetFullPath([IO.Path]::Combine($script:Project, $Cache)).TrimEnd('\')
    $dist = Join-Path $script:Project 'dist'
    $output = Join-Path $dist 'Installation'
    if ($build -ieq $script:Project -or $build -ieq $dist -or
        $build.StartsWith($dist + '\', [StringComparison]::OrdinalIgnoreCase)) {
        throw (Get-Text 'The CMake cache must be separate from the source root and the dist folder.')
    }
    [pscustomobject]@{ Build = $build; Output = $output }
}
function Get-BuildTools {
    if (!(Test-Path -LiteralPath (Join-Path $script:Project 'CMakeLists.txt') -PathType Leaf)) {
        throw (Get-Text 'This action requires the source folder.')
    }
    $command = Get-Command cmake.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    $cmake = if ($command) { $command.Source } else {
        $paths = foreach ($base in @($env:ProgramFiles, ${env:ProgramFiles(x86)})) {
            if (!$base) { continue }
            Join-Path $base 'CMake\bin\cmake.exe'
            foreach ($year in '18','2026','2022','2019') {
                foreach ($edition in 'Community','Professional','Enterprise','BuildTools') {
                    Join-Path $base "Microsoft Visual Studio\$year\$edition\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
                }
            }
        }
        $paths | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
    }
    if (!$cmake) { throw (Get-Text 'CMake not found. Install CMake and Visual Studio C++ x64 with the Windows SDK.') }
    $paths = Get-BuildPaths $BuildDirectory
    [pscustomobject]@{ CMake = $cmake; CTest = Join-Path (Split-Path -Parent $cmake) 'ctest.exe'
        Build = $paths.Build; Output = $paths.Output }
}
function Invoke-Checked($Program, [string[]]$Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw ((Get-Text '{0}: exit code {1}.') -f $Program, $LASTEXITCODE) }
}
function Get-PayloadHash([string]$Path) {
    # Get-FileHash -LiteralPath (PowerShell 5.1) skips reading the file under -WhatIf.
    $stream = [IO.File]::OpenRead($Path)
    try { (Get-FileHash -InputStream $stream -Algorithm SHA256).Hash }
    finally { $stream.Dispose() }
}
function Get-MissingPayload($Package) {
    @($script:Required | Where-Object { !(Test-Path -LiteralPath (Join-Path $Package $_) -PathType Leaf) })
}
function Get-PayloadDirectory {
    if (Test-Path -LiteralPath (Join-Path $script:Project 'CMakeLists.txt') -PathType Leaf) { return Join-Path $script:Project 'dist\Installation' }
    $script:Project
}
function Get-PayloadLocales($Package) {
    $folder = Join-Path $Package 'locales'
    if (!(Test-Path -LiteralPath $folder -PathType Container)) { return }
    Get-ChildItem -LiteralPath $folder -Filter '*.po' -File | ForEach-Object { "locales\$($_.Name)" } |
        Where-Object { $_ -match $script:LocalePattern }
}
function Get-Payload($Package) {
    $missing = @(Get-MissingPayload $Package)
    if ($missing.Count) {
        $unbuilt = $Package -ieq (Join-Path $script:Project 'dist\Installation') -and (Test-Path -LiteralPath (Join-Path $script:Project 'CMakeLists.txt') -PathType Leaf)
        $hint = if ($unbuilt) { Get-Text ' Build it with: MaximusAudio.ps1 Package' } else { '' }
        throw ((Get-Text 'Incomplete package: {0} missing in {1}. Use a complete dist\Installation folder.{2}') -f ($missing -join ', '), $Package, $hint)
    }
    foreach ($rel in $script:Required + $script:Optional + @(Get-PayloadLocales $Package)) {
        $source = Join-Path $Package $rel
        if (Test-Path -LiteralPath $source -PathType Leaf) { [pscustomobject]@{ File = $rel; Hash = Get-PayloadHash $source } }
    }
}
function Publish-Package($Tools) {
    $out = $Tools.Output
    $parent = Split-Path -Parent $out
    $suffix = [guid]::NewGuid().ToString('N')
    $stage = Join-Path $parent "Installation.stage-$suffix"
    $previous = Join-Path $parent "Installation.previous-$suffix"
    try {
        Invoke-Checked $Tools.CMake @('--install',$Tools.Build,'--config','Release','--component','Installation','--prefix',$stage)
        $null = @(Get-Payload $stage)
        if ([IO.Directory]::Exists($out)) { [IO.Directory]::Move($out, $previous) }
        try { [IO.Directory]::Move($stage, $out) } catch {
            if ([IO.Directory]::Exists($previous)) { [IO.Directory]::Move($previous, $out) }
            throw
        }
        if (Test-Path -LiteralPath (Join-Path $previous "install\Install-$script:LegacyProductName.ps1")) {
            Write-Host ((Get-Text 'Previous package kept for its uninstallation: {0}') -f $previous)
        } elseif ([IO.Directory]::Exists($previous)) { Remove-Item -LiteralPath $previous -Recurse -Force }
        Write-Host ((Get-Text 'Maximus Audio package: {0}') -f $out)
    } finally { if ([IO.Directory]::Exists($stage)) { Remove-Item -LiteralPath $stage -Recurse -Force } }
}
function Get-KitTool([string]$Name) {
    $roots = foreach ($key in 'HKLM:\SOFTWARE\Microsoft\Windows Kits\Installed Roots','HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows Kits\Installed Roots') {
        $value = Get-ItemProperty -LiteralPath $key -Name KitsRoot10 -ErrorAction SilentlyContinue
        if ($value) { $value.KitsRoot10 }
    }
    if (${env:ProgramFiles(x86)}) { $roots = @($roots) + (Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10') }
    foreach ($root in @($roots) | Select-Object -Unique) {
        $bin = Join-Path $root 'bin'
        if (!(Test-Path -LiteralPath $bin -PathType Container)) { continue }
        $tool = Get-ChildItem -LiteralPath $bin -Directory | Where-Object { $_.Name -match '^\d+(\.\d+){3}$' } |
            Sort-Object { [version]$_.Name } -Descending | ForEach-Object { Join-Path $_.FullName "x64\$Name" } |
            Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
        if ($tool) { return $tool }
    }
    throw ((Get-Text '{0} not found. Install the Windows SDK (MSIX tools).') -f $Name)
}
function Invoke-Quiet($Program, [string[]]$Arguments) {
    $output = & $Program @Arguments 2>&1
    if ($LASTEXITCODE -ne 0) { $output | Out-Host; throw ((Get-Text '{0}: exit code {1}.') -f $Program, $LASTEXITCODE) }
}
# Microsoft Store MSIX package: studio only (the APO comes from Install, or from a driver submitted to the Hardware Dev Center).
# The MSIX version is the product version of CMakeLists.txt, the single source of every version number.
function Get-ProjectVersion {
    $cmake = Join-Path $script:Project 'CMakeLists.txt'
    $match = [regex]::Match((Get-Content -Raw -Encoding UTF8 -LiteralPath $cmake), '(?m)^\s*project\(\s*MaximusAudio\s+VERSION\s+(\d+(?:\.\d+){3})\b')
    if (!$match.Success) { throw (Get-Text 'CMakeLists.txt: project(MaximusAudio VERSION a.b.c.d) not found.') }
    $match.Groups[1].Value
}
function Get-StoreSettings($Config, [bool]$Submission, [string]$Policy, [string]$ProductVersion) {
    $values = @{}
    foreach ($key in 'IdentityName','Publisher','PublisherDisplayName','PrivacyPolicyUrl','SigningThumbprint','TimestampUrl') {
        $values[$key] = if ($config.PSObject.Properties[$key]) { [string]$config.$key } else { '' }
    }
    $values.Version = $ProductVersion
    foreach ($key in 'IdentityName','Publisher','PublisherDisplayName') {
        if ([string]::IsNullOrWhiteSpace($values[$key])) { throw ((Get-Text 'packaging\store\Store.json: {0} is required.') -f $key) }
    }
    if ($values.IdentityName -notmatch '^[A-Za-z0-9.-]{3,50}$') { throw (Get-Text 'Store.json: IdentityName accepts 3 to 50 letters, digits, dots or hyphens.') }
    # MSIX uses four unsigned 16-bit parts; the Store reserves the revision.
    $version = $null
    if (![version]::TryParse($values.Version, [ref]$version) -or $version.ToString() -cne $values.Version -or
        $version.Major -lt 1 -or $version.Major -gt 65535 -or $version.Minor -gt 65535 -or
        $version.Build -gt 65535 -or $version.Revision -ne 0) {
        throw (Get-Text 'The product version must look like 1.0.0.0 with a zero revision to be an MSIX version.')
    }
    if ($values.Publisher -eq 'CN=Maximus Audio (signature locale)') {
        if ($Submission) { throw (Get-Text 'Submission requires a Partner Center identity, not the local test publisher.') }
        Write-Warning (Get-Text 'Store.json still holds the local test identity: this package is for a local trial only. Copy the Partner Center identity into it before submitting.')
    }
    if ($Submission -and ($values.PrivacyPolicyUrl -notmatch '^https://' -or
        ![uri]::IsWellFormedUriString($values.PrivacyPolicyUrl, [UriKind]::Absolute) -or
        !$Policy -or $Policy -match 'to be filled in')) {
        throw (Get-Text 'Submission requires a completed privacy policy and its public HTTPS URL in Store.json.')
    }
    $values
}
function Publish-StorePackage($Tools, $Values) {
    $source = Join-Path $script:Project 'packaging\store'
    $root = Join-Path $script:Project 'dist\Store'
    $stage = Join-Path $root 'stage'
    $priConfig = Join-Path $root 'priconfig.xml'
    if ((Test-Path -LiteralPath $stage) -or (Test-Path -LiteralPath $priConfig)) {
        throw (Get-Text 'Store staging files already exist. Check for an active build or use Cleanup.')
    }
    $null = New-Item -ItemType Directory -Path $stage
    Invoke-Checked $Tools.CMake @('--install',$Tools.Build,'--config','Release','--component','Store','--prefix',$stage)
    Invoke-Checked $script:PowerShell @('-NoProfile','-NonInteractive','-STA','-ExecutionPolicy','Bypass','-File',
        (Join-Path $PSScriptRoot 'New-MaximusAudioIcon.ps1'),'-StoreAssets',(Join-Path $stage 'Assets'))
    $manifest = Get-Content -Raw -Encoding UTF8 -LiteralPath (Join-Path $source 'Package.appxmanifest')
    foreach ($key in 'IdentityName','Publisher','PublisherDisplayName','Version') {
        $manifest = $manifest.Replace("{{$key}}", [Security.SecurityElement]::Escape($values[$key]))
    }
    if ($manifest -match '\{\{\w+\}\}') { throw ((Get-Text 'Package.appxmanifest: unknown token {0}.') -f $Matches[0]) }
    $manifestPath = Join-Path $stage 'AppxManifest.xml'
    [IO.File]::WriteAllText($manifestPath, $manifest, [Text.UTF8Encoding]::new($false))
    # Index the logos (scales and target sizes) and the manifest texts (Strings\<language>\Resources.resw,
    # en-US by default, fr-CA); the configuration stays outside the indexed folder.
    Copy-Item -LiteralPath (Join-Path $source 'Strings') -Destination $stage -Recurse
    $makepri = Get-KitTool 'makepri.exe'
    Invoke-Quiet $makepri @('createconfig','/cf',$priConfig,'/dq','en-US_fr-CA','/pv','10.0.0','/o')
    [xml]$pri = Get-Content -Raw -LiteralPath $priConfig
    $split = $pri.SelectSingleNode('/resources/packaging')
    if ($split) { $null = $split.ParentNode.RemoveChild($split) }
    $pri.Save($priConfig)
    Invoke-Quiet $makepri @('new','/pr',$stage,'/cf',$priConfig,'/mn',$manifestPath,'/of',(Join-Path $stage 'resources.pri'),'/o')
    Remove-Item -LiteralPath $priConfig -Force
    # The texts are compiled into resources.pri: the .resw files are not shipped.
    Remove-Item -LiteralPath (Join-Path $stage 'Strings') -Recurse -Force
    $msix = Join-Path $root ("MaximusAudio_{0}_x64.msix" -f $values.Version)
    $pending = Join-Path $root ("MaximusAudio_{0}_{1}.msix" -f $values.Version, [guid]::NewGuid().ToString('N'))
    $sign = @('-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-File',
        (Join-Path $PSScriptRoot 'Sign-MaximusAudio.ps1'),'-MsixPath',$pending,
        '-SignTool',(Get-KitTool 'signtool.exe'),'-Subject',$values.Publisher,
        '-CertificatePath',(Join-Path $root ("MaximusAudio_{0}_x64.cer" -f $values.Version)))
    if ($values.SigningThumbprint) { $sign += '-Thumbprint', $values.SigningThumbprint }
    if ($values.TimestampUrl) { $sign += '-TimestampUrl', $values.TimestampUrl }
    try {
        Invoke-Quiet (Get-KitTool 'makeappx.exe') @('pack','/d',$stage,'/p',$pending,'/no')
        Invoke-Checked $script:PowerShell $sign
        if ([IO.File]::Exists($msix)) { [IO.File]::Replace($pending, $msix, [NullString]::Value) }
        else { [IO.File]::Move($pending, $msix) }
    } finally { if ([IO.File]::Exists($pending)) { [IO.File]::Delete($pending) } }
    Remove-Item -LiteralPath $stage -Recurse -Force
    Write-Host ((Get-Text 'Microsoft Store package {0}: {1}') -f $values.Version, $msix)
}
function Invoke-Development {
    $t = Get-BuildTools
    if ($Action -eq 'StorePackage') {
        $source = Join-Path $script:Project 'packaging\store'
        $config = Get-Content -Raw -Encoding UTF8 -LiteralPath (Join-Path $source 'Store.json') | ConvertFrom-Json
        $policy = Get-Content -Raw -Encoding UTF8 -LiteralPath (Join-Path $source 'Privacy-Policy.md')
        $settings = Get-StoreSettings $config $ForSubmission $policy (Get-ProjectVersion)
        if ($ForSubmission -and (Select-String -LiteralPath (Join-Path $script:Project 'src\studio\OnlineServices.h') -SimpleMatch 'maximus-audio.example' -Quiet)) {
            throw (Get-Text 'Replace the example player domain with your own domain before submission.')
        }
    }
    if ($Action -in 'Build','Release','BuildEffectPack','StorePackage') {
        Invoke-Checked $t.CMake @('-S',$script:Project,'-B',$t.Build,'-A','x64','-DCMAKE_CONFIGURATION_TYPES:STRING=Release','-DMAXIMUS_BUILD_APO=ON','-DBUILD_TESTING=ON')
        Invoke-Checked $t.CMake @('--build',$t.Build,'--config','Release')
    }
    if ($Action -in 'Test','Release','BuildEffectPack','StorePackage') {
        Invoke-Checked $script:PowerShell @('-NoProfile','-NonInteractive','-ExecutionPolicy','RemoteSigned','-File',
            (Join-Path $script:Project 'tests\LifecycleTest.ps1'))
        Invoke-Checked $t.CTest @('--test-dir',$t.Build,'-C','Release','--no-tests=error','--output-on-failure')
    }
    if ($Action -in 'Package','Release','BuildEffectPack') { Publish-Package $t }
    if ($Action -eq 'StorePackage') { Publish-StorePackage $t $settings }
    if ($Action -eq 'BuildEffectPack') {
        Invoke-Checked $t.CMake @('--build',$t.Build,'--config','Release','--target','maximus_effect_pack')
        Write-Host ((Get-Text 'Windows effect pack: {0} (copied into {1}; Install uses it)') -f (Join-Path $script:Project 'dist\EffectPack'), (Join-Path $script:Project 'dist\Installation'))
    }
    if ($Action -in 'Package','Release','BuildEffectPack','StorePackage') { Write-Checksums }
}
# SHA-256 sums of every deliverable in dist, in sha256sum format (lowercase hash, two spaces, relative path
# with /, LF line ends), to verify a copied or downloaded package. Temporary folders are excluded.
function Write-Checksums {
    $dist = Join-Path $script:Project 'dist'
    $list = Join-Path $dist 'SHA256SUMS.txt'
    $names = [string[]]@(Get-ChildItem -LiteralPath $dist -File -Recurse | ForEach-Object {
        $_.FullName.Substring($dist.Length + 1).Replace('\', '/')
    } | Where-Object { $_ -ne 'SHA256SUMS.txt' -and $_ -notmatch '^(Installation\.(stage|previous)-[0-9a-f]{32}|Store/stage)/' })
    [Array]::Sort($names, [StringComparer]::Ordinal)
    $lines = foreach ($name in $names) {
        '{0}  {1}' -f (Get-PayloadHash (Join-Path $dist $name.Replace('/', '\'))).ToLowerInvariant(), $name
    }
    [IO.File]::WriteAllText($list, ((@($lines) | ForEach-Object { "$_`n" }) -join ''), [Text.UTF8Encoding]::new($false))
    Write-Host ((Get-Text 'SHA-256 checksums ({0} files): {1}') -f $names.Count, $list)
}
function Get-CleanupLastWriteTimeUtc([string]$Path) {
    $item = Get-Item -LiteralPath $Path -Force
    $latest = $item.LastWriteTimeUtc
    if (!$item.PSIsContainer -or ($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) { return $latest }
    $pending = [Collections.Generic.Stack[string]]::new()
    $pending.Push($item.FullName)
    while ($pending.Count) {
        foreach ($child in Get-ChildItem -LiteralPath $pending.Pop() -Force) {
            if ($child.Attributes -band [IO.FileAttributes]::ReparsePoint) { continue }
            if ($child.LastWriteTimeUtc -gt $latest) { $latest = $child.LastWriteTimeUtc }
            if ($child.PSIsContainer) { $pending.Push($child.FullName) }
        }
    }
    $latest
}
function Test-CleanupContents([string]$Path, [string]$Kind) {
    $installationFiles = $script:Required + $script:Optional + @(Get-PayloadLocales $script:Project)
    $storeFiles = @('MaximusAudio.exe','AppxManifest.xml','resources.pri') + $script:Notices
    $assetNames = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($logo in 'StoreLogo','Square44x44Logo','Square71x71Logo','Square150x150Logo','Wide310x150Logo','Square310x310Logo','SplashScreen') {
        foreach ($scale in 100,200) { $null = $assetNames.Add("$logo.scale-$scale.png") }
    }
    foreach ($target in 16,24,32,48,256) {
        foreach ($suffix in '','_altform-unplated') { $null = $assetNames.Add("Square44x44Logo.targetsize-$target$suffix.png") }
    }
    $pending = [Collections.Generic.Stack[string]]::new()
    $pending.Push($Path)
    while ($pending.Count) {
        foreach ($entry in Get-ChildItem -LiteralPath $pending.Pop() -Force) {
            if ($entry.Attributes -band [IO.FileAttributes]::ReparsePoint) { return $false }
            $relative = $entry.FullName.Substring($Path.Length + 1).Replace('/','\')
            if ($entry.PSIsContainer) {
                if ($Kind -eq 'installation-stage' -and $relative -ne 'locales') { return $false }
                if ($Kind -eq 'store-stage' -and $relative -notin 'Assets','Strings','Strings\en-US','Strings\fr-CA') { return $false }
                $pending.Push($entry.FullName)
                continue
            }
            if ($Kind -eq 'installation-stage') {
                if ($relative -notin $installationFiles) { return $false }
            } elseif ($Kind -eq 'store-stage') {
                if ($relative -notin $storeFiles -and
                    $relative -notmatch '^Strings\\(en-US|fr-CA)\\Resources\.resw$' -and
                    !($relative -match '^Assets\\(.+\.png)$' -and $assetNames.Contains($Matches[1]))) { return $false }
            } else { return $false }
        }
    }
    return $true
}
function Get-CleanupTargets {
    if (!(Test-Path -LiteralPath (Join-Path $script:Project 'CMakeLists.txt') -PathType Leaf)) {
        throw (Get-Text 'Cleanup is available only from the source folder.')
    }
    $dist = Join-Path $script:Project 'dist'
    if (![IO.Directory]::Exists($dist)) { return @() }
    $distItem = Get-Item -LiteralPath $dist -Force
    if ($distItem.Attributes -band [IO.FileAttributes]::ReparsePoint) {
        throw (Get-Text 'Cleanup will not follow a link at the dist folder.')
    }
    $candidates = @(
        Get-ChildItem -LiteralPath $dist -Directory -Force |
            Where-Object { $_.Name -match '^Installation\.stage-[0-9a-f]{32}$' } |
            ForEach-Object { [pscustomobject]@{ Path = $_.FullName; Kind = 'installation-stage' } }
    )
    $store = Join-Path $dist 'Store'
    if ([IO.Directory]::Exists($store)) {
        $storeItem = Get-Item -LiteralPath $store -Force
        if (($storeItem.Attributes -band [IO.FileAttributes]::ReparsePoint) -eq 0) {
            foreach ($relative in 'stage','priconfig.xml') {
                $path = Join-Path $store $relative
                if (Test-Path -LiteralPath $path) {
                    $item = Get-Item -LiteralPath $path -Force
                    if (($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -eq 0) {
                        $candidates += [pscustomobject]@{ Path = $item.FullName; Kind = "store-$relative" }
                    }
                }
            }
        }
    }
    $cutoff = [DateTime]::UtcNow.AddHours(-24)
    @(
        foreach ($candidate in $candidates) {
            $item = Get-Item -LiteralPath $candidate.Path -Force
            if (($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -eq 0 -and
                (Get-CleanupLastWriteTimeUtc $item.FullName) -lt $cutoff -and
                (($candidate.Kind -eq 'store-priconfig.xml' -and !$item.PSIsContainer) -or
                    ($item.PSIsContainer -and (Test-CleanupContents $item.FullName $candidate.Kind)))) {
                [pscustomobject]@{ Path = $item.FullName; Kind = $candidate.Kind }
            }
        }
    )
}
function Remove-CleanupEntry([string]$Path) {
    $item = Get-Item -LiteralPath $Path -Force
    if ($item.PSIsContainer) {
        if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) {
            [IO.Directory]::Delete($item.FullName)
            return
        }
        foreach ($child in Get-ChildItem -LiteralPath $item.FullName -Force) {
            Remove-CleanupEntry $child.FullName
        }
        [IO.Directory]::Delete($item.FullName, $false)
    } else {
        [IO.File]::Delete($item.FullName)
    }
}
function Remove-CleanupTarget($Target) {
    $dist = [IO.Path]::GetFullPath((Join-Path $script:Project 'dist')).TrimEnd('\')
    $distItem = Get-Item -LiteralPath $dist -Force
    if ($distItem.Attributes -band [IO.FileAttributes]::ReparsePoint) {
        throw (Get-Text 'Cleanup will not follow a link at the dist folder.')
    }
    $path = [IO.Path]::GetFullPath($Target.Path)
    if (!$path.StartsWith($dist + '\', [StringComparison]::OrdinalIgnoreCase)) {
        throw (Get-Text 'Cleanup target is outside the approved dist folder.')
    }
    $relative = $path.Substring($dist.Length + 1)
    if ($relative -notmatch '^(Installation\.stage-[0-9a-f]{32}|Store\\stage|Store\\priconfig\.xml)$') {
        throw (Get-Text 'Cleanup target is not a recognized staging path.')
    }
    if ($relative.StartsWith('Store\', [StringComparison]::OrdinalIgnoreCase)) {
        $store = Get-Item -LiteralPath (Join-Path $dist 'Store') -Force
        if ($store.Attributes -band [IO.FileAttributes]::ReparsePoint) {
            throw (Get-Text 'Cleanup will not follow a link at the Store folder.')
        }
    }
    $item = Get-Item -LiteralPath $path -Force
    $kind = if ($relative -eq 'Store\stage') { 'store-stage' } else { 'installation-stage' }
    if (($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -or
        ($relative -eq 'Store\priconfig.xml' -and $item.PSIsContainer) -or
        ($relative -ne 'Store\priconfig.xml' -and (!$item.PSIsContainer -or !(Test-CleanupContents $path $kind)))) {
        throw (Get-Text 'Cleanup target is not a recognized staging path.')
    }
    $cutoff = [DateTime]::UtcNow.AddHours(-24)
    if ((Get-CleanupLastWriteTimeUtc $path) -ge $cutoff) {
        Write-Warning ((Get-Text 'Skipping a staging path changed in the last 24 hours: {0}') -f $path)
        return $false
    }
    Remove-CleanupEntry $path
    $true
}
function Invoke-Cleanup($Apply, $Caller) {
    $targets = @(Get-CleanupTargets)
    if (!$targets.Count) { Write-Host (Get-Text 'No stale staging paths found.'); return }
    if (!$Apply) {
        Write-Host (Get-Text 'Cleanup preview only; paths older than 24 hours:')
        foreach ($target in $targets) { Write-Host "  $($target.Path)" }
        Write-Host (Get-Text 'Use -ApplyCleanup to remove only these recognized staging paths.')
        return
    }
    foreach ($target in $targets) {
        if ($Caller.ShouldProcess($target.Path, (Get-Text 'Remove stale staging output'))) {
            if (Remove-CleanupTarget $target) {
                Write-Host ((Get-Text 'Removed stale staging path: {0}') -f $target.Path)
            }
        }
    }
}
function Read-State {
    if (!(Test-Path -LiteralPath $script:Backup -PathType Leaf)) { return }
    $s = Get-Content -Raw -Encoding UTF8 -LiteralPath $script:Backup | ConvertFrom-Json
    if ($s.Version -ne 1 -or $s.Phase -notin 'Installing','Changing','Ready','Removing') {
        throw ((Get-Text 'Unrecognized backup; keep {0}.') -f $script:Backup)
    }
    if (!$s.PSObject.Properties['App']) { $s | Add-Member NoteProperty App @() }
    if ($s.PSObject.Properties['LabPack'] -and $s.LabPack) {
        throw (Get-Text "Lab ROOT pack from a previous version: uninstall it with that version's manager.")
    }
    if ($s.PSObject.Properties['VirtualOutput']) {
        if ($s.VirtualOutput -and @($s.VirtualOutput.Packages).Count) {
            throw (Get-Text "Virtual audio device from a previous version: uninstall it with that version's manager.")
        }
        $s.PSObject.Properties.Remove('VirtualOutput')
    }
    $entry = if ($s.PSObject.Properties['EffectPack']) { $s.EffectPack }
    if ($entry -and !$entry.PSObject.Properties['Packages']) { throw ((Get-Text 'Unrecognized EffectPack journal; keep {0}.') -f $script:Backup) }
    # Windows PowerShell 5.1 serialized an empty pipeline result as {}.
    if ($s.Trust -is [pscustomobject] -and @($s.Trust.PSObject.Properties).Count -eq 0) { $s.Trust = $null }
    foreach ($f in $s.Files) {
        if (($f.File -notin $script:JournalFiles -and $f.File -notmatch $script:LocalePattern) -or $f.Hash -notmatch '^[A-F0-9]{64}$') {
            throw (Get-Text 'Unrecognized package inventory.')
        }
    }
    return $s
}
function Save-State($State) {
    $bytes = [Text.UTF8Encoding]::new($false).GetBytes((ConvertTo-Json -InputObject $State -Depth 12))
    $new = "$script:Backup.$([guid]::NewGuid().ToString('N'))"
    try {
        $stream = [IO.File]::Open($new, 'CreateNew', 'Write', 'None')
        try { $stream.Write($bytes, 0, $bytes.Length); $stream.Flush($true) } finally { $stream.Dispose() }
        if ([IO.File]::Exists($script:Backup)) { [IO.File]::Replace($new, $script:Backup, [NullString]::Value) }
        else { [IO.File]::Move($new, $script:Backup) }
    } finally { if ([IO.File]::Exists($new)) { [IO.File]::Delete($new) } }
}
function Test-HasApo($Endpoint) {
    foreach ($n in 1,2,5,6,7,13,14,15) {
        $snap = Get-FxValue $Endpoint.Values "$script:FxClass$n"
        if ($snap.Value -contains $script:Clsid) { return $true }
    }
    return $false
}
function Get-FlowText([string]$Flow) {
    switch ($Flow) {
        'Render' { Get-Text 'Render' }
        'Capture' { Get-Text 'Capture' }
        default { $Flow }
    }
}
function Get-BooleanText([bool]$Value) {
    if ($Value) { Get-Text 'True' } else { Get-Text 'False' }
}
function Get-Conflicts($Root, $Endpoints, $State) {
    $legacy = $script:LegacyProductName
    $data = Join-Path ([Environment]::GetFolderPath('CommonApplicationData')) $legacy
    foreach ($p in @((Join-Path ([Environment]::GetFolderPath('ProgramFiles')) $legacy),
        (Join-Path $data 'backup.json'), (Join-Path $data 'certificate.json'))) {
        if (Test-Path -LiteralPath $p) { $p }
    }
    if (Test-Key $Root "SOFTWARE\$legacy") { "HKLM\SOFTWARE\$legacy" }
    if (Test-Key $Root "$script:UninstallKeys\$legacy") { "HKLM\$script:UninstallKeys\$legacy" }
    if ((Test-Key $Root $script:AppKey) -and (!$State -or !$State.App)) { (Get-Text 'Installed apps entry without backup: HKLM\{0}') -f $script:AppKey }
    if ((Read-PathValue $Root $script:RunKey $legacy).Kind -ne 'Absent') { (Get-Text '{0} automatic startup') -f $legacy }
    $server = (Read-PathValue $Root "$script:ComKey\InprocServer32" '').Value
    if ((Test-Key $Root $script:ComKey) -or (Test-Key $Root $script:ApoKey)) {
        if (!$State -or $server -ine $script:Dll) { (Get-Text 'CLSID registration {0} ({1})') -f $script:Clsid, $server }
    }
    if (!$State) {
        if (Test-Path -LiteralPath $script:HomeDir) { (Get-Text 'Folder without backup: {0}') -f $script:HomeDir }
        if (Test-Key $Root $script:Settings) { (Get-Text 'HKLM\{0} without backup') -f $script:Settings }
        if ((Read-PathValue $Root $script:RunKey 'MaximusAudio').Kind -ne 'Absent') { Get-Text 'MaximusAudio automatic startup without backup' }
    }
    $owned = @{}
    if ($State) {
        foreach ($r in @($State.Records) + @($State.Pending)) { $owned["$($r.Flow):$($r.Id)"] = $r.Edits[-1].Name }
    }
    foreach ($e in $Endpoints) {
        foreach ($n in 1,2,5,6,7,13,14,15) {
            $name = "$script:FxClass$n"
            if ((Get-FxValue $e.Values $name).Value -contains $script:Clsid -and $owned["$($e.Flow):$($e.Id)"] -ne $name) {
                (Get-Text 'Unmanaged APO: {0} {1}, slot {2}') -f (Get-FlowText $e.Flow), $e.Id, $n
            }
        }
    }
}
function Select-OneEndpoint($List, $Label, [string]$Selector, [switch]$Optional) {
    $list = @($List)
    if ($Selector) {
        $guid = [guid]::Empty
        $isGuid = [guid]::TryParse($Selector, [ref]$guid)
        $found = @($list | Where-Object {
            if ($isGuid) { [guid]$_.Id -eq $guid } else { $_.Name -and $_.Name.IndexOf($Selector, [StringComparison]::OrdinalIgnoreCase) -ge 0 }
        })
        if ($found.Count -ne 1) { throw ((Get-Text "Selection '{0}' ({1}): {2} active matches. Use the GUID shown by Status.") -f $Selector, $Label, $found.Count) }
        return $found[0]
    }
    if (!$list.Count -and $Optional) { return }
    if (!$list.Count) { throw ((Get-Text 'No active device: {0}.') -f $Label) }
    Write-Host ((Get-Text "`n{0}:") -f $Label)
    for ($i = 0; $i -lt $list.Count; $i++) { Write-Host (" {0}. {1} {2}" -f ($i+1),$list[$i].Name,$list[$i].Id) }
    $hint = if ($Optional) { Get-Text 'Number, or Enter to skip' } else { Get-Text 'Number' }
    $value = Read-Host $hint
    if (!$value -and $Optional) { return }
    $i = 0
    if (![int]::TryParse($value, [ref]$i) -or $i -lt 1 -or $i -gt $list.Count) { throw ((Get-Text 'Invalid {0} selection.') -f $Label) }
    return $list[$i-1]
}
function Select-Targets($Endpoints) {
    $render = @($Endpoints | Where-Object { $_.Active -and $_.InstanceId -and $_.Flow -eq 'Render' })
    $capture = @($Endpoints | Where-Object { $_.Active -and $_.InstanceId -and $_.Flow -eq 'Capture' })
    if ($All) {
        if (!$render.Count) { throw (Get-Text 'No active output.') }
        $render
    } elseif ($Device) { Select-OneEndpoint $render (Get-Text 'Output device') $Device }
    if ($CaptureDevice) { Select-OneEndpoint $capture (Get-Text 'Microphone') $CaptureDevice }
    if (!$All -and !$Device -and !$CaptureDevice) {
        Select-OneEndpoint $render (Get-Text 'Output (optional)') '' -Optional
        Select-OneEndpoint $capture (Get-Text 'Microphone (optional, SFX)') '' -Optional
    }
}
function Write-Components($Package) {
    $missing = @(Get-MissingPayload $Package)
    $present = @($script:Optional | Where-Object { Test-Path -LiteralPath (Join-Path $Package $_) -PathType Leaf })
    $completeness = if ($missing.Count) { (Get-Text 'missing: {0}') -f ($missing -join ', ') } else { Get-Text 'complete' }
    $optional = if ($present.Count) { $present -join ', ' } else { Get-Text 'none' }
    Write-Host ((Get-Text 'Package: {0}; {1}; optional files: {2}') -f $Package, $completeness, $optional)
    $languages = @(Get-PayloadLocales $Package | ForEach-Object { [IO.Path]::GetFileNameWithoutExtension($_) })
    Write-Host ((Get-Text 'Languages: {0}') -f $(if ($languages.Count) { $languages -join ', ' } else { Get-Text 'none' }))
    $pack = Find-PackDirectory (Get-PackSpec)
    $partial = $pack.Searched | Where-Object Partial | Select-Object -First 1
    $found = if ($pack.Path) { (Get-Text '{0}; complete') -f $pack.Path }
        elseif ($partial) { (Get-Text '{0}; missing: {1}') -f $partial.Path, ($partial.Missing -join ', ') }
        else { (Get-Text 'not found (searched: {0})') -f ($pack.Searched.Path -join '; ') }
    Write-Host ((Get-Text 'Effect pack: {0}') -f $found)
}
function Write-Status($Root, $State, $Endpoints, $Conflicts, $Package) {
    if ($State) {
        $phase = switch ($State.Phase) {
            'Installing' { Get-Text 'Installing' }
            'Changing' { Get-Text 'Changing' }
            'Ready' { Get-Text 'Ready' }
            'Removing' { Get-Text 'Removing' }
            default { $State.Phase }
        }
        Write-Host ((Get-Text 'Maximus Audio: {0}; backup: {1}') -f $phase, $script:Backup)
    } else { Write-Host (Get-Text 'Maximus Audio: no managed installation.') }
    if ($Package) { Write-Components $Package }
    $spec = Get-PackSpec
    $installed = $State -and $State.PSObject.Properties[$spec.Key] -and $State.($spec.Key)
    $studioOnly = $State -and $State.Phase -eq 'Ready' -and !@($State.Records).Count
    $node = $null
    $unavailable = $script:PnpError
    # WMI is queried only to match an installed state with its PnP instance, and not again after a failure.
    if (!$unavailable -and ($installed -or $studioOnly)) {
        try { $node = Get-PackNode $spec } catch {
            $unavailable = $_.Exception.Message
            Write-Warning ((Get-Text 'PnP state of the effect pack unavailable: {0}') -f $unavailable)
        }
    }
    if ($installed) {
        $published = ($State.($spec.Key).Packages | ForEach-Object Published) -join ', '
        $instance = if ($unavailable) { Get-Text 'unknown' }
            elseif ($node) { "$($node.DeviceID) ; $($node.PNPClass) ; code=$($node.ConfigManagerErrorCode)" }
            else { Get-Text 'absent' }
        Write-Host ((Get-Text '{0}: {1}; instance: {2}') -f $spec.Label, $published, $instance)
    } elseif ($studioOnly -and !$unavailable -and !$node) {
        Write-Host (Get-Text 'Studio only: the Maximus Audio effect pack is not installed. Run Install on Windows 11 24H2 or later.')
    }
    foreach ($pack in @(Get-RegisteredEffectPacks)) {
        Write-Host ((Get-Text 'Pack registered with the audio service: {0}; {1}; state={2}') -f $pack.Id, $pack.Device, $pack.State)
    }
    Write-Host ((Get-Text 'Program: {0}; present={1}') -f $script:Tray, (Get-BooleanText ([IO.File]::Exists($script:Tray))))
    if ([IO.File]::Exists($script:Dll)) {
        $signature = Get-AuthenticodeSignature -LiteralPath $script:Dll
        Write-Host ((Get-Text 'APO: {0}; signature={1}') -f $script:Dll, (Get-SignatureText $signature.Status))
    } else { Write-Host ((Get-Text 'APO: {0}; absent') -f $script:Dll) }
    Write-Host ((Get-Text 'Automatic startup: {0}') -f (Read-PathValue $Root $script:RunKey 'MaximusAudio').Value)
    if (Test-Key $Root $script:AppKey) {
        $label = (Read-PathValue $Root $script:AppKey 'DisplayName').Value
        $version = (Read-PathValue $Root $script:AppKey 'DisplayVersion').Value
        $command = (Read-PathValue $Root $script:AppKey 'UninstallString').Value
        Write-Host ((Get-Text 'Installed apps (HKLM 64-bit): {0} {1}; {2}') -f $label, $version, $command)
    } else { Write-Host (Get-Text 'Installed apps (HKLM 64-bit): no entry.') }
    foreach ($e in $Endpoints) {
        Write-Host ((Get-Text '{0} | {1} | {2} | active={3} | APO attached={4} | effects disabled={5}') -f
            (Get-FlowText $e.Flow), $e.Name, $e.Id, (Get-BooleanText $e.Active),
            (Get-BooleanText (Test-HasApo $e)), (Get-BooleanText $e.EffectsDisabled))
        if ($e.InstanceId) { Write-Host ((Get-Text '    PnP instance: {0}') -f $e.InstanceId) }
    }
    if ($Conflicts.Count) { Write-Warning ((Get-Text 'Conflicts: {0}') -f ($Conflicts -join '; ')) }
}
function Assert-InstalledFile($Entry) {
    $path = Join-Path $script:HomeDir $Entry.File
    if ((Get-PayloadHash $path) -ne $Entry.Hash) {
        throw ((Get-Text 'Installed file modified: {0}. Restore the file from the original package before continuing.') -f $path)
    }
}
function Stop-InstalledTray {
    foreach ($p in @(Get-Process -Name MaximusAudio -ErrorAction SilentlyContinue)) {
        if ($p.Path -ieq $script:Tray) {
            Stop-Process -Id $p.Id -Force
            if (!$p.WaitForExit(5000)) { throw ((Get-Text 'MaximusAudio.exe is still running ({0}).') -f $p.Id) }
        }
    }
}
function Start-InstalledTray {
    try {
        Start-Process -FilePath (Join-Path ([Environment]::GetFolderPath('Windows')) 'explorer.exe') -ArgumentList ('"' + $script:Tray + '"')
    } catch { Write-Warning ((Get-Text 'Start the app from {0}.') -f $script:Tray) }
}
function Set-Startup($Root, [switch]$Remove) {
    $key = $Root.OpenSubKey($script:RunKey, $true)
    if (!$key) {
        if ($Remove) { return }
        $key = $Root.CreateSubKey($script:RunKey)
    }
    try {
        $expected = New-Snapshot 'String' ('"' + $script:Tray + '"')
        $current = Read-Value $key 'MaximusAudio'
        if ($Remove) {
            if (Test-Snapshot $current $expected) { $key.DeleteValue('MaximusAudio') }
        } elseif ($current.Kind -eq 'Absent') { Write-Value $key 'MaximusAudio' $expected }
        else { throw (Get-Text 'The MaximusAudio automatic startup entry was modified.') }
    } finally { $key.Dispose() }
}
function Remove-OwnedPayload($Root, $State) {
    if ((Test-Key $Root $script:ComKey) -or (Test-Key $Root $script:ApoKey)) {
        if ((Read-PathValue $Root "$script:ComKey\InprocServer32" '').Value -ine $script:Dll) {
            throw (Get-Text 'Unrecognized COM server: unregistration refused.')
        }
        Assert-InstalledFile ($State.Files | Where-Object File -eq 'MaximusAPO.dll')
        Invoke-Registration -Unregister
    }
    Set-Startup $Root -Remove
    $Root.DeleteSubKeyTree($script:Settings, $false)
    Set-LocalTrust $State.Trust -Remove
    foreach ($f in $State.Files) {
        if ($f.File -in 'MaximusAudio.ps1','install\WindowsAudio.ps1') { continue }
        $path = Join-Path $script:HomeDir $f.File
        if ([IO.File]::Exists($path)) { [IO.File]::Delete($path) }
    }
    $locales = Join-Path $script:HomeDir 'locales'
    if ([IO.Directory]::Exists($locales) -and ![IO.Directory]::GetFileSystemEntries($locales).Length) { [IO.Directory]::Delete($locales) }
}
function Approve-ApoSigner($Trust) {
    if (!$Trust) { return }
    Set-LocalTrust $Trust
    if ((Get-AuthenticodeSignature -LiteralPath $script:Dll).Status -ne 'Valid') {
        throw (Get-Text 'APO signature still invalid after the certificate was trusted.')
    }
}
function Install-Payload($Root, $Package, $State) {
    foreach ($f in $State.Files) {
        $target = Join-Path $script:HomeDir $f.File
        $null = [IO.Directory]::CreateDirectory((Split-Path -Parent $target))
        [IO.File]::Copy((Join-Path $Package $f.File), $target, $false)
        Assert-InstalledFile $f
    }
    Approve-ApoSigner $State.Trust
    Invoke-Registration
    Initialize-Settings $Root
    Set-Startup $Root
}
function Remove-Journal($State) {
    # All operations including restarting audio finished; no further source file is loaded.
    if ($State.Files.File -contains 'install\WindowsAudio.ps1') {
        $support = Join-Path $script:HomeDir 'install'
        [IO.File]::Delete((Join-Path $support 'WindowsAudio.ps1'))
        if ([IO.Directory]::Exists($support) -and ![IO.Directory]::GetFileSystemEntries($support).Length) { [IO.Directory]::Delete($support) }
    }
    [IO.File]::Delete((Join-Path $script:HomeDir 'MaximusAudio.ps1'))
    [IO.File]::Delete($script:Backup)
    if (![IO.Directory]::GetFileSystemEntries($script:HomeDir).Length) { [IO.Directory]::Delete($script:HomeDir) }
}
function Invoke-WithAudioStopped($Endpoints, [scriptblock]$Operation) {
    if ($NoRestart) { & $Operation; return }
    # A capture-only change also restarts the entire render stack.
    $requests = @($Endpoints | Where-Object { $_.Flow -eq 'Render' -and $_.Active } |
        ForEach-Object { @{ Id = $_.Id.ToLowerInvariant(); Format = '' } })
    $formats = @(Invoke-SpatialSnapshot $requests)
    $running = @(Get-AudioServiceState)
    try { Stop-AudioStack $running; & $Operation }
    finally { try { Start-AudioStack $running } finally { $null = Invoke-SpatialSnapshot $formats } }
}
function Read-QualityCode($Package, $Id) {
    & (Join-Path $Package 'MaximusAudio.exe') --quality $Id | Out-Host
    return $LASTEXITCODE
}
function Confirm-TargetQuality($Package, $Endpoint, [switch]$Installed) {
    $prefix = if ($Endpoint.Flow -eq 'Render') { '{0.0.0.00000000}' } else { '{0.0.1.00000000}' }
    $id = "$prefix.$($Endpoint.Id)"
    Write-Host ((Get-Text 'Quality | {0} | {1}') -f $Endpoint.Name, $id)
    if ($KeepFormat) { Write-Host (Get-Text 'Windows format kept as requested; maximum not required.'); return }
    $code = Read-QualityCode $Package $id
    if ($code -eq 0) { return }
    $hint = if ($code -eq 3) { Get-Text 'The driver accepts a higher format in exclusive mode; check the shared mode choices.' }
            else { (Get-Text 'Driver capabilities not confirmed (code {0}).') -f $code }
    $uri = "ms-settings:sound-properties?endpointId=$id"
    if ($WhatIfPreference) { Write-Warning ((Get-Text '{0} Check the format before installing: {1}') -f $hint, $uri); return }
    if ($Pause -and (Read-Host ((Get-Text '{0} Open the Windows properties for this target (Y/N)') -f $hint)) -ieq (Get-Text 'Y')) {
        Start-Process -FilePath $uri
        $null = Read-Host (Get-Text 'Choose Format in Windows, then press Enter to check again')
        if ((Read-QualityCode $Package $id) -eq 0) { return }
    }
    $result = if ($Installed) { Get-Text 'Package installed and journaled, but final quality not confirmed.' }
              else { Get-Text 'Installation not performed.' }
    throw ((Get-Text '{0} {1} Open {2}, then run Install again; use -KeepFormat to explicitly accept the current format.') -f $hint, $result, $uri)
}
function Test-PackInstalled($State) {
    [bool]($State -and $State.PSObject.Properties['EffectPack'] -and $State.EffectPack)
}
# Plain Install puts the studio and the Windows effect pack in place; a device selector, -KeepFormat, -Slot or an
# existing attachment selects the compatibility attachment (APO attached to endpoints) instead, and -StudioOnly installs
# neither. Without a usable pack (Windows before 24H2, pack not built) Install falls back to the attachment.
function Get-InstallMode($Params, $State) {
    if ($StudioOnly) { return 'Studio' }
    if ($All -or $Device -or $CaptureDevice -or $KeepFormat -or $Params.ContainsKey('Slot') -or ($State -and @($State.Records).Count)) { return 'Attach' }
    if (Test-PackInstalled $State) { return 'Pack' }
    if ((Get-WindowsBuild) -lt 26100) {
        Write-Warning (Get-Text 'The Windows effect pack requires Windows 11 24H2 (26100) or later: using the compatibility attachment to audio devices.')
        return 'Attach'
    }
    $pack = Find-PackDirectory (Get-PackSpec)
    if (!$pack.Path) {
        Write-Warning ((Get-Text 'Effect pack not found (searched: {0}): using the compatibility attachment to audio devices. Run BuildEffectPack from the sources to install the pack.') -f ($pack.Searched.Path -join '; '))
        return 'Attach'
    }
    'Pack'
}
function Install-Audio($Root, $Package, $State, $Endpoints, $Caller, $Mode) {
    $attach = $Mode -eq 'Attach'
    if ($State -and $State.Phase -ne 'Ready') { throw (Get-Text 'Interrupted installation: complete Uninstall before trying again.') }
    $files = @(Get-Payload $Package)
    if ($State) {
        foreach ($f in $State.Files) { Assert-InstalledFile $f }
        $diff = @(Compare-Object @($State.Files) $files -Property File,Hash)
        if ($diff.Count) {
            throw (Get-Text 'Different package. Nothing was changed. Uninstall the current version, then run Install from the NEW package.')
        }
        if ((Read-PathValue $Root "$script:ComKey\InprocServer32" '').Value -ine $script:Dll -or !(Test-Key $Root $script:ApoKey)) {
            throw (Get-Text 'Incomplete COM installation: uninstall, then reinstall from the package.')
        }
        if (!$State.App -or !(Test-Key $Root $script:AppKey)) {
            throw (Get-Text 'Installed apps entry missing: uninstall, then reinstall from the package.')
        }
    }
    if ($State -and $Mode -eq 'Studio' -and @($State.Records).Count) {
        throw (Get-Text 'Uninstall the existing attachments before switching to studio only.')
    }
    if ($attach -and ((Test-PackInstalled $State) -or (Get-PackNode))) {
        throw (Get-Text 'PnP pack already configured: compatibility attachment refused to avoid double processing.')
    }
    $targets = @(if ($attach) { Select-Targets $Endpoints })
    if ($attach -and !$targets.Count) { throw (Get-Text 'No device selected; nothing will be changed.') }
    foreach ($e in $targets) { Confirm-TargetQuality $Package $e }
    $plans = @(foreach ($e in $targets) {
        if ($State) {
            $existing = @($State.Records | Where-Object { $_.Flow -eq $e.Flow -and $_.Id -eq $e.Id })
            if ($existing.Count) {
                if (!(Test-HasApo $e)) { throw ((Get-Text 'Attachment modified on {0}; uninstall, then reinstall.') -f $e.Id) }
                Write-Host ((Get-Text 'Already configured: {0}.') -f $e.Name)
                continue
            }
        }
        if ($e.EffectsDisabled) { Write-Warning ((Get-Text 'Audio enhancements disabled on {0}: Windows may ignore the APO.') -f $e.Name) }
        New-FxPlan $e $Slot
    })
    if (!$plans.Count -and ($attach -or $State)) {
        if ($Mode -eq 'Studio') { Write-Host (Get-Text 'Maximus Audio is already installed; nothing to change.') }
        return
    }
    if (!$WhatIfPreference) { foreach ($p in $plans) { Assert-FxAccess $Root $p } }
    $fresh = !$State
    $newTrust = $null
    if ($attach -and ($fresh -or !$State.Trust)) {
        $plan = Get-LocalTrustPlan $Package
        if ($plan) { $newTrust = $plan }
    }
    if ($fresh) {
        $version = [Diagnostics.FileVersionInfo]::GetVersionInfo((Join-Path $Package 'MaximusAudio.exe')).ProductVersion
        $State = [pscustomobject]@{ Version = 1; Phase = 'Installing'; Files = $files; Trust = $newTrust
            Records = @(); Pending = $plans; App = @(New-AppEntry $version) }
    } else { $State.Phase = 'Changing'; $State.Pending = $plans }
    $names = if ($Mode -eq 'Studio') { Get-Text 'studio only, no audio device attachment' }
        elseif ($Mode -eq 'Pack') { Get-Text 'studio and effect pack' }
        else { ($plans | ForEach-Object { "$(Get-FlowText $_.Flow) $($_.Name) [$($_.Slot)]" }) -join '; ' }
    if (!$Caller.ShouldProcess($names, (Get-Text 'Install Maximus Audio'))) { return }
    if ($fresh) { $null = [IO.Directory]::CreateDirectory($script:HomeDir) }
    elseif ($newTrust) { $State.Trust = $newTrust }
    Save-State $State
    $install = {
        $started = @()
        try {
            if ($fresh) { Install-Payload $Root $Package $State }
            elseif ($newTrust) { Approve-ApoSigner $newTrust }
            foreach ($p in $plans) { $started += $p; Install-FxPlan $Root $p }
            if ($fresh) { Register-AppEntry $Root $State.App }
        } catch {
            $failure = $_
            foreach ($p in $started) { Restore-FxPlan $Root $p }
            if ($fresh) { Remove-OwnedPayload $Root $State; Remove-AppEntry $Root $State.App; Remove-Journal $State }
            else {
                if ($newTrust) { Set-LocalTrust $newTrust -Remove; $State.Trust = $null }
                $State.Phase = 'Ready'; $State.Pending = @(); Save-State $State
            }
            throw $failure
        }
    }
    if (!$attach) { & $install } else { Invoke-WithAudioStopped $Endpoints $install }
    $State.Records = @($State.Records) + $plans
    $State.Pending = @()
    $State.Phase = 'Ready'
    Save-State $State
    if ($fresh) { Start-InstalledTray }
    if (!$KeepFormat) { foreach ($e in $targets) { Confirm-TargetQuality $Package $e -Installed } }
    if ($Mode -ne 'Pack') { Write-Host ((Get-Text 'Maximus Audio installed: {0}') -f $names) }
}
# The pack goes in after the studio, from its journal: if it fails, the studio stays installed and Install can be run again.
function Install-EffectPack($Caller) {
    $state = Read-State
    if (!$state) { return }
    if (Test-PackInstalled $state) {
        Write-Host (Get-Text 'Maximus Audio is already installed; nothing to change.')
        return
    }
    try { Install-PnpPack $state $Caller }
    catch { throw ((Get-Text 'The studio is installed but the effect pack is not: {0} Run Install again once the cause is fixed.') -f $_.Exception.Message) }
    if (Test-PackInstalled (Read-State)) { Write-Host ((Get-Text 'Maximus Audio installed: {0}') -f (Get-Text 'studio and effect pack')) }
}
function Uninstall-Audio($Root, $State, $Endpoints, $Caller) {
    if (!$State) { Write-Host (Get-Text 'Maximus Audio is already uninstalled.'); return }
    if (!$Caller.ShouldProcess($script:HomeDir, (Get-Text 'Restore devices and uninstall Maximus Audio'))) { return }
    $records = @($State.Records) + @($State.Pending)
    $State.Phase = 'Removing'
    Save-State $State
    Stop-InstalledTray
    $pack = $State.PSObject.Properties['EffectPack'] -and $State.EffectPack
    # audiodg releases the pack DLL before the driver store entry is removed.
    $remove = {
        Remove-PnpPack $State
        foreach ($r in $records) { Restore-FxPlan $Root $r }
        Remove-OwnedPayload $Root $State
    }
    if (!$records.Count -and !$pack) { & $remove } else { Invoke-WithAudioStopped $Endpoints $remove }
    Remove-AppEntry $Root $State.App
    Remove-Journal $State
    if ($script:RebootRequired) { Write-Warning (Get-Text 'Windows requires a restart to finish removing the pack.') }
    Write-Host (Get-Text 'Maximus Audio uninstalled. Third-party effects were kept.')
}
function Quote-Argument([string]$Value) {
    '"' + ([regex]::Replace(([regex]::Replace($Value, '(\\*)"', '$1$1\"')), '(\\+)$', '$1$1')) + '"'
}
function Get-ElevationArguments($Params, [bool]$Interactive) {
    $items = @('-NoProfile','-ExecutionPolicy','RemoteSigned','-File',$script:Tool,'-Action',$Action)
    foreach ($k in 'Device','CaptureDevice','Slot') {
        if ($Params.ContainsKey($k)) { $items += "-$k", [string]$Params[$k] }
    }
    if ($PackDirectory) { $items += '-PackDirectory', (Resolve-Path -LiteralPath $PackDirectory).ProviderPath }
    # From a console the elevated window stays open (-Pause); otherwise it would close before the result can be read.
    # An explicit -Pause:$false closes it without waiting.
    foreach ($k in 'All','StudioOnly','KeepFormat','NoRestart','Pause','Confirm') {
        $on = if ($Params.ContainsKey($k)) { [bool]$Params[$k] } else { $k -eq 'Pause' -and $Interactive }
        if ($on) { $items += "-$k" }
    }
    ($items | ForEach-Object { Quote-Argument $_ }) -join ' '
}
function Invoke-Elevated($Params) {
    $interactive = [Environment]::UserInteractive -and ![Console]::IsInputRedirected -and ![Console]::IsOutputRedirected
    $line = Get-ElevationArguments $Params $interactive
    try { $process = Start-Process -FilePath $script:PowerShell -Verb RunAs -ArgumentList $line -Wait -PassThru }
    catch {
        # 1223 (ERROR_CANCELLED): the User Account Control prompt was declined.
        $cause = $_.Exception.InnerException
        if ($cause -is [ComponentModel.Win32Exception] -and $cause.NativeErrorCode -eq 1223) {
            throw (Get-Text 'Administrator approval declined. Nothing was changed.')
        }
        throw
    }
    $script:HandedOff = $true
    if ($process.ExitCode -ne 0) {
        Write-Warning ((Get-Text 'The administrator session ended with code {0}: see its window.') -f $process.ExitCode)
    }
    return $process.ExitCode
}
# Audio devices. The registry is enough except to choose attachment targets (-Select) or to display the state: the PnP
# state (WMI, slow) is then queried only where it is needed, and its failure blocks neither Status (warning) nor actions
# without an audio target.
function Get-ActionEndpoints($Root, [switch]$Display, [switch]$Select) {
    if (!$Select -and !$Display) { return @(Get-AudioEndpoints $Root) }
    $script:PnpError = $null
    try { return @(Get-AudioEndpoints $Root -WithPnp) }
    catch {
        $script:PnpError = $_.Exception.Message
        if ($Select) {
            throw ((Get-Text 'Audio devices cannot be listed (WMI: {0}). Check the Windows Management Instrumentation service, or use Install -StudioOnly.') -f $script:PnpError)
        }
        Write-Warning ((Get-Text 'PnP state unavailable, showing the registry only: {0}') -f $script:PnpError)
        return @(Get-AudioEndpoints $Root)
    }
}
function Invoke-Lifecycle($Params, $Caller) {
    if ($ForSubmission -and $Action -ne 'StorePackage') { throw (Get-Text '-ForSubmission applies only to StorePackage.') }
    if ($ApplyCleanup -and $Action -ne 'Cleanup') { throw (Get-Text '-ApplyCleanup applies only to -Action Cleanup.') }
    if ($KeepFormat -and ($StudioOnly -or $Action -ne 'Install')) { throw (Get-Text '-KeepFormat applies only to Install audio targets.') }
    if ($PackDirectory -and $Action -notin 'Install','InstallEffectPack') { throw (Get-Text '-PackDirectory applies only to Install and InstallEffectPack.') }
    if ($Params.ContainsKey('BuildDirectory') -and $Action -notin 'Build','Test','Package','Release','BuildEffectPack','StorePackage') {
        throw (Get-Text '-BuildDirectory applies only to development actions.')
    }
    if ($StudioOnly -and ($Action -ne 'Install' -or $All -or $Device -or $CaptureDevice -or $Params.ContainsKey('Slot'))) {
        throw (Get-Text 'Use Install -StudioOnly without a device selector.')
    }
    if ($Action -ne 'Install' -and ($All -or $Device -or $CaptureDevice -or $Params.ContainsKey('Slot'))) {
        throw (Get-Text 'Device selectors apply only to Install.')
    }
    if ($All -and $Device) { throw (Get-Text 'Choose -Device or -All, not both.') }
    if ($Action -eq 'Cleanup') { Invoke-Cleanup $ApplyCleanup $Caller; return 0 }
    if ($Action -in 'Build','Test','Package','Release','BuildEffectPack','StorePackage') {
        if ($Caller.ShouldProcess($script:Project, $Action)) { Invoke-Development | Out-Host }
        return 0
    }
    if (![Environment]::Is64BitProcess) { throw (Get-Text 'Use 64-bit Windows PowerShell (System32 or Sysnative).') }
    $package = Get-PayloadDirectory
    $principal = [Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent())
    if ($Action -ne 'Status' -and !$WhatIfPreference -and !$principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        return Invoke-Elevated $Params
    }
    $mutex = $null
    $locked = $false
    try {
        if ($Action -ne 'Status' -and !$WhatIfPreference) {
            $mutex = [Threading.Mutex]::new($false, 'Global\MaximusAudio.Install')
            try { $locked = $mutex.WaitOne(0) } catch [Threading.AbandonedMutexException] { $locked = $true }
            if (!$locked) { throw (Get-Text 'Another Maximus Audio operation is in progress.') }
        }
        $root = [Microsoft.Win32.RegistryKey]::OpenBaseKey('LocalMachine','Registry64')
        try {
            $state = Read-State
            $mode = if ($Action -eq 'Install') { Get-InstallMode $Params $state }
            $endpoints = @(Get-ActionEndpoints $root -Display:($Action -eq 'Status') -Select:($mode -eq 'Attach'))
            $conflicts = @(Get-Conflicts $root $endpoints $state)
            if ($Action -eq 'Status') { Write-Status $root $state $endpoints $conflicts $package; return 0 }
            if ($conflicts.Count) {
                throw ((Get-Text 'Conflict or previous installation. Nothing was changed. {0}. For {1}, run .\install\Install-{1}.ps1 -Uninstall from its ORIGINAL package with its backup. For an orphaned MaximusAudio installation, restore its journal and the matching package. Do not remove the effects manually. Run Status again.') -f ($conflicts -join '; '), $script:LegacyProductName)
            }
            if ($Action -eq 'InstallEffectPack') { Install-PnpPack $state $Caller }
            elseif ($Action -eq 'Install') {
                Install-Audio $root $package $state $endpoints $Caller $mode
                if ($mode -eq 'Pack') { Install-EffectPack $Caller }
            }
            else { Uninstall-Audio $root $state $endpoints $Caller }
            if ($Pause -and !$WhatIfPreference) {
                try {
                    $current = Read-State; $live = @(Get-ActionEndpoints $root -Display)
                    Write-Status $root $current $live @(Get-Conflicts $root $live $current)
                } catch { Write-Warning ((Get-Text 'Final state unavailable: {0}') -f $_.Exception.Message) }
            }
            return 0
        } finally { $root.Dispose() }
    } finally {
        if ($locked) { $mutex.ReleaseMutex() }
        if ($mutex) { $mutex.Dispose() }
    }
}

# CMake inlines these definitions into the standalone manager before signing.
. (Join-Path $PSScriptRoot 'WindowsAudio.ps1')
if ($MyInvocation.InvocationName -eq '.') { return }
$code = 1
try {
    if ($Status) {
        if ($Action -ne 'Install') { throw (Get-Text 'Use -Action Status.') }
        $Action = 'Status'
    }
    if ($Action -in 'Install','InstallEffectPack','Uninstall','Status') {
        if ($PSVersionTable.PSEdition -eq 'Desktop') {
            Import-Module (Join-Path $PSHOME 'Modules\Microsoft.PowerShell.Security\Microsoft.PowerShell.Security.psd1')
            # Under -WhatIf, auto-loading CimCmdlets would print the creation of each of its aliases.
            if ($WhatIfPreference) {
                $WhatIfPreference = $false
                try { Import-Module (Join-Path $PSHOME 'Modules\CimCmdlets\CimCmdlets.psd1') } finally { $WhatIfPreference = $true }
            }
        }
    }
    $code = Invoke-Lifecycle $PSBoundParameters $PSCmdlet
} catch { [Console]::Error.WriteLine(((Get-Text 'Maximus Audio: {0}') -f $_.Exception.Message)) }
finally { if ($Pause -and !$script:HandedOff) { [void](Read-Host (Get-Text 'Press Enter to close')) } }
exit $code
