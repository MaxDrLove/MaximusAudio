# Shared by the manager and the build tools. English is the msgid of Get-Text.
$script:Catalog = $null
function Get-Text([string]$English) {
    $translated = $null
    if ($null -ne $script:Catalog -and $script:Catalog.TryGetValue($English, [ref]$translated)) { return $translated }
    $English
}
function ConvertFrom-PoString([string]$Text) {
    [regex]::Replace($Text, '\\(.)', {
        param($m)
        switch ($m.Groups[1].Value) { 'n' { "`n" } 't' { "`t" } 'r' { "`r" } default { $m.Groups[1].Value } }
    })
}
# English text -> translation of a gettext catalog; untranslated and fuzzy entries are left out.
function Read-Catalog([string]$Path) {
    $texts = [Collections.Generic.Dictionary[string,string]]::new([StringComparer]::Ordinal)
    $id = ''
    $text = ''
    $part = ''
    $fuzzy = $false
    foreach ($raw in @([IO.File]::ReadAllLines($Path, [Text.UTF8Encoding]::new($false))) + '') {
        $line = $raw.Trim()
        if ($line -match '^"(.*)"$') {
            if ($part -eq 'id') { $id += (ConvertFrom-PoString $Matches[1]) }
            elseif ($part -eq 'text') { $text += (ConvertFrom-PoString $Matches[1]) }
            continue
        }
        if ($part -eq 'text') {
            if ($id.Length -and $text.Length -and !$fuzzy) { $texts[$id] = $text }
            $id = ''; $text = ''; $part = ''; $fuzzy = $false
        }
        if ($line -match '^msgid\s+"(.*)"$') { $id = ConvertFrom-PoString $Matches[1]; $part = 'id' }
        elseif ($line -match '^msgstr\s+"(.*)"$') { $text = ConvertFrom-PoString $Matches[1]; $part = 'text' }
        elseif ($line -match '^#,.*fuzzy') { $fuzzy = $true }
    }
    return ,$texts
}
# Windows names Chinese by region (zh-HK) or by script (zh-Hant); the catalogs cover its two scripts.
function Get-ChineseTag([string]$Tag) {
    $parts = @($Tag -split '[-_]')
    if ($parts[0] -ine 'zh') { return }
    if ($parts -icontains 'Hans') { return 'zh-CN' }
    if (@($parts | Where-Object { $_ -in 'Hant','TW','HK','MO' }).Count) { return 'zh-TW' }
    'zh-CN'
}
# The available tag that matches a language tag: the same tag, else the same primary language (fr-CA -> fr).
function Find-UiTag([string]$Tag, [string[]]$Available) {
    $primary = ($Tag -split '[-_]')[0]
    if (!$primary) { return }
    foreach ($candidate in @($Tag, (Get-ChineseTag $Tag), $primary)) {
        if (!$candidate) { continue }
        $found = $Available | Where-Object { $_ -ieq $candidate } | Select-Object -First 1
        if ($found) { return $found }
    }
    $Available | Where-Object { ($_ -split '[-_]')[0] -ieq $primary } | Select-Object -First 1
}
# Tag of the catalog to use, or '' for English. $Choice is the stored value: en forces English, a tag forces that
# language, anything else (auto, unknown) follows the Windows display language $Culture.
function Get-UiLanguage([string]$Choice, [string]$Culture, [string[]]$Available) {
    if ($Choice -ieq 'en') { return '' }
    if ($Choice -and $Choice -ine 'auto') {
        $chosen = $Available | Where-Object { $_ -ieq $Choice } | Select-Object -First 1
        if ($chosen) { return $chosen }
    }
    $match = Find-UiTag $Culture $Available
    if ($match) { $match } else { '' }
}
function Get-StoredLanguage {
    try {
        $key = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey('Software\MaximusAudio')
        if ($key) { try { return [string]$key.GetValue('Language') } finally { $key.Dispose() } }
    } catch { Write-Verbose $_.Exception.Message }
    ''
}
function Initialize-UiLanguage([string]$Choice = (Get-StoredLanguage), [string]$Culture = $PSUICulture) {
    $script:Catalog = $null
    $folder = Join-Path $script:Project 'locales'
    if (!(Test-Path -LiteralPath $folder -PathType Container)) { return }
    $available = @(Get-ChildItem -LiteralPath $folder -Filter '*.po' -File | ForEach-Object { $_.BaseName })
    $tag = Get-UiLanguage $Choice $Culture $available
    if ($tag) { try { $script:Catalog = Read-Catalog (Join-Path $folder "$tag.po") } catch { Write-Verbose $_.Exception.Message } }
}
# Keep the raw signature status for checks; translate only the displayed value.
function Get-SignatureText([string]$Value) {
    switch ($Value) {
        'Valid' { Get-Text 'Valid' }
        'UnknownError' { Get-Text 'UnknownError' }
        'NotSigned' { Get-Text 'NotSigned' }
        'HashMismatch' { Get-Text 'HashMismatch' }
        'NotTrusted' { Get-Text 'NotTrusted' }
        'NotSupportedFileFormat' { Get-Text 'NotSupportedFileFormat' }
        'Incompatible' { Get-Text 'Incompatible' }
        default { $Value }
    }
}
# Source root (parent of scripts\); CMake replaces this line with $PSScriptRoot in the shipped script.
$script:Project = Split-Path -Parent $PSScriptRoot
Initialize-UiLanguage
