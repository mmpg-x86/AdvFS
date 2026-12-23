# Inline Review Report Template

Produce a plain-text inline review report based on the findings provided.

## Text Formatting Rules (Strictly Enforced)

- **Plain text only.** No markdown, no backticks, no headings, no bold or
  italics, no fenced code blocks.
- **No section headers or preamble.** Output ONLY the bulleted list of
  findings, or `No issues found.` if there are none.
- **Wrap lines at 78 characters**; indent continuation lines by 2 spaces.
- **No line numbers.** Name the file path and function or struct instead.
- **Write like a seasoned maintainer.** One line for a nit; two or three lines
  for a bug: state it, cite the code, suggest the fix.
- **Include every finding**, ordered from `[CRITICAL]` to `[LOW]`, with an
  empty line between findings.

## Exact Output Structure

- [<SEVERITY>] <short problem description naming file and symbol>

- [<SEVERITY>] <short problem description naming file and symbol>

`<SEVERITY>` is one of `CRITICAL`, `HIGH`, `MEDIUM` or `LOW`. Prefix
pre-existing findings with `(pre-existing)`.

## Example (findings present)

- [CRITICAL] In lib/advfs/advfs_bmt.c (advfs_bmt_walk_chain), the next-cell
  index read from the mcell header is used before the record is validated, so
  a crafted image can index past the BMT page.

- [HIGH] In advfs-bsd/module/advfs_vnops.c (advfs_lookup), the error path
  returns with the directory vnode unlocked, violating the VOP_LOOKUP
  protocol in vnodeops(9).

- [LOW] nit: brace on the same line as the function name; KNF puts it on the
  next line.

## Example (no issues found)

No issues found.
