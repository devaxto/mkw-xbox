# Build and sign the UWP MKW bring-up host (platform smoke + D3D12 present).
# Run from a Visual Studio x64 Developer PowerShell. Needs clang-cl for platform.h.
#   .\build.ps1                # smokes + triangle (0.3.x path)
#   .\build.ps1 -WithRuntime   # link the runtime and D3D12 replay
param([switch] $WithRuntime, [switch] $VerifyReplay)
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
    $blit = "$PSScriptRoot/blit.hlsl"
    Invoke-Tool $dxc @('-T', 'vs_6_0', '-E', 'vertex_main', '-O3', '-WX', '-Fh', "$staging/blit_vs.h", '-Vn', 'BlitVS', $blit)
    Invoke-Tool $dxc @('-T', 'ps_6_0', '-E', 'pixel_main', '-O3', '-WX', '-Fh', "$staging/blit_ps.h", '-Vn', 'BlitPS', $blit)
    $uwpFlags = @(
        '/nologo', '/c', '/std:c17', '/W3', '/O2', '/MT',
        '/DUNICODE', '/D_UNICODE', '/DWINAPI_FAMILY=WINAPI_FAMILY_APP', '/DMKW_UWP_NATIVE=1',
        "/I$platformInc"
    )
    Invoke-Tool $clangCl (@($uwpFlags) + @("/Fo$staging/uwp_plat_smoke.obj", "$PSScriptRoot/uwp_plat_smoke.c"))
    Invoke-Tool $clangCl (@($uwpFlags) + @("/Fo$staging/nup_boot.obj", "$PSScriptRoot/nup_boot.c"))

    $linkObjs = @("$staging/uwp_plat_smoke.obj", "$staging/nup_boot.obj")
    $hostDefines = @('/DUNICODE', '/D_UNICODE', '/DWINAPI_FAMILY=WINAPI_FAMILY_APP', '/DMKW_UWP_NATIVE=1')
    if ($WithRuntime -or $VerifyReplay) {
        Invoke-Tool 'cl.exe' (@('/nologo', '/std:c++20', '/EHsc', '/W4', '/WX', '/O2', '/MT', '/c') + $hostDefines + @(
            "/I$cppwinrt", "/I$staging", "/Fo$staging/d3d12_replay.obj", "$PSScriptRoot/d3d12_replay.cpp"
        ))
        # Every folder that holds a runtime header (same set as tools/xbox/build_runtime.py).
        $rtInc = @(
            Get-ChildItem -Path "$repo/runtime" -Recurse -Filter *.h |
                ForEach-Object { $_.DirectoryName } |
                Sort-Object -Unique |
                ForEach-Object { "/I$_" }
        )
        $rtInc += "/I$repo/runtime"
    }
    if ($VerifyReplay) {
        $vs = 'a' * 64
        $ps = 'b' * 64
        Invoke-Tool $dxc @('-T', 'vs_6_0', '-E', 'vertex_main', '-Fo', "$staging/$vs.dxil", $shader)
        Invoke-Tool $dxc @('-T', 'ps_6_0', '-E', 'pixel_main', '-Fo', "$staging/$ps.dxil", $shader)
        $depthShader = "$PSScriptRoot/d3d12_replay_test.hlsl"
        $depthVs = 'c' * 64
        $depthPs = 'd' * 64
        Invoke-Tool $dxc @('-T', 'vs_6_0', '-E', 'vertex_main', '-Fo', "$staging/$depthVs.dxil", $depthShader)
        Invoke-Tool $dxc @('-T', 'ps_6_0', '-E', 'pixel_main', '-Fo', "$staging/$depthPs.dxil", $depthShader)
        $constantVs = 'e' * 64
        $constantPs = 'f' * 64
        Invoke-Tool $dxc @('-D', 'TEST_CONSTANTS=1', '-T', 'vs_6_0', '-E', 'vertex_main', '-Fo', "$staging/$constantVs.dxil", $depthShader)
        Invoke-Tool $dxc @('-D', 'TEST_CONSTANTS=1', '-T', 'ps_6_0', '-E', 'pixel_main', '-Fo', "$staging/$constantPs.dxil", $depthShader)
        # CBV1 records are little-endian pairs of DXIL register and NVN bank.
        $cbvHeader = [Text.Encoding]::ASCII.GetBytes('CBV1')
        [IO.File]::WriteAllBytes("$staging/$constantVs.cbv", [byte[]]($cbvHeader + @(7, 0, 3, 0)))
        [IO.File]::WriteAllBytes("$staging/$constantPs.cbv", [byte[]]($cbvHeader + @(7, 0, 24, 0)))
        $wordVs = '1' * 64
        Invoke-Tool $dxc @('-D', 'TEST_WORDS=1', '-T', 'vs_6_0', '-E', 'vertex_main', '-Fo', "$staging/$wordVs.dxil", $depthShader)
        $wordHeader = [Text.Encoding]::ASCII.GetBytes('CBV2')
        [IO.File]::WriteAllBytes("$staging/$wordVs.cbv", [byte[]]($wordHeader + @(8, 0, 3, 128)))
        $texturePs = '2' * 64
        Invoke-Tool $dxc @('-D', 'TEST_TEXTURE=1', '-T', 'ps_6_0', '-E', 'pixel_main', '-Fo', "$staging/$texturePs.dxil", $depthShader)
        $textureHeader = [Text.Encoding]::ASCII.GetBytes('CBV3')
        [IO.File]::WriteAllBytes("$staging/$texturePs.cbv", [byte[]]($textureHeader + @(7, 0, 5, 64)))
        Invoke-Tool 'cl.exe' @(
            '/nologo', '/std:c++20', '/EHsc', '/W4', '/WX', '/O2', '/MT', "/I$cppwinrt",
            "/Fo$staging/d3d12_replay_test.obj", "/Fe$staging/d3d12_replay_test.exe",
            "$PSScriptRoot/d3d12_replay_test.cpp", "$staging/d3d12_replay.obj",
            '/link', 'windowsapp.lib', 'd3d12.lib', 'dxgi.lib'
        )
        Invoke-Tool "$staging/d3d12_replay_test.exe" @($staging)
        Invoke-Tool "$staging/d3d12_replay_test.exe" @($staging, 'indexed')
        Invoke-Tool "$staging/d3d12_replay_test.exe" @($staging, 'degenerate')
        Invoke-Tool "$staging/d3d12_replay_test.exe" @($staging, 'depth')
        Invoke-Tool "$staging/d3d12_replay_test.exe" @($staging, 'constants')
        Invoke-Tool "$staging/d3d12_replay_test.exe" @($staging, 'blend')
        Invoke-Tool "$staging/d3d12_replay_test.exe" @($staging, 'upload')
        Invoke-Tool "$staging/d3d12_replay_test.exe" @($staging, 'cull')
        Invoke-Tool "$staging/d3d12_replay_test.exe" @($staging, 'words')
        Invoke-Tool "$staging/d3d12_replay_test.exe" @($staging, 'texture')
        Invoke-Tool "$staging/d3d12_replay_test.exe" @($staging, 'material')
        $guestLayout = & python -c "import sys; sys.path.insert(0, sys.argv[1]); from layout import DEFAULT, placement_defines; print(placement_defines(DEFAULT))" "$repo/recomp"
        if ($LASTEXITCODE -ne 0) { throw 'Failed to generate the guest layout header.' }
        $guestLayout | Set-Content -LiteralPath "$staging/guest_layout.h" -Encoding ascii
        foreach ($file in @('gfx_null.c', 'gfx_d3d12_uwp.c')) {
            Invoke-Tool $clangCl ($uwpFlags + $rtInc + @("/I$staging", "/Fo$staging/$file.obj", "$repo/runtime/gfx/nvn/host/$file"))
        }
        Invoke-Tool 'cl.exe' (@('/nologo', '/std:c++20', '/EHsc', '/W4', '/WX', '/O2', '/MT', '/c', '/DMKW_UWP_RUNTIME=1') + $hostDefines + @(
            "/I$cppwinrt", "/I$staging", "/Fo$staging/host-runtime.obj", "$PSScriptRoot/host.cpp"
        ))
    }
    if ($WithRuntime) {
        $hostDefines += '/DMKW_UWP_RUNTIME=1'
        $rtInc += @(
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
        ) + $rtObjs + $gameObjs + @("$staging/d3d12_replay.obj")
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
    $hostObj = Join-Path $staging 'host.obj'
    $hostExe = Join-Path $layout 'XboxMkwHost.exe'
    $compilerArgs = @('/nologo', '/std:c++20', '/EHsc', '/W4', '/O2', '/MT', '/c') + $hostDefines + @(
        "/I$cppwinrt", "/I$staging", "/I$PSScriptRoot", "/Fo$hostObj",
        "$PSScriptRoot/host.cpp"
    )
    if ($WithRuntime) { $compilerArgs += "/I$repo/runtime/platform" }
    Invoke-Tool 'cl.exe' $compilerArgs

    # cl.exe can ignore linker flags after /link inside its response file.
    # Invoke link.exe directly because all runtime object paths exceed the process command-line limit.
    $rsp = Join-Path $staging 'link.rsp'
    $linkArgs = @(
        '/NOLOGO', '/MACHINE:X64', '/SUBSYSTEM:WINDOWS', '/APPCONTAINER', "/OUT:$hostExe", $hostObj,
        'windowsapp.lib', 'd3d12.lib', 'dxgi.lib', 'bcrypt.lib'
    ) + $linkObjs
    if ($WithRuntime) { $linkArgs += @('xaudio2.lib', $zstdLib) }
    $rspLines = foreach ($item in $linkArgs) {
        if ($item -match '\s') { '"' + $item + '"' } else { $item }
    }
    $rspLines | Set-Content -LiteralPath $rsp -Encoding ascii
    Invoke-Tool 'link.exe' @("@$rsp")

    # Read Subsystem and DllCharacteristics from the PE optional header.
    $pe = [IO.BinaryReader]::new([IO.File]::OpenRead($hostExe))
    try {
        $pe.BaseStream.Position = 0x3c
        $pe.BaseStream.Position = $pe.ReadUInt32() + 24 + 68
        $subsystem = $pe.ReadUInt16()
        $characteristics = $pe.ReadUInt16()
        if ($subsystem -ne 2 -or -not ($characteristics -band 0x1000)) {
            throw 'XboxMkwHost.exe must use the Windows GUI subsystem and AppContainer.'
        }
    } finally { $pe.Dispose() }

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
