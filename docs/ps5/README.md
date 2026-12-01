# docs/ps5

Mario Kart World: Pit Stop, the PS5 port of this project, and what it brought that the PC build shares (multiplayer,
the Pit Stop overlay).

| File | What it is |
|---|---|
| [ps5.md](ps5.md) | Mario Kart World: Pit Stop (PS5 port): architecture, memory, frame rate, profiling and release flow |
| [on-console-build.md](on-console-build.md) | Building on the PS5 itself, for players without a PC: clang and lld running on the console, what broke and how it was fixed (the PlayStation ABI's empty-base alignment), and the plan for a builder app other recomps can reuse |
| [multiplayer.md](multiplayer.md) | Split screen, local wireless over the LAN and over the internet (lobby, invite codes, relay): what the game does, the protocol, security, limits, settings, tests, what a lobby costs |
| [pit-stop.md](pit-stop.md) | Controller-first design for the in-game Pit Stop settings overlay |
| `release-template-ps5.md` | What every PS5 release's notes repeat (requirements, PC preparation, console transfer, updating, known issues, reporting); `tools/build/notes.py --template docs/ps5/release-template-ps5.md` fills it |
