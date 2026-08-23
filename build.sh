#!/usr/bin/env bash
#
# build.sh — one-key build for AFLMAE.
#
# Does two things:
#   1. Obtains AFL++ source (preferring the bundled vendor archive), overlays
#      the AFLMAE-customized afl-showmap.c,
#      and builds afl-showmap + afl-clang-fast.
#   2. Compiles the AFLMAE framework binary (CMake, Release).
#
# Run once on a fresh Ubuntu machine/container.
# Requires: build-essential, cmake, git, clang, llvm, lld (see setup steps
# in README.md).
#
# Usage:
#   bash build.sh                 # full build
#   bash build.sh --no-afl        # skip AFL++ clone/build (already done)
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

AFLPP_DIR="$SCRIPT_DIR/aflpp"
AFLPP_TAG="v4.35c"
# Keep both spellings for compatibility with the existing checkout (which
# currently uses `vender`) and the conventional `vendor` directory name.
VENDOR_DIRS=("$SCRIPT_DIR/vendor" "$SCRIPT_DIR/vender")
NO_AFL=0
for arg in "$@"; do
    case "$arg" in
        --no-afl) NO_AFL=1 ;;
        *) echo "[!] unknown arg: $arg" >&2; exit 2 ;;
    esac
done

# ---------------------------------------------------------------------------
# 1. Build AFLMAE-adapted afl-showmap + afl-clang-fast
# ---------------------------------------------------------------------------
if [[ $NO_AFL -eq 0 ]]; then
    echo "=== [build] AFL++ ($AFLPP_TAG) ==="
    if [[ ! -d "$AFLPP_DIR/.git" ]]; then
        # Prefer a checked-in archive so offline/reproducible builds work.
        AFLPP_ARCHIVE=""
        for vendor_dir in "${VENDOR_DIRS[@]}"; do
            if [[ -d "$vendor_dir" ]]; then
                # Prefer the archive matching the pinned version, then any
                # AFL++ tarball supplied by the user.
                for candidate in \
                    "$vendor_dir/AFLplusplus-${AFLPP_TAG#v}.tar.gz" \
                    "$vendor_dir/AFLplusplus-${AFLPP_TAG#v}.tar" \
                    "$vendor_dir"/AFLplusplus-*.tar.gz \
                    "$vendor_dir"/AFLplusplus-*.tar; do
                    if [[ -f "$candidate" ]]; then
                        AFLPP_ARCHIVE="$candidate"
                        break 2
                    fi
                done
            fi
        done

        if [[ -n "$AFLPP_ARCHIVE" ]]; then
            echo "[*] using bundled AFL++ archive: $AFLPP_ARCHIVE"
            AFLPP_TMP="$(mktemp -d)"
            trap 'rm -rf "$AFLPP_TMP"' EXIT
            tar -xf "$AFLPP_ARCHIVE" -C "$AFLPP_TMP"
            AFLPP_EXTRACTED="$(find "$AFLPP_TMP" -mindepth 1 -maxdepth 1 -type d -print -quit)"
            if [[ -z "$AFLPP_EXTRACTED" ]]; then
                echo "[!] AFL++ archive has no top-level directory: $AFLPP_ARCHIVE" >&2
                exit 1
            fi
            mv "$AFLPP_EXTRACTED" "$AFLPP_DIR"
            rm -rf "$AFLPP_TMP"
            trap - EXIT
        else
            echo "[*] no bundled AFL++ archive found; downloading $AFLPP_TAG"
            git clone --depth 1 --branch "$AFLPP_TAG" \
                https://github.com/AFLplusplus/AFLplusplus.git "$AFLPP_DIR"
        fi
    else
        echo "[*] AFL++ already cloned at $AFLPP_DIR"
    fi

    # Overlay our customized afl-showmap.c (adds -P pipe mode + .abnormal marker).
    cp -f "$SCRIPT_DIR/showmap-for-aflmae/afl-showmap.c" "$AFLPP_DIR/src/afl-showmap.c"

    echo "[*] building AFL++ ..."
    cd "$AFLPP_DIR"
    make distrib -j"$(nproc)" || make all -j"$(nproc)"
    cd "$SCRIPT_DIR"

    cp -f "$AFLPP_DIR/afl-showmap" "$SCRIPT_DIR/afl-showmap"
    chmod +x "$SCRIPT_DIR/afl-showmap"

    # Persist env so run.sh finds the tooling.
    {
        echo "export AFLPP_DIR=\"$AFLPP_DIR\""
        echo "export PATH=\"$AFLPP_DIR:\$PATH\""
        echo "export AFL_QUIET=1"
    } > "$SCRIPT_DIR/.afl_env"
    echo "[+] afl-showmap + afl-clang-fast ready"
fi

# ---------------------------------------------------------------------------
# 2. Build AFLMAE framework
# ---------------------------------------------------------------------------
echo "=== [build] AFLMAE framework ==="
BUILD_TYPE="${BUILD_TYPE:-Release}"
BUILD_DIR="$SCRIPT_DIR/build"

cmake -S "$SCRIPT_DIR" -B "$BUILD_DIR" \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE"
cmake --build "$BUILD_DIR" --parallel "$(nproc)"

if [[ -x "$SCRIPT_DIR/build/aflmae" ]]; then
    echo
    echo "=== [build] done ==="
    echo "  binary:      $SCRIPT_DIR/build/aflmae"
    echo "  afl-showmap: $SCRIPT_DIR/afl-showmap"
    echo
    echo "Quick test (needs ./target + ./afl-showmap):"
    echo "  ./run.sh Graphviz_DOT 10 corpus_input smoke"
else
    echo "[!] build failed: build/aflmae not found" >&2
    exit 1
fi
