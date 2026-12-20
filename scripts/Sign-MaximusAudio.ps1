[CmdletBinding()]
param(
    [Parameter(Mandatory = $true, ParameterSetName = 'Files')]
    [string[]]$Path,
    [Parameter(Mandatory = $true, ParameterSetName = 'Package')]
    [string]$PackageDirectory,
    [Parameter(Mandatory = $true, ParameterSetName = 'Msix')]
    [string]$MsixPath,
    [Parameter(Mandatory = $true, ParameterSetName = 'Msix')]
    [string]$SignTool,
    [string]$CertificatePath,
    [string]$Thumbprint,
    [string]$TimestampUrl,
    [string]$Subject = 'CN=Maximus Audio (signature locale)'
)

# Without -Thumbprint, a local self-signed certificate is created once in Cert:\CurrentUser\My and reused.
# Its public part is exported to -CertificatePath; the installer adds it to the machine trust stores
# only if it exactly matches the signer of the DLL.
# With -MsixPath the certificate subject must be the manifest Publisher; the Store re-signs the
# submitted package with its own certificate.

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'UiLanguage.ps1')
$codeSigningOid = '1.3.6.1.5.5.7.3.3'

# When launched from PowerShell 7, powershell.exe inherits its PSModulePath and would load the PowerShell 7
# security module, whose Cert: provider has no -CodeSigningCert.
if ($PSVersionTable.PSEdition -ne 'Core') {
    Import-Module (Join-Path $PSHOME 'Modules\Microsoft.PowerShell.Security\Microsoft.PowerShell.Security.psd1')
}

function Test-SelfSigned([System.Security.Cryptography.X509Certificates.X509Certificate2]$Certificate) {
    return $Certificate.Subject -eq $Certificate.Issuer
}

function Test-ExpectedSignature($Signature, $Certificate) {
    if (!$Signature.SignerCertificate -or $Signature.SignerCertificate.Thumbprint -ne $Certificate.Thumbprint) { return $false }
    if ($Signature.Status -eq 'Valid') { return $true }
    # Windows PowerShell reports CERT_E_UNTRUSTEDROOT (0x800B0109) as UnknownError.
    # Accept only that cause for the local certificate, never HashMismatch or any other error.
    $untrustedRoot = [ComponentModel.Win32Exception]::new(-2146762487).Message
    return (Test-SelfSigned $Certificate) -and $Signature.StatusMessage.TrimEnd() -eq $untrustedRoot.TrimEnd()
}

function Get-SigningCertificate {
    if (-not [string]::IsNullOrWhiteSpace($Thumbprint)) {
        $wanted = ($Thumbprint -replace '[^0-9A-Fa-f]', '').ToUpperInvariant()
        foreach ($store in 'Cert:\CurrentUser\My', 'Cert:\LocalMachine\My') {
            $certificate = Get-ChildItem -LiteralPath $store | Where-Object { $_.Thumbprint -eq $wanted } |
                Select-Object -First 1
            if ($certificate) {
                if (-not $certificate.HasPrivateKey) { throw ((Get-Text 'Certificate {0} has no usable private key.') -f $wanted) }
                return $certificate
            }
        }
        throw ((Get-Text 'Signing certificate {0} not found in CurrentUser\My or LocalMachine\My.') -f $wanted)
    }

    $minimumExpiry = (Get-Date).AddDays(30)
    $certificate = Get-ChildItem -LiteralPath 'Cert:\CurrentUser\My' -CodeSigningCert |
        Where-Object { $_.Subject -eq $Subject -and (Test-SelfSigned $_) -and $_.HasPrivateKey -and $_.NotAfter -gt $minimumExpiry } |
        Sort-Object NotAfter -Descending | Select-Object -First 1
    if ($certificate) { return $certificate }

    Write-Host ((Get-Text "Signing: creating the local certificate '{0}' (Cert:\CurrentUser\My, non-exportable key).") -f $Subject)
    return New-SelfSignedCertificate -Type CodeSigningCert -Subject $Subject `
        -FriendlyName (Get-Text 'Maximus Audio - local signature') `
        -CertStoreLocation 'Cert:\CurrentUser\My' -KeyAlgorithm RSA -KeyLength 3072 -HashAlgorithm SHA256 `
        -KeyExportPolicy NonExportable -KeyUsage DigitalSignature -NotAfter (Get-Date).AddYears(5) `
        -TextExtension @('2.5.29.19={critical}{text}ca=false')
}

if ($PSCmdlet.ParameterSetName -eq 'Package') {
    $Path = foreach ($name in 'MaximusAPO.dll','MaximusAudio.exe','MaximusAudio.ps1') {
        (Get-Item -LiteralPath (Join-Path $PackageDirectory $name) -ErrorAction Stop).FullName
    }
    $CertificatePath = Join-Path $PackageDirectory 'MaximusAudio.cer'
}

