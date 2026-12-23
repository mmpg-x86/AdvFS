# Review Cycle Policy

## The problem with sequential review

Sequential review means each reviewer only sees the branch after the
previous one approved it.  A branch with 13 findings goes:

  policeman rejects (4 findings) → agent fixes → policeman approves
  → reviewer rejects (9 findings) → agent fixes → reviewer approves
  → sanitizer finds 2 more → agent fixes
  Total: 3 cycles, 3+ hours

## The correct flow: parallel first submission

  Agent finishes → run ALL THREE simultaneously:
    policeman + reviewer + sanitizer in parallel
  Collect all findings in one pass
  Agent fixes everything in one round
  Run ALL THREE again in parallel
  If clean: human merges

  Target: 2 cycles maximum (first pass finds issues, second confirms fixes)

## When to run each reviewer

| Reviewer   | Runs when                          | Can run in parallel with |
|------------|------------------------------------|--------------------------|
| Policeman  | Any branch ready for merge         | Reviewer, Sanitizer      |
| Reviewer   | Any branch touching lib/ or tools/ | Policeman, Sanitizer     |
| Sanitizer  | Any branch touching C source       | Policeman, Reviewer      |

Always run all three in parallel.  Never wait for one to finish before
starting another.

## Fast-path for docs and blog branches

Branches touching only docs/ or blog/:
- Policeman only (check no out-of-scope files, make qa passes)
- Reviewer and Sanitizer: SKIP
- One round, human merges

## The merge decision

Only the human merges to main.  The reviewers report.  They do not merge.
Human merges when ALL of:
  □ Policeman: APPROVED
  □ Reviewer: APPROVED or APPROVED WITH NOTES
  □ Sanitizer: PASS or SKIP (clang not available)
  □ make qa: green on main after merge

## Expected cycle times by branch type

| Branch type              | Expected cycles | Expected time |
|--------------------------|-----------------|---------------|
| docs/blog only           | 1               | 15 min        |
| tools/ new feature       | 1-2             | 30-45 min     |
| lib/ extraction/refactor | 2-3             | 1-2 hours     |
| kernel code (future)     | 3+              | 2-4 hours     |

## The cost is proportional to the risk

Docs get one fast review.  Tools get two parallel reviews.  Lib/ gets
full parallel review with sanitizers.  Kernel code gets all of that
plus manual inspection of every function that touches kernel data
structures.  The review cost scales with how bad a bug in that code
would be.
