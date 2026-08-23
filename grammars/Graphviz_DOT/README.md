# Graphviz DOT Grammar Profile

This directory is the Graphviz grammar package shipped with the current
AFLMAE release. It models a normalized, directed DOT subset for the local
Graphviz parsing/layout harness used by the project experiments.

## 1. Package Files and Loading

- `TokenType.rule` defines fixed DOT keywords, punctuation and generic tokens.
- `FSM.rule` defines lexical transitions for identifiers, numbers, quoted
  strings, separators and symbols.
- `TokenSet.rule` defines the recursive directed-DOT production paths.
- `validation.json` records representative accepted and rejected inputs.

The three `.rule` files are whitespace-delimited and must not contain comments.
Select this package with `./run.sh Graphviz_DOT ...` or
`AFLMAE_GRAMMAR=Graphviz_DOT`. AFLMAE loads it from
`grammars/Graphviz_DOT/` in the order TokenType, FSM, then TokenSet.

## 2. Supported Profile

- `digraph`, optional `strict`, and an optional graph identifier.
- Canonical semicolon-terminated node, edge, assignment and attribute
  statements.
- Directed edge chains using `->`, node ports and compass points.
- Anonymous or named subgraphs, including cluster-like identifiers.
- Graph, node and edge attribute statements with repeated attribute blocks.
- A bounded attribute/value vocabulary plus generic identifiers, integers and
  quoted strings.

`SEP` is an effective single-space token. It is emitted only where adjacent
identifier-like tokens require lexical separation; arbitrary layout whitespace
is intentionally outside this normalized profile.

## 3. Deliberate Limits

- Undirected `graph`/`--` syntax is not accepted.
- HTML-like labels, comments, string concatenation and non-ASCII identifiers
  are not modeled.
- Statements require their canonical semicolon terminator.
- Cross-statement uniqueness, cluster hierarchy and application-specific
  attribute relationships are semantic concerns, not grammar constraints.

When a seed set needs finite local names or exact nested choices, place an
optional `Semantic.rule` below `<seed_dir>/semantic/`; do not add local semantic
state to these shared grammar files.

## 4. Validation Examples

Accepted examples include:

- `digraph G{a->b;}`
- `strict digraph{subgraph cluster{a;b;};a->b[color=red];}`
- `digraph{graph[rankdir=LR];node[shape=box];a:out->b:n;}`

The validation suite rejects undirected edges, missing semicolons and unmatched
closing delimiters. These examples describe the package contract; runtime
coverage still comes from the configured local Graphviz target.

## 5. Current AFLMAE Integration Notes

- Keyword entries use `Effective=2`, allowing the keyword trie to override a
  compatible generic FSM token only on an exact lexeme match.
- `TokenSet` ID `1` (`DOCUMENT`) is the root grammar set.
- The grammar is syntax-only. Semantic filtering, generation scheduling and
  path relinking are handled by the current AFLMAE core.
- Use only a local, authorized Graphviz harness. The package contains no network
  operation, external resource reference or executable payload.

