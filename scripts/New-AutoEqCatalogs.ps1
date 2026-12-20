# Supply the current and 2.0.0 AutoEq checkouts pinned in THIRD-PARTY-NOTICES.txt.
param([Parameter(Mandatory)][string]$AutoEqRoot, [Parameter(Mandatory)][string]$LegacyRoot)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'UiLanguage.ps1')
$resources = Join-Path $PSScriptRoot '..\resources'
$utf8 = [Text.UTF8Encoding]::new($false)
$names = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
$presets = [Collections.Generic.List[string]]::new()
$recommended = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
$results = Join-Path $AutoEqRoot 'results'
foreach ($line in [IO.File]::ReadLines((Join-Path $results 'README.md'))) {
    if ($line -cmatch '^- \[.+\]\(\./(.+)\)$') { [void]$recommended.Add($Matches[1]) }
}
foreach ($legacy in $false, $true) {
    $index = if ($legacy) { Join-Path $LegacyRoot 'results\README.md' } else { Join-Path $results 'INDEX.md' }
    foreach ($line in [IO.File]::ReadLines($index)) {
        if (!$line.StartsWith('- [')) { continue }
        if ($line -cnotmatch '^- \[([^\t]+)\]\(\./(.+)\)(?: by .+)?$') { throw ((Get-Text 'Invalid index entry: {0}') -f $line) }
        $name = $Matches[1]
        $url = $Matches[2]
        $parts = [Uri]::UnescapeDataString($url).Split('/')
        if ($parts.Count -ne 3 -or $parts -contains '..') { throw ((Get-Text 'Invalid model path: {0}') -f $url) }
        # Do not bring back Reference Audio Analyzer (removed upstream for quality), or unidentified models.
        if ($legacy -and ($parts[0] -eq 'referenceaudioanalyzer' -or $name -eq 'Beats by Dr' -or $names.Contains($name))) { continue }
        [void]$names.Add($name)
        $source = $parts[0] + ' / ' + $parts[1]
        $label = if ($legacy) { "$name [AutoEq 2.0]" } elseif ($recommended.Contains($url)) { $name } else { "$name [$source]" }
        $path = Join-Path ([IO.Path]::GetDirectoryName($index)) (($parts -join '\') + '\' + $parts[-1] + ' ParametricEQ.txt')
        $lines = [IO.File]::ReadAllLines($path)
        if ($lines.Count -lt 2 -or $lines.Count -gt 17 -or $lines[0] -cnotmatch '^Preamp: -?\d+(\.\d+)? dB$' -or
            ($lines[1..($lines.Count - 1)] -cnotmatch '^Filter \d+: ON (PK|[LH]SC?) Fc \d+ Hz Gain -?\d+(\.\d+)? dB Q \d+(\.\d+)?$')) {
            throw ((Get-Text 'Unsupported preset: {0}') -f $path)
        }
        $presets.Add("$label`t$source`t$($lines -join "`t")")
    }
}
$presets.Sort([StringComparer]::OrdinalIgnoreCase)
$targets = [Collections.Generic.List[string]]::new()
foreach ($file in (Get-ChildItem -LiteralPath (Join-Path $AutoEqRoot 'targets') -Filter '*.csv' | Sort-Object Name)) {
    # The comparison table duplicates individual Harman targets. Deltas transform between rigs and are not targets.
    if ($file.BaseName -in 'All Harman Targets','711 5128 delta','Innerfidelity transformation 2016 to 2017') { continue }
    $lines = [IO.File]::ReadAllLines($file.FullName)
    $column = switch ($lines[0]) {
        'frequency,raw,error,target' { 3 }
        'frequency,raw' { 1 }
        '* Freq(Hz), SPL(dB)' { 1 }
        default { throw ((Get-Text 'Unknown target columns in {0}') -f $file) }
    }
    $points = foreach ($row in $lines[1..($lines.Count - 1)]) {
        if (!$row.Trim()) { continue }
        $parts = $row.Split(',')
        $hz = $parts[0].Trim()
        $db = $parts[$column].Trim()
        if ($hz -notmatch '^\d+(\.\d+)?$' -or $db -notmatch '^-?\d+(\.\d+)?$') { throw ((Get-Text 'Invalid frequency/level in {0}') -f $file) }
        "$hz,$db"
    }
    $targets.Add("$($file.BaseName)`t$($points -join "`t")")
}
if ($recommended.Count -lt 6000 -or $presets.Count -lt 8800 -or $targets.Count -lt 58) { throw (Get-Text 'Incomplete AutoEq checkout') }
[IO.File]::WriteAllText((Join-Path $resources 'HeadphonePresets.tsv'), ($presets -join "`n") + "`n", $utf8)
[IO.File]::WriteAllText((Join-Path $resources 'AutoEqTargets.tsv'), ($targets -join "`n") + "`n", $utf8)
Write-Output ((Get-Text '{0} presets; {1} model/variant names; {2} targets.') -f $presets.Count, $names.Count, $targets.Count)
