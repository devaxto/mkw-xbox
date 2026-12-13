# Deploy a signed APPX to Xbox Device Portal, optionally launch it and pull its LocalState report.
#   powershell -NoProfile -File tools/xbox/deploy.ps1 -Target Host -Launch -PullReport
# Env overrides: XBOX_HOST, XBOX_USER, XBOX_PASSWORD
param(
    [string] $HostAddress = $(if ($env:XBOX_HOST) { $env:XBOX_HOST } else { '192.168.1.19' }),
    [string] $User = $(if ($env:XBOX_USER) { $env:XBOX_USER } else { 'a' }),
    [string] $Password = $(if ($env:XBOX_PASSWORD) { $env:XBOX_PASSWORD } else { 'a' }),
    [string] $Appx = '',
    [string] $Cert = '',
    [string] $Aumid = '',
    [string] $PackageFullName = '',
    [switch] $Launch,
    [switch] $PullReport,
    [switch] $SignIn,
    [switch] $NoInstall,
    [int] $UserId = 16,
    [ValidateSet('Probe', 'Host')][string] $Target = 'Probe'
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$repo = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
$layouts = @{
    Host = @{ Folder = 'xboxhost'; Stem = 'XboxMkwHost'; Report = 'host-report.txt' }
    Probe = @{ Folder = 'xboxprobe'; Stem = 'XboxD3D12Probe'; Report = 'graphics-report.txt' }
}
$layout = $layouts[$Target]
$defaultAppx = -not $Appx
if ($defaultAppx) { $Appx = Join-Path $repo "build/$($layout.Folder)/$($layout.Stem)-x64.appx" }
if (-not $NoInstall -and -not (Test-Path -LiteralPath $Appx -PathType Leaf)) {
    throw "APPX not found: $Appx"
}
if (-not $NoInstall -and $Cert -and -not (Test-Path -LiteralPath $Cert -PathType Leaf)) {
    throw "Certificate not found: $Cert"
}

if (($Launch -and -not $Aumid) -or ($PullReport -and -not $PackageFullName)) {
    if (Test-Path -LiteralPath $Appx -PathType Leaf) {
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        $zip = [IO.Compression.ZipFile]::OpenRead((Resolve-Path -LiteralPath $Appx).Path)
        try {
            $entry = $zip.GetEntry('AppxManifest.xml')
            if (-not $entry) { throw "APPX has no manifest: $Appx" }
            $reader = [IO.StreamReader]::new($entry.Open())
            try { [xml] $manifest = $reader.ReadToEnd() }
            finally { $reader.Dispose() }
        } finally { $zip.Dispose() }
    } elseif ($defaultAppx) {
        $manifestPath = Join-Path $repo "$($layout.Folder)/src/AppxManifest.xml"
        [xml] $manifest = Get-Content -LiteralPath $manifestPath -Raw
    } else {
        throw 'Pass -Aumid for launch and -PackageFullName for report download, or provide the APPX.'
    }

    $identity = $manifest.Package.Identity
    # Both repository APPX packages use this publisher and its Windows package publisher ID.
    if ($identity.Publisher -ne 'CN=Pit Stop Xbox Graphics Probe') {
        throw 'Pass -Aumid for launch and -PackageFullName for report download for a custom publisher.'
    }
    $publisherId = 'ben61504xgtta'
    if (-not $Aumid) {
        $Aumid = '{0}_{1}!{2}' -f $identity.Name, $publisherId, $manifest.Package.Applications.Application.Id
    }
    if (-not $PackageFullName) {
        $PackageFullName = '{0}_{1}_{2}_{3}_{4}' -f $identity.Name, $identity.Version, $identity.ProcessorArchitecture,
            $identity.GetAttribute('ResourceId'), $publisherId
    }
}
if ($PackageFullName -like 'PitStop.Xbox.MkwHost_*') { $layout = $layouts.Host }
if ($PackageFullName -like 'PitStop.Xbox.GraphicsProbe_*') { $layout = $layouts.Probe }

$base = 'https://{0}:11443' -f $HostAddress
$auth = '{0}:{1}' -f $User, $Password
$auto = "auto-$auth"

function Invoke-XboxCurl {
    param(
        [Parameter(Mandatory = $true)][string[]] $CurlArguments,
        [bool] $UseAutoAuth = $false,
        [int[]] $ExpectedStatus = @(),
        [int] $TimeoutSeconds = 300
    )
    $u = if ($UseAutoAuth) { $auto } else { $auth }
    $url = $CurlArguments[-1]
    $out = @(& curl.exe -k -sS -u $u --connect-timeout 10 --max-time $TimeoutSeconds -w '\n%{http_code}' @CurlArguments)
    if ($LASTEXITCODE -ne 0) { throw "curl failed ($LASTEXITCODE) for $url" }
    $status = [int] $out[-1]
    $body = ($out | Select-Object -SkipLast 1) -join [Environment]::NewLine
    if ($ExpectedStatus.Count) {
        $ok = $status -in $ExpectedStatus
    } else {
        $ok = $status -ge 200 -and $status -lt 300
    }
    if (-not $ok) { throw "Device Portal returned HTTP $status for $url. $body" }
    return [pscustomobject] @{ Status = $status; Body = $body }
}

Write-Host "Xbox Device Portal $base"

if ($SignIn) {
    $cookie = Join-Path $env:TEMP ("xbox-csrf-" + [Guid]::NewGuid() + '.txt')
    $body = Join-Path $env:TEMP ("xbox-signin-" + [Guid]::NewGuid() + '.json')
    try {
        [void](Invoke-XboxCurl -CurlArguments @('-c', $cookie, '-b', $cookie, "$base/api/os/info"))
        $line = Get-Content -LiteralPath $cookie | Where-Object { $_ -match '\tCSRF-Token\t' } | Select-Object -Last 1
        if (-not $line) { throw 'CSRF-Token cookie missing' }
        $csrf = ($line -split '\t')[-1]
        @{ Users = @(@{ UserId = $UserId; SignedIn = $true }) } |
            ConvertTo-Json -Compress | Set-Content -LiteralPath $body -NoNewline -Encoding ascii
        [void](Invoke-XboxCurl -UseAutoAuth $true -CurlArguments @('-H', "X-CSRF-Token: $csrf", '-H', 'Content-Type: application/json', '-X', 'PUT', '--data-binary', "@$body", "$base/ext/user"))
    } finally {
        Remove-Item -LiteralPath $cookie, $body -Force -ErrorAction SilentlyContinue
    }
    Write-Host "Signed in user $UserId"
}

if (-not $NoInstall) {
    $name = [uri]::EscapeDataString([IO.Path]::GetFileName($Appx))
    $installArgs = @('-X', 'POST', '-F', "file=@$Appx")
    if ($Cert) { $installArgs += @('-F', "file=@$Cert") }
    $installArgs += "$base/api/app/packagemanager/package?package=$name"
    $upload = Invoke-XboxCurl -UseAutoAuth $true -CurlArguments $installArgs
    if ($upload.Body) { Write-Host $upload.Body }
    $clock = [Diagnostics.Stopwatch]::StartNew()
    do {
        Start-Sleep -Seconds 1
        $state = Invoke-XboxCurl -ExpectedStatus @(200, 202, 204) -TimeoutSeconds 10 -CurlArguments @("$base/api/app/packagemanager/state")
    } until ($state.Status -eq 200 -or $clock.Elapsed.TotalSeconds -ge 60)
    if ($state.Status -ne 200) { throw 'Device Portal did not confirm installation within 60 seconds.' }
    $result = ConvertFrom-Json -InputObject $state.Body
    if (-not $result -or -not $result.PSObject.Properties['Success'] -or $result.Success -ne $true) {
        throw "Deploy failed: $($state.Body)"
    }
    Write-Host $state.Body
}

if ($Launch) {
    $b64 = [uri]::EscapeDataString([Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($Aumid)))
    $launchUrl = "$base/api/taskmanager/app?appid=$b64"
    if ($PackageFullName) {
        $packageB64 = [uri]::EscapeDataString([Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($PackageFullName)))
        $launchUrl += "&package=$packageB64"
    }
    $launchOut = Invoke-XboxCurl -UseAutoAuth $true -CurlArguments @('-X', 'POST', '-H', 'Content-Length: 0', $launchUrl)
    if ($launchOut.Body) { Write-Host $launchOut.Body }
    Write-Host "Launched $Aumid"
}

if ($PullReport) {
    if ($Launch) { Start-Sleep -Seconds 6 }
    $outDir = Join-Path $repo "build/$($layout.Folder)"
    New-Item -ItemType Directory -Force -Path $outDir | Out-Null
    $report = Join-Path $outDir $layout.Report
    $pkgQ = [uri]::EscapeDataString($PackageFullName)
    $download = "$report.$([Guid]::NewGuid()).tmp"
    try {
        [void](Invoke-XboxCurl -CurlArguments @(
            '-o', $download,
            "$base/api/filesystem/apps/file?knownfolderid=LocalAppData&packagefullname=$pkgQ&path=%5C%5CLocalState&filename=$($layout.Report)"
        ))
        Move-Item -LiteralPath $download -Destination $report -Force
    } finally {
        Remove-Item -LiteralPath $download -Force -ErrorAction SilentlyContinue
    }
    Write-Host "Wrote $report"
    Get-Content -LiteralPath $report
}
