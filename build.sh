#!/usr/bin/env bash
# =============================================================================
#  Acme Arsenal (575207D2) recompilation pipeline, Linux, Clang + Ninja.
#  Needs your own copy of the Xbox 360 game (disc image or extracted disc).
#
#    0. install the game (--game)          -> game/   (title ID checked)
#    1. clone XenonRecomp (pinned)         -> tools/XenonRecomp
#    2. build XenonAnalyse, XenonRecomp, find_helpers, acme_install
#    3. check the helper addresses in config/575207D2.toml
#    4. XenonAnalyse: jump tables           -> config/575207D2_switch_tables.toml
#    5. XenonRecomp: C++ codegen            -> ppc/
#    6. re-configure + build the game       -> bin/AcmeArsenalRecomp
#
#  Run from anywhere; every path is relative to the project root.
#
#  Options:
#    --game PATH         install the game from your disc image (.iso) or an
#                        extracted disc folder into game/ first
#    --find-helpers      print helper addresses found in game/default.xex and stop
#    --autofill          with --find-helpers: write them into the TOML (zeros only)
#    --reanalyse         regenerate the switch-table TOML (the old one is backed up)
#    --tools-only        stop after step 2
#    --codegen-only      stop after step 5
#    --skip-codegen      skip steps 3-5 (rebuild the runtime against existing ppc/)
#    --release           CMAKE_BUILD_TYPE=Release (default RelWithDebInfo)
#    --clean             delete build/ and ppc/*.cpp|h before starting
#    --windows           also cross-compile the game for Windows (MinGW-w64 +
#                        Clang) into bin/windows/; the tools still run here
#    --package           after building, make dist/AcmeArsenalRecomp-linux-x86_64.tar.gz
#                        (with --windows also dist/AcmeArsenalRecomp-windows-x86_64.zip)
#    -j N                parallel jobs (default: nproc)
# =============================================================================
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT"

XENONRECOMP_URL="https://github.com/hedge-dev/XenonRecomp"
XENONRECOMP_REV="ddd128bcca99fe8bfbb99bea583c972351fa6ace"   # tested revision (2025-08-04)

TOML="config/575207D2.toml"
SWITCH_TOML="config/575207D2_switch_tables.toml"
XEX="game/default.xex"
BUILD_DIR="build"
BUILD_TYPE="RelWithDebInfo"
JOBS="$(nproc 2>/dev/null || echo 4)"

GAME_SOURCE="" WINDOWS=0 PACKAGE=0 FIND_HELPERS=0 AUTOFILL=0 REANALYSE=0 TOOLS_ONLY=0 CODEGEN_ONLY=0 SKIP_CODEGEN=0 CLEAN=0
while [[ $# -gt 0 ]]; do
    case "$1" in
        --game)         GAME_SOURCE="${2:?--game needs a path}"; shift ;;
        --package)      PACKAGE=1 ;;
        --windows)      WINDOWS=1 ;;
        --find-helpers) FIND_HELPERS=1 ;;
        --autofill)     AUTOFILL=1 ;;
        --reanalyse)    REANALYSE=1 ;;
        --tools-only)   TOOLS_ONLY=1 ;;
        --codegen-only) CODEGEN_ONLY=1 ;;
        --skip-codegen) SKIP_CODEGEN=1 ;;
        --release)      BUILD_TYPE="Release" ;;
        --clean)        CLEAN=1 ;;
        -j)             JOBS="$2"; shift ;;
        -h|--help)      sed -n '2,35p' "$0"; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done

log()  { printf '\033[1;36m==>\033[0m %s\n' "$*"; }
warn() { printf '\033[1;33mwarning:\033[0m %s\n' "$*" >&2; }
die()  { printf '\033[1;31merror:\033[0m %s\n' "$*" >&2; exit 1; }

# ---- 0. prerequisites --------------------------------------------------------
for tool in git cmake ninja clang clang++; do
    command -v "$tool" >/dev/null || die "'$tool' not found (apt install git cmake ninja-build clang-18)"
done
CLANG_MAJOR="$(clang -dumpversion | cut -d. -f1)"
(( CLANG_MAJOR >= 18 )) || die "clang $CLANG_MAJOR found; XenonRecomp needs clang 18+ (set CC/CXX or update-alternatives)"
CMAKE_VER="$(cmake --version | head -1 | awk '{print $3}')"
[[ "$(printf '%s\n3.20\n' "$CMAKE_VER" | sort -V | head -1)" == "3.20" ]] || die "cmake $CMAKE_VER found; need 3.20+"

