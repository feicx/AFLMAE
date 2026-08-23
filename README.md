# AFLMAE — Master-Apprentice Evolutionary Grammar-Aware Fuzzing

AFLMAE (AFL with **M**aster **A**pprentice **E**volution) is a coverage-guided,
grammar-aware fuzzing framework built on AFL++. It uses a **master-apprentice evolution** 
(MAE) algorithm combining **path relinking** and **grammar-aware mutation** to 
generate syntactically valid inputs that deeply explore target parser code.

This is the **general-purpose** AFLMAE distribution: a self-contained C project
plus two scripts that set up the toolchain and build the framework. Point it at
any text-parsing target by writing a grammar and a small harness.

> **Platform**: Ubuntu 20.04+ / Debian-based Linux (server or container).
> The framework is a native C99 project (GNU extensions, CMake >= 3.16).

---

## Table of Contents

- [How It Works](#how-it-works)
- [Directory Structure](#directory-structure)
- [Quick Start](#quick-start)
- [Setup (one-time)](#setup-one-time)
- [Build](#build)
- [Configuration Parameters](#configuration-parameters)
- [Running AFLMAE](#running-aflmae)
- [Grammar Rule Files](#grammar-rule-files)
  - [Compiler-oriented mental model](#compiler-oriented-mental-model)
  - [1. TokenType.rule](#1-tokentyperule--lexical-token-definitions)
  - [2. FSM.rule](#2-fsmrule--finite-state-automaton)
  - [3. TokenSet.rule](#3-tokensetrule--grammar-productions)
  - [4. validation.json](#4-validationjson--grammar-test-suite)
- [Local Semantic Constraints](#local-semantic-constraints)
  - [1. Semantic package](#1-semantic-package--directory-and-activation)
  - [2. Semantic.rule](#2-semanticrule--local-stp-constraints)
  - [3. Outer.template](#3-outertemplate--target-input-wrapper)
  - [4. Writing and validation workflow](#4-recommended-writing-and-validation-workflow)
- [Writing Grammar Rules for a New Target](#writing-grammar-rules-for-a-new-target)
- [Output & Results](#output--results)
- [Safety and Authorized Use](#safety-and-authorized-use)
- [License](#license)

---

## How It Works

AFLMAE extends coverage-guided fuzzing with a generation-based
**master-apprentice evolution (G-MAE)** loop:

```
1. Build M/A populations  select master and apprentice groups from external,
                          corpus, bridge, return, and generated seeds
2. Match pairs            construct behavior-first, grammar/semantic-feasible
                          maximum-cardinality M/A matching
3. Directed PR            execute PR(A, M) for every selected pair
4. Build neighborhoods    enumerate grammar- and local-semantic-constrained
                          terminal, sequence, and structural candidates
5. Select & admit         advance only along decreasing GSD, retain live
                          new-edge candidates, and archive fusion-region R_Q
6. Rebuild generation     after P complete pair rounds, form the next master
                          population from final R_Q returns
```

**Key mechanisms**:

- **Grammar-Structural Distance (GSD)** — a hierarchical tree-edit distance
  between two parsed token trees that compares lexical contents, grammar
  types, sibling order, and nesting. It provides the direction of movement
  during path relinking (separate from runtime coverage).
- **Directed Path Relinking** — each selected pair executes `PR(A, M)`, moving
  the apprentice-side initial state toward the master guide. At each step,
  AFLMAE executes the complete generated
  neighborhood. Only candidates with a strictly smaller GSD than the current
  state may advance the trajectory. Eligible candidates are ranked jointly by
  distance and coverage potential, with the next state sampled from the best
  `gamma` candidates.
- **Grammar + Local-Semantic Mutator** — terminal-token, sibling-sequence, and
  composite-structure mutations remain inside the grammar and, when an
  optional seed-local semantic package is present, also preserve exact-string,
  semantic-type, and recursive path constraints.
- **Length-conditioned Generator** — a grammar-automaton random walk that
  injects fresh structurally diverse seeds when the active pair stagnates.
- **Coverage-responsible Corpus** — candidates that discover live new edges
  may enter the corpus immediately; ownership and maintenance keep the live
  corpus compact while preserving edge responsibility.
- **Persistent Forkserver Execution** — by default, candidate bytes are
  serialized in memory and sent through a bidirectional pipe to one long-lived
  `afl-showmap -P` process. The AFL forkserver is reused across inputs, avoiding
  repeated shell startup, shared-memory initialization, and forkserver
  handshakes. The target itself is still started afresh for each candidate and
  does not retain application state between inputs.

---

## Directory Structure

```
AFLMAE/
├── main.c                      # Framework boot, scheduler loop, shutdown
├── scanner.c / scanner.h       # Lexer: FSM-based tokenizer + keyword Trie
├── parser.c / parser.h         # Parser: token-path-set grammar -> nested trees
├── parser_util.c               # Parser helpers
├── mutator.c / mutator.h       # Grammar-aware mutation operators
├── mutator_local.c             # Local distance (d_l) pre-filter
├── mutator_sensitivity.c       # Sensitivity context for terminal mutation
├── mutator_test.c              # Mutation test helpers
├── generator.c / generator.h   # Length-conditioned grammar generator
├── distance.c                  # GSD: tree-edit distance on parsed trees
├── path_relinking.c / .h       # Progressive path relinking + corpus admission
├── scheduler.c / scheduler.h   # G-MAE populations, matching, generations
├── semantic.c / semantic.h     # Optional local static semantic constraints
├── sfd_selector.c / .h         # Structure/feedback-diversity selection
├── forkserver_client.c / .h    # Persistent pipe-mode afl-showmap client
├── map_analyzer.c / map_analyzer.h  # AFL bitmap coverage analysis
├── queue.c / queue.h           # FIFO queue
├── stack.c / stack.h           # LIFO stack
├── rb_tree.c / rb_tree.h       # Red-black tree (coverage dedup)
├── stats.c / stats.h           # Run statistics & CSV export
├── ablation.c / ablation.h     # Runtime parameter loader (AFLMAE_* env)
├── constant.h                  # Framework-wide constants (forward to getters)
├── CMakeLists.txt              # CMake build configuration
├── build.sh                    # One-key: build AFL++ + afl-showmap + framework
├── run.sh                      # Launch AFLMAE on a target grammar
├── grammars/                   # Grammar rules (shipped with 6 example targets)
│   ├── Graphviz_DOT/ json-c/ libxml2/
│   ├── MuJS/     Oniguruma/ TinyExpr/
│   └── each contains: TokenType.rule, FSM.rule, TokenSet.rule,
│                     validation.json, README.md
└── showmap-for-aflmae/
    └── afl-showmap.c           # Pipe protocol + fallback .abnormal markers
```

---

## Quick Start

```bash
# 1. Install system dependencies (apt packages, see below)
sudo apt-get install -y build-essential cmake git clang llvm lld llvm-dev

# 2. One-key build: clones AFL++, builds afl-showmap + afl-clang-fast, compiles AFLMAE
bash build.sh

# 3. Put an instrumented target binary at ./target, then run:
./run.sh Graphviz_DOT 60
#   or equivalently:
AFLMAE_GRAMMAR=Graphviz_DOT AFLMAE_DURATION=60 ./build/aflmae
```

You need a target binary (compiled with `afl-clang-fast`, placed at `./target`)
and a matching grammar directory. See [Target setup](#target-setup) below.

---

## Build (one-key)

`build.sh` is the single entry point. It:

1. Clones AFL++ (pinned to `v4.35c`), overlays the customized `afl-showmap.c`,
   and builds `afl-showmap` + `afl-clang-fast`.
2. Compiles the AFLMAE framework binary with CMake (C99, `-O2`).

```bash
bash build.sh              # full build (clones AFL++ + compiles framework)
bash build.sh --no-afl     # skip AFL++ clone/build if already done
```

After it finishes:

- `build/aflmae` — the framework binary.
- `afl-showmap` — the AFLMAE-adapted coverage collector (supports `-P` pipe mode).
- `aflpp/` — the AFL++ source tree, providing `afl-clang-fast` for target instrumentation.
- `.afl_env` — exports `PATH` so later shells find `afl-clang-fast`;
  `source .afl_env` before building target harnesses.

### System dependencies

```bash
sudo apt-get install -y build-essential cmake git clang llvm lld llvm-dev
```

---

## Run

```bash
# Simple way:
./run.sh <grammar> [duration_sec] [seed_dir] [run_tag]
./run.sh Graphviz_DOT 3600 corpus_input graphviz-s1

# Or directly with env vars:
AFLMAE_GRAMMAR=json-c AFLMAE_DURATION=600 ./build/aflmae
```

`run.sh` verifies the current binary, the three grammar files, `afl-showmap`,
the instrumented target, and the optional local semantic package. It writes the
console log, CSV statistics, and a snapshot of the final live corpus under
`<results_dir>/<run_tag>/`.

---

## Configuration Parameters

AFLMAE reads **environment variables** at startup (`ablation.c`). No
recompilation is needed to change parameters — just set them before running.

### Core Algorithm Parameters

| Variable | Type | Default | Description |
|---|---|---|---|
| `AFLMAE_ALPHA` | double | `0.4` | PR termination distance ratio. Constraint: `0 < alpha < beta < 1` |
| `AFLMAE_BETA` | double | `0.6` | Fusion-region threshold (states within `beta * D0` are recorded) |
| `AFLMAE_GAMMA` | int | `5` | Elite randomized selection range (top-gamma candidates) |
| `AFLMAE_P` | int | `3` | Complete population-pair rounds per generation. Values `1–5` are recommended but not clamped |
| `AFLMAE_MU` | int | `10` | Apprentice tabu measured in completed PR pairs |
| `AFLMAE_MU_COOL` | int | `10` | Deprecated compatibility alias for `AFLMAE_MU` |
| `AFLMAE_KPOP` | int | `8` | Master/apprentice and bridge capacity |
| `AFLMAE_NCYCLE` | int | `10` | Corpus-maintenance interval; this is not the generation count |
| `AFLMAE_DURATION` | int | `30` | Total run time in seconds |
| `AFLMAE_GEN_TOKEN_MIN` | int | `1` | Minimum token count requested from the Generator |
| `AFLMAE_GEN_TOKEN_MAX` | int | `500` | Maximum token count requested from the Generator |
| `AFLMAE_SEED` | integer | `0` | RNG seed; `0` uses the clock |

### Target & Paths

| Variable | Type | Default | Description |
|---|---|---|---|
| `AFLMAE_TARGET` | string | `./target` | Path to the instrumented target binary |
| `AFLMAE_GRAMMAR` | string | `Graphviz_DOT` | Grammar directory name under `grammars/` |
| `AFLMAE_RUN_TAG` | string | `run` | Unique tag for this run (results subdirectory) |
| `AFLMAE_RESULTS_DIR` | string | `results_run` | Root results output directory |
| `AFLMAE_SEED_DIR` | string | `corpus_input` | Initial-seed directory; an optional `semantic/` package is loaded below it |

### Execution Mode

| Variable | Type | Default | Description |
|---|---|---|---|
| `AFLMAE_USE_PIPE` | bool | `1` | Reuse one persistent pipe-mode `afl-showmap` process. Set to `0` to use the compatible file-batch execution path. |

If pipe-mode startup fails, or if the pipe-mode `afl-showmap` process terminates
during a run, AFLMAE automatically switches to the compatible file-batch path.

### Example

```bash
AFLMAE_ALPHA=0.25 \
AFLMAE_BETA=0.70 \
AFLMAE_GAMMA=3 \
AFLMAE_P=3 \
AFLMAE_MU=5 \
AFLMAE_KPOP=8 \
AFLMAE_SEED=1 \
AFLMAE_DURATION=3600 \
AFLMAE_GRAMMAR=json-c \
AFLMAE_RUN_TAG=run01 \
./build/aflmae
```

---

## Running AFLMAE

### Target setup

AFLMAE drives a target binary through its customized `afl-showmap`. By default,
the framework starts one `afl-showmap -P` process and reuses its AFL forkserver
for all candidate inputs. This persistence applies to the coverage collector
and forkserver infrastructure, not to target application state: the target is
still executed separately for each input. The target must:

1. Be compiled with `afl-clang-fast` (AFL++ instrumentation) so edges are
   recorded. `build.sh` builds AFL++ and provides `afl-clang-fast`.
2. Read its input from the file path supplied as `argv[1]`. In the default
   mode, the framework starts an interface equivalent to
   `./afl-showmap -P -r -t <timeout> -- ./target @@` and then supplies each
   candidate through the pipe protocol. `afl-showmap` materializes the current
   input for `@@` before starting the target. A stdin-only harness is therefore
   not compatible with the current execution interface.
3. Be placed at `./target` in the framework's working directory.

Example harness (reads the required file argument):

```c
#include <stdio.h>
int main(int argc, char **argv) {
    static char buf[65536];
    if (argc < 2) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    size_t n = fread(buf, 1, sizeof(buf)-1, f);
    fclose(f);
    if (n == 0) return 0;
    /* ... call the target parser on buf/n ... */
    return 0;
}
```

Compile it:

```bash
source .afl_env
afl-clang-fast -O2 harness.c <target lib sources> -o target
```

### Initial seeds (optional)

Place seed files (any names, conventionally `.txt`) in `./corpus_input/`, or
pass another directory as the third argument to `run.sh`. If the directory is
empty, the Generator bootstraps a seed automatically. Optional local semantic
metadata belongs under `<seed_dir>/semantic/`; it is metadata, not a fuzz seed.

### Launch

```bash
# Ensure afl-showmap and target are in place
ls ./afl-showmap ./target

# Run on the Graphviz DOT grammar for 1 hour
./run.sh Graphviz_DOT 3600 corpus_input graphviz-s1
```

The framework creates `seeds/`, `results/`, `exception/`, `corpus_input/`,
and `corpus_output/` in its working directory on startup.

`seeds/` and `results/` are temporary compatibility directories for the
file-batch execution path. Their existing contents are removed when AFLMAE
starts, so they must not be used to store user files. The default pipe mode
normally exchanges candidate data and coverage results in memory. In contrast,
`corpus_input/` supplies optional initial seeds and local semantic metadata,
`corpus_output/` receives the final retained corpus, and `exception/` stores
inputs associated with abnormal target executions. `run.sh` also snapshots the
final corpus into the run-specific results directory.

---

## Grammar Rule Files

Each target under `grammars/<name>/` requires **three rule files** plus an
optional **validation.json**. All rule files are **whitespace-delimited plain
text** with **no comments** (read by `fscanf`).

### Compiler-oriented mental model

The rule files separate the two front-end phases familiar from compiler
construction:

- **Lexical analysis** groups raw bytes into tokens. `TokenType.rule` names the
  token classes. `FSM.rule` describes variable-form classes such as numbers,
  identifiers, strings, and ignored whitespace.
- **Syntax analysis** groups the emitted tokens into legal structures.
  `TokenSet.rule` describes alternative token paths and nested path sets; the
  parser preprocesses each set into a token-path Trie and constructs a nested
  token tree for a successful parse.

The lexical layer is deliberately **not a standalone, universal FSM**. AFLMAE
uses two complementary recognizers over the same byte sequence: a general-token
FSM and a keyword Trie built from the fixed strings in `TokenType.rule`.

```mermaid
flowchart TD
    A["Raw bytes"] --> B["General-token FSM"]
    A --> C["Keyword Trie"]
    B --> D["One lexical decision"]
    C --> D
    D --> E["TokenSet parser"]
    E --> F["Nested-token tree"]
```

The FSM and keyword Trie advance in parallel. At a valid token boundary, an
exact complete keyword match takes precedence over the generic type associated
with the FSM accepting state. Otherwise, the FSM type is used. For example,
`while` may follow the same FSM path as an identifier while still being emitted
as a distinct keyword token. The Trie does not bypass the FSM: the keyword's
bytes must also follow valid FSM transitions.

This division is the recommended design principle for new grammars: describe
open-ended lexical families in the FSM, enumerate fixed reserved words and
punctuation in the keyword Trie, and express ordering and nesting only in
`TokenSet.rule`. Program-specific semantic constraints remain the responsibility
of the target program rather than these rule files.

### 1. TokenType.rule — Lexical Token Definitions

Defines the **lexical token classes** recognized by the scanner.

**Format**:
```
<total_count>
<id> <effective> <identify> [<keyword_count> <keyword1> <keyword2> ...]
```

**Fields**:
- `id`: Unique integer ID (1-based, sequential)
- `effective`:
  - `0` — **discarded** (e.g., whitespace). Recognized but not passed to parser.
  - `1` — **generic**. An accepting FSM state recognizes this class.
  - `2` — **fixed keyword**. Its literal strings are inserted into the keyword
    Trie and take precedence over the generic FSM type on an exact complete
    match.
- `identify`: Uppercase token type name (max 30 chars)
- `keyword_count`: Number of keyword strings (only for `effective=2`)
- `keyword1, keyword2, ...`: Literal keyword strings

**Example** (from `grammars/json-c/TokenType.rule`):

```
14
1 0 WS
2 1 NUMBER
3 1 STRING
4 1 IDENT
5 1 SYMBOL
6 2 LBRACE 1 {
7 2 RBRACE 1 }
8 2 LBRACKET 1 [
9 2 RBRACKET 1 ]
10 2 COLON 1 :
11 2 COMMA 1 ,
12 2 TRUE 1 true
13 2 FALSE 1 false
14 2 NULL 1 null
```

**Rules**:
- IDs must be sequential starting from 1
- Keywords for `effective=2` token types must use exact byte strings that are
  also traversable through the FSM. Rule fields are whitespace-delimited, so a
  keyword cannot contain embedded whitespace.
- Put variable-form categories in FSM accepting states and fixed literals in
  keyword entries. Do not duplicate every keyword as a dedicated FSM path.
- Token type names are referenced in `TokenSet.rule` by their `identify` string

### 2. FSM.rule — Finite-State Automaton

Defines the byte-level FSM used for **general lexical patterns**. It is one half
of lexical recognition; fixed keywords are recognized concurrently by the
keyword Trie described above.

**Format**:

```
<state_count>
<state_id> <accepted_token_type_or_->
...
<start_state_id>

<transition_count>
<transition_record_1>
...
<transition_count>
...
-1
```

Each state declaration contains its explicit numeric ID and either the name of
the token type accepted at that state or `-` for a non-accepting state. The
state list is followed by the start-state ID. Transitions may be split into any
number of counted blocks; a negative block count terminates the file.

#### Transition records

Bytes are written as decimal values in the range `0`–`255`. The third field is
the boundary control value and the fourth field selects the construction kind.

| Kind | Record | Meaning |
|---|---|---|
| `0` | `<source> <destination> <boundary> 0 <byte>` | Add one exact-byte transition. |
| `1` | `<source> <destination> <boundary> 1 <first_byte> <last_byte>` | Add the same transition for an inclusive byte range. |
| `2` | `<source> <template> <boundary> 2` | Copy the template state's existing outgoing destination table into the source state. This is a compact rule-construction directive, not a new runtime edge type. |
| `3` | `<destination> <byte> <boundary> 3` | Add this exact-byte transition from every accepting state. |
| `4` | `<destination> <byte> <boundary> 4` | Add this exact-byte transition from every non-accepting state. |

For `boundary`, `0` means that the byte continues the current lexeme. A positive
value closes the previous lexeme before the current byte is consumed in the
destination state; this is how one token is separated from the next. A negative
value also creates a boundary but marks the preceding lexical segment invalid,
so it should be reserved for deliberate rejection rules.

Kinds `0`, `1`, `3`, and `4` are the four semantic construction methods used to
create exact, range, global-accepting, and global-non-accepting transitions.
Kind `2` only reuses an already defined transition table. Later assignments can
overwrite earlier entries, so keep the ordering of broad completion directives
and specific exceptions intentional.

**Design notes**:

- **Do not fill all 256 transitions by default.** An unspecified entry remains
  absent and causes the corresponding byte sequence to be rejected. Define only
  the bytes accepted by the intended lexical language.
- Use range transitions for true character classes such as digits or ASCII
  letters, and exact transitions for delimiters, quote characters, escapes,
  decimal points, exponent markers, and other exceptional bytes.
- Use accepting states to represent valid stopping points. A prefix that is not
  yet a complete token must stay in a non-accepting state.
- Model quoted strings with separate body, escape, and closing-quote states.
  If both quote styles are supported, keep their closing conditions distinct so
  that only the matching quote terminates the string.
- A self-loop represents unbounded repetition. Use a finite chain of counter
  states when an identifier, number, string, or other token must have a maximum
  length.
- Define whitespace as a normal FSM-recognized token type with `effective=0`
  when it should separate tokens but not reach the parser.
- Add UTF-8 state sequences only for targets whose input language permits
  UTF-8. Byte-oriented formats should instead constrain their allowed byte set
  directly.
- Ensure every fixed keyword has a compatible FSM path and a usable token
  boundary. The Trie supplies the preferred token type; it does not make an
  otherwise invalid FSM byte sequence valid.

### 3. TokenSet.rule — Grammar Productions

Defines the syntactic layer as **token path sets**. Each set acts like a
non-terminal in a context-free grammar, and each path is one alternative
production. During preprocessing, paths with common prefixes are merged into a
token-path Trie; during parsing, nested set references become internal nodes of
the resulting nested-token tree.

**Format** (block-structured):
```
<non_terminal_count>
<id_1> <is_first_layer> <identify>
<id_2> <is_first_layer> <identify>
...

<production_count_for_set_1>
<len> <token1> <token2> ...
<len> <token1> <token2> ...
...

<production_count_for_set_2>
...
```

**Fields**:

- `non_terminal_count`: Number of non-terminal sets
- `id`: Unique non-terminal ID (1-based, sequential)
- `is_first_layer`: `1` for a top-level entry set, `0` for a nested-only set
- `identify`: Uppercase non-terminal name
- `production_count`: Number of alternative productions for this non-terminal
- Each production line: `<length> <symbol_1> ... <symbol_length>`

**Symbols in a path** can be:

- A terminal token type from `TokenType.rule`, such as `STRING`, `NUMBER`, or
  `LBRACE`.
- Another TokenSet name from this file, such as `VALUE` or `MEMBER_LIST`. This
  adds a nested grammatical structure and may be recursive.
- Either form followed by `+`, such as `VALUE+` or `COMMA+`. The suffix means
  **one or more** occurrences; it is not zero-or-more and does not make the
  symbol optional. The suffixed item still counts as one symbol in `<length>`.

For example, assuming `NUMBER`, `LPAREN`, and `RPAREN` are lexical token types,
the following complete grammar accepts one or more nested items. It also shows
that a path may begin with a nested TokenSet rather than a terminal token:

```
3
1 1 INPUT
2 0 LIST
3 0 ITEM
1
1 LIST
1
1 ITEM+
2
1 NUMBER
3 LPAREN LIST RPAREN
```

**Rules**:

- A path may start with either a terminal token type or a nested TokenSet.
- Epsilon productions are not supported: every path must contain at least one
  symbol. Express optional constructs as separate complete alternatives, such
  as one path without the construct and another path with it.
- Two adjacent occurrences of the same symbol are rejected. Use `SYMBOL+` for
  repeatable runs, or redesign the surrounding set when exactly two occurrences
  have a distinct grammatical meaning.
- Every recursive dependency cycle must have at least one finite, non-recursive
  base path. AFLMAE computes the minimum valid length of every TokenSet; a cycle
  without a base case leaves that minimum unresolved and is a grammar error.
- Prefer one clear first-layer entry for a normal input language. Add more only
  when the input format genuinely has multiple independent top-level forms.
- Keep token boundaries in the lexical rules and structural order in the syntax
  rules. Do not create separate TokenSets merely to duplicate an FSM character
  class or a keyword list.
- Factor shared prefixes into nested sets and avoid many indistinguishable
  alternatives. The parser preserves viable branches, but heavily ambiguous
  grammars can increase the number of active parsing hypotheses.
- Keep `TokenSet.rule` syntactic. Finite local vocabularies, exact literals, and
  recursive path/type compatibility belong in the optional
  `<seed_dir>/semantic/Semantic.rule`. Dynamic or global properties such as
  declared-before-use symbol tables and numeric cross-field relations remain
  the target's responsibility.

### 4. validation.json — Grammar Test Suite

An optional JSON file that validates grammar correctness. It defines:
- **Accepted inputs**: expected-to-parse examples with their token sequences
- **Lexically rejected**: byte sequences that should be rejected by the lexer
- **Syntactically rejected**: token sequences that should be rejected by the parser
- **Teacher-generator contract**: round-trip tests for keyword types and
  independent token generation

See `grammars/json-c/validation.json` for a complete example.

---

## Local Semantic Constraints

The three grammar files define syntax. A seed library may additionally provide
a **local static semantic package** that restricts selected grammar slots
without changing the shared grammar:

### 1. Semantic package — Directory and Activation

```text
<seed_dir>/
├── seed_000.txt
├── seed_001.txt
└── semantic/
    ├── Semantic.rule       # optional S/T/P constraints
    └── Outer.template      # optional execution-only wrapper
```

The package is resolved below `AFLMAE_SEED_DIR`, not below `grammars/`. This is
intentional: the same grammar may be reused with different local vocabularies,
binding policies, or target wrappers. If both files are absent, AFLMAE follows
the original grammar-only behavior. A present but malformed file is a startup
error; constraints are never silently ignored.

### 2. Semantic.rule — Local S/T/P Constraints

`Semantic.rule` is whitespace-delimited and has no comments. IDs and indexes
are decimal integers; indexes are zero-based. The complete file layout is:

```text
<format_version: must be 1>
<semantic_type_count>
<type_id> <type_name>                         # repeated type_count times

<keyword_set_count>
<keyword_set_id> <type_id> <word_count> <word...>
                                                # repeated keyword_set_count times

<root_rule_count: at least 1>
<root_path_spec>                               # repeated root_rule_count times
```

The comments above explain the fields; do not copy `# ...` comments into the
actual file. A path specification starts with:

```text
<rule_id> <semantic_type_id> <token_set_id> <path_index> <constraint_count>
```

It is followed by `constraint_count` slot constraints:

```text
<slot_index> S <exact_token_text>
<slot_index> T <semantic_type_id>
<slot_index> P <nested_path_spec>
```

The constraint kinds are:

- `S` — exact string. The referenced slot must be a terminal grammar slot and
  the literal must be recognized by that slot's token type. Since the file is
  whitespace-delimited, the literal itself cannot contain whitespace.
- `T` — semantic type. A terminal slot may use only compatible words registered
  for that type; a nested slot may use only paths carrying that semantic type.
- `P` — exact recursive path. The slot must be a nested TokenSet and the nested
  path specification must reference that same TokenSet. A nested path may use
  semantic type `-1` when only the exact structure, rather than a named type,
  is required.

`token_set_id` is the numeric TokenSet ID from `TokenSet.rule`; `path_index` is
the zero-based production index inside that set; `slot_index` is the zero-based
symbol index inside that production. Rule IDs must be globally unique. Type IDs
and type names must also be unique. Every keyword must scan as exactly one known
token, and every root grammar path that may appear in constrained seeds should
have a corresponding root rule.

Minimal example (assuming TokenSet `10`, path `0`, slot `0` accepts `foo` and
`bar` as individual tokens):

```text
1
1
100 entity
1
1 100 2 foo bar
1
1000 100 10 0 1
0 T 100
```

This defines semantic type `entity`, gives it the local domain `{foo, bar}`,
and constrains slot `0` of path `10:0` to that domain. An exact nested-path rule
can be written as follows inside a root rule's constraint list:

```text
1 P 2001 -1 10 0 1
0 T 100
```

Here outer slot `1` must contain TokenSet `10`, path `0`, whose slot `0` has
semantic type `100`. Because nested path specifications are inline, the second
line belongs to the nested rule and counts toward its own constraint count.

At startup a successful package prints a message similar to:

```text
[semantic] loaded types=1 paths=1 roots=1 from corpus_input/semantic/Semantic.rule
```

The Parser validates initial seeds against the package. The Generator produces
only reachable constrained paths and exact token counts. The Mutator preserves
the semantic type/path domain during terminal replacement, path replacement,
self-nesting, collapse, and repeated-slot insertion/deletion.

### 3. Outer.template — Target Input Wrapper

`Outer.template` contains the target-facing prefix and suffix with exactly one
marker:

```text
BEGIN[
@@AFLMAE_SEED@@
]END
```

Only bytes sent to the target are wrapped. Parsed corpus seeds, exported corpus
files, distance calculations, and semantic validation continue to use the
unwrapped seed. The marker must occur exactly once; zero or multiple occurrences
make startup fail. `Outer.template` may be used with or without `Semantic.rule`.

### 4. Recommended Writing and Validation Workflow

1. Finish and validate `TokenType.rule`, `FSM.rule`, and `TokenSet.rule` first.
2. Record the relevant TokenSet IDs, zero-based path indexes, and slot indexes.
3. Start with one semantic type and one root rule; confirm all initial seeds load.
4. Add `S`, `T`, and nested `P` constraints incrementally.
5. Use a fixed `AFLMAE_SEED` and a short run before a long experiment. Treat any
   `invalid rule package` or `semantic constraint failed` message as a rule bug,
   not as a candidate to ignore.
6. If `Outer.template` is used, ensure the target harness expects the wrapped
   bytes while the grammar continues to describe only the unwrapped seed.

---

## Writing Grammar Rules for a New Target

### 1. Create the grammar directory

```bash
mkdir -p grammars/<your_target>/
```

### 2. Write TokenType.rule

Make a lexical inventory before writing transitions:

- Put variable-form families such as numbers, strings, and identifiers in
  `effective=1` token types.
- Put recognized-but-discarded separators such as whitespace in
  `effective=0` token types.
- Put exact reserved words, operators, and delimiters in `effective=2` token
  types with their literal keyword lists.

Choose names by grammatical role rather than by one concrete spelling. Several
fixed spellings may share a token type when the grammar treats them identically.

### 3. Write FSM.rule

Design the FSM from token shapes, not from complete program syntax:

- Start at a state that can enter each permitted generic token family.
- Add only valid byte transitions; missing transitions intentionally reject
  unsupported input.
- Mark every valid lexical stopping point with its generic or discarded token
  type, and keep incomplete prefixes non-accepting.
- Use range rules for real character classes and exact rules for exceptional
  characters, quoting, escaping, and boundaries.
- Use loops only when the lexical language is intentionally unbounded; use
  finite chains where the rule requires a length limit.
- Check that each keyword can traverse the FSM while the keyword Trie follows
  the same bytes. At a complete match, the keyword type will win.

### 4. Write TokenSet.rule

Identify the grammar's non-terminals and their productions:

- The start symbol gets `is_first_layer=1`
- Each production is `<length> <symbol1> <symbol2> ...`
- A symbol may be a terminal token type or another TokenSet, including at the
  beginning of a path
- Use `+` only for one-or-more repetition
- Give every recursive group a finite base path
- Factor common structures to keep alternatives readable and reduce ambiguity

### 5. (Optional) Write validation.json

Validate the layers separately before using the grammar for a full run:

- **Lexical positives**: the shortest, longest, quoted, escaped, and boundary
  forms of every generic token type
- **Keyword precedence**: reserved words that also satisfy an identifier-like
  FSM path, keyword prefixes, and punctuation next to generic tokens
- **Lexical negatives**: incomplete prefixes, unsupported bytes, mismatched
  quotes, truncated escapes, and over-limit tokens where limits exist
- **Syntax positives**: at least one input for every TokenSet alternative and
  representative nested or repeated structures
- **Syntax negatives**: valid tokens in invalid orders, missing delimiters, and
  incomplete nested structures
- **Round trip**: generated inputs should scan and parse again under the same
  rules, demonstrating that the Scanner, Parser, Generator, and Mutator share
  one lexical and syntactic interpretation

### 6. (Optional) Add local semantic rules

Create `<seed_dir>/semantic/Semantic.rule` only when the syntax grammar cannot
express a finite local type, exact slot value, or recursive path constraint.
Keep the package small and follow [Local Semantic Constraints](#local-semantic-constraints).
Add `Outer.template` only when the target requires an execution wrapper that
must not become part of the parsed corpus seed.

### 7. Build a harness

Write a minimal C program that reads the input file named by `argv[1]` and calls
the target's parse function. Compile it with `afl-clang-fast` and place the
binary at `./target`. A stdin-only harness does not satisfy the current `@@`
execution interface.

### 8. Run

```bash
./run.sh <your_target> 600 corpus_input target-s1
```

---

## Output & Results

Each run writes its statistical records to `<results_dir>/<run_tag>/`:

```
results_run/run/
├── summary.csv               # Runtime, executions, candidates, crashes, RSS
├── coverage_over_time.csv    # Coverage time series (for plotting + AUC)
├── phase_timing.csv          # Cumulative timing for internal phases
├── counts.csv                # Scanner/parser/GSD/d_l invocation counts
├── tasks.csv                 # Per-pair PR outcomes
├── run.log                   # Console output captured by run.sh
└── corpus_output/            # Snapshot of the final live corpus
```

The retained inputs are stored separately in working-directory outputs:

```
corpus_output/                # Final retained corpus (corpus_NNNN.txt)
exception/                    # Crash/timeout-associated inputs
```

`seeds/` and `results/` are temporary directories used only by the compatible
file-batch path; they are not run-result archives. `run.sh` captures `run.log`
and snapshots the final corpus automatically.

**Coverage metric**: AFL-style edge coverage (`afl-showmap` bitmap), tracking
unique edge IDs. The framework reports **absolute edge counts**, not
percentages.

**Crash and timeout detection**: in the default pipe mode, `afl-showmap`
returns an explicit per-input status through the response protocol. In the
compatible file-batch mode, the framework checks the result file and the
per-input `.abnormal` marker emitted by the customized `afl-showmap`. Inputs
reported as crashes or timeouts are preserved under `exception/`.

**Statistics** (`stats.c`) records, per run:
- total target executions, execs/sec, peak RSS
- candidates generated / executed / valid / admitted / new-edge
- crash/timeout count
- per-phase accumulated time (scanner, parser, GSD, d_l, generator,
  target execution, partner selection, corpus maintenance, etc.)
- coverage over time (recorded after each completed main-loop iteration) for
  curve plotting and AUC

---

## Safety and Authorized Use

AFLMAE is intended solely for academic research and defensive robustness
evaluation of local software that you own or are explicitly authorized to
test. It is designed to help identify abnormal-input handling issues and
improve parser stability; it is not intended for use against third-party
systems, production services, or real network targets.

Run the framework in an isolated test environment with least-privilege
accounts, controlled inputs, and appropriate resource limits. Generated inputs
may cause the target program to crash, hang, or consume excessive resources,
so do not run untrusted targets with elevated privileges or access to sensitive
data.

Do not use this project for vulnerability exploitation, permission bypass,
network scanning, credential access, persistence, deployment of malicious
payloads, or any activity that violates applicable laws, licenses, policies, or
the authorization granted by the system owner. Users are responsible for
obtaining permission and operating the framework safely and lawfully.

---

## License

This project is released under the **MIT License**. You may use, copy, modify,
merge, publish, distribute, sublicense, and/or sell copies of the project under
the terms of the MIT License. Third-party components, including AFL++ and target
parsers, remain subject to their respective licenses and notices.
