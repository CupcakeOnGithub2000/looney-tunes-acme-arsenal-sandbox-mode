#!/usr/bin/env bash
# =============================================================================
#  Makes a self-contained PC package from a finished build:
#      dist/AcmeArsenalRecomp-linux-x86_64.tar.gz     (build dir "build")
#      dist/AcmeArsenalRecomp-windows-x86_64.zip      (build dir "build-win",
#                                                      from ./build.sh --windows)
#
#  Usage: ./package.sh [build-dir]        (default: build; run ./build.sh first)
#  On Windows, .\build.ps1 -Package does the same.
#
#  The package holds the game executable, the installer, configs, docs and
#  launchers. SDL2 is linked in statically, so players need nothing else
#  installed. It holds NO game data: players install their own copy of the
#  game with install-game.sh, which checks the title ID (575207D2).
#
#  The executable is built from the game's own code (recompiled from your
#  default.xex). Share the package only with people who own the game, and do
#  not upload it publicly.
# =============================================================================
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT"
BUILD_DIR="${1:-build}"
NAME="AcmeArsenalRecomp"
die() { printf '\033[1;31merror:\033[0m %s\n' "$*" >&2; exit 1; }

[[ -f "$BUILD_DIR/CMakeCache.txt" ]] || die "$BUILD_DIR is not a configured build directory"
BIN_DIR="$(sed -n 's/^ACME_BIN_DIR:PATH=//p' "$BUILD_DIR/CMakeCache.txt")"
BIN_DIR="${BIN_DIR:-$ROOT/bin}"
if [[ -f "$BIN_DIR/AcmeArsenalRecomp.exe" ]]; then
    PLATFORM="windows" EXE=".exe"
    ARCHIVE="dist/$NAME-windows-x86_64.zip"
else
    PLATFORM="linux" EXE=""
    ARCHIVE="dist/$NAME-linux-$(uname -m).tar.gz"
fi
STAGE="dist/$PLATFORM/$NAME"

[[ -f "$BIN_DIR/AcmeArsenalRecomp$EXE" ]] || die "$BIN_DIR/AcmeArsenalRecomp$EXE not built yet; run ./build.sh first"
[[ -f "$BIN_DIR/acme_install$EXE" ]] || die "$BIN_DIR/acme_install$EXE not built yet; run ./build.sh first"

rm -rf "$STAGE" "$ARCHIVE"
cmake --install "$BUILD_DIR" --prefix "$STAGE" >/dev/null

# Remember which default.xex the executable was recompiled from: the launcher
# warns when the installed game is a different version.
if [[ -f game/default.xex ]]; then
    sha256sum game/default.xex | cut -d' ' -f1 > "$STAGE/config/recompiled_from.sha256"
fi

# Strip debug info from the shipped binary (keeps exported symbols for crash logs).
STRIP="$(command -v llvm-strip || command -v llvm-strip-18 || command -v strip || true)"
if [[ -n "$STRIP" ]]; then
    "$STRIP" --strip-debug "$STAGE/AcmeArsenalRecomp$EXE" "$STAGE/acme_install$EXE" 2>/dev/null || true
fi

# Nothing from game/ or userdata/ may end up in the package.
if [[ -n "$(find "$STAGE/game" "$STAGE/userdata" -mindepth 1 -print -quit)" ]]; then
    die "game/ or userdata/ in the package is not empty; refusing to package game data"
fi

if [[ "$PLATFORM" == windows ]]; then
    python3 -I -c 'import shutil, sys; shutil.make_archive(sys.argv[1], "zip", sys.argv[2], sys.argv[3])' \
        "${ARCHIVE%.zip}" "dist/$PLATFORM" "$NAME"
    HOWTO="Unzip, then run install-game.bat (drag your .iso onto it) and play.bat"
else
    tar -C "dist/$PLATFORM" -czf "$ARCHIVE" "$NAME"
    HOWTO="Unpack, then: ./install-game.sh <your-acme-arsenal.iso>  and  ./play.sh"
fi
printf '\033[1;36m==>\033[0m %s (%s)\n' "$ARCHIVE" "$(du -h "$ARCHIVE" | cut -f1)"
echo "    $HOWTO"
echo "    The executable contains recompiled game code: share it only with people who own the game."
