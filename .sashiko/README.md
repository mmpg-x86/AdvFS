# sashiko configuration for AdvFS

Used by `scripts/sashiko-review.sh` and the git hooks in `.githooks/`.
The workflow and the rules are in [docs/process/devflow.md](../docs/process/devflow.md).

| File | Purpose |
|---|---|
| `settings.toml` | Default provider: Claude Code CLI (no API key) |
| `settings.codex-cli.toml` | Alternative provider: Codex CLI |
| `linux-context.md` | Appended to `linux` profile reviews (`--project linux`) |
| `bsd-context.md` | Appended to `bsd` profile reviews |
| `netbsd/` | Prompt directory for the `bsd` profile (`--project qemu --prompts .sashiko/netbsd`) |
| `netbsd/review-core.md` | What AdvFS is and what to check first (every stage) |
| `netbsd/severity.md`, `netbsd/false-positive-guide.md` | Verification-stage guides |
| `netbsd/report-template.md` | Report format |
| `netbsd/maintainers/*.md` | Rules loaded only for the paths in each file's front matter |

sashiko 0.8 has no NetBSD project, so the `bsd` profile uses the QEMU
pipeline, which is sashiko's generic C-project workflow, with these prompts in
place of the QEMU ones. The file names in `netbsd/` are the ones that pipeline
loads; do not rename them.
