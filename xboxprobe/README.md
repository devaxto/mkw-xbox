# Xbox Dev Mode

The x64 UWP host clears a D3D12 swap chain. Hold A to change the frame from blue to green. The probe exercises the app container, CoreWindow, frame presentation, GPU synchronization and controller input with synthetic content.

- [src/](src/README.md) contains the host, manifest and build script.
- [assets/](assets/README.md) contains the probe's package icons.

Open a Visual Studio 2022 x64 Developer PowerShell with the C++ tools and Windows 10 or 11 SDK. From the repository root run `powershell -NoProfile -File xboxprobe/src/build.ps1`. The output is a signed APPX and public test certificate in `build/xboxprobe/`. Each invocation makes a fresh signing certificate. Trust the matching public certificate on the Xbox before uploading the APPX through Device Portal in Dev Mode.

On the console launch **Xbox D3D12 Probe**. Expect a blue frame at rest and green while A is held. Bring up the Guide and dismiss it to exercise the window visibility path. Record the OS build and the stage and message displayed if initialization or rendering fails.

## JavaUWP reference

[JavaUWP at 586cba9](https://github.com/veroxsity/JavaUWP/tree/586cba9) illustrates a native x64 UWP host, CoreWindow lifecycle handling and a signed APPX under Xbox Dev Mode. Its graphics shim uses D3D11 and Mesa for the OpenGL workload. This host uses Direct3D 12 directly to test the presentation primitives independently. The JavaUWP implementation was consulted as an architectural reference. The probe uses original source and icons.
