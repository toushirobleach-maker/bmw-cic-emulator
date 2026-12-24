# QEMU v11.1.4 patches (sh4 / r2d / sh7785)

**Build:** `emulator/qemu/build.sh` downloads the pinned upstream v11.1.4 tarball (sha256 recorded in the script) into `var/qemu/`, extracts it to `var/qemu/src`, applies every patch here in order with `patch -p1 -F0` (any reject aborts), configures into `var/qemu/build` and builds `qemu-system-sh4`. Proven 2026-12-19: all 35 patches apply to the pristine tarball with no fuzz and the resulting source tree is identical to the former `emu/qemu-src`. The regression tests are in `emulator/qemu/tests/` (`sh7785/`, `sh4-tlb/`). Apply by hand: `patch -p1 < NNNN-*.patch` in a clean v11.1.4 tree. Line numbers below are in the fully patched tree.
Proven: the series applies cleanly to a fresh shallow clone of v11.1.4 and builds without warnings (`ninja qemu-system-sh4`, 1546 steps, ~40 s); the built binary passes the tests in `emulator/qemu/tests/sh7785/` (see `emu/m1-notes/qemu-sh7785.md`).

Series history: the former 0003 (`-cpu sh7785` registered the SH7751R interrupt sources) was superseded by 0007 and removed; the former 0004/0005 are now 0003/0004.

## 0001-sh7750-unimp-log.patch
Guest MMIO on unmodelled SH7750 registers no longer aborts QEMU; it logs `sh7750: unimplemented read32|write32 @0x<off> [= value]` (LOG_UNIMP, see `-d unimp`), reads return 0, writes are ignored.
- `hw/sh4/sh7750.c:169` new `unimp_access()` helper
- readb/readw/readl defaults: :186, :222, :275; writeb :292; writew default :344; writel default :426
- GPIOIC "I/O interrupts not implemented" abort (:339): guest-triggerable, now logs and continues
- `invalid_read`/`invalid_write` (:638, :682): non-32-bit access to the F0000000-F7FFFFFF TLB/cache array region now logs, returns 0 / ignored (write path now returns instead of falling into the switch)
- `target/sh4/helper.c:220` `itlb_replacement()`: `cpu_abort` on an unhandled MMUCR LRUI pattern (guest-writable) now logs and returns 0.

Aborts deliberately left (not guest-reachable): `sh7750.c:675` and `:719` (`default:` of `switch (MM_REGION_TYPE(addr))`, a 3-bit mask, all 8 values are handled); `g_assert_not_reached()` on access size in `sh7750_mem_readfn/writefn` (MemoryRegionOps limits sizes to 1/2/4... inferred); `helper.c` `load_tlb` size default (2-bit field, all values handled) and `MMU fault` default (internal exception codes); `hw/intc/sh_intc.c` `g_assert_not_reached()` (3 sites: no-pending-source, `sh_intc_locate`, write mode) - regions are registered per existing register so unknown offsets cannot reach them (inferred, untested).
`hw/timer/sh_timer.c` and `hw/char/sh_serial.c` have no abort on unknown registers (already LOG_GUEST_ERROR); no change. The mmaped TLB accessors in `helper.c` (`cpu_sh4_{read,write}_mmaped_*`) contain no aborts.

## 0002-fsrra-return.patch
`target/sh4/translate.c:1716` `fsrra FRn` (0xf07d) ended with `break;`, falling through to `do_illegal`, so every fsrra raised an illegal-instruction exception. Now `return;` like neighbours.

## 0003-r2d-ram-at-0x08000000.patch
- `hw/sh4/r2d.c:51-52`: SDRAM moved from 0x0C000000/64 MiB to **0x08000000/128 MiB** (areas 2+3).
- Why: the car's root IFS (fs0p2) has image_paddr/ram_paddr 0x08010000 and its `procnto-instr` is prelinked at P1 0x88020000 (phys 0x08020000), and the car's startup is given `-n84M`, so RAM must start at 0x08000000 and exceed 84 MiB (see `emu/m1-notes/car-startup.md`). Area 2 is unused on r2d (FPGA is area 1 at 0x04000000, SM501 at 0x10000000).
- Side effect: the Linux `-kernel` path now loads at 0x08800000. We do not use it; images are loaded with `-device loader,file=...,addr=0x08010000` plus `-device loader,addr=<entry>,cpu-num=0`.

## 0004-sh4-log-masked-exception.patch (debug aid)
- `target/sh4/helper.c` (superh_cpu_do_interrupt): when an exception is raised with SR.BL=1, QEMU silently requests a system reset (real silicon would take a reset exception). We now log the exception code, pc, sr, tea, pr, r4-r7, r15 under `-d int` / `-d guest_errors` first. No behaviour change.
- Why: the car's procnto hit this during its shutdown path; without the log the run just restarted from the startup.

## 0005-sh-intc-mask-polarity-and-groups.patch
`hw/intc/sh_intc.c`, `include/hw/sh4/sh_intc.h`, `hw/sh4/sh7750.c` (`sh7750_irl`). Needed by the SH7785 INTC2; also changes SH7750-family behaviour where the old model was wrong:
- **Mask registers**: a set bit now masks the source, the CLR register unmasks (`sh_intc_write`, :213). Before, it was inverted (set = enable), so e.g. SH7751 INTMSK00/INTMSKCLR00 (TMU3/4, PCI) could never enable a source. Mask registers reset to "all implemented sources masked" (`sh_intc_init`, :446), bits without a source read 0. SH7750/SH7751 effect: TMU3/TMU4/PCI sources in INTMSK00 now stay masked until the guest writes INTMSKCLR00 (real-hardware behaviour; not exercised by anything we run).
- **Priority registers**: a write that changes a non-zero field to another non-zero value no longer toggles the enable count a second time (it used to leave the source permanently disabled). The priority *level* is still not modelled (pending vector = first pending source, only SR.IMASK=15 blocks), as before.
- **Groups in several registers** (`sh_intc_count_refs`, :283): a group (e.g. SCIF0) that sits in both a priority and a mask register now makes each member need both enables (the member chain is still a single linked list, so a source is in at most one group).
- `sh_intc_source_asserted()` (:322, new): "is this source/group signalled", used for INT2A0.
- `sh_intc_set_irl()` no longer force-enables the IRL level it asserts; the owner enables the levels once: `sh7750_irl()` (SH7750 family) now does it for IRL_0..IRL_E; SH7785 leaves them to INTMSK1/INTMSK2. SH7750-family IRL: **untested** (no device in our runs raises the FPGA IRL).

