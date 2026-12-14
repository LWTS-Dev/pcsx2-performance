# Banked GS memory

The Enhanced Hardware profile
enables the guest port. Unmodified software continues using the native
4 MiB window. Tagged GIF transfers allocate up to seven additional
4 MiB banks on demand. The total is 32 MiB (4096 pages of 8192 bytes).
There is no extra EE RAM requirement. No game IDs are interpreted.

## Simultaneous storage (GSB2)

Use Preview 3 or later with Settings > Advanced > Enhanced Hardware Profile
enabled. The profile allows software to issue the commands below.

At a pass boundary, before uploading the textures, issue a packed GIF
A+D write to 0x72 with high word 0x47534232 and this low word.

| Bits | Value |
| --- | --- |
| 8-0 | First base page, inclusive |
| 17-9 | Last base page, inclusive |
| 20-18 | Texture bank 1-7 |
| 31-21 | Zero |

Low word zero unbinds without erasing data. Select one range at a time.
A remap flushes queued draws. No automatic copy occurs. Use GSB1 for
prefill or upload after binding. Invalid ranges and changes during a
partial image transfer are ignored.

TEX0.TBP0, palette CBP and transfer SBP/DBP select memory independently
by base block divided by 32. The whole surface uses its selected bank
with native swizzle and 4 MiB wrapping. An image starting outside the
range stays outside even if later rows cross it. Local copies use the
same rule for each endpoint. FRAME, ZBUF and DISPFB always use bank 0.
Use base-level textures (MXL=0). Hardware sampling uses one level and
indexed textures use a GPU palette. Leave framebuffer feedback bases
outside the range. Reload palettes with CLD=1 after changing banks.

Example for 512x448. Reserve native pages 0-111 and 336-447 for two
32-bit colors, 112-223 for Z24 (32-bit storage) and keep page 300 free
for scratch. Write 0x475342320005C6D8 to route texture bases 216-227
to bank 1. The texture data can now overlap depth addresses without
overwriting depth. Confirm all remaining allocations before adopting
this example. The emulator does not rewrite a game's buffer layout.

## Page transfers (GSB1)

Submit one packed GIF A+D register write to address 0x72. Set the upper
32 data bits to 0x47534231 (GSB1). Pack the lower 32 bits as follows.

| Bits | Value |
| --- | --- |
| 8-0 | First local page, 0-511 |
| 20-9 | First extended page, 512-4095, absolute |
| 29-21 | Number of pages minus one, 0-511 |
| 31-30 | 0 store local to extended, 1 load extended to local, 2 exchange, 3 reserved |

Ranges must fit entirely. Extended transfers may cross bank boundaries.
A store from local page 0 to extended page 4095 for one page uses
0x47534231001FFE00. The matching load uses 0x47534231401FFE00.
Use unsigned 64-bit packet data. The GS copies raw page bytes without
reformatting. The first reference provisions zero-filled storage up to
the highest selected bank. Older builds ignore the command.

Submit at pass boundaries after completing image transfers. Disabled,
untagged, reserved, out-of-bounds or partially busy requests are ignored.
Hardware stores and exchanges require downloads enabled. They use the
renderer snapshot path and can incur a GPU stall and a 4 MiB snapshot.
Software stores and exchanges wait for the rasterizer. Local writes use
native cache invalidation and upload tracking. The transfer never
modifies the format or pitch of the game's surfaces.

GSB1 always addresses native pages directly, even while GSB2 is active.
Neither command moves render targets or scanout into a higher bank.

## Save states and rollback

A hard reset discards extra banks. Disabling the profile discards them.
Avoid changing hardware settings with live guest allocations.

States without extended storage retain their existing GS format.
Unmapped banked states use version 12, a base version (9-11), a byte
length, the extra banks and the previous payload after its version word.
Version 13 adds the active mapping word immediately after the length. Load
them only on a compatible enhanced build. This does not alter PS2 cards.
For rollback use a native game save, disable all bank-dependent guest
patches and cold boot on the previous binary. Do not load a banked
state in a stock emulator.
