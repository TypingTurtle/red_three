# True fastmem for the generated code (design note, not implemented)

## Goal

Make a guest load or store `movbe reg, [GUEST_BASE + a]` with no checks on the hot path. Accesses
that cannot complete (VM page not mapped or not writable yet, I/O) fault on the host, and a fault
handler runs what the slow path does today. R2_FAST_MEM (ctx.h) is the step before this: fixed
guest base, delta TLB for the VM region, out-of-line misses.

## What the codebase already has

- One 4 GiB reservation at a fixed address (memory.cpp, 0x20000000000), MEM1 mapped twice from
  one memfd / section (0x80000000, 0xC0000000), the locked cache and the port arena committed.
- Host fault handlers on both platforms: Windows VEH (`onAccessViolation`) and Linux
  SIGSEGV/SIGBUS (`onSegv`), already used to commit pages past MEM1 and to report bad accesses.
- The VM region 0x7E000000-0x7FFFFFFF is PROT_NONE inside the reservation and never touched
  at g_base + a; vm.cpp keeps a software TLB with exact fill and flush points (vmMiss, tlbie,
  mtsr, SDR1, state load, R2_RWATCH).

## Design

1. **VM pages mapped by the TLB fill.** Where vmMiss fills an entry today, map the 4 KiB host
   page at GUEST_BASE + va onto the MEM1 frame (Linux: `mmap(MAP_SHARED | MAP_FIXED, memfd,
   frame)`; Windows: a view of the MEM1 section). Read-only while C is clear or PP forbids
   writes (the first store then faults, sets C, remaps read-write: the same rule as
   g_vmWrite today). tlbie, mtsr, SDR1 and state load unmap (or PROT_NONE) the page or the
   whole VM region. The pager's frame sharing works because MEM1 is already a shared object
   that can be mapped at several addresses.
2. **Fault path.** The handler must not run the guest pager inside the signal/VEH context (the
   pager runs guest code that can switch fibers, wait for ARAM DMA and fault again). Instead it
   rewrites the faulting context to "call" an assembly trampoline: push the faulting RIP, set
   RIP to the trampoline, pass the address and the read/write bit. The trampoline saves all
   GPRs and XMM registers, calls `vmMiss(addr, write)` (which may run the game's DSI handler
   exactly as now), restores and returns to the faulting instruction, which runs again and
   now succeeds. Linux gives the write bit in the page-fault error code (already read in
   `onSegv`), Windows in ExceptionInformation[0].
3. **I/O stays inline.** Keep one check per access for 0xC8000000-0xDFFFFFFF (`lea`; `cmp`/`jb`, a
   single fused branch) and call ioRead/ioWrite. Emulating I/O from a fault would need an x86
   decoder for every load/store form the compiler emits, and the GX gather pipe is hot.
4. **Page crossings disappear.** An access crossing into an unmapped or read-only VM page
   faults on the second page; the retry then succeeds. Two VM pages on non-adjacent frames are
   still adjacent host pages, so no split path is needed.
5. **Generated code.** `rd32(a)` becomes `isIo(a) ? ioRead(a, 4) : bswap(load(GUEST_BASE + a))`.
   No change to the recompiler.

## Expected gain

Today, with R2_FAST_MEM: a MEM1 access is about 9 instructions with 2 branches, and a VM hit is
about 15 with 4 branches (one of them a table load). With fastmem both become about 4 instructions with 1
branch. The current hot functions (SDK GX/matrix code at 0x8003xxxx) are load/store heavy, but
the bench in tools/fastmem_test shows that dependency chains through `Ctx` (every guest register
lives in memory) hide much of the check cost. A rough estimate is 5-10% of game-code time
(3-6% of the game thread). It is not a step change. Keeping guest registers in host locals
across a block (a recompiler change) probably gains as much or more.

## Risks and open questions

- **Windows 4 KiB views:** MapViewOfFileEx needs a base address aligned to 64 KiB. Mapping one
  4 KiB guest page needs placeholders (VirtualAlloc2 / MapViewOfFile3, Windows 10 1803 or
  later) and must be checked first. If 4 KiB views are not possible, fastmem cannot work on
  Windows for the VM region (most of the game's code and data). This is the deciding question.
- **Mapping cost:** every TLB fill and every tlbie becomes a syscall (mmap/mprotect/munmap,
  about 1-5 us each), where today it is a store into a table. The pager's eviction rate in heavy
  missions decides whether this costs more than it saves. Measure tlbie/vmMiss counts first
  (R2_VM_LOG already counts faults).
- **Host threads:** host threads that read guest memory (Aurora's GX worker, audio) must
  never touch the VM region. They do not today, and onGuestFault already rejects their faults.
- **Save states / fibers:** a state must not be taken while a fault trampoline is in flight (it
  is not: states are taken at safepoints). Loading a state unmaps the whole VM region.
  Fiber stacks are unaffected.
- **Debugging:** SIGSEGV and first-chance access violations become normal control flow, which
  is noisy under gdb and Visual Studio (`handle SIGSEGV nostop noprint`). R2_RWATCH keeps
  working by leaving watched pages unmapped, as today.
- **Android/AArch64:** the same design works (ESR write bit already decoded), but the
  trampoline is per-architecture.

## Effort

About 4-6 working days: 1 day to check the Windows placeholder API on Sam's PC, 1-2 days for
the mapping layer and trampolines (x86-64 SysV + Win64, later AArch64), 1 day to wire vm.cpp
fills and flushes, and 1-2 days of testing (tools/fastmem_test extended with real faults, full
missions, save/load, R2_RWATCH). Keep R2_FAST_MEM as the fallback build.
