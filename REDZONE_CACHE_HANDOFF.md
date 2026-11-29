# Red-zone analysis cache handoff

The staged parallel patcher takes about 4.1 seconds before guest startup. Most of that time goes to decoding and analyzing instructions. Reuse the analysis on repeat launches while preserving the original executable and the existing ordered patch and trampoline writes.

| Owner | Work |
|---|---|
| Cache implementation agent | Persist cacheable function analysis, validate inputs and records, and fall back to normal decoding when necessary. |
| Cache audit agent | Review runtime dependencies, invalidation, malformed cache handling, and whether replay preserves patch bytes and counts. |
| Lead agent | Integrate, build, stage, and run same-binary cold, warm, and fallback launches. Record timing, digest, counts, and shutdown evidence. |

Cache only no-effect function summaries initially. Keep instruction counts and the read-dependency bounds needed to decide whether a function can skip decoding. Explicit patch candidates and red-zone functions continue through the live patcher. Read the cache after the executable is mapped and startup patches have been applied. Key the cache by the actual bytes analyzed, function boundaries, and a format and analysis version. Include CPU or configuration inputs wherever they affect eligibility. Validate the complete cache before using it. Re-decode any summary whose code or jump-table dependencies could have been changed by earlier patch writes.

Treat every cache read or validation failure as a miss. Check sizes, counts, offsets, and record bounds before allocation or use. Write a new result to a temporary file in the destination directory and publish it atomically. Keep the cache under the writable user cache directory.

Run the same staged binary from PowerShell with redirected process output. Use an isolated cache for cold and malformed-cache runs. Wait for the first presented frame, close the game, and preserve each log before launching again. Compare disabled, cold, warm, and invalid-cache runs for digest and patch-count identity. Confirm that corrupt or stale data triggers analysis, the warm run actually hits, and no launch crashes or hangs. Report patch time, time to first frame, and the difference between cold and warm runs.

After first-launch caching works, wire PKG extraction to the shared generator only when extraction has the same executable bytes, function boundaries, and patch inputs as startup. Otherwise keep first-launch generation. Never rewrite the extracted executable for this feature.

## Verified Windows checkpoint

Staged executable SHA-256: `d147927e9d5f96e506c0483d37b514d29ba882073252fa55040e6f208722b9b6`. Enable the local cache with `NHLPORT_REDZONE_CACHE=1`. The existing default parallel analysis remains available with the cache disabled.

| Launch | Static patching | First frame |
|---|---:|---:|
| Disabled | 4.034 s | 10.934 s |
| Cold miss and publish | 4.656 s | 11.346 s |
| Warm hit | 2.858 s | 8.863 s |
| Truncated cache and rebuild | 4.705 s | 11.242 s |
| Hit after rebuild | 2.824 s | 9.110 s |
| Simulated stale segment key and rebuild | 4.708 s | 11.077 s |

All six launches reached first frame and closed cleanly with matching digest `a9b6177463170c12` and patch counts. The stale-key test changed only a generated cache header. Cache checksums detect corruption. Use only locally generated cache data. Bump the cache schema when changing analysis semantics, including in dirty builds at the same revision. Extraction-time generation, real changed-patch testing, and full gameplay on the cached path remain open.

## Default enabled

The staged default-on build has SHA-256 `a7dc9dbd99d18af615252772e927fbd01c1bf1dc2e730b7830f69fd96c741e8f`. A launch with the cache variable unset created the cache (4.727 s patching, 11.433 s first frame), and the next launch reused it (2.844 s, 9.282 s). The `NHLPORT_REDZONE_CACHE=0` override bypassed the cache. All three runs reached first frame, shut down cleanly, and matched the baseline digest and patch counts.

Owner full-run checkpoint `20261129-121505` hit the default cache and reused 261,829 function summaries. Static patching took 2.822 s and first frame arrived at 8.835 s. The run recorded 69,303 frames through 1,214.840 s and shut down cleanly, with no new crash dump. Digest and patch counts matched the baseline.
