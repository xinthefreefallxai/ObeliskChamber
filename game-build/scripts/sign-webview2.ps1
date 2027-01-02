# SPDX-License-Identifier: GPL-3.0-or-later
#Requires -Version 7.2
# Run under the Windows account that owns the release key. Only sign a tested CAB.
param(
    [Parameter(Mandatory)] [string] $Cab,
    [Parameter(Mandatory)] [string] $Url,
    [switch] $Initialize
)
$ErrorActionPreference = 'Stop'
if (!$IsWindows) { throw 'Signing requires Windows certificate verification and DPAPI.' }
if ($Url -cnotmatch '^https://msedge\.sf\.dl\.delivery\.mp\.microsoft\.com/filestreamingservice/files/[a-f0-9-]{36}/Microsoft\.WebView2\.FixedVersionRuntime\.(\d+\.\d+\.\d+\.\d+)\.x64\.cab$') {
    throw 'Supply the direct Microsoft x64 Fixed Version URL.'
}
$version = $Matches[1]
$file = Get-Item -LiteralPath $Cab
$auth = Get-AuthenticodeSignature -LiteralPath $file.FullName
if ($auth.Status -ne 'Valid' -or $auth.SignerCertificate.GetNameInfo('SimpleName', $false) -ne 'Microsoft Corporation') {
    throw 'The CAB must have a valid Microsoft signature.'
}
$dir = Join-Path $PSScriptRoot '../../launcher/src-tauri'
$public = Join-Path $dir 'webview2.pub'
$feed = Join-Path $dir 'webview2.json'
$private = Join-Path $env:LOCALAPPDATA 'ObeliskChamberSigning\webview2.dpapi'
$key = [Security.Cryptography.ECDsa]::Create([Security.Cryptography.ECCurve+NamedCurves]::nistP256)
try {
    if ($Initialize) {
        if ((Test-Path $private) -or (Test-Path $public) -or (Test-Path $feed)) { throw 'Refusing to replace an existing signing identity.' }
        $encrypted = [Security.Cryptography.ProtectedData]::Protect($key.ExportPkcs8PrivateKey(), $null, 'CurrentUser')
        [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($private)) | Out-Null
        [IO.File]::WriteAllBytes($private, $encrypted)
    } else {
        $bytes = [Security.Cryptography.ProtectedData]::Unprotect([IO.File]::ReadAllBytes($private), $null, 'CurrentUser')
        $read = 0
        $key.ImportPkcs8PrivateKey($bytes, [ref]$read)
        [Array]::Clear($bytes)
    }
    $point = $key.ExportParameters($false).Q
    $hex = '04' + [Convert]::ToHexString($point.X) + [Convert]::ToHexString($point.Y)
    if ($Initialize) { Set-Content -LiteralPath $public -Value $hex -Encoding ascii }
    if ($hex -ne (Get-Content -LiteralPath $public -Raw).Trim()) { throw 'Wrong signing key.' }
    $payload = [ordered]@{
        version = $version
        url = $Url
        size = $file.Length
        sha256 = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
    } | ConvertTo-Json -Compress
    $signature = $key.SignData([Text.Encoding]::UTF8.GetBytes($payload), [Security.Cryptography.HashAlgorithmName]::SHA256)
    [ordered]@{ payload = $payload; signature = [Convert]::ToHexString($signature) } |
        ConvertTo-Json | Set-Content -LiteralPath $feed -Encoding utf8NoBOM
} finally {
    $key.Dispose()
}
