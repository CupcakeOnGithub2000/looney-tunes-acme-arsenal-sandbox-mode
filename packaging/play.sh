#!/usr/bin/env bash
# Starts Looney Tunes: Acme Arsenal (recompiled). Extra options are passed on,
# for example:  ./play.sh --fullscreen   or   ./play.sh --sandbox
# Run ./AcmeArsenalRecomp --help for the full list.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")"

if [[ ! -f game/default.xex ]]; then
    echo "The game is not installed yet. This needs your own copy of"
    echo "Looney Tunes: Acme Arsenal for Xbox 360. Install it with:"
    echo "    ./install-game.sh /path/to/acme-arsenal.iso"
    echo "or, for an already-extracted disc:"
    echo "    ./install-game.sh /path/to/extracted-disc-folder"
    exit 1
fi

if [[ -f config/recompiled_from.sha256 ]] && command -v sha256sum >/dev/null; then
    if [[ "$(sha256sum game/default.xex | cut -d' ' -f1)" != "$(cat config/recompiled_from.sha256)" ]]; then
        echo "warning: the installed game is not the version this build was recompiled from." >&2
        echo "         It will probably not work. Install the same disc version (see docs/PLAYING.md)." >&2
    fi
fi

exec ./AcmeArsenalRecomp "$@"
