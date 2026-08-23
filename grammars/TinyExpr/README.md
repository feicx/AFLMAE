# TinyExpr Arithmetic Grammar Profile

This directory contains the arithmetic-expression grammar used by the current
AFLMAE release for local TinyExpr parse/evaluation fuzzing.

## 1. Package Files and Loading

- `TokenType.rule` defines numbers, identifiers, operators, delimiters,
  functions and constants.
- `FSM.rule` recognizes whitespace, bounded numbers, identifiers and symbols.
- `TokenSet.rule` defines the recursive expression production paths.
- `validation.json` records accepted and rejected samples plus the
  generator/lexer contract.

The `.rule` files are whitespace-delimited and contain no comments. Select this
package with `./run.sh TinyExpr ...` or `AFLMAE_GRAMMAR=TinyExpr`; the name is
case-sensitive on WSL/Linux.

## 2. Supported Profile

- Decimal/scientific numbers, unary signs, binary operators and parentheses.
- Fixed constants `e` and `pi`.
- One-argument and two-argument built-in functions.
- Ignored whitespace through the `WS` token (`Effective=0`).
- Identifier and numeric lexemes bounded to 64 bytes.

## 3. Deliberate Limits

- User-defined variables and callbacks are excluded to avoid unresolved binding
  constraints.
- Functions with arity 3-7 and comma-list expressions are excluded.
- Numeric domain/range errors are evaluated by the local TinyExpr harness and
  are not encoded as grammar constraints.

If an experiment needs a smaller finite function/value domain, define it in
`<seed_dir>/semantic/Semantic.rule` rather than modifying the shared grammar.

## 4. Validation Examples

Accepted examples include:

- `1+2*3`
- `sin(1)+pow(2,3)`
- `-(.5^2)`
- a 64-digit bounded numeric lexeme

The validation suite rejects identifiers or numbers longer than 64 bytes and
number-letter token fusion such as `1abc`.

## 5. Current AFLMAE Integration Notes

- Built-in functions, constants and operators use exact `Effective=2` keyword
  trie overrides over compatible generic FSM tokens.
- `TokenSet` ID `1` (`EXPR`) is the root grammar set.
- AFLMAE performs tree generation/mutation, optional local semantic checking and
  path relinking around this syntax profile.
- Run only against a local, authorized TinyExpr harness with resource limits.

