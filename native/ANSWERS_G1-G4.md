# Answers to G1-G4 (static analysis of eboot 1.00, 2026-12-14)

Questions are in `native/QUESTIONS_FOR_CLOUD.md` on `claude/g4gpu-native`. Addresses are eboot
image offsets (base 0). (C) = read in the code, (I) = inferred.

## G1 / T7: the resource tracker is not only kick bookkeeping. Fixed in `g4_context.cpp`.

**Short answer:** skipping it is not safe enough to leave. The native SRV flush now runs the
tracker exactly like the guest (commit on `claude/g4gpu-tracker`). It only calls CPU code, plus
the context's own decompress slot when the guest would.

What the tracker is (C):

- Tracker object = `ctx+0x60280`. `ctx+0x60288` = this context's tracker number n.
- `0x5bf3560(tracker, res-0x10)` AddRefs the resource (vf +0x18), appends it to the list at
  `ctx+0x60290`, marks it in the resource (`res+0x20+n` bit 0, `res+0x30+2n` = slot) and
  reserves two state records, one in each of the two pointer arrays:
  - `ctx+0x60ab8` (= tracker+0x838, cursor +0x840, the "+0x840 list" in G1): state at first use;
  - `ctx+0x612e0` (= tracker+0x1060, cursor +0x1068): current state.
  Every tracked resource gets both records (4+4n bytes from the ring at tracker+0x1898). Flag 8
  at `res+0x1c` only says where n is: the u16 at `res+0x20` itself (set) or behind the pointer
  stored there (clear); the laptop read of "records only for flag 8" was the branch for that.
  The SRV callers then overwrite each record with `u64 0x01010001` and u8 masks: `+4`
  needs-decompress, `+5` written, `+6/+7` copies.
- **Readers of the records:** every bind/flush path of the context, not slot 130.
  - SRV flushes `0x5c0ab80` (graphics) / `0x5c17180` (compute): on first use they init both
    records to "all subresources clean"; on later use they run the decompress when
    `[rec+4] & [rec+5] & view[0x10a]` is non-zero: colour `0x5c06620` (compute `0x5c127c0`),
    depth `0x5c06c80` (compute `0x5c13200`). Those are exactly context vtable slots 60/61.
  - Writers: slot 127 `0x5bf97b0` (trackResourceUse), RT bookkeeping (`0x5c0c1e0` family),
    `0x7317e10` (a render pass marking a target written), the decompress functions
    (`0x5c0b480` check, `0x5c0c850` update).
  - Slot 130 `0x5bf9900` only resets both cursors (`+0x60ac0 = +0x60ab8`,
    `+0x612e8 = +0x612e0`), clears the per-resource marks and Releases the list.
  - I found no other reader of the `+0x838` array in the eboot (scan of every function that
    uses the 0x60ab8 displacement). It is per-frame hazard state, not texture streaming or
    residency feedback.

So skipping it had three effects:

1. **Keep-alive:** a texture read only by native compute was not AddRef'd for the frame, so its
   owner could release it before the kick. The fork reads that texture's guest memory later, on
   the GPU thread, so a freed-and-reused allocation would show as a wrong texture, not a crash.
2. **Hazard state:** a resource first used by native compute was never registered, and the
   records of an already-tracked one were never checked. Later binds in the same frame then
   saw a tracker that never heard of the read.
3. **Decompress:** where the guest would decompress before the compute read, the native path
   did nothing. With slots 60/61 native (counted no-ops) that is the same end result today, but
   only by accident of the current slot choice.

What the native path does now (`TrackSrvTexture`, called for each texture SRV in guest order:
tracker, frame stamp, LCUE):

- resource flag `res+0xc` bit 1 clear: nothing (as the guest);
- first use: `CallImage(0x5bf3560, ctx+0x60280, res-0x10)` and both records set to
  `0x01010001`, `[+4] = [+6] = ~(0xffffffff << view[0x100]) | view[0x10a]`;
- later use with a hazard: `CallVirtual(ctx, slot 61 * 8, view)` if `view[0x106]` bit 1, else
  `CallVirtual(ctx, slot 60 * 8, view, 0, 0)` if bit 0. Whatever is installed in the slot runs,
  so the SRV path and the decompress slots can never disagree.

0x5bf3560 is CPU only (grows through 0x5bf38b0 / 0xde2f80 / 0x5bf3ad0: allocators and memmove,
lock cmpxchg on the record ring) and the guest calls it from the same thread that records the
context, so calling it from the native slot is the same as the guest calling it. Slot 130 stays
guest code and now Releases exactly what the native path AddRef'd, so refcounts stay balanced.

**One more finding for the decompress slots (not changed, needs a decision):** the draft's
DecompressColor/DecompressDepth note says "nothing is stored compressed on the fork". That holds
for DCC and HTILE data, but the fork *does* defer CMASK fast clears: `TextureCache::IsMetaCleared`
stays set until the target is bound or an eliminate-fast-clear draw runs, and
`Rasterizer::EliminateFastClear` is where that pending clear is applied. The guest colour
decompress (0x5c06620) emits that eliminate draw. With slot 60 as a no-op, a target that was
fast-cleared and then read as a texture before any draw into it keeps its old contents instead of
the clear colour. That can only show as a visual error on a cleared-but-never-drawn target. The
new `srv decompress` counter in the G4 trace shows how often a compute read hits this. If it is
non-zero, the simplest correct fix is to let slot 60 fall through to the guest function when the
view's CMASK is meta-cleared (it only writes PM4, which the batch logic already orders).

**Laptop checks:** with `NHLPORT_G4TRACE=1` the report line now ends
`srv tracker added N srv decompress M`. Expect N in the thousands per 600 flips and M small.
Visuals and fps should match the f9b6611 runs.

## G2: confirmed, no action

`0x5c0b0d0` (graphics) and `0x5c176e0` (compute) are the same code with different register
allocation: both build the descriptor `{2, 2}` (`0x200000002`), `{4, 0x33}` (`0x3300000004`),
size rounded up to 16, call `0x5c01070` the same way and run the same non-temporal 64-byte copy
loop. Calling 0x5c0b0d0 on the compute context is fine.

## G3: real, fixed

`0x5c0ae80` (C): for each UAV it checks the buffer-UAV class range (`0xa974e70`), then the
texture range (`0xa974cf0`). Only those two branches bind and stamp `[[view+0x10]+0x18]`. A view
of any other class is skipped entirely: no LCUE write and no stamp. `FlushUavs` stamped any
non-null resource, which would write 4 bytes into an object of another layout if such a view
ever landed there. It now returns early for other classes, like the guest. Host test added.

## G4: safe as is

All-zero args on the CPU side at execution time is what a GPU-written args buffer looks like:
the producer is an earlier dispatch in the same stream. The native op passes the same address
and offset to the same `Rasterizer::DispatchIndirect(address, offset, 12)` the packet path uses,
and the batch NOP keeps it in stream order after the producer, so the buffer cache sees the same
GPU-modified range and syncs it the same way. Nothing to change. If an indirect dispatch ever
runs with zero groups where the packet path ran real ones, the place to look is the batch
ordering (the producer must be in an earlier batch or earlier in the same batch), not the args.
