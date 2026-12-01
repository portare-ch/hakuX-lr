# Savestate changelog

One entry per section version (tools/native/statelock.py).

## ACI, APU, CACHE, FILE, KERN, MISC, MM, NV2A, PAGE, PBD, RAM, THRD, TIMR, USB, VM v1 (2026-10-20)

- first version

## FILE v2 (2026-10-21, after ba8ad66cc6)

- NcFile.del: a file deleted through a handle stays until the last handle on it closes (v1 states: a file deleted while open reopens empty)
- upgraded: v1..v1 states load

## MODS v1 (2026-10-21, after 6abc1f8db4)

- first version

## TIMR v2 (2026-10-22, after ed4707c8ae)

- a timer's APC routine, context and thread (NtSetTimerEx's TimerApcRoutine, delivered at expiry)
- upgraded: v1..v1 states load

## FILE v3 (2026-10-23, after e9b90ac2d6)

- NcFile.no_buffering: a handle opened with FILE_NO_INTERMEDIATE_BUFFERING; only its writes pend (v2 states: buffered, writes complete in the call)
- upgraded: v1..v2 states load

## THRD v2 (2026-10-25, after 8768ba9ef1)

- NcThread.tib_base, frame_top: a thread's stack keeps the Xbox kernel's FX save area (0x210 bytes) under its top; the TIB's StackBase (fs:[4]) and the thread's frames sit under it (v1 states: 0, the stack's old layout, kept)
- upgraded: v1..v1 states load

## KERN v2 (2026-10-26, after a8d491bd5d)

- NcKernel.handles_more: the handle table grows from 4096 slots to 16384 (Super Monkey Ball Deluxe keeps ~6100 files open); its slots past 4096 (v1 states: none, all free)
- upgraded: v1..v1 states load

## MM v2 (2026-10-26, after d5616b97b1)

- Contig.protect: a contiguous block's protection, cache bits included (MmAllocateContiguousMemoryEx's ProtectionType, MmSetAddressProtect), for MmQueryAddressProtect (v1 states: 0, read-write)
- upgraded: v1..v1 states load

## NIC v1 (2026-10-26, after a7063de469)

- first version

## PBD v2 (2026-10-29, after d44f6d0fe3)

- HlePbdState.disp_w, disp_h, disp_moded: the device's display and whether the video mode sized it, for the run that loads the state (the title doesn't set its mode again); v1 states: 0, the display from the first frame swapped as before
- upgraded: v1..v1 states load

## KERN v3 (2026-10-29, after 113a34e7e7)

- the kernel pool's first 64 KiB range sits just above the kernel (physical 0x50000), not 512 KiB under the top reserve (Burnout 2 lays out 0x2377000-0x3F00000 at fixed addresses); a state's boot puts it under the state's process object (v1, v2 states, and states saved since by a run that loaded one: where it was)
- upgraded: v1..v2 states load

## THRD v3 (2026-11-04, after 0897cd025e)

- NcThread.priority is the current priority and KTHREAD.BasePriority the base (priority boosts after waits, the Xbox kernel's); v2 states: the priority was the base, copied to KTHREAD.BasePriority as they load
- upgraded: v1..v2 states load

## THRD v4 (2026-11-08, after 7f7f61c3b5)

- Raised the per-thread exception nesting limit from 8 to 64.
- Added `NcThread.seh_more` for levels 9–64. Savestates from THRD v1–v3 remain supported.

## MODS v2 (2026-11-09)

- Record whether cheats, patches or mods changed the game. Modified states
  and states from earlier versions load with Xbox Live disabled.

## FILE v4 (2026-11-14, after 9d23fc01a7)

- NcFile.share_has, share_lets: the access each open of a hard disk file has and lets others have, checked at each open as NT's share access (v3 states: their open files take no part)
- upgraded: v1..v3 states load

## PBD v3 (2026-11-17, after 329a8e9235)

- HlePbState.clip2d, beta: the 2D clip rectangle (class 0x19) and beta factor (class 0x12) the blits use; v1..v2 states: what the subchannels' objects of those classes were last given
- upgraded: v1..v2 states load

## CACHE v2 (2026-11-22, after d35c1fbd4d)

- NcCacheFile.disc_sector, disc_size: a cache file the title copied from its disc is stored as a reference to the disc file (its first sector and size) and what differs from it, not as its content (v1 states: 0, stored whole)
- partition 1's CACHE folder (E:\CACHE, the Xbox Live library's LocalCache files) is held like the cache drives' files, without a partition head (v1 states: none of it; a state of a title that had one open and written could not be saved)
- upgraded: v1..v1 states load

## PBD v4 (2026-12-02)

- Preserve a guest DMA_GET reset pending on the decoder. Earlier states recover pending resets from CACHE1.
- upgraded: v1..v3 states load
