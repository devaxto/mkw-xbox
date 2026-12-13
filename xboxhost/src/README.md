# Host sources

- `host.cpp` opens a CoreWindow and presents through D3D12 before running the platform and file diagnostics. It records startup in `host-report.txt`. With `-WithRuntime` it starts `uwp_rt_run` (`MKW_GPU=null`, `boot=0`) on a worker thread and pulses the clear colour with guest presents. Use the separate graphics probe for the memory commitment benchmark.
- `uwp_plat_smoke.c` / `nup_boot.c` — platform smokes and ExeFS map into guest VA.
- `uwp_rt_run.c` / `uwp_rt_stubs.c` — runtime entry and Vulkan/SDL/window stubs for the null-GPU bring-up.
- `uwp_log.c` writes the runtime log to LocalState.
- `uwp_misc_stubs.c`, `uwp_opus_stubs.c`, `uwp_plugin_stubs.c` and `uwp_vk_stubs.c` provide the temporary host implementations for the runtime bring-up.
- `d3d12_pipeline.h` / `triangle.hlsl` — splash triangle (blit.hlsl kept for a future D3D12 backend).
- `AppxManifest.xml` declares the x64 UWP game-host identity (`PitStop.Xbox.MkwHost`).
- `build.ps1` compiles C platform bits with `clang-cl`, shaders with `dxc`, the host with MSVC, packs and signs the APPX (`-WithRuntime` links `build/xbox-rt-obj` + `build/xbox-game-obj`).
