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

| Windows | Linux |
|---|---|
| drag the `.iso` (or folder) onto `install-game.bat` | `./install-game.sh /path/to/acme-arsenal.iso` |

From source:

| Windows (PowerShell) | Linux |
|---|---|
| `.\build.ps1 -Game D:\acme-arsenal.iso` | `./build.sh --game /path/to/acme-arsenal.iso` |

The installer reads `default.xex` from the image first and checks:

- that it really is Acme Arsenal (title ID `575207D2`); any other game is refused before anything is copied;
- that its headers are complete, so a damaged or truncated dump is caught now rather than as a crash later.

It then extracts every file into `game/` and notes the disc's media ID and
version in `game/.acme_install.toml`. Pass `--force` to replace a game that
is already installed.

## 3. Play

| | Windows | Linux |
|---|---|---|
| package | double-click `play.bat` | `./play.sh` |
| from source | `bin\AcmeArsenalRecomp.exe` | `./bin/AcmeArsenalRecomp` |

Run from source in the project root. Options go after the command
(`play.bat --fullscreen`, `./play.sh --sandbox`).

| Option | |
|---|---|
| `--fullscreen` | start fullscreen (F11 or Alt+Enter toggles) |
| `--sandbox` | sandbox mode: choose a stage and a character first (docs/SANDBOX.md) |
| `--input-config <path>` | other keyboard & mouse bindings |
| `--headless` | no window, controllers only |
| `--gpu-threads <n>` | rendering threads (default: one per CPU core); `--gpu-stats` logs the frame rate |
| `--help` | everything else |

Controls: [CONTROLS.md](CONTROLS.md). Saves and settings go in `userdata/`.

## Game version

The executable is recompiled from one specific `default.xex`. A package
remembers which one (`config/recompiled_from.sha256`). If you install a
different disc version, `play.sh` warns you, and the game stops at start-up
because its code no longer matches. Rebuild from source with your disc in that case.

## Making a package

On the machine where you built the game:

| Package | Command |
|---|---|
| Windows, built on Windows | `.\build.ps1 -Package` |
| Windows, cross-compiled on Linux | `./build.sh --windows --package` |
| Linux | `./build.sh --package` (or `./package.sh` after a build) |

This writes `dist/AcmeArsenalRecomp-windows-x86_64.zip` and/or
`dist/AcmeArsenalRecomp-linux-x86_64.tar.gz` (about 2 MB plus the recompiled
code). SDL2 and the C++ runtime are built in, so players need nothing else:

- **Windows:** Windows 10 or 11, 64-bit. The executable only uses DLLs that come with Windows. SmartScreen may warn the first time because it is unsigned.
- **Linux:** a standard desktop (X11, or Wayland through XWayland).
- **Both:** a CPU with AVX (2011 or newer; `-DACME_NATIVE_ARCH=ON` builds for your own CPU only).
  Graphics are rendered on the CPU ([GRAPHICS.md](GRAPHICS.md)): the more cores, the
  better the frame rate, and it will be low on any machine for now.

The package contains no game files; its `game/` folder is empty.

The executable is, however, built from the game's own code. Share the
package only with people who own the game, and don't upload it publicly.
