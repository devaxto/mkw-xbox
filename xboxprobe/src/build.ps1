# Build and sign the synthetic Xbox graphics probe with the Windows SDK.
# Run from a Visual Studio x64 Developer PowerShell.
param([switch] $VerifyPipeline)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
if ($env:VSCMD_ARG_TGT_ARCH -ne 'x64' -or -not $env:WindowsSdkVerBinPath) {
    throw 'Open a Visual Studio x64 Developer PowerShell with a Windows SDK.'
}

function Invoke-Tool {
    param([string] $Tool, [string[]] $ToolArgs)
    & $Tool @ToolArgs
    if ($LASTEXITCODE -ne 0) { throw "$Tool failed with code $LASTEXITCODE" }
}

$repo = (Resolve-Path "$PSScriptRoot/../..").Path
$out = Join-Path $repo 'build/xboxprobe'
$package = Join-Path $out 'XboxD3D12Probe-x64.appx'
$publicCert = Join-Path $out 'XboxD3D12Probe.cer'
$tools = Join-Path $env:WindowsSdkVerBinPath 'x64'
$staging = Join-Path $out ('stage-' + [Guid]::NewGuid())
$layout = Join-Path $staging 'layout'
New-Item -ItemType Directory -Path "$layout/Assets" -Force | Out-Null
$signingCert = $null
try {
    Copy-Item "$PSScriptRoot/AppxManifest.xml" $layout
    Copy-Item "$PSScriptRoot/../assets/*.png" "$layout/Assets"
    $cppwinrt = Join-Path $env:WindowsSdkDir "Include/$($env:WindowsSDKVersion.TrimEnd('\'))/cppwinrt"
    $dxc = Join-Path $tools 'dxc.exe'
    if (-not (Test-Path -LiteralPath $dxc)) {
        $dxc = (Get-Command dxc.exe -ErrorAction Stop).Source
    }
    $shader = "$PSScriptRoot/triangle.hlsl"
    Invoke-Tool $dxc @('-T', 'vs_6_0', '-E', 'vertex_main', '-O3', '-WX', '-Fh', "$staging/triangle_vs.h", '-Vn', 'TriangleVS', $shader)
    Invoke-Tool $dxc @('-T', 'ps_6_0', '-E', 'pixel_main', '-O3', '-WX', '-Fh', "$staging/triangle_ps.h", '-Vn', 'TrianglePS', $shader)
    if ($VerifyPipeline) {
        Invoke-Tool 'cl.exe' @(
            '/nologo', '/std:c++17', '/EHsc', '/W4', '/WX', '/O2', '/MT',
            "/I$cppwinrt", "/I$staging", "/Fo$staging/graphics-test.obj", "/Fe$staging/graphics-test.exe",
            "$PSScriptRoot/uwp_graphics_test.cpp", '/link', 'windowsapp.lib', 'd3d12.lib', 'dxgi.lib'
        )
        Invoke-Tool "$staging/graphics-test.exe" @()
    }
    Invoke-Tool 'cl.exe' @(
        '/nologo', '/std:c++17', '/EHsc', '/W4', '/O2', '/MT',
        '/DUNICODE', '/D_UNICODE', '/DWINAPI_FAMILY=WINAPI_FAMILY_APP',
        "/I$cppwinrt", "/I$staging", "/Fo$staging/probe.obj", "/Fe$layout/XboxD3D12Probe.exe",
        "$PSScriptRoot/probe.cpp", '/link', '/SUBSYSTEM:WINDOWS', '/APPCONTAINER',
        'windowsapp.lib', 'd3d12.lib', 'dxgi.lib'
    )
    $temporaryPackage = Join-Path $staging 'XboxD3D12Probe-x64.appx'
    Invoke-Tool "$tools/MakeAppx.exe" @('pack', '/d', $layout, '/p', $temporaryPackage)

    [xml] $manifest = Get-Content -LiteralPath "$layout/AppxManifest.xml" -Raw
    $signingCert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $manifest.Package.Identity.Publisher -CertStoreLocation 'Cert:\CurrentUser\My'
    Invoke-Tool "$tools/SignTool.exe" @('sign', '/fd', 'SHA256', '/sha1', $signingCert.Thumbprint, $temporaryPackage)
    Export-Certificate -Cert $signingCert -FilePath $publicCert -Force | Out-Null
    Move-Item -LiteralPath $temporaryPackage -Destination $package -Force
    Get-FileHash -Algorithm SHA256 $package
} finally {
    if ($signingCert) { Remove-Item -LiteralPath "Cert:\CurrentUser\My\$($signingCert.Thumbprint)" }
    Remove-Item -LiteralPath $staging -Recurse -Force
}
