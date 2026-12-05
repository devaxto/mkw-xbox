# Xbox Series S bring-up notes

Target console: Lockhart (Series S), Dev Mode, Device Portal on the LAN.

## Measured budgets (probe 0.4.2, installed as Game)

With `DefaultUWPContentTypeToGame=true` and a fresh install:

| Metric | As App (earlier) | As Game |
|---|---|---|
| `app_memory_limit_bytes` | 1 073 741 824 (1 GiB) | **5 368 709 120 (5 GiB)** |
| `dxgi_local_budget_bytes` | ~691 MiB | **~3.71 GiB** |
| `commit_total_bytes` (`VirtualAllocFromApp`) | — | **~5.30 GiB** (79 × 64 MiB) |
| D3D feature level | 11_0 | 11_0 |
| Shader model | 6.4 | 6.4 |
| Tiled resources | tier 1 | tier 1 |

Present path of the synthetic probe stays ~16–20 ms (vsync 60 Hz).

## Dump

PC path (already decrypted `.nup`, do not commit):

`E:\mariokartiteworld\Mario Kart World + Update 1.8.0\Mario Kart World + Update 1.8.0.nup`

On console (pushed with `tools/xbox/push-game.ps1` over Dev Mode SMB, ~94 MiB/s):

`D:\DevelopmentFiles\mkw\mkw.nup` — **21.59 GiB**, title `0400c3f00006e000`, version **917504** (1.8.0). Host opens it (`dump_nup=ok`) via `broadFileSystemAccess`.

Loose ExeFS: `D:\DevelopmentFiles\mkw\exefs\` via `tools/xbox/extract_exefs.py` + SMB.

## Tools

- [tools/xbox/deploy.ps1](../../tools/xbox/deploy.ps1) — cert, APPX, sign-in, launch, pull LocalState reports
- [xboxprobe/](../../xboxprobe/README.md) — D3D12 present / controller / lifecycle probe
- [xboxhost/](../../xboxhost/README.md) — Game-package host linking game + runtime

## Host 0.4.8 (`-WithRuntime`, `MKW_GPU=null`)

Built APPX ≈ 73 MiB compressed / ≈ 193 MiB exe (395 game chunks + runtime). Runtime boots on a **background thread** so the CoreWindow present loop keeps pumping. A UWP **vsync thread** signals `nn::vi` events at ~60 Hz (without it every guest thread parked on SVC).

Measured on console:

| Step | Result |
|---|---|
| ExeFS map smoke | 4 modules, NSO0, then **released** for the real loader |
| `rt_boot` load | main/subsdk0/subsdk1/sdk at desktop guest VA |
| DT_INIT | all modules state=2 |
| `nnMain` | RomFS, NVN pools, HID, XAudio2/audren |
| `--boot` NVN checkpoint | **passed** (0.4.3, `boot=1`) |
| past Opus IPC | HOST_OVERRIDE silence stubs (`uwp_opus_stubs.c`) |
| vsync | 0.4.8 binder — unblocks title loop |
| guest presents | **~58 fps** on null GPU (`frametime: 3603 frames / 61.5 s`) |
| host present | `first_present=ok`, `rt_alive=1` (green clear; bluer once guest presents) |

Logs: `LocalState/mkw.log`, `LocalState/host-report.txt`.

```powershell
# VsDevCmd x64, then:
.\xboxhost\src\build.ps1 -WithRuntime
# Kill a previous instance first if Device Portal returns single-instance.
.\tools\xbox\deploy.ps1 -Appx build\xboxhost\XboxMkwHost-x64.appx -Cert build\xboxhost\XboxMkwHost.cer `
  -Aumid 'PitStop.Xbox.MkwHost_ben61504xgtta!Host' `
  -PackageFullName 'PitStop.Xbox.MkwHost_0.4.8.0_x64__ben61504xgtta' -SignIn -Launch
```

## Next

1. **D3D12 `GfxBackend`** — real replay/present into the host swapchain (SM86→DXIL).
2. Menu/race on null GPU (input / `MKW_QUICK_RACE`) while D3D12 is wired.
3. Real Opus (`ov_media` + libopus) if silence stubs block title movies.
