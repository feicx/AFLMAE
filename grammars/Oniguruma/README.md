# Oniguruma Regular-Expression Grammar Profile

This directory contains the regular-expression syntax subset used by the
current AFLMAE release for local Oniguruma compilation fuzzing.

## 1. Package Files and Loading

- `TokenType.rule` defines literal, class, escape, grouping, alternation,
  anchor and quantifier tokens.
- `FSM.rule` recognizes regex lexical forms and valid UTF-8 scalar sequences.
- `TokenSet.rule` defines the recursive regular-expression production paths.
- `validation.json` stores accepted, lexical-rejection and syntax-rejection
  cases plus generator/lexer checks.

All `.rule` files are whitespace-delimited and contain no comments. Select the
package with `./run.sh Oniguruma ...` or `AFLMAE_GRAMMAR=Oniguruma`; the
directory name is case-sensitive on WSL/Linux.

## 2. Supported Profile

- Concatenation, alternation, groups, dot and anchors.
- Escaped literals, common escape classes and bracket character classes.
- Greedy `?`, `*`, `+`, `{n}`, `{n,}` and `{n,m}` quantifiers.
- Valid raw UTF-8 literals, escaped literals and class members.
- At most six decimal digits per bounded-quantifier integer.

## 3. Deliberate Limits

- Lookaround, named groups, backreferences, option groups, conditionals and
  subroutine calls are excluded.
- Lazy/possessive quantifiers, nested class intersections and encoding-specific
  Unicode properties are excluded.
- Empty expressions, alternatives and groups are excluded because the current
  TokenSet representation has no epsilon production.

Any finite target-local regex vocabulary belongs in an optional
`<seed_dir>/semantic/Semantic.rule` package.

## 4. Validation Examples

Accepted examples include:

- `a(b|c)*`
- `^[a-z]+\d{2,4}$`
- `(foo|bar)?`
- `文字[éß]{2,100}`

The validation suite rejects malformed UTF-8, truncated escaped UTF-8,
unsupported escape sequences and bounded-quantifier integers over six digits.

## 5. Current AFLMAE Integration Notes

- Metacharacters and known escapes use exact `Effective=2` trie classification
  where applicable.
- `TokenSet` ID `1` (`REGEX`) is the root grammar set.
- The harness should compile patterns only against controlled local sample data;
  match-time resource limits remain a harness responsibility.
- Grammar parsing is separate from AFLMAE's scheduler, semantic filter and path
  relinking logic.

