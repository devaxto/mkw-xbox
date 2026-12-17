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

## Host 0.4.17 (`-WithRuntime`, `MKW_GPU=null`)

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

From 0.4.18 the standalone host can check Xbox controllers before any game files are available. Hold **A** to brighten the background or tap **RB** to test vibration. The runtime build uses physical inputs by default. Automated runs can provide an explicit `MKW_INPUT_SCRIPT`.

```powershell
# VsDevCmd x64, then:
.\xboxhost\src\build.ps1 -WithRuntime
# Close a previous instance if Device Portal reports that it is already running.
.\tools\xbox\deploy.ps1 -Target Host -SignIn -Launch -PullReport
```

`0.4.17`: soft 4K deswizzle/clear disabled — it OOM'd the 5 GiB Game budget (`commit heap … out of memory`) after ~1200 frames (black screen then crash). Host pulses colour again while `MKW_GPU=null`. Real pixels need a D3D12 `GfxBackend`.

## Experimental D3D12 replay

The runtime build selects `MKW_GPU=d3d12` when `D:\DevelopmentFiles\mkw\dxil\dxil-report.json` is present. Use the
[DXIL preparation step](../../tools/xbox/README.md) to create that directory from your prepared shaders. The replay
handles RGBA8 render targets, clears, full copies, CPU buffer uploads into texture regions and triangle lists
and strips with CPU-visible vertex streams and 16-bit or 32-bit indices. It honors the front-face winding and cull mode. Depth testing supports single-sample D16, D24 and D32F surfaces that have been cleared. Vertex and pixel
shaders can read constant banks and dynamically indexed word views through the `.cbv` maps produced alongside their DXIL. A single color
target supports standard blend factors and per-channel write masks. A draw can sample another single-level RGBA8
surface previously rendered or uploaded by the replay, using its registered NVN texture and sampler. Static CPU-visible RGBA8 materials load on first sample from linear or block-linear storage. The replay caches the base level until texture release.
Single indirect draws can use arguments snapshotted from CPU-visible memory at submit. Windows CI verifies the
Direct3D paths by reading back pixels after replay.
It copies the NVN present into a GPU texture shared with the host's swapchain queue. Windows CI verifies this path through WARP.

## Next

1. Extend D3D12 replay to GPU-only vertex and index buffers, material textures, storage buffers, compute and GPU-generated indirect draws.
   Verify the full shader set and real frames on Series S.
2. Ship `seq_nodes-180.tsv` + `MKW_QUICK_RACE` for phase-timed menus.
3. Real Opus (`ov_media` + libopus) if silence stubs block title movies.
