# Sandbox mode

Play any **Battle Mode stage** as a free-play sandbox: pick **any character** before you play, with AI **enemies**, **all weapons** unlocked, **infinite ammo** and **no end of match**.

```sh
./bin/AcmeArsenalRecomp --sandbox                      # asks for stage + character before boot
./bin/AcmeArsenalRecomp --sandbox --sandbox-stage 2 --sandbox-character "Character 3"
./bin/AcmeArsenalRecomp --sandbox-list                 # show what config/sandbox.toml offers
```
Then start **Battle Mode** from the game's own menu. While sandbox mode is on, the runtime swaps in your stage and character and applies the sandbox rules.

## How it works

The game has no sandbox mode, so this mod reuses Battle Mode's own code path. Six mid-asm hooks (`runtime/mods/sandbox.cpp`) sit at points in the game code:

| Hook | Placed at | Effect while ON |
|---|---|---|
| `SandboxStageHook(stage)` | entry of the "load battle stage" function | a stage listed in `[[stages]]` is replaced with your pick. Anything else (menus, story levels) passes through untouched |
| `SandboxCharacterHook(player, character)` | where a player slot's character id is assigned/spawned | the local player's (`local_player_index`) character becomes your pick. Any id works, including characters the select screen does not offer |
| `SandboxEnemyCountHook(count)` | after the load of Battle Mode's CPU-opponent count | `enemy_count` AI enemies |
| `SandboxWeaponUnlockedHook(r3)` | entry of "is weapon unlocked/available" | always TRUE |
| `SandboxAmmoHook(ammo)` | after the ammo decrement | ammo reset to `ammo_value` |
| `SandboxMatchOverHook(r3)` | entry of "is the match over" | never over. Leave through the pause menu |

Each hook is optional. Any you leave out just means that rule keeps the game's normal behaviour.

### Console
While the game runs, the terminal accepts commands, which take effect at the next stage load or spawn:
```
on | off                 stage <n|name|->     char <n|name|->
enemies <n>              ammo on|off          weapons on|off
endless on|off           discover on|off      stages | chars | status | help
```

## Setting it up for your XEX

The addresses and IDs below are specific to the game binary and are not known in advance. They come from your own `default.xex`. Do this **after** the game boots to its menu (see `docs/CHECKLIST.md`). Before that, the hooks have nothing to act on.

### 1. Find the hook addresses (Ghidra)
Tips that narrow each search quickly:
- **Stage load.** Run with `ACME_LOG_IO=1` and start a battle. The log shows which stage files open. In Ghidra, search for that file name's string (or its directory/extension format string) and follow the references up to the function that takes a stage id or name and builds the path. Its first instruction is the hook address, and the argument register (usually `r3`) goes in `registers`. If that argument is a string pointer, set `stage_argument = "string"` in `config/sandbox.toml`.
- **Character.** Find the character-select screen's confirm handler, or the string table of character model names. Follow the id it stores into the per-player slot structure, then find where the spawn code reads it. Use that point, with `[player-index register, character-id register]`.
- **Enemy count / weapons / ammo / match end.** Search for the Battle Mode options (bot count, score or time limit) in the menu code and follow where the values are read during a match. For ammo, set a watch on the HUD ammo value: the `addi rX, rX, -1` before the store is the instruction, with `after_instruction = true` and that `rX`.
- `TraceArgsHook` (`runtime/hooks/midasm_hooks.cpp`) logs r3–r6 at any address. Put it on a candidate, play, and confirm the values change when you expect.

Uncomment the matching `[[midasm_hook]]` blocks at the end of `config/575207D2.toml`, fill in the addresses and registers, then run `./build.sh` (codegen is required for hooks).

### 2. Discover the IDs
```sh
./bin/AcmeArsenalRecomp --sandbox-discover
```
Play each Battle Mode stage once and pick each character once. Every new stage and character id is logged and appended to `userdata/sandbox_discovered.toml`. Copy those `[[stages]]` / `[[characters]]` blocks into `config/sandbox.toml` and give them real names. Entries with `id = -1` are listed but do nothing.

### 3. Play
```sh
./bin/AcmeArsenalRecomp --sandbox
```

## Verifying the mod logic
`./build/acme_selftest </dev/null` exercises the stage/character/weapon hooks against a sample config: a battle stage is redirected, a non-battle stage is left alone, only the local player's character changes, and weapon checks return TRUE.
