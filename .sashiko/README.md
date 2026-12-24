# sashiko configuration for AdvFS

Used by `scripts/sashiko-review.sh` and the git hooks in `.githooks/`.
Only C source/header changes (`*.c`, `*.h`) are reviewed by sashiko; scripts,
TOML, Makefiles, and docs are skipped.

| File | Purpose |
|---|---|
| `settings.toml` | Claude reviewer: Claude Code CLI (`claude-opus-5-5`) |
| `settings.codex-cli.toml` | Codex reviewer: Codex CLI (`gpt-6.2-sol`) |
| `settings.agy-cli.toml` | Gemini reviewer: Antigravity CLI (`gemini-4-carbon`) |
| `linux-context.md` | Appended to `linux` profile reviews (`--project linux`) |
| `bsd-context.md` | Appended to `bsd` profile reviews |
| `netbsd/` | Prompt directory for the `bsd` profile (`--project qemu --prompts .sashiko/netbsd`) |

### Cross-Model Review Rule
`scripts/sashiko-review.sh` never reviews code with the same model family that
authored it (`SASHIKO_DEV_MODEL=gemini|claude|codex`, default `claude`, so Codex reviews; add Gemini with `SASHIKO_MODELS=codex,agy`), and supports running
either every eligible reviewer (`SASHIKO_MIX=both`, default) or a `random` eligible reviewer
(`SASHIKO_MIX=random`), using `--cheap` single-pass mode by default for fast
turnaround. All review outputs and temporary worktrees are stored under
`/data-srv/advfs-dev/reviews/sashiko`.
