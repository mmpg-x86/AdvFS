# NetBSD Kernel Normal Form (KNF) Style Guide

Reference: https://www.netbsd.org/developers/kernel/kerne-style.html

## Key rules for this project

### Indentation
- Tabs, not spaces. Tab width = 8.
- Continuation lines: one additional tab.

### Braces
- Functions: opening brace on its OWN LINE.
- Control structures (if/for/while): opening brace on SAME line.

```c
/* CORRECT function */
int
advfs_vol_header_validate(const advfs_vol_header_t *h, uint64_t vol_size)
{
	if (ADVFS_R64(h->avh_magic) != ADVFS_VOL_MAGIC)
		return ADVFS_E_BAD_MAGIC;
	return 0;
}

/* WRONG -- brace on same line as function */
int advfs_vol_header_validate(...) {
```

### Spaces
- Space after keywords: if, for, while, switch, return
- No space before function call parens
- Space around binary operators

### Comments
- Block comments use /* */ style
- Single line: /* comment */
- Never use // comments in kernel code

### Types
- Use uint8_t, uint16_t, uint32_t, uint64_t for fixed-width types
- Use size_t for sizes, off_t for offsets
- Use bool from <stdbool.h> (C99 ok for userspace tools)

### Lint check
make lint from repo root runs indent check.

## Build system

### Compiler targets
The root Makefile provides three build variants:

```sh
make all            # default compiler (cc)
make all-gcc        # force gcc
make all-clang      # force clang
make all-sanitizer  # clang + ASan + UBSan (-fsanitize=address,undefined)
```

### Installing clang (Debian/Ubuntu host)
Steps 8 and 9 of `make qa` require clang.  If not present:

```sh
sudo apt-get install clang
```

On NetBSD VM (pkgsrc):
```sh
cd /usr/pkgsrc/lang/clang && make install
```

Without clang, `make qa` shows `[SKIP]` for steps 8 and 9 and still exits 0.
