# Host sources

- `host.cpp` opens a CoreWindow (Activate in `SetWindow`), runs UWP platform + desktop guest-VA smokes, then presents a DXIL triangle through D3D12; writes `host-report.txt`. With `-WithRuntime` it releases the ExeFS smoke map, starts `uwp_rt_run` (`MKW_GPU=null`, `boot=0`) on a worker thread, and tracks `guest_presents` from the null backend.
- `uwp_plat_smoke.c` / `nup_boot.c` — platform smokes and ExeFS map into guest VA.
- `uwp_rt_run.c` / `uwp_rt_stubs.c` — runtime entry and Vulkan/SDL/window stubs for the null-GPU bring-up.
- `d3d12_pipeline.h` / `triangle.hlsl` — same synthetic DXIL path as the graphics probe.
- `AppxManifest.xml` declares the x64 UWP game-host identity (`PitStop.Xbox.MkwHost`).
- `build.ps1` compiles C platform bits with `clang-cl`, shaders with `dxc`, the host with MSVC, packs and signs the APPX (`-WithRuntime` links `build/xbox-rt-obj` + `build/xbox-game-obj`).
