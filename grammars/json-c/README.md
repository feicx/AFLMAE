# json-c JSON Grammar Profile

This directory contains the JSON grammar package used by the current AFLMAE
release for local json-c parser fuzzing. It describes lexical and syntactic
JSON structure; json-c runtime behavior remains the target's responsibility.

## 1. Package Files and Loading

- `TokenType.rule` defines JSON punctuation, literals and generic token types.
- `FSM.rule` recognizes whitespace, numbers, strings, identifier-like text and
  symbols, including valid UTF-8 string content.
- `TokenSet.rule` defines JSON values, objects, arrays and recursive lists.
- `validation.json` stores accepted, lexically rejected and syntactically
  rejected examples plus generator/lexer contract checks.

The `.rule` files are whitespace-delimited and contain no comments. Select this
package with `./run.sh json-c ...` or `AFLMAE_GRAMMAR=json-c`; AFLMAE resolves
the files below `grammars/json-c/`.

## 2. Supported Profile

- Objects, arrays and arbitrary recursive combinations of JSON values.
- Strings, numbers, `true`, `false` and `null`.
- JSON escapes and complete UTF-8 scalar sequences in strings.
- Ignored JSON whitespace through the `WS` token (`Effective=0`).
- Numeric and identifier-like lexemes bounded to 64 bytes by the DFA profile.

## 3. Deliberate Limits

- Comments, trailing commas, NaN/Infinity and implementation extensions are not
  part of the grammar.
- Unicode escape shape is checked lexically, while surrogate-pair compatibility
  is left to the target parser.
- Duplicate object-name policy, numeric range and application-specific schema
  checks are semantic rather than syntactic constraints.

Optional local finite vocabularies or nested constraints belong in
`<seed_dir>/semantic/Semantic.rule`, leaving this grammar reusable.

## 4. Validation Examples

Accepted examples include:

- `{"a":[1,true,null]}`
- `["x",-0.25e+2,{}]`
- `"top-level"`
- `{"文字":"你好🌍","escaped":"\"quote\""}`

The validation suite also rejects malformed UTF-8, invalid string escapes,
overlong bounded tokens, leading-zero numbers and token sequences that are
lexically valid but not valid JSON.

## 5. Current AFLMAE Integration Notes

- Fixed literals use `Effective=2`; exact trie matches override generic FSM
  classifications.
- `TokenSet` ID `1` (`JSON_TEXT`) is the root grammar set.
- Generation, mutation and path relinking operate on the parsed tree produced
  by these rule files; optional semantic constraints are applied separately.
- Run against a local, authorized json-c harness only.

