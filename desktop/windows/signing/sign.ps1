# Sign one Windows file with the network SafeNet signer, then add an RFC 3161 timestamp.
# EXE and DLL files stream to the signer and receive a JSON patch. MSI files send only
# their Authenticode attributes. Requires WINDOWS_SIGNER_URL, WINDOWS_SIGNER_PIN,
# osslsigncode 2.10 on PATH, and the Python packages asn1crypto, olefile and certifi.
param(
    [Parameter(Mandatory)][string]$Path,
    [Parameter(Mandatory)][string]$Output,
    [string]$TimestampUrl = 'http://timestamp.globalsign.com/tsa/r6advanced1'
)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false
# The signer client prints Chinese messages; the runner console defaults to cp1252.
$env:PYTHONUTF8 = '1'

foreach ($name in 'WINDOWS_SIGNER_URL', 'WINDOWS_SIGNER_PIN') {
    if (-not [Environment]::GetEnvironmentVariable($name)) { throw "$name is not set" }
}

$work = Join-Path ([IO.Path]::GetTempPath()) "voicestick-sign-$([Guid]::NewGuid())"
New-Item -ItemType Directory $work | Out-Null
try {
    $config = Join-Path $work 'signer.curl'
    @(
        "url = `"$env:WINDOWS_SIGNER_URL`""
        'header = "Content-Type: application/octet-stream"'
    ) | Set-Content -Encoding ascii $config

    # osslsigncode rejects an MSI signature whose chain it cannot build, after the PIN
    # was already used, so give it the Windows roots plus the Mozilla bundle.
    $roots = Join-Path $work 'roots.pem'
    $windowsRoots = Get-ChildItem Cert:\LocalMachine\Root, Cert:\LocalMachine\AuthRoot | ForEach-Object {
        '-----BEGIN CERTIFICATE-----'
        [Convert]::ToBase64String($_.RawData, 'InsertLineBreaks')
        '-----END CERTIFICATE-----'
    }
    $mozillaRoots = Get-Content -Raw (python -c 'import certifi; print(certifi.where())')
    @($windowsRoots; $mozillaRoots) | Set-Content -Encoding ascii $roots

    $signed = Join-Path $work ("signed" + [IO.Path]::GetExtension($Path))
    # The signer allows a few wrong PINs before SafeNet locks the key, so never retry here.
    $env:WINDOWS_SIGNER_PIN | python (Join-Path $PSScriptRoot 'network_sign_file.py') $Path `
        -o $signed --config $config --cafile $roots --pin-stdin
    if ($LASTEXITCODE) { throw "Signing $Path failed" }

    $options = @()
    if ($Path -like '*.msi') { $options += '-add-msi-dse' }
    osslsigncode add -ts $TimestampUrl @options -in $signed -out $Output
    if ($LASTEXITCODE) { throw "Timestamping $Path failed" }

    $signature = Get-AuthenticodeSignature $Output
    if ($signature.Status -ne 'Valid') { throw "$Output signature: $($signature.Status) $($signature.StatusMessage)" }
    if (-not $signature.TimeStamperCertificate) { throw "$Output has no timestamp" }
    "Signed $Output by $($signature.SignerCertificate.Subject)"
}
finally {
    Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue
}
