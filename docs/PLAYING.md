# Installing and playing

This project needs **your own copy** of Looney Tunes: Acme Arsenal for
Xbox 360 (title ID `575207D2`). No game files come with it, nothing is
downloaded, and both the build and the game refuse to run without it.

## 1. Dump your disc

Any of these works:

- a full disc image (`.iso`, as made by a Redump-style dump, XGD2)
- a game-partition image (XISO)
- a folder with the extracted disc (`default.xex` at its top level)

The `default.xex` straight from the disc is fine: it does not need to be
decrypted first. The recompiler handles the retail encryption and compression.

## 2. Install it

From a downloaded package:

```sh
./install-game.sh /path/to/acme-arsenal.iso
```

From source:

```sh
./build.sh --game /path/to/acme-arsenal.iso
```

The installer reads `default.xex` from the image first and checks:

- that it really is Acme Arsenal (title ID `575207D2`); any other game is refused before anything is copied;
- that its headers are complete, so a damaged or truncated dump is caught now rather than as a crash later.

It then extracts every file into `game/` and notes the disc's media ID and
version in `game/.acme_install.toml`. Pass `--force` to replace a game that
is already installed.

## 3. Play

```sh
./play.sh                  # from a package
./bin/AcmeArsenalRecomp    # from source, run in the project root
```

| Option | |
|---|---|
| `--fullscreen` | start fullscreen (F11 or Alt+Enter toggles) |
| `--sandbox` | sandbox mode: choose a stage and a character first (docs/SANDBOX.md) |
| `--input-config <path>` | other keyboard & mouse bindings |
| `--headless` | no window, controllers only |
| `--help` | everything else |

Controls: [CONTROLS.md](CONTROLS.md). Saves and settings go in `userdata/`.

## Game version

The executable is recompiled from one specific `default.xex`. A package
remembers which one (`config/recompiled_from.sha256`). If you install a
different disc version, `play.sh` warns you, and the game stops at start-up
because its code no longer matches. Rebuild from source with your disc in that case.

## Making a package

On the machine where you built the game:

```sh
./build.sh --package        # or ./package.sh after a build
```

This writes `dist/AcmeArsenalRecomp-linux-x86_64.tar.gz` (about 2 MB plus the
recompiled code). It includes SDL2 and the C++ runtime, so it needs nothing
installed except a standard Linux desktop (X11 or Wayland through XWayland). It contains no game files; the
`game/` folder in it is empty.

The executable is, however, built from the game's own code. Share the
package only with people who own the game, and don't upload it publicly.
