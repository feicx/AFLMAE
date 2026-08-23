# libxml2 XML Grammar Profile

This directory contains the well-formed XML core profile used by the current
AFLMAE release for local libxml2 parser fuzzing. The intentionally finite tag
vocabulary keeps matching start/end tags expressible as syntax.

## 1. Package Files and Loading

- `TokenType.rule` defines whitespace, text, entities and fixed open, close and
  self-closing element tokens.
- `FSM.rule` recognizes generic tag/entity text and complete UTF-8 character
  data before exact keyword promotion.
- `TokenSet.rule` defines a recursive XML document/content grammar.
- `validation.json` records accepted and rejected lexical/parser examples and
  generator/lexer contract checks.

All `.rule` files are whitespace-delimited and contain no comments. Select the
package with `./run.sh libxml2 ...` or `AFLMAE_GRAMMAR=libxml2`; AFLMAE loads
the files from `grammars/libxml2/`.

## 2. Supported Profile

- Five fixed element names with matched open/close and self-closing forms.
- Recursive element content.
- Character data and the five predefined XML entities.
- Complete RFC 3629 UTF-8 scalar sequences in raw character data.
- Generic tag and entity lexemes bounded to 32 and 16 bytes respectively.

## 3. Deliberate Limits

- Attributes, namespace prefixes, XML declarations, comments and CDATA are
  excluded.
- DOCTYPE, DTD/internal or external entities, Schema and XInclude are excluded.
- Arbitrary tag names are not generated because matching two unrestricted names
  requires a non-local binding constraint.

Use `<seed_dir>/semantic/Semantic.rule` for additional finite local choices;
keep target-specific state out of this shared grammar package.

## 4. Validation Examples

Accepted examples include:

- `<root/>`
- `<root><node>text&amp;more</node><item/></root>`
- `<a><b/></a>`
- `<root>你好🌍 &amp; café</root>`

The validation suite rejects isolated or truncated UTF-8, code points outside
the Unicode scalar range, overlong generic tags and overlong entity lexemes.

## 5. Current AFLMAE Integration Notes

- Whitespace uses `Effective=0`; fixed tags/entities use `Effective=2` for exact
  trie promotion over compatible generic FSM paths.
- `TokenSet` ID `1` (`DOCUMENT`) is the root grammar set.
- The grammar constrains syntax only. libxml2 options, resource resolution and
  runtime policy must be fixed by the local harness.
- Do not enable external network/entity loading in the fuzz target.

