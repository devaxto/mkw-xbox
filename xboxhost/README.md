# Xbox UWP game host (bring-up)

Native x64 UWP host for Xbox Dev Mode. The standalone APPX shows a diagnostic triangle and writes `host-report.txt` in LocalState. The optional `build.ps1 -WithRuntime` build links the local runtime and starts with `MKW_GPU=null`. See [Xbox bring-up notes](../docs/xbox/bringup.md).

- [src/](src/README.md) holds the host, manifest and build script.
- [assets/](assets/README.md) holds package icons (shared with the graphics probe).

Build from a Visual Studio x64 Developer PowerShell at the repo root:

```powershell
powershell -NoProfile -File xboxhost/src/build.ps1
powershell -NoProfile -File tools/xbox/deploy.ps1 -Target Host -Launch -PullReport
```

Set `XBOX_HOST`, `XBOX_USER` and `XBOX_PASSWORD` to your Device Portal settings before deploying. For a runtime build, enable `DefaultUWPContentTypeToGame` before installation so the package gets the Game memory limit (~5 GiB on Series S).

The Xbox workflow uploads the signed standalone APPX and its test certificate together as the `XboxMkwHost-x64` artifact.

On Xbox, hold **A** on any controller to brighten the background or press **RB** for a short vibration test. The report lists the connected controller slots as `gamepad_mask` and records each vibration request. Open the Guide during a test, return to the host, then reconnect a controller and repeat. Suspend and resume from Dev Home to check that the host resumes presenting. The report records the suspend, resume and any D3D12 device recovery.
