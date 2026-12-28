# Downloads Wintun for the optional joining of received packets (docs/build.md) and
# checks its published hash and signature. Installs nothing.
param([string]$Deps = (Join-Path $PSScriptRoot '..\..\deps'))
$ErrorActionPreference = 'Stop'
$awdlUrl = 'https://www.wintun.net/builds/wintun-0.14.1.zip'
$awdlSha256 = '07c256185d6ee3652e09fa55c0b673e2624b565e02c4b9091c79ca7d2f24ef51'
$awdlTarget = Join-Path (Resolve-Path -LiteralPath $Deps).Path 'wintun'
$awdlWork = Join-Path $env:TEMP ('pulseit-wintun-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $awdlWork | Out-Null
try {
    $awdlZip = Join-Path $awdlWork 'wintun.zip'
    Invoke-WebRequest -Uri $awdlUrl -OutFile $awdlZip -UseBasicParsing
    if ((Get-FileHash -LiteralPath $awdlZip -Algorithm SHA256).Hash -ne $awdlSha256) { throw 'Wintun hash mismatch.' }
    Expand-Archive -LiteralPath $awdlZip -DestinationPath $awdlWork
    $awdlDll = Join-Path $awdlWork 'wintun\bin\amd64\wintun.dll'
    $awdlSignature = Get-AuthenticodeSignature -LiteralPath $awdlDll
    if ($awdlSignature.Status -ne 'Valid' -or $awdlSignature.SignerCertificate.Subject -notmatch 'WireGuard LLC') { throw 'Wintun signature failed.' }
    New-Item -ItemType Directory -Path $awdlTarget -Force | Out-Null
    Copy-Item -LiteralPath $awdlDll, (Join-Path $awdlWork 'wintun\LICENSE.txt') -Destination $awdlTarget -Force
} finally { Remove-Item -LiteralPath $awdlWork -Recurse -Force }
Write-Output "Wintun 0.14.1 is in $awdlTarget"
