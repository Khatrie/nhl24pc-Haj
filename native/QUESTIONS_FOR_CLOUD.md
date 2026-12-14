# Questions for the cloud side (PlatformPs4.prx / eboot static analysis)

One question per line. Answers can go under each line or in a reply file.

- Q1 (blocks the switchover): Queue slot 8 (execute command lists): which function walks the lists and calls the encoder handlers, and on which thread(s)? Does it encode lists in parallel on job threads into separate DCBs, or serially into one?
- Q2 (blocks the switchover): The encoder writes PM4 into a Gnm DrawCommandBuffer at [encoder+0x900] (cursor at +0x10). Is that DCB the eboot's own per-frame DCB (the one passed to SubmitCommandBuffers / SubmitAndFlip), so RC2 PM4 sits inline between G4GPU packets, or a PRX-owned buffer the eboot reaches through an INDIRECT_BUFFER/CALL packet? Where is that DCB pointer stored into the encoder?
- Q3: Is there a single place in slot 8 where we can skip the per-record encoding for a whole list (so the native translator takes the list instead) while keeping whatever side effects the eboot relies on: fences, label writes, list reset/recycle, Marker timestamps?
- Q4: Op 36 (GraphicsLocalTables): what does the handler store in the range shadow at encoder+0xa28+8*i? Live data shows op 35 stores the raw value and op 37 stores [raw+0x48]. For op 36, is it [[encoder+0x958+8*heap] + 8*page] + offset (page = raw bits 13-24, offset = (raw>>36)&0xfffffe0 for heap 0, (raw>>37)&0x7fffff0 for heap 1)? Run 17 checks this live too.
  - ANSWERED live (run 17, 5,370 checks, 0 mismatches): yes, exactly that formula. No need to look.
- Q5: Op 31 (VertexBufferTable, never seen live): [obj+0x48] is the prebuilt V# table; how many V#s does the handler copy (the pipeline's slot count at +0x210?) and does it patch offsets/word3 like op 29?
- Q6: Encoder state the eboot reads back after slot 8 (anything besides the DCB cursor), so a native path that skips the handlers doesn't break it.

- Q1 follow-up (local, run 18): slot 91 confirmed on Job0..Job5 threads (70 sampled calls). The native switch now starts a new list snapshot whenever the encoder's DCB cursor moved between two handlers (fn_33000 defaults, eboot packets), so the NOP lands in stream order inside the context DCB.
- Q7: In the slot-91 path, which of the 55 handlers can call the DCB grow/callback (new chunk) mid-record, and does any handler read back PM4 it wrote earlier in the same list (e.g. patching op 34's NOP from a later record)? The switch rewinds the cursor after every handler, so any later write through a saved pointer would land on the next list's packets.
- Q8: Do ops 0 and 1 (Nop/End) write any PM4 in the slot-91 path? Ops other than 0/1 are captured.
- Q7 partly answered locally (runtime Zydis dump): fn_2f640 dispatches only the first record (`call [table+op*8]` with rdi=enc); every handler ends with `movzx eax,[rsi+1]; lea rsi,[rsi+rax]; jmp [enc+8+8*op]` (e.g. 0x64bb2..0x64bd7), so the whole list runs as one threaded chain and the PM4 of record n is complete when handler n+1 is entered. Still open: can any handler back-patch PM4 of an earlier record?

- Stage 2 input, what the native side already reads (live-verified, src/video_core/renderer_vulkan/native_ir/ir_format.h):
  - Resource object (Rc2Resource): +0x20 kind, +0xc size, +0x108 u64 GPU address (ops 30/33 fold it into the view offset), +0xf8 counter base.
  - Pipeline object (Rc2Pipeline): +0xd type (1/2 graphics, 3 compute), +0x90 vertex table SGPR, +0x91 tessellation (0xff none), +0x126 GDS slot (0xff none), +0xa8 VS register block, +0xe0 PS register block, +0x110/+0x120 PS input list/count, +0xc4/+0xc8 fetch shader SGPR/pointer.
  - BeginRenderPass record holds pointers to CB blocks (15 dwords, CB_COLOR0 layout) and a DB block; the native side decodes attachments from those blocks only, not from resource objects.
  - Still unknown and wanted for Stage 2: where a resource object keeps format/tiling/dimensions for textures, how T#s in descriptor pages map back to their resource object, and the create/release entry points.

- Q11 (STAGE2_RESOURCES.md 6.1, tried live 2026-12-14): writing a native observer pointer into PRX data +0x400140 at load (it was 0x0, as predicted; object = {vtable -> [onCreate, onDestroy]}, both PS4_SYSV_ABI) crashed the game in a Job0 guest thread before the main menu: access violation at eboot offset 0x64ed23f (eboot base 0x54f0000), with no "upload page" create logged first. So something reads that pointer and expects a different object: does the eboot (DeviceObserver?) read PRX+0x400140 through an export and call more than two slots, or treat it as its own type? Which function is at eboot 0x64ed23f? Until this is answered, the native side will not install the observer.
