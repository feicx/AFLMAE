#!/usr/bin/env bash
# run.sh — launch the current G-MAE/SFD/semantic-aware AFLMAE framework.
#
# Usage:
#   ./run.sh <grammar> [duration_sec] [seed_dir] [run_tag]
#   ./run.sh Graphviz_DOT 300 corpus_input graphviz-s1
#
# Environment variables override defaults. Important current-version knobs:
#   AFLMAE_ALPHA=0.4 AFLMAE_BETA=0.6 AFLMAE_GAMMA=5
#   AFLMAE_P=3 AFLMAE_MU=10 AFLMAE_KPOP=8
#   AFLMAE_GEN_TOKEN_MIN=1 AFLMAE_GEN_TOKEN_MAX=500
#   AFLMAE_SEED=1 AFLMAE_USE_PIPE=1
#   AFLMAE_TARGET=./target AFLMAE_RESULTS_DIR=results_run
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

GRAMMAR="${1:-${AFLMAE_GRAMMAR:-}}"
DURATION="${2:-${AFLMAE_DURATION:-60}}"
SEED_DIR="${3:-${AFLMAE_SEED_DIR:-corpus_input}}"
RUN_TAG="${4:-${AFLMAE_RUN_TAG:-run-$(date +%Y%m%d-%H%M%S)}}"
TARGET="${AFLMAE_TARGET:-./target}"
RESULTS_DIR="${AFLMAE_RESULTS_DIR:-results_run}"

if [[ -z "$GRAMMAR" ]]; then
    echo "Usage: $0 <grammar> [duration_sec] [seed_dir] [run_tag]" >&2
    echo "  grammar: directory under grammars/ (for example Graphviz_DOT or json-c)" >&2
    exit 2
fi
if ! [[ "$DURATION" =~ ^[1-9][0-9]*$ ]]; then
    echo "[!] duration must be a positive integer: $DURATION" >&2
    exit 2
fi

GRAMMAR_DIR="grammars/$GRAMMAR"
for rule in TokenType.rule FSM.rule TokenSet.rule; do
    if [[ ! -f "$GRAMMAR_DIR/$rule" ]]; then
        echo "[!] missing grammar rule: $GRAMMAR_DIR/$rule" >&2
        exit 1
    fi
done

if [[ -f .afl_env ]]; then
    # shellcheck disable=SC1091
    source .afl_env
fi

for executable in build/aflmae afl-showmap "$TARGET"; do
    if [[ ! -x "$executable" ]]; then
        echo "[!] missing executable: $executable" >&2
        echo "    Run ./build.sh first and provide an AFL-instrumented target." >&2
        exit 1
    fi
done

mkdir -p "$SEED_DIR" corpus_output exception "$RESULTS_DIR/$RUN_TAG"

if [[ -f "$SEED_DIR/semantic/Semantic.rule" ]]; then
    echo "[*] local semantic rules: $SEED_DIR/semantic/Semantic.rule"
else
    echo "[*] local semantic rules: disabled (legacy grammar-only mode)"
fi
if [[ -f "$SEED_DIR/semantic/Outer.template" ]]; then
    echo "[*] execution wrapper: $SEED_DIR/semantic/Outer.template"
fi

export AFLMAE_GRAMMAR="$GRAMMAR"
export AFLMAE_DURATION="$DURATION"
export AFLMAE_SEED_DIR="$SEED_DIR"
export AFLMAE_RUN_TAG="$RUN_TAG"
export AFLMAE_RESULTS_DIR="$RESULTS_DIR"
export AFLMAE_TARGET="$TARGET"

echo "=== AFLMAE current release ==="
echo "grammar=$GRAMMAR duration=${DURATION}s seed_dir=$SEED_DIR"
echo "run_tag=$RUN_TAG target=$TARGET"
echo "alpha=${AFLMAE_ALPHA:-0.4} beta=${AFLMAE_BETA:-0.6} gamma=${AFLMAE_GAMMA:-5}"
echo "P=${AFLMAE_P:-3} mu=${AFLMAE_MU:-${AFLMAE_MU_COOL:-10}} K_pop=${AFLMAE_KPOP:-8}"

RUN_DIR="$RESULTS_DIR/$RUN_TAG"

# Keep corpus_output reusable without letting stale generated files leak into
# this run's final snapshot. Previous files remain recoverable with this run.
if find corpus_output -maxdepth 1 -type f -name 'corpus_*.txt' -print -quit | grep -q .; then
    PREVIOUS_CORPUS_DIR="$RUN_DIR/preexisting_corpus_output"
    mkdir -p "$PREVIOUS_CORPUS_DIR"
    find corpus_output -maxdepth 1 -type f -name 'corpus_*.txt' \
        -exec mv -f -- {} "$PREVIOUS_CORPUS_DIR/" \;
    echo "[*] previous working corpus archived: $PREVIOUS_CORPUS_DIR"
fi

set +e
./build/aflmae 2>&1 | tee "$RUN_DIR/run.log"
status=${PIPESTATUS[0]}
set -e

# Preserve the final live corpus next to the run statistics. The framework
# also keeps the conventional working copy in ./corpus_output.
mkdir -p "$RUN_DIR/corpus_output"
find corpus_output -maxdepth 1 -type f -exec cp -f -- {} "$RUN_DIR/corpus_output/" \;

if [[ $status -ne 0 ]]; then
    echo "[!] AFLMAE exited with status $status; see $RUN_DIR/run.log" >&2
    exit "$status"
fi
echo "[+] results: $RUN_DIR"
