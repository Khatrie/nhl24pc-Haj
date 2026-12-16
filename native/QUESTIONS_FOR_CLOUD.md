# Questions for the cloud side (PlatformPs4.prx / eboot static analysis)

Only open questions live here. Add a new one at the end of "Open questions", one entry per
question, numbered from Q27 on. The cloud answers in native/CLOUD_ANSWERS.md. Once a question is
answered, its useful facts move into native/NATIVE_DRAW_PATH_PLAN.md ("Game-side facts") and the
question is removed from both files. Laptop results go into the findings file, not here.

## Open questions

Q1-Q27 are answered; Q24 was closed by Khat (designed glow sticks).

Q27 answered (7ebedbfe4); facts in native/NATIVE_DRAW_PATH_PLAN.md "Engine model". Runtime result for its check 1: every executed pipeline has no D or E records (NativeRegs stubs them; stubs=0 over 8.03M draws), so NHL 24 binds through A records only.

## Where the answered questions went

- Facts from Q1-Q26: native/NATIVE_DRAW_PATH_PLAN.md, "Game-side facts".
- Laptop results that were posted here: native/NATIVE_DRAW_PATH_PLAN.md, "Laptop results".
- The original question texts: `git show 13e45b96:native/QUESTIONS_FOR_CLOUD.md`.
