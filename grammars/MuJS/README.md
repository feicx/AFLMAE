# MuJS JavaScript Grammar Profile

This directory contains the explicit-semicolon JavaScript subset used by the
current AFLMAE release for local MuJS parse/compile fuzzing.

## 1. Package Files and Loading

- `TokenType.rule` defines JavaScript literals, identifiers, keywords,
  punctuation and operator classes.
- `FSM.rule` recognizes numbers, strings, identifiers, symbols and valid UTF-8
  string content.
- `TokenSet.rule` defines expressions, argument/parameter lists, statements,
  blocks and programs.
- `validation.json` records accepted and rejected samples plus the
  generator/lexer contract.

The `.rule` files are whitespace-delimited and contain no comments. Select this
package with `./run.sh MuJS ...` or `AFLMAE_GRAMMAR=MuJS`; names are
case-sensitive on WSL/Linux.

## 2. Supported Profile

- Variables, assignments, calls, arrays and function definitions.
- `return`, `if`/`else` and `while` statements.
- Decimal numbers, quoted strings, booleans, `null` and common unary/binary
  operators.
- Independent single- and double-quoted string states with structural escape
  handling, including `\xHH` and `\uHHHH` forms.
- Complete UTF-8 scalar sequences in raw string content.
- Identifier and numeric lexemes bounded to 64 bytes.

## 3. Deliberate Limits

- Semicolons are explicit; automatic semicolon insertion is not modeled.
- Object literals, property access, regex literals and broader statement forms
  such as `for`, `switch` and `try` are excluded.
- The package models syntax only and does not execute scripts or expose host
  bindings.

Target-specific identifier domains or exact nested choices should be expressed
with `<seed_dir>/semantic/Semantic.rule` rather than embedded in these rules.

## 4. Validation Examples

Accepted examples include:

- `var x=1+2;`
- `function f(a,b){return a+b;}var y=f(1,2);`
- `if(true){var x="a";}else{var x="b";}`
- `var u="你好🌍";`

The validation suite rejects overlong identifiers/numbers, number-letter token
fusion, mismatched string delimiters, invalid escapes and malformed UTF-8.

## 5. Current AFLMAE Integration Notes

- Reserved words and multi-character operators use exact `Effective=2` trie
  overrides over compatible generic FSM tokens.
- `TokenSet` ID `7` (`PROGRAM`) is the root grammar set.
- AFLMAE applies generation scheduling, tree mutation, optional semantic
  filtering and path relinking after these rules are loaded.
- Use a local, authorized MuJS parse/compile harness with execution disabled.

