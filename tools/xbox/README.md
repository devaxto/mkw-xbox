# Xbox Device Portal tools

| File | Contents |
|---|---|
| `deploy.ps1` | Uploads a signed APPX through Xbox Device Portal, optionally signs in a test account, launches the app and downloads the report for the selected package |
| `push-game.ps1` | Copies the decrypted MKW `.nup` to Xbox `DevelopmentFiles\mkw\mkw.nup` over the Dev Mode SMB share (never commits the dump) |
| `extract_exefs.py` | Decompresses ExeFS modules from a `.nup` (stdlib `compression.zstd`) for guest mapping on console |
| `compile_game.py` | Compiles `build/generated-180` with clang-cl into `build/xbox-game-obj` (COFF for the UWP host) |
| `build_runtime.py` | Compiles the `MKW_UWP_NATIVE` runtime (null GPU, no SDL/Vulkan) into `build/xbox-rt-obj` |

Credentials default to `a`/`a` on `192.168.1.19`, or `XBOX_HOST` / `XBOX_USER` / `XBOX_PASSWORD`. Do not commit passwords or the dump.

Use `-Target Host` for the UWP host and `-Target Probe` for the graphics probe (the default). With `-Launch` and `-PullReport`, the script reads the app identity and version from the APPX manifest and saves the report under the corresponding build directory. When using `-NoInstall` with an older installed build, pass its exact `-PackageFullName` if it differs from the local manifest.

Xbox Device Portal accepts the signed APPX directly. Use `-Cert` to include a certificate in the same upload when needed.
