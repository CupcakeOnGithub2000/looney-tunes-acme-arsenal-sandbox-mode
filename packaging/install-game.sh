#!/usr/bin/env bash
# Installs your own copy of Looney Tunes: Acme Arsenal (Xbox 360) into game/.
#   ./install-game.sh /path/to/acme-arsenal.iso        (disc image)
#   ./install-game.sh /path/to/extracted-disc-folder   (folder with default.xex)
# Add --force to replace a game that is already installed.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")"
if [[ $# -lt 1 ]]; then
    sed -n '2,5p' "$0"
    exit 2
fi
SOURCE="$1"; shift
# Resolve relative paths against where the user ran the script from.
[[ "$SOURCE" = /* ]] || SOURCE="$OLDPWD/$SOURCE"
exec ./acme_install "$SOURCE" --dest game "$@"
