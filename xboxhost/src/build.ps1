# Build and sign the UWP MKW bring-up host (platform smoke + D3D12 present).
# Run from a Visual Studio x64 Developer PowerShell. Needs clang-cl for platform.h.
#   .\build.ps1                # smokes + triangle (0.3.x path)
#   .\build.ps1 -WithRuntime   # also link game+runtime objects (MKW_GPU=null boot)
param([switch] $WithRuntime)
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

function Resolve-ClangCl {
    $fromEnv = $env:CLANG_CL
    if ($fromEnv -and (Test-Path -LiteralPath $fromEnv)) { return $fromEnv }
    $candidates = @(
        "${env:ProgramFiles}\LLVM\bin\clang-cl.exe",
        "${env:ProgramFiles(x86)}\LLVM\bin\clang-cl.exe"
    )
    foreach ($path in $candidates) {
        if (Test-Path -LiteralPath $path) { return $path }
    }
    $cmd = Get-Command clang-cl.exe -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    throw 'clang-cl.exe not found (needed for runtime/platform/platform.h). Install LLVM or set CLANG_CL.'
}

$repo = (Resolve-Path "$PSScriptRoot/../..").Path
$out = Join-Path $repo 'build/xboxhost'
$package = Join-Path $out 'XboxMkwHost-x64.appx'
$publicCert = Join-Path $out 'XboxMkwHost.cer'
$tools = Join-Path $env:WindowsSdkVerBinPath 'x64'
$staging = Join-Path $out ('stage-' + [Guid]::NewGuid())
$layout = Join-Path $staging 'layout'
$clangCl = Resolve-ClangCl
$platformInc = Join-Path $repo 'runtime/platform'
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
    $uwpFlags = @(
        '/nologo', '/c', '/std:c17', '/W3', '/O2', '/MT',
        '/DUNICODE', '/D_UNICODE', '/DWINAPI_FAMILY=WINAPI_FAMILY_APP', '/DMKW_UWP_NATIVE=1',
        "/I$platformInc"
    )
    Invoke-Tool $clangCl (@($uwpFlags) + @("/Fo$staging/uwp_plat_smoke.obj", "$PSScriptRoot/uwp_plat_smoke.c"))
    Invoke-Tool $clangCl (@($uwpFlags) + @("/Fo$staging/nup_boot.obj", "$PSScriptRoot/nup_boot.c"))

    $linkObjs = @("$staging/uwp_plat_smoke.obj", "$staging/nup_boot.obj")
    $hostDefines = @('/DUNICODE', '/D_UNICODE', '/DWINAPI_FAMILY=WINAPI_FAMILY_APP', '/DMKW_UWP_NATIVE=1')
    if ($WithRuntime) {
        $hostDefines += '/DMKW_UWP_RUNTIME=1'
        # Every folder that holds a runtime header (same set as tools/xbox/build_runtime.py).
        $rtInc = @(
            Get-ChildItem -Path "$repo/runtime" -Recurse -Filter *.h |
                ForEach-Object { $_.DirectoryName } |
                Sort-Object -Unique |
                ForEach-Object { "/I$_" }
        )
        $rtInc += @(
            "/I$repo/runtime",
            "/I$repo/build/xbox-rt-obj",
            "/I$repo/build/generated-180",
            "/I$repo/build/xbox-deps/Vulkan-Headers/include",
            "/I$repo/build/xbox-deps/vma",
            "/I$repo/build/xbox-deps/zstd/include"
        )
        $rtFlags = $uwpFlags + $rtInc + @(
            '/Dstrcasecmp=_stricmp', '/Dstrncasecmp=_strnicmp', '/Dstrtok_r=strtok_s', '/D_USE_MATH_DEFINES'
        )
        Invoke-Tool $clangCl (@($rtFlags) + @("/Fo$staging/uwp_rt_run.obj", "$PSScriptRoot/uwp_rt_run.c"))
        Invoke-Tool $clangCl (@($rtFlags) + @("/Fo$staging/uwp_rt_stubs.obj", "$PSScriptRoot/uwp_rt_stubs.c"))
        Invoke-Tool $clangCl (@($rtFlags) + @("/Fo$staging/uwp_plugin_stubs.obj", "$PSScriptRoot/uwp_plugin_stubs.c"))
        Invoke-Tool $clangCl (@($rtFlags) + @("/Fo$staging/uwp_log.obj", "$PSScriptRoot/uwp_log.c"))
        Invoke-Tool $clangCl (@($rtFlags) + @("/Fo$staging/uwp_misc_stubs.obj", "$PSScriptRoot/uwp_misc_stubs.c"))
        Invoke-Tool $clangCl (@($rtFlags) + @("/Fo$staging/uwp_vk_stubs.obj", "$PSScriptRoot/uwp_vk_stubs.c"))
        Invoke-Tool $clangCl (@($rtFlags) + @("/Fo$staging/uwp_opus_stubs.obj", "$PSScriptRoot/uwp_opus_stubs.c"))
        $rtSkip = @(
            'runtime_plugin_plugin_overlay.cpp.obj',
            'runtime_ui_glyphs_pad_icons.cpp.obj'
        )
        $rtObjs = @(Get-ChildItem "$repo/build/xbox-rt-obj/*.obj" -ErrorAction Stop |
            Where-Object {
                $_.Name -notlike '*.h.obj' -and (Test-Path ($_.FullName + '.ok')) -and ($rtSkip -notcontains $_.Name)
            } | ForEach-Object FullName)
        $gameObjs = @(Get-ChildItem "$repo/build/xbox-game-obj/*.obj" -ErrorAction Stop |
            Where-Object { $_.Name -notlike 'test.*' -and (Test-Path ($_.FullName + '.ok')) } |
            ForEach-Object FullName)
        if ($rtObjs.Count -lt 20 -or $gameObjs.Count -lt 50) {
            throw "WithRuntime needs populated build/xbox-rt-obj and build/xbox-game-obj (compile_game.py / build_runtime.py)."
        }
        $linkObjs += @(
            "$staging/uwp_rt_run.obj", "$staging/uwp_rt_stubs.obj", "$staging/uwp_plugin_stubs.obj",
            "$staging/uwp_log.obj", "$staging/uwp_misc_stubs.obj", "$staging/uwp_vk_stubs.obj",
            "$staging/uwp_opus_stubs.obj"
        ) + $rtObjs + $gameObjs
        $zstdLib = "$repo/build/xbox-deps/zstd/lib/zstd.lib"
        if (-not (Test-Path -LiteralPath $zstdLib)) { throw "missing $zstdLib" }
    } else {
        Invoke-Tool $clangCl (@($uwpFlags) + @("/Fo$staging/uwp_mem.obj", "$repo/runtime/platform/uwp_mem.c"))
        Invoke-Tool $clangCl (@($uwpFlags) + @("/Fo$staging/prot_watch.obj", "$repo/runtime/platform/prot_watch.c"))
        Invoke-Tool $clangCl (@($uwpFlags) + @("/Fo$staging/uwp_sync.obj", "$repo/runtime/platform/uwp_sync.c"))
        Invoke-Tool $clangCl (@($uwpFlags) + @("/Fo$staging/uwp_fs.obj", "$repo/runtime/platform/uwp_fs.c"))
        Invoke-Tool $clangCl (@($uwpFlags) + @("/Fo$staging/win32_mem_scan.obj", "$repo/runtime/platform/win32_mem_scan.c"))
        Invoke-Tool 'cl.exe' @(
            '/nologo', '/std:c++20', '/EHsc', '/W4', '/O2', '/MT', '/c',
            '/DUNICODE', '/D_UNICODE', '/DWINAPI_FAMILY=WINAPI_FAMILY_APP',
            "/I$cppwinrt", "/Fo$staging/uwp_input.obj", "$repo/runtime/input/uwp_input.cpp"
        )
        $linkObjs += @(
            "$staging/uwp_mem.obj", "$staging/prot_watch.obj", "$staging/uwp_sync.obj",
            "$staging/uwp_fs.obj", "$staging/win32_mem_scan.obj", "$staging/uwp_input.obj"
        )
    }
    # Response file: game+runtime objects blow past CreateProcess command-line limits.
    # Quote every path that may contain spaces (Program Files, user folders).
    function Quote-Rsp([string] $value) {
        if ($value -match '[\s"]' -or $value -match '[\\/]') {
            if ($value.StartsWith('/') -and $value.Length -gt 2 -and $value[2] -eq ':' -eq $false) {
                # Keep short flags like /MT unquoted; quote /Ipath and /Fopath when needed.
            }
        }
        if ($value -match '\s') { return '"' + ($value -replace '"', '""') + '"' }
        return $value
    }
    $rsp = Join-Path $staging 'link.rsp'
    $rspLines = [System.Collections.Generic.List[string]]::new()
    foreach ($item in @(
        '/nologo', '/std:c++20', '/EHsc', '/W4', '/O2', '/MT'
        $hostDefines
        "/I$cppwinrt", "/I$staging", "/I$PSScriptRoot"
        $(if ($WithRuntime) { "/I$repo/runtime/platform" })
        "/Fo$staging/host.obj", "/Fe$layout/XboxMkwHost.exe"
        "$PSScriptRoot/host.cpp"
        $linkObjs
        '/link', '/SUBSYSTEM:WINDOWS', '/APPCONTAINER'
        'windowsapp.lib', 'd3d12.lib', 'dxgi.lib', 'bcrypt.lib'
        $(if ($WithRuntime) { 'xaudio2.lib' })
        $(if ($WithRuntime) { "$repo/build/xbox-deps/zstd/lib/zstd.lib" })
    )) {
        if ($null -eq $item -or $item -eq '') { continue }
        [void]$rspLines.Add((Quote-Rsp ([string]$item)))
    }
    $rspLines | Set-Content -LiteralPath $rsp -Encoding ascii
    Invoke-Tool 'cl.exe' @("@$rsp")
    $temporaryPackage = Join-Path $staging 'XboxMkwHost-x64.appx'
    Invoke-Tool "$tools/MakeAppx.exe" @('pack', '/d', $layout, '/p', $temporaryPackage)

    [xml] $manifest = Get-Content -LiteralPath "$layout/AppxManifest.xml" -Raw
    $signingCert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $manifest.Package.Identity.Publisher -CertStoreLocation 'Cert:\CurrentUser\My'
    Invoke-Tool "$tools/SignTool.exe" @('sign', '/fd', 'SHA256', '/sha1', $signingCert.Thumbprint, $temporaryPackage)
    Export-Certificate -Cert $signingCert -FilePath $publicCert -Force | Out-Null
    New-Item -ItemType Directory -Force -Path $out | Out-Null
    Move-Item -LiteralPath $temporaryPackage -Destination $package -Force
    Get-FileHash -Algorithm SHA256 $package
} finally {
    if ($signingCert) { Remove-Item -LiteralPath "Cert:\CurrentUser\My\$($signingCert.Thumbprint)" }
    Remove-Item -LiteralPath $staging -Recurse -Force
}