if (( CLEAN )); then
    log "cleaning $BUILD_DIR/ and ppc/"
    rm -rf "$BUILD_DIR"
    find ppc -maxdepth 1 -type f \( -name '*.cpp' -o -name '*.h' \) -delete
fi

# ---- 1. XenonRecomp ----------------------------------------------------------
if [[ ! -f tools/XenonRecomp/CMakeLists.txt ]]; then
    log "cloning XenonRecomp @ ${XENONRECOMP_REV:0:7}"
    git clone "$XENONRECOMP_URL" tools/XenonRecomp
    git -C tools/XenonRecomp checkout --quiet "$XENONRECOMP_REV"
    git -C tools/XenonRecomp submodule update --init --recursive
fi
HAVE_REV="$(git -C tools/XenonRecomp rev-parse HEAD)"
[[ "$HAVE_REV" == "$XENONRECOMP_REV" ]] || warn "tools/XenonRecomp is at ${HAVE_REV:0:7}, not the tested ${XENONRECOMP_REV:0:7}"

configure() {
    cmake -S . -B "$BUILD_DIR" -G Ninja \
        -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
        -DCMAKE_BUILD_TYPE="$BUILD_TYPE" >/dev/null
}

# ---- 2. tools ----------------------------------------------------------------
log "configuring ($BUILD_TYPE)"
configure
log "building XenonAnalyse, XenonRecomp, find_helpers, acme_install"
cmake --build "$BUILD_DIR" -j "$JOBS" --target XenonAnalyse XenonRecomp find_helpers acme_install

XENON_ANALYSE="$BUILD_DIR/XenonRecomp/XenonAnalyse/XenonAnalyse"
XENON_RECOMP="$BUILD_DIR/XenonRecomp/XenonRecomp/XenonRecomp"
FIND_HELPERS_BIN="$BUILD_DIR/find_helpers"
PPC_CONTEXT_H="tools/XenonRecomp/XenonUtils/ppc_context.h"

(( TOOLS_ONLY )) && { log "tools built"; exit 0; }

# ---- game files (your own copy; nothing is downloaded) --------------------------
if [[ -n "$GAME_SOURCE" ]]; then
    log "installing the game from $GAME_SOURCE"
    ./bin/acme_install "$GAME_SOURCE" --dest game $( [[ -f "$XEX" ]] && echo --force )
fi
if [[ ! -f "$XEX" ]]; then
    die "the game is not installed. This project needs your own copy of Looney Tunes: Acme Arsenal (Xbox 360):
       ./build.sh --game /path/to/acme-arsenal.iso      (disc image)
       ./build.sh --game /path/to/extracted-disc/       (folder with default.xex)"
fi
./bin/acme_install game --verify-only >/dev/null || die "$XEX is not Looney Tunes: Acme Arsenal (575207D2); see the message above"
log "input: $XEX  sha256 $(sha256sum "$XEX" | cut -c1-16)…"

