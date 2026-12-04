# Host and build

- `probe.cpp` starts the UWP CoreWindow, presents frames and polls Windows.Gaming.Input.
- `AppxManifest.xml` declares the x64 UWP application and package identity.
- `build.ps1` compiles the host, packs it with MakeAppx and signs it with a test certificate.
- `uwp_memory_test.c` exercises the runtime's UWP memory primitives on Windows with synthetic data pages.
