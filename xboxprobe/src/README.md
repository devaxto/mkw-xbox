# Host and build

- `probe.cpp` starts the UWP CoreWindow, presents frames, polls Windows.Gaming.Input and handles suspend, resume and device recovery. The graphics report also records app memory usage and usage level beside the limit.
- `AppxManifest.xml` declares the x64 UWP application and package identity.
- `build.ps1` compiles the host, packs it with MakeAppx and signs it with a test certificate.
- `uwp_memory_test.c` exercises the runtime's UWP memory primitives on Windows with synthetic data pages and checks coalesced readable regions.
- `uwp_file_test.c` exercises file identity, read-only mapping and positional reads, including concurrent reads across the 4 GiB boundary, with a synthetic sparse file on Windows. The optional `--bench` mode times cached one-byte positional reads.
- `uwp_audio_test.cpp` links the UWP XAudio2 sink and tests configuration rejection and, with a working endpoint, buffer refill and shutdown.
- `uwp_input_test.cpp` checks physical button mapping, trigger thresholds, stick axes empty reads and vibration amplitude mapping with synthetic WinRT snapshots.
- `triangle.hlsl` defines the synthetic vertex and pixel shaders compiled to embedded DXIL at build time.
- `d3d12_pipeline.h` creates the root signature and graphics pipeline shared by the UWP host and Windows test.
- `uwp_graphics_test.cpp` uses WARP to validate the embedded DXIL and graphics pipeline, including recreation after device removal where supported.
- `uwp_sync_test.c` checks the monotonic clock, timed waits, locks, conditions and worker joins on Windows. The optional `--clock-bench` mode times QPC-backed nanosecond reads.
- `uwp_fiber_test.c` checks stack and floating-point state across a thread migration and verifies fiber-local cleanup.
- `uwp_save_test.c` checks nested directories, absolute UTF-8 paths, atomic creation, replacement, rollback and retry after a sharing failure.
