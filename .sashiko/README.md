# sashiko configuration for AdvFS

Used by `scripts/sashiko-review.sh` and the git hooks in `.githooks/`.
Only C source/header changes (`*.c`, `*.h`) are reviewed by sashiko; scripts,
TOML, Makefiles, and docs are skipped.

| File | Purpose |
|---|---|
| `settings.fable.toml` | Claude Fable, for risky changes |
| `settings.opus.toml` | Claude Opus, when Codex and agy cannot review a change |
| `settings.codex-cli.toml` | Codex reviewer: Codex CLI (`gpt-6.2-sol`) |
| `settings.agy-cli.toml` | Gemini reviewer: Antigravity CLI (`gemini-4-carbon`) |
| `linux-context.md` | Appended to `linux` profile reviews (`--project linux`) |
| `bsd-context.md` | Appended to `bsd` profile reviews |
| `netbsd/` | Prompt directory for the `bsd` profile (`--project qemu --prompts .sashiko/netbsd`) |

Who reviews what is described in
[docs/process/devflow.md](../docs/process/devflow.md#reviewers-and-effort).
Reports and logs are stored under `/data-srv/advfs-dev/reviews/sashiko`.
