# Native rendering handoff, December 14, 2026

## Checkouts

- Main checkout on codex/native-dec14, based on 90e8d468. bb9cbda1 combines the source and notes from 186a168b and f4f8bf4c with the supplied NATIVE_SEED_STATE_FIX patch. Test files excluded per AGENTS.md. The resource map from c1fb13f8 was already in the allocator branch.
- The two pre-existing TMP store diagnostics in liverpool.cpp and vk_rasterizer.h are still local and compiled into the main builds. Leave them and the release files alone. The empty untracked renderer_vulkan/native_regs.cpp is outside the built native_ir folder.
- Separate nhl24pc-g4gpu checkout on codex/g4-tracker-dec14 from c8e28983. 58900844 brings in tracker sources and notes from 033d761f. e8178d30 adds the same graphics work as bb9cbda1. The local Claude branch diverges from origin, so the original branch was left alone.
- Local commits only. No release staging. The checkout lacked DRAW_COMMANDS.md and STAGE3_PROVIDER.md. The observer crash and large upload investigation are in ANSWER_Q11.md.

## Runs

Use the existing tools/make_test_root.ps1 and tools/start_cpu_match.ps1 with -FrameDiagnostics and -Roots C:\github\nhl24pc-test-roots\codex14. The private snapshot came from qfix without logs or temp. One game at a time. The harness counts shot intervals without the PowerShell capture overhead, so check wall time separately. Log and CSV are under each profile's user/log. Use py build/codex-stats.py on the CSV files. The figures below filter on draws + dispatches >= 1000, including cinematics. Different scene mixes and shot frequencies limit comparisons.

| Run | Frames | FPS | Median ms | P99 ms | Over 50 ms | Skipped pipeline or bind |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Desktop khat2.zip | 8871 | 56.78 | 16.67 | 28.53 | 24 | 0 |
| seed | 5746 | 55.20 | 16.67 | 38.06 | 30 | 0 |

- Release LTO built in build. The original build executable matched qfix by SHA256 and is saved as nhl24-pre-codex-dec14.exe. The allocator and pipeline build before the seed patch is nhl24-preseed.exe. Patched binary is nhl24-seed.exe. If Windows PowerShell drops empty Git helper environment entries during CMake, use GIT_CONFIG_COUNT=0 for that local build process only.
- seed used NHLPORT_NATIVE_IR=2, NHLPORT_NATIVE_SEED_DIFF=1, NHLPORT_STAGE2_ALLOC=0. The native IR mode must be 2 for the seed diagnostic. Closed normally after 123 seconds from the harness on-ice signal. Last periodic report showed 8,341,826 native draws with zero skips and stubs. The first 400 changes included clip, polygon, all blend controls, target mask, depth shader control and 0xa200 (depth control). No tessellation log. The trace ran out early and cannot identify a particular faceoff draw.
- Front end showed backgrounds without menu text. See start_cpu_match_seed_4.png and _5 for purple ice and missing players with visible score strip, _8 for correct broadcast gameplay, _38 for a broken cinematic. The seed patch alone is insufficient. No claim of a speedup or of a goal replay fix.
- lower used NHLPORT_NATIVE_IR_MASK=0000ffff on the seed build. Job threads hit access violations before any bucket was logged. The dump was empty. Treat as a failed launch, not evidence against a particular bucket.
- lower2 retried the same mask on nhl24-seed.exe. Exit 0. Faceoff ice and players restored in start_cpu_match_lower2_2.png and _3. Team menu still missing in lower2-teams.png. Last native report showed 4,677 skipped draws in this mixed mode. This is a clue only. A build overlapped this diagnostic, so ignore its timing. Next compare ffff0000 and 00ffffff and check signature stability across launches before narrowing further.
- 41e5f571 (c19d3634 in G4) moves ResolveVertexInputs under the existing lookup lock. GetVertexInputs calls GetSharp and ReadUdReg on mutable shader info. Other command-thread lookups could overwrite that data after Prepare released the lock. BindNativeDraw now consumes the resolved packet without holding the lock during uploads. Release LTO passed. Saved as build/nhl24-vertex.exe.
- The pipeline verification flag previously bypassed the overload taking native registers. Use the shared verifier with the native full lookup for this overload. Check P2-G verified, mismatches, and replay mismatches, not just the startup flag.
- Important for Stage 2 performance: FreezeRecord copies each attachment block into snapshot storage. The target memo uses the temporary copy address. Check hit rate before assuming that address represents a persistent view. Consider keying by block contents and target kind with a byte equality check. Keep Stage 2 opt-in until verified.
- vertex (same seed flags) reached the match after one menu retry and exited 0. Broken faceoff in vertex_2 and _3, correct gameplay in _4. Build activity overlapped this visual run. No conclusion on frame time.
- Main 6d1fa02e and G4 8e63c25d include the native verification change. Main Release LTO built. Test the verification flag as a correctness diagnostic only.

