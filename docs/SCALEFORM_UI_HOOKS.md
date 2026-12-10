# Scaleform / Zinc UI hook points (NHL 24 v1.00)

Findings from the menu-mouse experiment (branch `claude/project-thread-mskkrw`, discarded 2026-12-10 at the
owner's request). The mouse feature itself was dropped. What follows is what is worth reusing,
mainly for UI-side diagnostics and frame-time work. Offsets are relative to the eboot load base (`eboot_base`)
of the v1.00 base game; they are not valid for the 1.6 update.

## Native hook points

| What | Offset / slot | Notes |
|---|---|---|
| Scaleform `MovieImpl` vtable | `0xA50CA50` | Shared by every UI movie. Validate a candidate by checking two known slots before patching. |
| `Advance` slot | vtable `+0xD8` | Called once per movie per UI frame. A naked trampoline that saves rdi..r9 and xmm0-2, calls out, then `jmp`s to the original works. This is the natural spot to time per-movie UI cost. |
| `HandleEvent` slot / fn | `+0x130` / `0x62121B0` | `HandleEvent(movie, GfxEvent*)`. Mouse event layout: `{u32 type; u32 modifiers; float x, y, scroll; u32 button; u32 mouse_index}`, type 1 move, 2 down, 3 up, 4 wheel. Coordinates are in 1920x1080 guest space. |
| `SetMouseCount` slot / fn | `+0x170` / `0x6213A60` | Mouse count lives at movie `+0x2400`; it must be 1 before mouse events are accepted. |
| Log-state vtable | `0xA50C350` | `movie+0x10` is a state bag; its vtable `+0x20` is `GetState(bag, 2)`, which returns the log state. The log object pointer is at log state `+0x18`, and its vtable `+0x10` is `LogMessage(self, const u32* id, const char* fmt, va_list*)`. Chaining that slot gives every Scaleform/ActionScript warning and trace in shad_log. When the pointer is null, install your own object. |
| UX logging flags | `0xBB09C08`, `0xBB09C98` | Pointers to flag structs; setting byte `+0x29` to 1 after they are populated turns on the game's own UX/UI logging. Poll until non-null. |

Implementation notes:
- Guest varargs are SysV `va_list` (`gp_offset`, `fp_offset`, `overflow_arg_area`, `reg_save_area`; GP regs below 48, FP regs below 176, stepping 16). Copy the `va_list` before formatting, so the chained original still sees it intact.
- Globals referenced only from inline asm need `__attribute__((used))`, or the LTO link fails with undefined symbols.
- Patch vtable slots with `VirtualProtect`; the vtable is only populated a few seconds after boot, so retry (600 x 20 ms was enough).
- Host to guest cursor mapping must go through the presenter's letterbox rectangle (`FitImage` in `vk_presenter.cpp`, honouring `StretchToFill`), not the raw window size.

## UI data layout (Frostbite archives)

- The menus are Zinc/UX ActionScript 3 in `zinc.swf` / `uxzinc.swf`, stored in `Data/Gen4b/superbundlelayout/nhl_installpackage_00/cas_01.cas`; `Data/Gen4b/globals.toc` indexes them. Payloads are Oodle-compressed. The working approach was to append the modified swfs to the cas, rebuild the UI index chunk, and update the four `globals.toc` fields that locate it. This is the same mechanism as the launcher's controls-font patch.
- Screen layouts are JSON `.layout` files (`nhl/ui/features/...`). Lists are Lua-driven `CollectionView`s that declare `InputActionBehavior` children (`actionName` next/previous, `inputCode` given as a string such as `META_DOWN`).
- A running game holds `cas_01.cas` locked, so patch tools must refuse while it is open.

## Testing gotchas

- Sandbox launches next to a running game fail about half the time with "Insufficient system resources" (`address_space.cpp`); retrying works.
- The owner's input config maps A to `N` and B to `B`, while Enter does nothing there. Automation that posts keys must use the config's bindings.
- Sandbox game folders built from hard links to `release\game` are safe only if the patch tool writes new files. The mouse patcher did, so the release game data was never modified.
