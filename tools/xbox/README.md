# Xbox Device Portal tools

| File | Contents |
|---|---|
| `deploy.ps1` | Uploads a signed APPX and its `.cer` through Xbox Device Portal, optionally signs in a test account, launches an AUMID and pulls `LocalState/graphics-report.txt` |
| `push-game.ps1` | Copies the decrypted MKW `.nup` to Xbox `DevelopmentFiles\mkw\mkw.nup` over the Dev Mode SMB share (never commits the dump) |
| `extract_exefs.py` | Decompresses ExeFS modules from a `.nup` (stdlib `compression.zstd`) for guest mapping on console |
| `compile_game.py` | Compiles `build/generated-180` with clang-cl into `build/xbox-game-obj` (COFF for the UWP host) |
| `build_runtime.py` | Compiles the `MKW_UWP_NATIVE` runtime (null GPU, no SDL/Vulkan) into `build/xbox-rt-obj` |

Credentials default to `a`/`a` on `192.168.1.19`, or `XBOX_HOST` / `XBOX_USER` / `XBOX_PASSWORD`. Do not commit passwords or the dump.
