# Xbox UWP game host (bring-up)

Native x64 UWP host for Mario Kart World under Xbox Dev Mode. Bring-up **0.4.6**: links game+runtime (`build.ps1 -WithRuntime`), boots `MKW_GPU=null` on a worker thread against `D:\DevelopmentFiles\mkw\`, DXIL host present loop, LocalState `host-report.txt` + `mkw.log`. See [docs/xbox/bringup.md](../docs/xbox/bringup.md).

- [src/](src/README.md) holds the host, manifest and build script.
- [assets/](assets/README.md) holds package icons (shared with the graphics probe).

Build from a Visual Studio x64 Developer PowerShell at the repo root:

```powershell
powershell -NoProfile -File xboxhost/src/build.ps1
```

Deploy with [tools/xbox/deploy.ps1](../tools/xbox/deploy.ps1) pointing at `build/xboxhost/XboxMkwHost-x64.appx`, after `DefaultUWPContentTypeToGame` is true so the package gets the Game memory limit (~5 GiB on Series S).

PC dump used for later boot work (not uploaded by this title yet):

`E:\mariokartiteworld\Mario Kart World + Update 1.8.0\Mario Kart World + Update 1.8.0.nup`
