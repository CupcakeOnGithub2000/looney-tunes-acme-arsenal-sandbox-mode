#!/usr/bin/env bash
# =============================================================================
#  Makes a self-contained PC package from a finished build:
#      dist/AcmeArsenalRecomp-linux-x86_64.tar.gz
#
#  Usage: ./package.sh [build-dir]        (default: build; run ./build.sh first)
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
ARCH="$(uname -m)"
STAGE="dist/$NAME"
ARCHIVE="dist/$NAME-linux-$ARCH.tar.gz"

die() { printf '\033[1;31merror:\033[0m %s\n' "$*" >&2; exit 1; }
[[ -x bin/AcmeArsenalRecomp ]] || die "bin/AcmeArsenalRecomp not built yet; run ./build.sh first"
[[ -x bin/acme_install ]] || die "bin/acme_install not built yet; run ./build.sh first"

rm -rf "$STAGE" "$ARCHIVE"
cmake --install "$BUILD_DIR" --prefix "$STAGE" >/dev/null

# Remember which default.xex the executable was recompiled from: the launcher
# warns when the installed game is a different version.
if [[ -f game/default.xex ]]; then
    sha256sum game/default.xex | cut -d' ' -f1 > "$STAGE/config/recompiled_from.sha256"
fi

# Strip debug info from the shipped binary (keeps exported symbols for crash logs).
if command -v llvm-strip >/dev/null; then
    llvm-strip --strip-debug "$STAGE/AcmeArsenalRecomp" "$STAGE/acme_install"
elif command -v strip >/dev/null; then
    strip --strip-debug "$STAGE/AcmeArsenalRecomp" "$STAGE/acme_install"
fi

# Nothing from game/ or userdata/ may end up in the package.
if [[ -n "$(find "$STAGE/game" "$STAGE/userdata" -mindepth 1 -print -quit)" ]]; then
    die "game/ or userdata/ in the package is not empty; refusing to package game data"
fi

tar -C dist -czf "$ARCHIVE" "$NAME"
printf '\033[1;36m==>\033[0m %s (%s)\n' "$ARCHIVE" "$(du -h "$ARCHIVE" | cut -f1)"
echo "    Unpack, then: ./install-game.sh <your-acme-arsenal.iso>  and  ./play.sh"
echo "    The executable contains recompiled game code: share it only with people who own the game."
