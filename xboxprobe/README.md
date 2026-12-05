# Xbox Dev Mode

The x64 UWP host renders a synthetic triangle using an offline-compiled Shader Model 6.0 pipeline. Hold A to change the frame from blue to green. The probe exercises the app container, CoreWindow, frame presentation, GPU synchronization and controller input with synthetic content.

- [src/](src/README.md) contains the host, manifest and build script.
- [assets/](assets/README.md) contains the probe's package icons.

Open a Visual Studio 2022 x64 Developer PowerShell with the C++ tools and a Windows SDK that includes DXC. From the repository root run `powershell -NoProfile -File xboxprobe/src/build.ps1`. The output is a signed APPX and public test certificate in `build/xboxprobe/`. Each invocation makes a fresh signing certificate. Trust the matching public certificate on the Xbox before uploading the APPX through Device Portal in Dev Mode.

On the console launch **Xbox D3D12 Probe**. Expect a coloured triangle over blue at rest and over green while A is held. Bring up the Guide and dismiss it to exercise visibility. Suspend and resume the app from Dev Home to exercise the app lifecycle. On resume the host validates the device and tries one recreation after a device removal or reset. Record the OS build and the stage and message displayed if initialization or rendering fails.

## JavaUWP reference

[JavaUWP at 586cba9](https://github.com/veroxsity/JavaUWP/tree/586cba9) illustrates a native x64 UWP host, CoreWindow lifecycle handling and a signed APPX under Xbox Dev Mode. Its graphics shim uses D3D11 and Mesa for the OpenGL workload. This host uses Direct3D 12 directly to test the presentation primitives independently. The JavaUWP implementation was consulted as an architectural reference. The probe uses original source and icons.

## Graphics report

In Xbox Device Portal, open File Explorer and select the probe's `LocalState` to retrieve `graphics-report.txt`. It records the device family and its packed OS version, D3D feature level, shader model, resource binding and tiled-resource tiers, and the DXGI local memory budget and app memory limit in bytes. Shader model and feature level use the SDK's hexadecimal encoding. A failed query includes its HRESULT. Successful pipeline creation adds `dxil_pipeline=ok`. A successful first frame adds `first_present=ok`. Startup failures add the stage and HRESULT. The report also logs suspend and resume, the fence status at suspension, and any device recovery. The report is recreated on every launch.

Leave the probe visible for the first 120 frames. The timing summary contains mean, 95th percentile and maximum elapsed milliseconds for recording the draw, calling Present with vsync and waiting only when a back buffer needs to be reused. It measures the synthetic frame path from the CPU, includes waiting and excludes startup and device recreation. Comparing game performance requires equivalent workloads and settings on both consoles.