# With a title update configured, analyse the patched XEX.
ANALYSE_XEX="$XEX"
if grep -qE '^[[:space:]]*patched_file_path' "$TOML"; then
    PATCHED="config/$(sed -nE 's/^[[:space:]]*patched_file_path[[:space:]]*=[[:space:]]*"([^"]+)".*/\1/p' "$TOML")"
    [[ -f "$PATCHED" ]] && ANALYSE_XEX="$PATCHED" || warn "TU configured but $PATCHED does not exist yet (XenonRecomp creates it)"
fi

HELPER_KEYS=(restgprlr_14_address savegprlr_14_address restfpr_14_address savefpr_14_address
             restvmx_14_address savevmx_14_address restvmx_64_address savevmx_64_address)

# ---- 3. helper addresses -----------------------------------------------------
if (( FIND_HELPERS )); then
    log "scanning $ANALYSE_XEX for register save/restore helpers"
    set +e
    FOUND="$("$FIND_HELPERS_BIN" "$ANALYSE_XEX")"
    FH_STATUS=$?
    set -e
    echo "$FOUND"
    if (( AUTOFILL )); then
        while IFS= read -r line; do
            [[ "$line" =~ ^([a-z0-9_]+)\ =\ (0x[0-9A-F]+)$ ]] || continue
            key="${BASH_REMATCH[1]}" addr="${BASH_REMATCH[2]}"
            if grep -qE "^${key}[[:space:]]*=[[:space:]]*0x0+([[:space:]]|$)" "$TOML"; then
                sed -i -E "s/^(${key}[[:space:]]*=[[:space:]]*)0x0+/\1${addr}/" "$TOML"
                log "  wrote $key = $addr"
            else
                log "  kept existing $key (not zero)"
            fi
        done <<< "$FOUND"
    fi
    exit "$FH_STATUS"
fi

if (( ! SKIP_CODEGEN )); then
    MISSING=()
    for key in "${HELPER_KEYS[@]}"; do
        if grep -qE "^${key}[[:space:]]*=[[:space:]]*0x0+([[:space:]]|$)" "$TOML" || ! grep -qE "^${key}[[:space:]]*=" "$TOML"; then
            MISSING+=("$key")
        fi
    done
    if (( ${#MISSING[@]} )); then
        warn "these helper addresses in $TOML are still zero: ${MISSING[*]}"
        echo "    Run: ./build.sh --find-helpers --autofill   (or see docs/CHECKLIST.md section 1)" >&2
        die "refusing to run XenonRecomp with missing helpers (the output would be silently wrong)"
    fi

    # ---- 4. jump tables ------------------------------------------------------
    if [[ ! -f "$SWITCH_TOML" || $REANALYSE -eq 1 ]]; then
        if [[ -f "$SWITCH_TOML" ]]; then
            BACKUP="$SWITCH_TOML.$(date +%Y%m%d-%H%M%S).bak"
            cp "$SWITCH_TOML" "$BACKUP"
            log "backed up old switch tables to $BACKUP"
        fi
        log "XenonAnalyse: detecting jump tables"
        "$XENON_ANALYSE" "$ANALYSE_XEX" "$SWITCH_TOML"
        log "  $(grep -c '^\[\[switch\]\]' "$SWITCH_TOML" || true) jump tables -> $SWITCH_TOML"
    else
        log "keeping existing $SWITCH_TOML (use --reanalyse to regenerate)"
    fi

    # ---- 5. codegen ------------------------------------------------------------
    mkdir -p ppc
    log "XenonRecomp: generating C++ into ppc/ (this takes a while and several GB of RAM)"
    "$XENON_RECOMP" "$TOML" "$PPC_CONTEXT_H" 2>&1 | tee "$BUILD_DIR/xenonrecomp.log"
    [[ -f ppc/ppc_config.h ]] || die "XenonRecomp produced no output; see $BUILD_DIR/xenonrecomp.log"
    log "  $(ls ppc/ppc_recomp.*.cpp | wc -l) translation units; warnings saved in $BUILD_DIR/xenonrecomp.log"
    grep -iE 'error|unimplemented|unrecognized' "$BUILD_DIR/xenonrecomp.log" | head -20 || true
fi

(( CODEGEN_ONLY )) && { log "codegen done"; exit 0; }

# ---- 6. game -----------------------------------------------------------------
[[ -f ppc/ppc_config.h ]] || die "ppc/ is empty; run without --skip-codegen first"
log "re-configuring with the generated sources"
configure
log "building AcmeArsenalRecomp (-j $JOBS)"
cmake --build "$BUILD_DIR" -j "$JOBS" --target AcmeArsenalRecomp

log "done: ./bin/AcmeArsenalRecomp   (run from $ROOT; sandbox mode: --sandbox)"

if (( WINDOWS )); then
    command -v x86_64-w64-mingw32-g++-posix >/dev/null || die "MinGW-w64 not found (apt install mingw-w64 g++-mingw-w64-x86-64-posix)"
    command -v ld.lld >/dev/null || die "ld.lld not found (apt install lld-18, or lld)"
    WIN_BUILD_DIR="build-win"
    log "configuring the Windows build ($WIN_BUILD_DIR/)"
    cmake -S . -B "$WIN_BUILD_DIR" -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-x86_64.cmake \
        -DCMAKE_BUILD_TYPE="$BUILD_TYPE" -DACME_BIN_DIR="$ROOT/bin/windows" >/dev/null
    log "building AcmeArsenalRecomp.exe and acme_install.exe (-j $JOBS)"
    cmake --build "$WIN_BUILD_DIR" -j "$JOBS" --target AcmeArsenalRecomp acme_install
    log "done: bin/windows/AcmeArsenalRecomp.exe"
fi

if (( PACKAGE )); then
    ./package.sh "$BUILD_DIR"
    (( WINDOWS )) && ./package.sh build-win
fi
