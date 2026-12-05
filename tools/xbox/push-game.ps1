# Copy the Mario Kart World .nup dump onto the Xbox (SMB DevelopmentFiles + optional LocalState HTTP).
# Does NOT commit the dump. Usage:
#   powershell -NoProfile -File tools/xbox/push-game.ps1
#   powershell -NoProfile -File tools/xbox/push-game.ps1 -AlsoLocalState
param(
    [string] $HostAddress = $(if ($env:XBOX_HOST) { $env:XBOX_HOST } else { '192.168.1.19' }),
    [string] $User = $(if ($env:XBOX_USER) { $env:XBOX_USER } else { 'a' }),
    [string] $Password = $(if ($env:XBOX_PASSWORD) { $env:XBOX_PASSWORD } else { 'a' }),
    [string] $Nup = $(if ($env:MKW_NUP) { $env:MKW_NUP } else {
        'E:\mariokartiteworld\Mario Kart World + Update 1.8.0\Mario Kart World + Update 1.8.0.nup'
    }),
    [string] $PackageFullName = 'PitStop.Xbox.MkwHost_0.2.3.0_x64__ben61504xgtta',
    [switch] $AlsoLocalState,
    [switch] $SmbOnly
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

if (-not (Test-Path -LiteralPath $Nup)) { throw "Dump not found: $Nup" }
$nupItem = Get-Item -LiteralPath $Nup
Write-Host ("Source {0:N2} GiB: {1}" -f ($nupItem.Length / 1GB), $nupItem.FullName)

$base = "https://${HostAddress}:11443"
$smbJson = & curl.exe -k -s -u "${User}:${Password}" "$base/ext/smb/developerfolder"
if ($LASTEXITCODE -ne 0) { throw 'SMB developerfolder query failed' }
$smb = $smbJson | ConvertFrom-Json
if (-not $smb.Username -or -not $smb.Password) { throw "Unexpected SMB payload: $smbJson" }

$share = "\\${HostAddress}\DevelopmentFiles"
$drive = 'X'
$destDir = "${drive}:\mkw"
$destNup = Join-Path $destDir 'mkw.nup'

Write-Host "Mounting $share as ${drive}: (user $($smb.Username))"
net use "${drive}:" /delete /y 2>$null | Out-Null
# Password may contain '$' — pass via cmd to avoid PowerShell expansion issues in net use.
$pass = [string]$smb.Password
cmd /c "net use ${drive}: `"$share`" `"$pass`" /user:`"$($smb.Username)`""
if ($LASTEXITCODE -ne 0) { throw 'net use failed' }

try {
    New-Item -ItemType Directory -Force -Path $destDir | Out-Null
    if ((Test-Path -LiteralPath $destNup) -and ((Get-Item -LiteralPath $destNup).Length -eq $nupItem.Length)) {
        Write-Host "Already on Xbox DevelopmentFiles (size match): $destNup"
    } else {
        Write-Host "Copying to $destNup ..."
        $t0 = Get-Date
        Copy-Item -LiteralPath $Nup -Destination $destNup -Force
        $sec = ((Get-Date) - $t0).TotalSeconds
        Write-Host ("Copied in {0:N1}s ({1:N1} MiB/s)" -f $sec, ($nupItem.Length / 1MB / [math]::Max($sec, 0.001)))
    }
    Get-Item -LiteralPath $destNup | Select-Object FullName, Length
} finally {
    net use "${drive}:" /delete /y | Out-Null
}

if ($SmbOnly -or -not $AlsoLocalState) {
    Write-Host 'Done (DevelopmentFiles). Host looks for D:\DevelopmentFiles\mkw\mkw.nup when allowed, else LocalState\mkw.nup.'
    return
}

# Optional mirror into the package LocalState (UWP-readable without broad FS access).
$pkgQ = [uri]::EscapeDataString($PackageFullName)
$url = "$base/api/filesystem/apps/file?knownfolderid=LocalAppData&packagefullname=$pkgQ&path=%5C%5CLocalState&filename=mkw.nup"
Write-Host "Uploading to LocalState via Device Portal (slow for ~22 GiB)..."
& curl.exe -k -u "${User}:${Password}" --http1.1 -X POST -F "file=@$Nup;filename=mkw.nup" $url
if ($LASTEXITCODE -ne 0) { throw "LocalState upload failed ($LASTEXITCODE)" }
Write-Host 'LocalState upload finished.'
