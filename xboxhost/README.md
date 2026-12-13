# Xbox UWP game host (bring-up)

Native x64 UWP host for Xbox Dev Mode. The `build.ps1 -WithRuntime` build links the local runtime and enables the experimental D3D12 replay when the prepared DXIL directory is available on the Xbox. The standalone APPX runs the graphics and controller checks. Both write `host-report.txt` in LocalState. See [Xbox bring-up notes](../docs/xbox/bringup.md#experimental-d3d12-replay).

- [src/](src/README.md) holds the host, manifest and build script.
- [assets/](assets/README.md) holds package icons (shared with the graphics probe).

Build from a Visual Studio x64 Developer PowerShell at the repo root:

```powershell
powershell -NoProfile -File xboxhost/src/build.ps1
powershell -NoProfile -File tools/xbox/deploy.ps1 -Target Host -Launch -PullReport
```

Set `XBOX_HOST`, `XBOX_USER` and `XBOX_PASSWORD` to your Device Portal settings before deploying. For a runtime build, enable `DefaultUWPContentTypeToGame` before installation so the package gets the Game memory limit (~5 GiB on Series S).

The Xbox workflow uploads the signed standalone APPX and its test certificate together as the `XboxMkwHost-x64` artifact.

In the standalone controller check, hold **A** to brighten the background or press **RB** for a short vibration test. The report lists the connected controller slots as `gamepad_mask` and records each vibration request. The report also records suspend, resume and any D3D12 device recovery.
