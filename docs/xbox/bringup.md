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

## Host 0.4.13 (`-WithRuntime`, `MKW_GPU=null`)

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
| vsync | binder — unblocks title loop |
| OE startup logo | finished (`oe: the game finished its startup logo`) |
| guest presents | **~56 fps** on null GPU; absolute-tick A mash (`press-a.txt`) |
| host present | splash triangle only until first guest present, then **full-screen color pulse** (null GPU has no game pixels) |

Logs: `LocalState/mkw.log`, `LocalState/host-report.txt`.

```powershell
# VsDevCmd x64, then:
.\xboxhost\src\build.ps1 -WithRuntime
# Kill a previous instance first if Device Portal returns single-instance.
.\tools\xbox\deploy.ps1 -Appx build\xboxhost\XboxMkwHost-x64.appx -Cert build\xboxhost\XboxMkwHost.cer `
  -Aumid 'PitStop.Xbox.MkwHost_ben61504xgtta!Host' `
  -PackageFullName 'PitStop.Xbox.MkwHost_0.4.13.0_x64__ben61504xgtta' -SignIn -Launch
```

`0.4.12`/`0.4.13`: real `plat_fs_list` + `plat_file_pwrite` on UWP (relaunch no longer fatals on save-tx 145 / save writes). Host drops the splash triangle once the guest presents and pulses full-screen colour. On console: OE logo finished, absolute A mash reaches cup intro (`KinokoOp.webm`); present targets are **3840×2160 RGBA8 CPU-visible** (still empty under null GPU — needs D3D12 replay for Mario Kart pixels).

## Next

1. **D3D12 `GfxBackend`** — real replay/present into the host swapchain (SM86→DXIL). Until then the TV only shows the host pulse, not Mario Kart frames.
2. Ship `seq_nodes-180.tsv` + `MKW_QUICK_RACE` for phase-timed menus.
3. Real Opus (`ov_media` + libopus) if silence stubs block title movies.
