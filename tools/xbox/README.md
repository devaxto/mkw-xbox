# Xbox Device Portal tools

| File | Contents |
|---|---|
| `deploy.ps1` | Uploads a signed APPX through Xbox Device Portal, optionally signs in a test account, launches the app and downloads the report for the selected package |
| `push-game.ps1` | Copies the decrypted MKW `.nup` to Xbox `DevelopmentFiles\mkw\mkw.nup` over the Dev Mode SMB share (never commits the dump) |
| `extract_exefs.py` | Decompresses ExeFS modules from a `.nup` (stdlib `compression.zstd`) for guest mapping on console |
| `compile_game.py` | Compiles `build/generated-180` with clang-cl into `build/xbox-game-obj` (COFF for the UWP host) |
| `compile_shaders.py` | Compiles prepared SPIR-V to DXIL Shader Model 6.4 with SPIRV-Cross and DXC in `build/xbox-dxil` |
| `build_runtime.py` | Compiles the `MKW_UWP_NATIVE` runtime and its D3D12 replay into `build/xbox-rt-obj` |

Credentials default to `a`/`a` on `192.168.1.19`, or `XBOX_HOST` / `XBOX_USER` / `XBOX_PASSWORD`. Do not commit passwords or the dump.

Use `-Target Host` for the UWP host and `-Target Probe` for the graphics probe (the default). With `-Launch` and `-PullReport`, the script reads the app identity and version from the APPX manifest and saves the report under the corresponding build directory. When using `-NoInstall` with an older installed build, pass its exact `-PackageFullName` if it differs from the local manifest.

Xbox Device Portal accepts the signed APPX directly. Use `-Cert` to include a certificate in the same upload when needed.

After running `tools/shaders/translate.py`, run `python tools/xbox/compile_shaders.py --spirv build/spirv`. The report
records the result for each program key. Keep the `.cbv` files with their vertex and pixel `.dxil` files so the runtime
can bind NVN constant banks, their raw word views and supported 2D textures to the compiled registers. A `.cs.dxil` entry for a mesh or task program comes from the prepared compute
fallback. Keep the `.cs.glsl` inputs and provide `glslc` on PATH for the Xbox compiler to replace Vulkan buffer
addresses with D3D12 descriptors. These use register space 2 with buffers 0–3 for task records, vertices, indices and
the workgroup map, and constant buffer 4 for `has_task`. Vertex shaders marked `point_size_ignored` require a topology
other than point lists unless the back end expands the points. The runtime still needs the D3D12 replay and resource
bindings to use these shaders.
