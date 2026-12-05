# Deploy a signed APPX (+ .cer) to Xbox Device Portal, optionally launch it and pull LocalState files.
# Usage:
#   powershell -NoProfile -File tools/xbox/deploy.ps1 -HostAddress 192.168.1.19 -User a -Password a
#   powershell -NoProfile -File tools/xbox/deploy.ps1 -Launch -PullReport
# Env overrides: XBOX_HOST, XBOX_USER, XBOX_PASSWORD
param(
    [string] $HostAddress = $(if ($env:XBOX_HOST) { $env:XBOX_HOST } else { '192.168.1.19' }),
    [string] $User = $(if ($env:XBOX_USER) { $env:XBOX_USER } else { 'a' }),
    [string] $Password = $(if ($env:XBOX_PASSWORD) { $env:XBOX_PASSWORD } else { 'a' }),
    [string] $Appx = '',
    [string] $Cert = '',
    [string] $Aumid = 'PitStop.Xbox.GraphicsProbe_ben61504xgtta!Probe',
    [string] $PackageFullName = 'PitStop.Xbox.GraphicsProbe_0.4.2.0_x64__ben61504xgtta',
    [switch] $Launch,
    [switch] $PullReport,
    [switch] $SignIn,
    [switch] $NoInstall,
    [int] $UserId = 16
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$repo = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
if (-not $Appx) { $Appx = Join-Path $repo 'build/xboxprobe/XboxD3D12Probe-x64.appx' }
if (-not $Cert) { $Cert = Join-Path $repo 'build/xboxprobe/XboxD3D12Probe.cer' }
$base = "https://${HostAddress}:11443"
$auth = "${User}:${Password}"
$auto = "auto-${User}:${Password}"

function Invoke-XboxCurl {
    param(
        [Parameter(Mandatory = $true)][string[]] $CurlArguments,
        [bool] $UseAutoAuth = $false
    )
    $u = if ($UseAutoAuth) { $auto } else { $auth }
    $out = & curl.exe -k -s -u $u @CurlArguments
    if ($LASTEXITCODE -ne 0) { throw "curl failed ($LASTEXITCODE)" }
    return $out
}

Write-Host "Xbox Device Portal $base"

if ($SignIn) {
    $cookie = Join-Path $env:TEMP ("xbox-csrf-" + [Guid]::NewGuid() + '.txt')
    [void](Invoke-XboxCurl -CurlArguments @('-c', $cookie, '-b', $cookie, '-o', 'NUL', "$base/api/os/info"))
    $line = Get-Content $cookie | Where-Object { $_ -match 'CSRF-Token' } | Select-Object -Last 1
    Remove-Item -LiteralPath $cookie -Force -ErrorAction SilentlyContinue
    if (-not $line) { throw 'CSRF-Token cookie missing' }
    $csrf = ($line -split '\s+')[-1]
    $body = Join-Path $env:TEMP 'xbox-signin.json'
    Set-Content -LiteralPath $body -Value "{`"Users`":[{`"UserId`":$UserId,`"SignedIn`":true}]}" -NoNewline -Encoding ascii
    [void](Invoke-XboxCurl -UseAutoAuth $true -CurlArguments @('-H', "X-CSRF-Token: $csrf", '-H', 'Content-Type: application/json', '-X', 'PUT', '--data-binary', "@$body", "$base/ext/user"))
    Remove-Item -LiteralPath $body -Force -ErrorAction SilentlyContinue
    Write-Host "Signed in user $UserId"
}

if (-not $NoInstall) {
    if (-not (Test-Path -LiteralPath $Appx)) { throw "APPX not found: $Appx" }
    if (Test-Path -LiteralPath $Cert) {
        [void](Invoke-XboxCurl -UseAutoAuth $true -CurlArguments @('-X', 'POST', '-F', "file=@$Cert", "$base/api/app/packagemanager/certificate"))
    }
    $name = [IO.Path]::GetFileName($Appx)
    $installArgs = @('-X', 'POST', '-F', "file=@$Appx")
    if (Test-Path -LiteralPath $Cert) { $installArgs += @('-F', "file=@$Cert") }
    $installArgs += "$base/api/app/packagemanager/package?package=$name"
    Write-Host (Invoke-XboxCurl -UseAutoAuth $true -CurlArguments $installArgs)
    for ($i = 0; $i -lt 60; $i++) {
        Start-Sleep -Seconds 1
        $statePath = Join-Path $env:TEMP 'xbox-deploy-state.json'
        $code = & curl.exe -k -s -u $auth -w '%{http_code}' -o $statePath "$base/api/app/packagemanager/state"
        $state = Get-Content -LiteralPath $statePath -Raw -ErrorAction SilentlyContinue
        if ($code -eq '200') {
            Write-Host $state
            if ($state -notmatch '"Success"\s*:\s*true') { throw "Deploy failed: $state" }
            break
        }
        if ($code -eq '404') { throw 'Deploy state missing' }
    }
}

if ($Launch) {
    $b64 = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($Aumid))
    $launchOut = Invoke-XboxCurl -UseAutoAuth $true -CurlArguments @('-X', 'POST', '-H', 'Content-Length: 0', "$base/api/taskmanager/app?appid=$b64")
    if ($launchOut) { Write-Host $launchOut }
    Write-Host "Launched $Aumid"
}

if ($PullReport) {
    Start-Sleep -Seconds 6
    $outDir = Join-Path $repo 'build/xboxprobe'
    New-Item -ItemType Directory -Force -Path $outDir | Out-Null
    $report = Join-Path $outDir 'graphics-report.txt'
    $pkgQ = [uri]::EscapeDataString($PackageFullName)
    [void](Invoke-XboxCurl -CurlArguments @(
        '-o', $report,
        "$base/api/filesystem/apps/file?knownfolderid=LocalAppData&packagefullname=$pkgQ&path=%5C%5CLocalState&filename=graphics-report.txt"
    ))
    Write-Host "Wrote $report"
    Get-Content -LiteralPath $report
}