## 0006-sh-serial-scif-split-fifo-count.patch
`hw/char/sh_serial.c`, `include/hw/sh4/sh.h`: new feature flag `SH_SERIAL_FEAT_SCIF_SPLIT_FDR` (bit 1). SH7750 SCIF has one FIFO count register SCFDR (0x1c), SCSPTR 0x20, SCLSR 0x24; the SH7785 SCIF (Linux `SCIx_SH4_SCIF_FIFODATA_REGTYPE`) has SCTFDR 0x1c (TX count, always 0: TX drains instantly), SCRFDR 0x20 (RX count), SCSPTR 0x24, SCLSR 0x28 (`sh_serial_sptr_offs`, :94). The register window is 0x30. SCSCR/SCFSR/SCFCR behaviour is unchanged. SCBRR is now readable on SCIF (was an "unsupported read" log).

## 0007-sh7785-soc.patch
Supersedes the old 0003. `-cpu sh7785` on r2d now instantiates SH7785 on-chip peripherals (new `hw/sh4/sh7785.c`, hooked from `sh7750_init`: `sh7750.c:774`, `sh7750_irl` :876) instead of the SH7750 set; SH7750R/SH7751R are unchanged (the old id remapping is gone).
- INTC (legacy 0xFFD00000: INTPRI, INTMSK0/1, INTMSKCLR0/1) and INTC2 (0xFFD40000: INT2PRI0-9, INT2MSKR/INT2MSKCR, INTMSK2/INTMSKCLR2) as `sh_intc` tables from Linux `setup-sh7785.c`; ICR0/ICR1/INTREQ/NMIFCR/USERIMASK/INT2A0/A1/INT2B0-7/INT2GPIC as plain registers (`sh7785_intc_ctl_*`, :264); INT2A0 reports signalled sources (layout inferred).
- TMU0-2 at 0xFFD80000 and TMU3-5 at 0xFFDC0000, Pclk 49.5 MHz (INTEVT 0x580/0x5A0/0x5C0/0x5E0 and 0xE00/0xE20/0xE40).
- SCIF0 0xFFEA0000 (`-serial` #0), SCIF1 0xFFEB0000 (`-serial` #1); no SCI at 0xFFE00000, no SCIF at 0xFFE80000.
- Catch-all for the on-chip window 0xFC000000-0xFFFFFFFF: unmodelled registers log `sh7785: unimplemented on-chip read32|write32 @0x...` (`-d unimp`), reads 0, writes ignored; exception: CPG FRQCR (0xFFC80000) reads back what was written.
- IRL3-0 from the r2d FPGA drive IRL0_LLLL..HHHL (vectors 0x200-0x3C0) via `sh7785_irl()`; gated by INTMSK1 bit 31 and INTMSK2 bits 31-17 (untested on a live IRL).
- Still SH7750-model for sh7785: CCR/MMU/PTEH/INTEVT/EXPEVT/PVR/PRR registers (0xFF000000), the BSC alias at 0xFF800000, TLB/cache arrays (0xF0000000); `SH_FEATURE_BCR3_AND_BCR4` is not set for SH7785 so BCR3/BCR4 accesses still print the non-fatal "not supported" line.

## 0008-sh4-urc-wired-and-sh7785-scif-txi.patch
- `target/sh4/helper.c` `increment_urc()`: with MMUCR.URB > 0 (entries URB..63 wired) URC used to be allowed to equal URB (`urc > urb` wrap), so a later ordinary `ldtlb` overwrote the first wired entry. Now `urc >= urb` wraps to 0. Root cause of the "every user process SIGSEGVs at cpupage 0x7bff0000" failure: procnto wires the syspage (entry 63) and cpupage (entry 62) with URB=62, and entry 62 was replaced by a user page. See `emu/m1-notes/user-mode.md`.
- `hw/char/sh_serial.c` (SH7785 only, `SH_SERIAL_FEAT_SCIF_SPLIT_FDR`): TXI is now level = SCSCR.TIE & SCFSR.TDFE; TDFE is set 20 us after a write to SCFTDR (new `tx_timer`) instead of "on the next SCFSR read". Before, TXI = TIE alone: devc-sersci's TX ISR clears TDFE and the source stayed asserted -> interrupt storm (~1.1 M INTEVT 0x7e0 in 14 s). The SH7750 SCIF model is unchanged.

## 0009-sh4-ocbp-tlb-and-sh7785-scif-tx-race.patch
Fixes the two nondeterministic m1 failures (guest reset with `word read to SH7750_PTEH_A7`; hang mid startup banner). Full evidence: `emu/m1-notes/stability.md`.
- `target/sh4/translate.c` (`ocbp`/`ocbwb`), `target/sh4/op_helper.c` (new `helper_ocbp`), `target/sh4/helper.h`: ocbp/ocbwb were no-ops. They now `probe_read` the operand (no data access, no MMIO side effect), so a UTLB miss / read protection violation is raised as on silicon (inferred from the SH-4 manual behaviour and proven necessary by the kernel trace). procnto's general-exception fast path (VBR+0x100) does `ocbp @spc` to preload the user page of the faulting instruction, then `mov.w @r1,r0`; without the TLB side effect that `mov.w` itself missed, the miss handler (VBR+0x400) clobbered banked r1 with 0xff000000 (PTEH address) and the retried `mov.w` read PTEH/PTEL -> corrupt state -> exception with SR.BL=1 -> reset.
- `hw/char/sh_serial.c` (SH7785 SCIF only): new `tx_unseen`. If the 20 us drain timer set TDFE/TEND after the guest's last SCFSR read and the guest's subsequent "clear TDFE" lands afterwards, the clear is treated as having happened first (flags kept, once). Before, a descheduled vCPU thread lost this race and the polled startup putc (or ISR TX) stalled forever.

## 0010-sm501-fb-bounds.patch
`hw/display/sm501.c` `sm501_update_display()` (:1840): the panel/CRT frame buffer address and size are guest-programmed; `offset + width*height*bpp` beyond the 8 MB local memory went into `memory_region_snapshot_and_clear_dirty()` and QEMU died with `Bad ram offset` (abort). Found in M3a when a guest bug programmed a nonsense mode. Now: `LOG_GUEST_ERROR` ("-d guest_errors": `sm501: frame buffer 0x... + WxHxB exceeds local memory`), update skipped. Proven by `emu/run/m3-run.py --cmd '/usr/bin/smfb bad &'` (QEMU stays alive, screendump black, log line present).
Gaps of the SM501 model that were found but NOT patched (not needed by our driver; see `emu/m3-notes/sm501.md`): no interrupt output (no vsync IRQ: `TODO : chain irq to IRL`), frame buffer pitch (`FB_OFFSET`) ignored (rows are `width*bpp`), only the panel/CRT graphics plane and hardware cursor are drawn (no video/alpha overlay), 2D engine only partly implemented.
Not a patch: display backends. the build is configured with `--enable-cocoa --enable-vnc --enable-png` (screendump to PNG) in addition to the flags in `emulator/qemu/BUILD-NOTES.md` (the exact line is in `emulator/qemu/build.sh`); `-display cocoa`, `-vnc :N` and QMP `screendump` (`format: png|ppm`) all work headless.

## 0011 — SCIF RXI/BRI vector order (2026-12-18)

`hw/sh4/sh7785.c`: RXI is at block +0x20 and BRI at +0x40. Patch 0007 had them swapped. Source:
SH7785 Hardware Manual (`third_party/rej09b0261_7785hm.pdf`, INTC tables, PDF pp. 301 and 365).
No effect on the car's `devc-sersci`, which uses one handler for all four vectors. A plain
`diff -u` against the tree after 0010; apply with `patch -p1`.

## 0012-0017 - SH7785 manual audit (2026-12-18)

Full table (model value / manual value / PDF page / verdict): `emu/m1-notes/sh7785-manual-audit.md`. Each patch is a plain `diff -u` against the tree after the previous one; apply with `patch -p1`.

- **0012** `hw/sh4/sh7785.c`: INT2MSKR/INT2MSKCR/INT2A0 bit 26 is SSI channel 1, bit 25 SSI channel 0 (PDF p. 342-343). The table had them swapped.
- **0013** `hw/sh4/sh7785.c`: SIOF INTEVT is H'CE0, not H'C00 (which is IRL[7:4]=HLLL); PCIC(5) has only three vectors AA0/AC0/AE0, the Linux-derived B00/B20 entries (IRL[7:4] vectors) are removed (PDF p. 301-302).
- **0014** `hw/timer/sh_timer.c`, `include/hw/timer/tmu012.h`, `hw/sh4/sh7785.c`: `sh_timer_init()` shifted byte offsets right by 2, so every reset write hit TCOR and left TCOR = 0xdeadbeef, TCNT = 0, clock unset; now TCOR/TCNT = 0xFFFFFFFF and TCR = 0 (Pck/4), as in the manual (PDF p. 835). The SH7785 TMU has no TOCR (flag dropped); input capture only on channel 2 (new `TMU012_FEAT_NOCAPT` for TMU3-5). Affects SH7750-family TMU resets the same way (SH7750 reset values are identical).
- **0015** `hw/intc/sh_intc.c`, `include/hw/sh4/sh_intc.h`, `hw/sh4/sh7785.c`: INT2PRI field value 0 or 1 masks (`mask_level`, PDF p. 332), INT2PRI reserved bits read 0 (`wmask`), set/clear pair clear registers read 0, INTMSK1 bits 29-24 and INT2MSKR bits 31-29 read 1 (`ones`), ICR0/ICR1 writable bits, USERIMASK needs H'A5 code, NMIFCR.NMIFL clear-only. SH7750-family INTC behaviour changes only through "clear registers read 0".
- **0016** `hw/char/sh_serial.c`, `include/hw/sh4/sh.h`, `hw/sh4/sh7785.c`: SH7785 SCIF: 64-byte RX FIFO, RTRG 1/16/32/48, SCSMR bit 7 and SCSCR bit 0 writable, SCSPTR bits 3-2 (and 7-4 on channel 0, new `SH_SERIAL_FEAT_SCIF_MODEM`), idle-timeout sets DR not RDF. SH7750 SCIF unchanged.
- **0017** `hw/char/sh_serial.c`, `hw/sh4/sh7785.c`: SH7785 SCSCR resets to 0 (was 0x20, "pretend TE"); FRQCR0 reads 0 (auto-clears; was a write-back shadow, PDF p. 773).

Regression after 0012-0017: m1-loop 10/10 clean (twice: after 0016 and after 0017), m2 compare PASS, m3 `--runs 2 --shell-check` PASS.

## 0018 — second RAM bank (2026-12-18)

`hw/sh4/r2d.c`: 128 MiB more RAM at `0x14000000` (areas 5+6), so the total is 256 MiB in two banks.
The car's other banks (`0x40000000`, `0x50000000`) need 32-bit PMB mode, which is not modelled. The CF/IDE
controller that used area 5 is removed (unused). `emulator/guest/startup/main.c` reports the bank with `add_ram`.
Proof: `emu/run/mem-run.py 200` → `MEMTEST got=200MiB bad_chunks=0 chunks_in_bank2=100 result=PASS`;
`pidin info` → `FreeMem:253Mb/256Mb`. The image entry moved to `0x88012620`; runners now read it from the
image (`emulator/runner/emulator/cic/qemu.py`).

## 0019 - pointer_wrap for page-crossing unaligned accesses (2026-12-18, M4)

`target/sh4/cpu.c`: `.pointer_wrap` was `cpu_pointer_wrap_notreached`, which aborts QEMU (`cputlb.c: cpu_pointer_wrap_notreached`)
when an `MO_UNALN` access crosses a page. SH-4A has such accesses (`movua.l`, used by the C++ runtime/HmiMain; also
`ocbi` write-back). Now `cpu_pointer_wrap_uint32` (32-bit virtual address space). Found when the car's HmiMain was started
(M4); the same abort had been seen earlier with `layermanager -v 3`. Plain `diff -u` against the tree after 0018.

## 0020 - SM501 local memory 32 MiB (2026-12-18, M3c compositor)

`hw/sh4/r2d.c`: `SM501_VRAM_SIZE` 0x800000 -> 0x2000000 (the `sysbus-sm501` `vram-size` property is set by the board, so a `-global` cannot override it).
VRAM now spans `0x10000000-0x11ffffff`, below the SM501 registers at `0x13e00000` (area 4 is `0x10000000-0x13ffffff`). The SM501 model accepts 32 MiB
(`sm501_mem_local_size`). Existing drivers/configs that say `vsize=0x800000` keep using 8 MiB. Needed by the 8-layer software compositor
(layermanager allocates two VFBs per displayable; the compositor reserves two 1280x480x4 scan-out buffers at the top of VRAM).
Plain `diff -u` against the tree after 0019; apply with `patch -p1`. Regression: m3 `--runs 2 --shell-check`, m3b `--runs 3`, m1-loop 2 PASS on the rebuilt binary.

## 0021 - privileged TLB fill for the RTE delay-slot fetch (2026-12-18, lm crash)

`target/sh4/helper.c` `superh_cpu_tlb_fill()`: `get_physical_address()` decides privilege from `SR.MD`, but the instruction in an RTE delay slot is fetched
privileged (`sh4_cpu_mmu_index()` returns idx 0) while RTE has already loaded SSR (MD=0) into SR. If the softmmu TLB did not hold the kernel page,
the slot fetch took an instruction address error (`Unauthorized access`) and the user process died with `SIGSEGV code=2 fltno=6 ip=<rte> ref=<rte+2>`
(layermanager at procnto 0x88048e9a, the kernel-exit `rte`). Fill now treats mmu_idx 0 as privileged. Plain `diff -u` against the tree after 0020. Details: `emu/m3-notes/lm-crash.md`.
- 0022 `hw/sh4/cic-keys.c` (new device `cic-keys`, `-device cic-keys,chardev=ID`): registers a QemuInputHandler, activates it ahead of the r2d usb-kbd, and writes `D <qcode>`/`U <qcode>` lines for every key typed into the QEMU window (cocoa/sdl/gtk) to a chardev; used by `emulator/runner/emulator/cic/keys.py` (QemuKeySource) so the QEMU window is the only window. Adds one file + one meson.build line (`files(r2d.c, cic-keys.c)`). Proven: QMP send-key -> chardev lines; `doom-play.py --test winkeys` (cocoa window) passes.

## 0023 - SM501 host layer compositor and 2D banks (2026-12-18, QEMU extension)

`hw/display/sm501.c`: a register window at SM501 MMIO offset `0xF0000` (`SM501_QLAYERS`, 0x4000 bytes; NOT on a real SM501) used only by
our guest driver `emulator/guest/drivers/devg-qsm501.c`. Stock guests never touch it and, while `QL_CTRL.EN` is 0, the panel/CRT scan-out is unchanged
(r2d with Linux or any other SM501 user is unaffected).
- **Layer compositor**: 8 layers (format, local-memory address, stride, source/size/destination, QNX blend mode + M1/M2, chroma key),
  z-order, `QL_COMMIT` latches them; with `QL_CTRL.EN` the display update composes the layers into the console surface (black, then
  bottom to top), recomposing only rows whose layer memory is dirty (plus everything after a commit/resize). The blend/chroma/format
  arithmetic is the former guest compositor's, unchanged (same pixels: menu md5 `a83f4fcc...` reproduced).
- **2D banks** (`Q2_ALLOC` claims one of 64 banks atomically, `GO` executes synchronously and frees it): COPY (memmove, optional 32-bit
  word rotation between the 0xRRGGBBAA and 0xAARRGGBB layouts), BLEND / FILLMAP (bit-exact reimplementation of the two libffb
  `ffb_process_pixel` paths HmiMain uses: mode 0x0102 with constant or source-pixel M1, and the alpha-map text fill 0x80102), ALPHA
  (the driver's alpha-lane pass). Writes mark the local memory dirty.
- No vmstate for the new registers (we do not migrate/savevm).
Plain `diff -u` of `hw/display/sm501.c` against the tree after 0022 (0022 does not touch it); apply with `patch -p1`. Details, profile and numbers: `emu/m3-notes/host-compositor.md`.

## 0024 - cic-hostpipe: polled byte pipe from the guest to a QEMU chardev (2026-12-18, AA transport)

`hw/sh4/cic-hostpipe.c` (new device `cic-hostpipe`, `-device cic-hostpipe,chardev=ID[,addr=0x06000000]`): maps itself into system memory at
`addr` (default `0x06000000`, unused r2d area 1 above the FPGA registers), so no r2d.c change. 0x30000 bytes: registers at 0, a 64 KiB TX RAM
window at 0x10000 and a 64 KiB RX RAM window at 0x20000; one MMIO write moves a whole chunk to/from the chardev (4 MiB host RX FIFO, flow
control through `can_read`). No IRQ (guest polls), no vmstate. Register map in the file header. Guest users:
`emulator/guest/fakes/dspipc` (AA video to the host decoder), `mirror-rx` (shadow mode); at the time of this patch `emu/aa/aa_pipe_qnx.c`
(libcicaa transport, since removed), `emu/aa/hpbench.c`. Adds one file + one meson.build line (`files('r2d.c', 'cic-keys.c', 'cic-hostpipe.c')`).
Built in a separate build dir at the time (same configure line as the main build; now part of `var/qemu/build`). Proven: hpbench through an echo server, 2 MiB tx 350 MB/s, rx 520 MB/s,
64 KiB round trips 21 MB/s each way, 16 B round trip 3 ms, 0 corrupt chunks. Details: `emu/aa-notes/aa-transport.md`.

## 0025 - sm501 host video overlay (2026-12-18, AA picture in the CIC window)

`hw/display/sm501.c` only. Plain `diff -u` against the file after 0023 (0024/0027/0028 do not touch it); apply with `patch -p1`.
A picture that lives in a HOST file, not in guest memory, composed by the 0023 layer compositor as one more layer: property
`host-overlay` (path; `-global sysbus-sm501.host-overlay=FILE`, no r2d.c change), file = 4 KiB header {magic 'QOVL', version, seq,
cur, width, height, stride, nbuf} + nbuf BGRA frames (written by `emu/aa/vidsink.py`'s decoder). Registers in the QL window (doc in
the file): `QO_CTRL` 0x40 (enable; only frames newer than the enable are shown), `QO_SRC/SSIZE` (source rect in the host frame),
`QO_DST/DSIZE` (panel rect; bilinear scaling), `QO_DEPTH` (composed directly above layer n's place in QL_ORDER, >= 8 on top),
`QO_STAT`, `QO_SEQ`, `QO_KICK` (hidden 3 s after the last kick). Live registers (not latched by QL_COMMIT); unused while
`QL_CTRL.EN` is 0 or no file is mapped, so stock guests and the cic/m4v images are unaffected. Guest user: `emu/aa/cicaalive-tap.c`.
Proven: m4v-best menu md5 `a83f4fcc...` at 30/45/60 s and m5 4/4 on the rebuilt binary; AA picture in the window,
`emu/aa-notes/aa-inwindow.md`. The overlay file format and the pixel path were replaced by 0026.

## 0026 - sm501 host video overlay: the car's post-decode video chain (2026-12-18, AA fidelity)

`hw/display/sm501.c`, overlay functions only (doc block, `QOvl`, `qo_row`, `sm501_ovl_prepare`, new `qo_car_render`,
`qo_scale_factors`; two `SM501State` fields; `QO_CTRL` bit 1). Plain `diff -u` against the tree after 0025 (and 0027/0028, which
do not touch this file); apply with `patch -p1`.
- Overlay file version 2: frames are the decoder's YCbCr 4:2:0 (`I420`, header word 8 fourcc, word 9 slot size); version 1 (BGRA)
  is no longer accepted. `emu/aa/vidsink.py` writes it (no host scaling or colour conversion any more).
- Per new frame/geometry the picture is rendered once (cached) through the car's chain, modelled from the car's binaries:
  DM642 720-pixel PAL raster + 4:2:0->4:2:2 line repetition -> Carmine capture (weave, or one field with `QO_CTRL` bit 1;
  devg-carmine's 11-bit step factors `(sw-2)*2048/dw`, `sh*2048/dh`; horizontal linear, vertical line repeat) -> Carmine L1
  BT.601 matrix 299/408/-100/-209/516 per 256. Reference in Python: `emu/aa/carvideo.py`. Evidence and labels:
  `emu/aa-notes/aa-video-fidelity.md`.
Proven: m4v-best menu md5 `a83f4fcc...` at 30/45/60 s, m5 (see the notes), `cic run --app aa --test aa` (see the notes).

## 0027 - sh4 softmmu TLB: ITLB replacement thrash, ASID-tagged mmu indexes, exact flush ranges (2026-12-18, performance)

`target/sh4/{cpu.c,cpu.h,helper.c,translate.c}`, `hw/sh4/sh7750.c`. Plain `diff -u` against the tree after 0024 (0025/0026 are the AA video
overlay and do not touch these files); apply with `patch -p1`.
- ITLB replacement no longer flushes the evicted page while an identical UTLB entry exists (was ~700 k softmmu page flushes + refills
  per second while the HMI worked); fills carry every permission silicon grants without an exception (no exec/read ping-pong on
  code pages with literal pools).
- ASID-tagged softmmu: 8 ASID slots x (privileged, user) mmu indexes, slot in TB flags bits 24:22; a PTEH.ASID write switches slot
  (flushes only a reassigned slot) instead of flushing the whole softmmu TLB; `cpu_exit` so the next TB uses the new slot. The RTE
  delay-slot rule of 0021 now means "even mmu_idx".
- Every TLB-entry change flushes the entry's whole range (64K/1M pages); associative UTLB writes flush on D 1->0; MMUCR AT/SV changes
  flush everything.
Proven: `emulator/qemu/tests/sh4-tlb/run.sh` = expected (pre-0027 differs only in two old bugs, see the notes); m5 t_press 5.0-5.7 s ->
2.9-3.2 s, t_menu 21.4 -> 12.2-15.3 s; acceptance list and numbers in `emu/m1-notes/qemu-perf.md`.

## 0028 - TMU lost-underflow replay + sub-millisecond main-loop wait on hosts without ppoll (2026-12-18, guest clock rate)

`hw/timer/sh_timer.c`, `util/qemu-timer.c`. Plain `diff -u` against the tree after 0027 (does not touch `hw/display/sm501.c`, so it is
independent of 0025/0026); apply with `patch -p1`.
- Symptom (proven, `emu/m1-notes/responsiveness.md` section 2): the guest's tick clock (QNX: 1 ms TMU0 underflow interrupt = 1 tick)
  ran at 0.80 of wall time on an idle guest and 0.5-0.75 under load, measured inside the guest against ClockCycles (TMU1 count, which
  QEMU derives from the virtual clock and which matched host time to 0.1 %). Every HMI timer, animation and timeout was stretched.
- Cause: macOS has no `ppoll()`, so the main loop waits with `g_poll()` in whole milliseconds, rounded up: a 1 ms periodic QEMUTimer
  is serviced late, the lateness accumulates until two expiries are delivered back to back, and the second finds UNF still set = one
  tick lost (also whenever the BQL is held longer than a tick, e.g. screendump / display update).
- `sh_timer.c`: underflows that arrive while UNF is pending (and UNIE is set) are counted (max 1000) and replayed one per guest
  UNF-clear, the interrupt line staying asserted (same idea as the PC timers' lost-tick "slew" policy). Cleared on timer stop / UNIE off.
- `qemu-timer.c` `qemu_poll_ns()` without CONFIG_PPOLL: whole milliseconds with `g_poll()`, the sub-millisecond rest with `pselect()`
  on the same descriptors, then `g_poll(.., 0)` reports the events (result semantics unchanged). Linux hosts (ppoll) are unaffected.
Proven: guest tick/ClockCycles ratio 0.762 -> 0.998 over a 150 s HMI session (0.99-1.00 in every 5 s window);
HMI transition (key -> last animation frame) 1.6-1.75 s -> 1.04-1.1 s; acceptance list in the notes.

## 0029 - SM501 host 2D: the HMI's fade modes, solid fill (2026-12-19, transition frame rate)

`hw/display/sm501.c`, 2D bank functions only (`sm501_q2_blend`, `sm501_q2_copy` and the register comment). Plain `diff -u` of those hunks
against the tree after 0026 (0025/0026 touch other parts of the file); apply with `patch -p1`.
- BLEND accepts M1 origin 0x50000 (source pixel alpha x constant M1, libffb.so.2 0xd420): the translucent blits of an HMI transition
  (mode 0x50102, ~1.1 M pixels per transition) were rejected and fell back to libffb's per-pixel path in the guest (81 % of the guest
  instructions of a transition). No driver change needed for this one.
- FILLMAP accepts mode 0xc0102 (alpha map x constant M1 = fading text; libffb 0xd480; alpha lane = libffb's own, as in BLEND).
- New operation 4 FILL (solid 32-bit rectangle = libffb `ffb_draw_solid_rect_32`).
- BLEND skips the store when m1 = 0 and the alpha lane is kept (result = destination, exact).
Guest side: `emulator/guest/drivers/devg-qsm501.c` (0xc0102 fills and core slot 4 go to the host; an older driver simply never sends them).
Proven: a verify build of the driver ran every host-accepted call twice (host, then libffb) and compared the destination:
10 240 calls / 31.0 M pixels / 0 differences; warm Radio open / BACK 12-15 fps -> 30 fps (the HMI's own animation rate), guest
instructions per transition 5.8e8 -> 1.1e8. Details: `emu/m1-notes/transition-fps.md`.

## 0030 - sh4: flush a TLB entry only from the softmmu slots it can live in (2026-12-19, performance)

`target/sh4/helper.c` `cpu_sh4_flush_tlb_entry()`. Plain `diff -u` against the tree after 0027; apply with `patch -p1`.
With 0027's ASID slots, a private (SH = 0) UTLB/ITLB entry can only have produced softmmu pages in the slot of its own ASID (fills
go through the current ASID's slot and match by ASID; MMUCR.SV changes flush everything), yet every entry change flushed the page
from all 8 slots x 2 mmu indexes. The guest's TLB-miss handler replaces an entry on every miss (221 000 misses per HMI transition):
`tlb_flush_page_by_mmuidx` was 4.6-8.6 % of the vCPU thread. Now: shared entries or MMUCR.SV -> all slots as before; otherwise the
slot tagged with the entry's ASID plus still untagged slots; nothing if no slot holds that ASID.
Proven: `emulator/qemu/tests/sh4-tlb/run.sh` = expected; acceptance list in the notes.

## 0031 - accel/tcg: track the thread's JIT write/execute mode (2026-12-19, performance, macOS hosts)

`accel/tcg/{cpu-exec.c,internal-common.h,tb-maint.c,translate-all.c}`. Plain `diff -u` against the pristine files (no earlier patch
touches them); apply with `patch -p1`.
`cpu_tb_exec()` called `qemu_thread_jit_execute()` = `pthread_jit_write_protect_np(true)` on every entry (a system-register write
with barriers on Apple silicon; 3-8 % of the vCPU thread for this guest, which leaves the code cache several hundred thousand
times a second). A per-thread flag now records that the thread is in execute mode; `tcg_jit_write()` (every former
`qemu_thread_jit_write()` of accel/tcg: `tb_gen_code`, `tb_add_jump`, `do_tb_phys_invalidate`) clears it. The mode at every
instant is the same as before; only redundant switches are skipped. `tcg_prologue_init()` (tcg/tcg.c) still calls
`qemu_thread_jit_write()` directly: it runs once before the first TB executes. No effect on hosts without per-thread W^X.
Proven: `pthread_jit_write_protect_np` no longer in the profile; acceptance list in `emu/m1-notes/transition-fps.md`.

## 0032 - SM501 host overlay: the Carmine capture's deinterlace modes, BOB by default (2026-12-19, AA video fidelity)

`hw/display/sm501.c`, host video overlay only (register comment, `QO_CTRL`, `qo_mode()`, `qo_car_render()`, `sm501_ovl_prepare()`, the
overlay's dirty rows in `sm501_ql_update()`). Plain `diff -u` against the tree after 0031 (touches only 0025/0026 code); apply with `patch -p1`.
- `QO_CTRL` bits 3..1 are now the capture flags as dev-videoctrl hands them to `gf_vcap_set_flags` (bit 1 = flag 1 WEAVE, bit 2 =
  flag 2 BOB, bit 3 = flag 4 ODD ONLY), decided like `carmine_vcap_set_props` 0xa6e6: WEAVE if flag 1, else ODD ONLY if flag 4,
  else BOB. 0026's bit 1 ("one field") is gone; 0 now means BOB (was WEAVE).
- Why (proven, `emu/aa-notes/aa-video-fidelity.md` section 8): dev-videoctrl maps mode 0 -> BOB, 1 -> WEAVE, 2 -> ODD ONLY and its
  per-VP default mode is 0; CicHighEceUsaRoot persists no deinterlace value and has no default for it, so the car captures in BOB
  unless a client sets a mode (whether the HMI does for the DSP source: unknown, on-car check in the notes).
- BOB: one field, upscaled like ODD ONLY, at its own raster lines; the field alternates every 20 ms of guest virtual time
  (`QO_FIELD_NS`) and a change of field redraws the overlay rows. Field placement (no half-line offset): inferred.
- `emu/aa/carvideo.py` `Car(..., mode=BOB|WEAVE|ODD_ONLY, parity=0|1)` is the reference.
- Native AA (2026-12-22): the capture bits (3..1) and QO_SRC/QO_SSIZE are written by the display driver (`devg-qsm501`) when the car's
  dev-videoctrl programs the capture for the route module `naaroute`; bit 0 by the DSP stand-in (`emulator/guest/fakes/dspipc`)
  (`car/apps/aa/notes/route-module.md`).
Proven: the real `qo_mode()`/`qo_car_render()` (cut out of sm501.c into a harness) vs `carvideo.py` on a decoded test-stream frame:
0 of 460800 pixels differ for WEAVE, BOB field 0 and 1, ODD ONLY, and flags 1|4 (WEAVE wins); build without warnings; acceptance in the notes.

## 0033 - r2d: SMC91C111 NIC + MII PHY, host-backed NV window, IRL interrupts as the CIC startup expects (2026-12-19, installer rehearsal)

`hw/sh4/{Kconfig,r2d.c,sh7785.c}`, `hw/net/smc91c111.c`, `hw/intc/sh_intc.c`. Plain `diff -u` against the tree after 0032 (no earlier
patch touches these hunks); apply with `patch -p1`. Built into `var/qemu/build` (the only build) on 2026-12-19; regression on it:
`cic test accept` 8/8, `--test nav` 16/16, installer `rehearse.py full` 24/24.
- NIC (only with `-nic user,model=smc91c111,...`): an SMC91C111 at 0x05000000 on the FPGA IRL line of the absent CF/IDE (IRL level
  1, INTEVT 0x220, QNX irq 1); the guest runs the QNX SDK's `devn-smc9000.so ioport=0x05000000,irq=1`. smc91c111 gains the MII
  management register (bank 3 +8) bit-bang and a PHY at address 0 (link up, 100/full), which devn-smc9000 needs to come up.
  `CICEMU_SMC_TRACE=1` logs every register access and received frame (LOG_GUEST_ERROR), off by default.
- NV window (only with `-object memory-backend-file,id=cicnv,size<=24M,share=on,mem-path=FILE`): mapped at physical 0x06800000;
  the guest runs `devf-ram -i9 -s0x06800000,16m`, i.e. an FFS3 flash file system whose bytes live in FILE and survive QEMU
  SIGKILL and system_reset (emulated EFS_RO + HDD for the installer). devf-generic on QEMU's pflash refused to format (EINVAL).
- IRL interrupts, three faults that together dropped or livelocked every FPGA interrupt (proven with `-d int` and the SMC trace):
  1. `sh7785.c` INTREQ read 0; the car's `sh7785_id_irl` callout treats INTREQ <= 0x0F000000 as spurious. Now 0xF0000000 while
     any IRL3_0 source is asserted (bit layout inferred).
  2. `r2d.c`: the callouts mask one IRL vector by setting bit <vector> of a Harman FPGA register at 0xFD000018 (unmodelled, it was
     the on-chip catch-all). Now storage that gates the FPGA's IRL encoder (`update_irl`); a 4-byte region at priority 1.
  3. `sh_intc.c`: QEMU took any pending interrupt unless IMASK = 15. The CIC kernel raises IMASK to the serviced level and re-enables
     interrupts before the id callout masks the FPGA bit, so the same IRL nested until the kernel stack ran into SM501 MMIO. IRL
     sources (INTEVT 0x200..0x3C0, level 15..1) are now accepted only above IMASK; other sources unchanged.
  No other run asserts an FPGA IRL (irlmsk is 0 unless the NIC is configured), so other images see no change (inferred).
Proven: telnet login prompt and active-mode FTP (STOR/RETR 5000 B) from the Mac to the emulated 169.254.199.99 through
`hostfwd`; nicinfo RX/TX counters move; the installer rehearsal in `car/installer/README.md`.

## 0034 - r2d: ATA channel for the HDD, two NV windows for the car's flash file systems, NIC moved (2026-12-19, emulated car units)

`hw/sh4/r2d.c`, `hw/ide/mmio.c`. Plain `diff -ru` against the tree after 0033; apply with `patch -p1`. Built into `var/qemu/build`.
Notes: `emu/unit-notes/unit.md`.
- NV windows (replace 0033's single 0x06800000 window): `-object memory-backend-file,id=cicnv,...` (<= 32 MiB) at 0x06000000 and
  `id=cicnv2` (<= 16 MiB) at 0x05000000, each only when given. devf-ram takes the largest power of two dividing its window size as
  the chip size (proven), hence two power-of-two windows: EFS_RO (car fs0p3) and equalizing+HBpersistence+logistics (fs0p1/5/6).
- SMC91C111 moved from 0x05000000 to 0x04800000 (guest: `devn-smc9000.so ioport=0x04800000,irq=1`).
- HDD: with `-drive if=ide,index=0,...` (index=1 = slave) a QEMU `mmio-ide` channel, shift 0, command block 0x04900000, control
  0x04900206, IRQ on the FPGA IRL line of the absent CF card-detect (IRL 2, QNX irq 2); guest: SDK `devb-eide eide
  ioport=0x04900000:0x04900206,irq=2` with the car's io-blk/cam-disk/fs-qnx6. Three faults found and fixed (proven with QEMU
  traces and a 412 KiB raw write compared on the host): the IRQ must be connected before realize (mmio-ide copies it at realize);
  32-bit accesses to the data register now move 32 bits (`ide_data_readl/writel`); a PIO sector request is completed inside the
  MMIO access that started it (`blk_drain`), because devb-eide reads the status once after its interrupt wait and under
  single-thread TCG the request was still BUSY (data words dropped, every mount "Corrupted file system detected").
- Debug aid: `CICEMU_IRL_TRACE=1` prints every FPGA IRL change (irlmon/irlmsk/cicmask) on stderr. Off by default.

## 0035 - sh4 / r2d: migratable machine state (2026-12-19, boot snapshots)

Upstream marks the SH-4 CPU `unmigratable` and the sh7750/sh7785 on-chip blocks, the TMU, the SCIF, the r2d FPGA and the
SH PCIC have no `VMStateDescription` at all, so neither `savevm` nor `migrate` could save this machine. This patch makes it
migratable; `emulator/cic/snapshot.py` uses it (QMP `migrate` to `file:` at HMI-ready, `-incoming defer` + `migrate-incoming` to
start from it; notes `emu/play-notes/snapshots.md`). A plain `diff -u` against the tree after 0034; apply with `patch -p1`.
- `target/sh4/cpu.c/.h`: `vmstate_sh_cpu` = `vmstate_cpu_common` + every `CPUSH4State` field the translator and helpers read
  (general/banked/FP registers, SR split bits, MAC, MMU registers, ASID slots of patch 0027, LDST lock, `in_sleep`). The
  bit-field TLBs (`itlb`/`utlb`) and the `movca.l` backup list are packed into `mig_*` arrays in `pre_save`/`post_load`;
  `fp_status` is rebuilt from FPSCR (`cpu_load_fpscr`); softmmu TLB/TB flush come from `cpu_common_post_load`.
- `hw/intc/sh_intc.c`: per source `asserted`/`enable_count`/`pending`, `desc->pending`, every mask and priority register value
  (`vmstate_register_any` from `sh_intc_init`; the pending CPU interrupt is in the CPU's migrated `interrupt_request`).
- `hw/timer/sh_timer.c`: per channel registers, levels, `enabled`, the 0028 `missed` count and the ptimer (`VMSTATE_PTIMER`:
  the deadline on QEMU_CLOCK_VIRTUAL); per TMU block TSTR/TOCR.
- `hw/char/sh_serial.c`: SCI/SCIF registers, RX FIFO, flags, RTRG, both timers, 0009 `tx_unseen` (`dc->vmsd`).
- `hw/sh4/sh7750.c`, `sh7785.c`, `r2d.c`, `hw/pci-host/sh_pci.c`: BSC/port/CCR registers; SH7785 ICR0/1, NMIFCR, USERIMASK,
  INT2GPIC, FRQCR; FPGA IRLMSK/IRLMON/OUTPORT + the 0033 Harman IRL mask; PCIC PAR/MBR/IOBR.
- `hw/display/sm501.c`: subsection `sm501-state/cic-ext` with the QEMU-extension registers (0023 host layer compositor shadow +
  active registers and control, 0029 2D banks + busy mask, 0025 overlay QO_* registers); `post_load` forces a full redraw. The
  overlay file mapping and its frame bookkeeping are host-side and start over in the restored process.
- `hw/net/smc91c111.c`: subsection with the 0033 MII management and PHY registers.
- `hw/sh4/cic-hostpipe.c`: counters, `connected`, `gen`, the RX ring (saved linearised, only the bytes held). After a restore the
  first `CHR_EVENT_OPENED` (the runner's host end reconnecting) keeps the restored FIFO, connection state and generation instead
  of looking like a new peer (`mig_reopen`), so the guest cannot tell a restored run from the original.
- Not migrated (no guest-visible state, or unused by our guests, inferred): `cic-keys` (host input -> chardev only), r2d
  `pflash_cfi02` command state (its contents are a RAM region and are migrated), the NV windows' `memory-backend-file share=on`
  RAM (left out of the stream with `x-ignore-shared`; the runner copies the files with the snapshot).
- Proven: `cic test boot` saves (0.8 s, ~100 MB stream) and `--test accept|nav|displayoff|naaroute|...` restore it
  (0.2 s) and pass; see `emu/play-notes/snapshots.md` for the full list.

## 0036 - usb-android: a phone on the board's USB, for the car's USB host stack (2026-12-22, AA)

`hw/sh4/r2d.c`, `hw/usb/{dev-android.c (new),hcd-ohci-sysbus.c,meson.build}`. Plain `diff -Nru`; apply with `patch -p1`.
- r2d: the SM501's OHCI at 0x13e40000 stands for the car's PCI one: `dma-offset` 0 (it masters system memory; nothing else on the board
  used it) and its FPGA IRL line is unmasked. Guest: the car's `io-usb -dohci ioport=0x13e40000,irq=4,dis_sf` with its `devu-ohci.so`.
- r2d: an EHCI at 0x04a00000 (IRL 5) stands for the car's PCI one; the phone, high speed, is on it. Guest: `-dehci ioport=0x04a00000,irq=5` with
  the car's `devu-ehci.so`. On the OHCI the car's driver splits libcicaa's 16 KB bulk read, so a short reply never completed it.
- `-device usb-android,chardev=ID`: a full-speed Android phone, plugged in while the chardev is connected. First 18d1:4ee1 (MTP-like
  interface, never answers); on the Android Open Accessory vendor requests 51/52/53 it leaves the bus and returns as 18d1:2d00 with bulk
  IN 0x81 / OUT 0x01, whose byte stream is the chardev. Chardev closed = cable pulled. Host end: `emulator/aahost/hprelay.py`.
- vmstate for the device (replugs the phone after a restore) and for the sysbus OHCI, so boot snapshots work.

## 0037 - sm501: translucent solid fill in the host 2D engine (2026-12-22, shadow mode)

`hw/display/sm501.c`. Plain `diff -u`; apply with `patch -p1`.
- Operations 5 and 6 of the 2D banks = BLEND and ALPHA with every source pixel = CONSTA: the HMI's dimming of the whole screen under a
  pop-up (ctx fill, modes 0x40602 and 0x40102). Guest: `host_blend` in `devg-qsm501.c`. An older QEMU rejects them and the driver
  draws in software as before.

## 0038 - cocoa: CIC_COCOA_SCALE for the host window size (2026-12-24, 6.5 branch)

`ui/cocoa.m`. Plain `diff -u`; apply with `patch -p1`.
- With no `CIC_COCOA_SCALE` the window is unchanged. With `CIC_COCOA_SCALE=1` the non-resizable Cocoa window is sized in points
  as the guest's pixels (800x480 on the 6.5 profile instead of 400x240 on a 2x Retina backing scale) and zoom interpolation is on.
  It is a host-view option only; the guest sees the same mode.

## 0039 - sm501: 800-column capture raster for the 6.5 profile (2026-12-24, 6.5 branch)

`hw/display/sm501.c`. Plain `diff -u`; apply with `patch -p1`.
- `QO_RASTER_W` 720 -> 800: the capture model can take the full 800-wide AA UI (`naad`: screen=full, full_margins=0 0 116,
  viewport 800x480). Because Carmine's horizontal factor is (sw-2)*0x800/dw, a 798-px destination is exact 1:1; the 6.5 profile
  places it at x=1. This is an emulator-only widening, not a claim about the real CIC capture path (still 720 columns).
