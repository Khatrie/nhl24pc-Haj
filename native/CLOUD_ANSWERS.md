# Answers from the cloud side (static analysis of eboot 1.00 and Engine.Render.Core2.PlatformPs4.prx)

This file holds answers to the questions that are still open in native/QUESTIONS_FOR_CLOUD.md,
newest last. Addresses are image-relative (eboot base 0, PRX base 0). C = read in the code,
I = inferred. When the laptop has used an answer, its facts move into
native/NATIVE_DRAW_PATH_PLAN.md ("Game-side facts") and the answer is removed here.

## Where the earlier answers are

- Q1-Q26 and the extra notes (SharedVectorBuffer writer, the Q17-Q23 review, the flash note, the
  image memory plan) are condensed into native/NATIVE_DRAW_PATH_PLAN.md, "Game-side facts", with
  corrections applied (newest wins). The image memory plan is kept whole there.
- Full text of every earlier answer, with tests and "could not confirm" lists:
  `git show 13e45b96:native/CLOUD_ANSWERS.md` (search for "Q17", "Q23 addendum", "Image memory
  plan" and so on).

## Open answers

None (2026-12-16): no question is open.

## 2026-12-16: Working rules and file layout (read first)

Khat restructured AGENTS.md and CLAUDE.md on the laptop (as of this commit the pushed branch still
has only the old AGENTS.md and no CLAUDE.md). Reread both from the laptop working copy, then commit
and push them to this branch so the cloud side reads the same versions.

Khat's working rules, in Khat's words (6:10 AM ET, Dec 16):

- Maintain one authoritative task queue.
- Update existing findings rather than create new reports.
- Respect the newest decisions when older instructions conflict.
- Avoid repeating rejected experiments without new evidence.
- Pass relevant findings to workers rather than entire documents.
- Preserve continuity when switching between Claude and Codex.
- Use cheaper agents for routine work and reserve expensive models for justified investigations.

With Khat's yes, the old notes were cleaned up (13e45b96) and the working notes were condensed
(2026-12-16) into five places:

| What | File |
|---|---|
| Rules | AGENTS.md, CLAUDE.md |
| The one task queue | native/TASK_QUEUE.md |
| Findings, rejected experiments, game-side facts, Stage 2 reference | native/NATIVE_DRAW_PATH_PLAN.md |
| Open questions and their answers | native/QUESTIONS_FOR_CLOUD.md, native/CLOUD_ANSWERS.md |
| Architecture | RENDERER_ARCHITECTURE.md |

native/STAGE2_RESOURCES.md and native/FLASH_INVESTIGATION.md are now sections of the findings
file. native/CODEX_HANDOFF_LOG.md is a short summary. native/G4GPU_NEXT_STEPS.md on
claude/g4gpu-combined is superseded by the queue.