$certificate = Get-SigningCertificate
if (-not ($certificate.EnhancedKeyUsageList | Where-Object { $_.ObjectId -eq $codeSigningOid })) {
    throw ((Get-Text 'Certificate {0} does not allow code signing.') -f $certificate.Thumbprint)
}

if ($PSCmdlet.ParameterSetName -eq 'Msix') {
    $MsixPath = [System.IO.Path]::GetFullPath($MsixPath)
    if ($certificate.Subject -ne $Subject) {
        throw ((Get-Text 'Certificate {0} ({1}) does not match the package publisher ({2}).') -f $certificate.Thumbprint, $certificate.Subject, $Subject)
    }
    $arguments = @('sign', '/fd', 'SHA256', '/sha1', $certificate.Thumbprint)
    if ($certificate.PSParentPath -like '*LocalMachine*') { $arguments += '/sm' }
    if (-not [string]::IsNullOrWhiteSpace($TimestampUrl)) { $arguments += '/tr', $TimestampUrl, '/td', 'SHA256' }
    & $SignTool @arguments $MsixPath | Out-Null
    if ($LASTEXITCODE -ne 0) { throw ((Get-Text "signtool: exit code {0} for '{1}'.") -f $LASTEXITCODE, $MsixPath) }
    $Path = @()
    $signature = Get-AuthenticodeSignature -LiteralPath $MsixPath
    if (!(Test-ExpectedSignature $signature $certificate)) {
        throw ((Get-Text "Invalid signature on '{0}' (status: {1}): {2}") -f $MsixPath, (Get-SignatureText $signature.Status), $signature.StatusMessage)
    }
    Write-Host ((Get-Text 'Signed {0}: SHA256, {1}, thumbprint {2}') -f
        [System.IO.Path]::GetFileName($MsixPath), $certificate.Subject, $certificate.Thumbprint)
}

foreach ($file in $Path) {
    $file = [System.IO.Path]::GetFullPath($file)
    $arguments = @{
        LiteralPath   = $file
        Certificate   = $certificate
        HashAlgorithm = 'SHA256'
        IncludeChain  = 'NotRoot'
    }
    if (-not [string]::IsNullOrWhiteSpace($TimestampUrl)) { $arguments.TimestampServer = $TimestampUrl }
    $signature = Get-AuthenticodeSignature -LiteralPath $file
    $result = $null
    if ($PSCmdlet.ParameterSetName -ne 'Package' -or !(Test-ExpectedSignature $signature $certificate) -or
        ($TimestampUrl -and !$signature.TimeStamperCertificate)) {
        # A freshly written file can stay open for a moment (antivirus scan): Set-AuthenticodeSignature then
        # fails without throwing. A few spaced retries are enough.
        for ($attempt = 1; $attempt -le 5; $attempt++) {
            $result = Set-AuthenticodeSignature @arguments
            $signature = Get-AuthenticodeSignature -LiteralPath $file
            if (Test-ExpectedSignature $signature $certificate) { break }
            Start-Sleep -Milliseconds (500 * $attempt)
        }
    }
    if (!(Test-ExpectedSignature $signature $certificate)) {
        $detail = if ($result) { " (Set-AuthenticodeSignature: $(Get-SignatureText $result.Status), $($result.StatusMessage))" } else { '' }
        throw ((Get-Text "Invalid signature on '{0}' (status: {1}): {2}") -f $file, (Get-SignatureText $signature.Status), ($signature.StatusMessage + $detail))
    }
    $trust = if ($signature.Status -eq 'Valid') { Get-Text 'valid on this PC' } else { Get-Text 'local certificate, trusted at install time' }
    Write-Host ((Get-Text 'Signed {0}: SHA256, {1}, thumbprint {2} ({3})') -f
        [System.IO.Path]::GetFileName($file), $certificate.Subject, $certificate.Thumbprint, $trust)
}

if (-not [string]::IsNullOrWhiteSpace($CertificatePath)) {
    $CertificatePath = [System.IO.Path]::GetFullPath($CertificatePath)
    if (Test-SelfSigned $certificate) {
        [System.IO.File]::WriteAllBytes($CertificatePath, $certificate.Export(
            [System.Security.Cryptography.X509Certificates.X509ContentType]::Cert))
    }
    elseif (Test-Path -LiteralPath $CertificatePath) {
        # Certificate from a recognized authority: there is no local certificate to trust.
        Remove-Item -LiteralPath $CertificatePath -Force
    }
}