## Hitch leads

- From seed, the 665.60 ms frame recorded 615.01 ms of pipeline compilation. A separate 580.21 ms frame had 223,004 page faults, 509.10 ms bt_drain_ms and 10.99 ms pipe_ms. These counters can overlap. Of the 30 heavy frames over 50 ms, four spent more than half the interval compiling and 11 saw over 10,000 page faults. See py build/codex-hitches.py.
- Native graphics compiled 1,071 distinct hashes in seed. 907 of the 923 hashes compiled by vertex were also in seed. Only five matched between pre-patch khat2 and seed. GetNativeGraphicsPipelineFull has no RegisterPipelineData or TakePending equivalent. Investigate warming native variants separately with the correct dynamic states. These profiles start with the same frozen snapshot, so measure a second launch with the same warmed cache before attributing hitches to persistence.

## Combined diagnostic

- verify on 6d1fa02e used NHLPORT_NATIVE_IR=2, NHLPORT_STAGE2_ALLOC=1, NHLPORT_OPT_PIPE_REUSE_VERIFY=1 and NHLPORT_COPY_LAZY_WAKE=ab. Exit 0. No build running. Last report at 3,162,112 lookups showed 2,869,690 verified, zero mismatches and zero replay mismatches. Counts aggregate the command and native paths. The flag forces full lookups. Do not infer allocator performance from this run. Heavy frames averaged 50.98 fps with 16.72 ms median, 46.32 ms P99 and 24 over 50 ms.
- Default observer was replaced at device creation. Fallback chained successfully. Last ring report was 2,097,152 copies, 2,935 MB as logged, three upload pages, 223 resources, 233 creates and ten destroys. The 10 MB read-only bind and the 10 MB and 23 MB written binds had no matching RC2 buffer. Target memo reported 65,536 hits against 315,761 misses (17.2% hits). Verify_3 shows the same purple ice, verify_5 shows normal gameplay.
- G4 Release LTO built at 8e63c25d. Original preserved as build/nhl24-pre-codex-dec14.exe in the G4 worktree. Slot 60 remains unchanged.

## G4GPU

- g4 on 8e63c25d used NHLPORT_NATIVE_IR=2, NHLPORT_G4TRACE=1 and NHLPORT_STAGE2_ALLOC=0. Exit 0. 20 slots patched, zero mismatches. At 7,200 flips the trace reported 554,226 direct and 60,738 indirect dispatches, 304,533 SRV tracker adds and 36,723 combined SRV decompress requests. No unknown, blocked, stale, unsupported or failed recordings. 3,324 heavy frames at 56.28 fps, median 16.67 ms, P99 30.13 ms, 17 above 50 ms. No simultaneous build. Do not promote this build. Purple faceoff in g4_3 and bright block corruption across the ice in g4_4, _6, _7 and _9. Check against the main-only build using the same flags before assigning cause.
- The SRV counter includes both slots 60 and 61. A request alone does not show a pending CMASK clear. Avoid reading GPU cache state directly from a recording thread.
- G4 42203dcf splits the aggregate counter into color and depth while retaining the total. Release LTO passed. Run split used NHLPORT_NATIVE_IR=0, NHLPORT_G4TRACE=1 and NHLPORT_STAGE2_ALLOC=0. The harness stopped on an Add-Content error after the first key. Continued with tools/game_key.ps1 on that PID, then closed the window normally. The CSV recorded 2,173 heavy frames at 55.43 fps, median 16.67 ms, P99 38.44 ms and 16 frames over 50 ms. At 6,600 flips, 293,595 tracker adds, 41,279 color requests and zero depth. No failed recordings. Correct title, team selection, goalie, faceoff and gameplay in split-menu2.png, split-teams2.png, split-faceoff.png, split-center.png and split-play*.png. No bright blocks in the inspected gameplay shots. This is a diagnostic configuration only.

## Next work

1. Repeat the combined G4 + native graphics case on 42203dcf, then compare matched main-only and G4 shots with allocator and verification off. Check for repeatability of the bright blocks. Trace pending color clears in GPU command order before deciding slot 60 behavior.
2. Continue the mask investigation on the main checkout with the allocator off. Compare faceoff and menus separately. Mixed runs can lose state. Check skipped draws and target signatures on every run.
3. Run paired allocator off/on captures without pipeline verification or background builds. Compare matched gameplay windows and warm-cache behavior. Keep disk usage bounded by reusing isolated profiles after saving the logs. Never reseed release or qfix.
4. The main checkout log is authoritative. Stop work at the user's handback or 03:00 Eastern on December 15. Local commits only.
