# Third-party notices

PS2RC-Vita is covered by the [PS2RC License 1.2](LICENSE). The items below are not: each
keeps its own licence. PS2RC-Vita is based on PS2RC, the author's recompiler for the PSP;
the code that comes from PS2RC and the PS Vita code are the same author's work, published
here under the PS2RC License 1.2.

## PS Vita toolchain and system libraries (VitaSDK)

The repository does not include them. Builds for the PS Vita are made on the player's PC
with the open-source **VitaSDK** ([vitasdk.org](https://vitasdk.org),
[github.com/vitasdk](https://github.com/vitasdk)). The converter app (a release
download) ships the subset it needs next to the converter as a separate program, with
each part's licence text in `licenses/vitasdk/` and the source offer of section
"Converter app" below.

- **GCC and binutils** for `arm-vita-eabi`: GPL-3.0. They run on the player's PC; they
  are not part of any build.
- **libgcc** (GCC's runtime library, linked into PS Vita builds): GPL-3.0 with the GCC
  Runtime Library Exception: no condition on the programs built with it.
- **libgcov** (GCC's profiling runtime, linked only into a PGO training build made with
  `--pgo-generate`): GPL-3.0 with the GCC Runtime Library Exception, as libgcc.
- **newlib** (the C library linked into PS Vita builds): the licences listed in its
  `COPYING.NEWLIB`, shipped with the toolchain.
- **pthread-embedded** (`libpthread.a`, linked into PS Vita builds): GNU LGPL 2.1 or
  later (its PS Vita patches: MIT, Copyright (c) 2016 Davee). PS2RC-Vita distributes no
  PS Vita program built from a game; whoever distributes any program built with
  PS2RC-Vita must meet the LGPL's conditions for it (library source, the means to
  relink). The source of the library is in the source offer next to every converter download.
- **zlib** (`libz.a`, linked into PS Vita builds): zlib licence.
- **vita-toolchain** (`vita-elf-create`, `vita-make-fself`, `vita-mksfoex`,
  `vita-pack-vpk`): the programs that turn the linked program into an `eboot.bin` and a
  VPK package on the player's PC; they run on the PC and are not part of any build.
- **vita-headers**: the headers and import stub libraries through which the runtime
  calls the console's system libraries by their public names. No Sony header, library,
  tool or documentation is included in this repository or used to build it.

### The console's shader compiler

The runtime's GPU programs are committed as source (`.cg` files). The runtime compiles
them on the player's PS Vita at first start with `libshacccg.suprx` from `ur0:data/`, and
keeps the result in a cache on the player's memory card. That module is not part of this
repository or of any release, and no compiled shader program is either.

## librw

The game pack's texture code contains parts adapted from librw (by aap, MIT licence);
the notice and the licence text are in the game pack's `NOTICE.md`.

## References (no code taken)

These projects and documents were used as behavioural references or sources of
public facts (instruction behaviour, syscall numbers, library semantics). No code
from them is included.

- **PCSX2** ([pcsx2.net](https://pcsx2.net/)), GPL-3.0-or-later: the reference
  emulator for bit-exact tests; behavioural reference for the R5900 FPU and VU0 rules
  and the SPU2 model.
- **ps2sdk** ([github.com/ps2dev](https://github.com/ps2dev)), AFL-2.0: EE syscall
  numbering and the behaviour, command numbers and error codes of the memory-card
  library; the memory-card HLE is written anew, no ps2sdk code is copied.
- **Play!** (a PS2 emulator), BSD-2-Clause: semantics of the EE kernel's syscalls.
- **PS2Recomp**, GPL-3.0: the signature-matching method that the Sony library scan
  re-implements. Its signature database is not included and is not needed.
- **psx-spx** ([problemkaputt.de/psx-spx.htm](https://problemkaputt.de/psx-spx.htm)):
  public documentation of the PlayStation sound hardware.
- **TheFloW**'s PS Vita ports: the layout of the touch zones that stand in for L2, R2, L3
  and R3 was studied from their controls. No code from them is included.
- **VitaSDK samples and documentation** ([github.com/vitasdk](https://github.com/vitasdk)):
  how a homebrew program sets up GXM, audio output, controller input and fibers.

## Host build

The PC build of the runtime links the system's **zlib** and C library; they are not
part of this repository.

## File formats

PS2RC-Vita reads data in formats defined by others: ELF, ISO9660, the PS2's ADPCM sound
format, Metrowerks code overlays, and writes PS Vita formats (SELF through
vita-make-fself, `param.sfo`, the LiveArea files, the VPK package). The code that
handles them in this repository is original.

## The converter window: Qt for Python

The converter window (`gui/`) is written with **Qt for Python (PySide6)** and runs on
**Qt** ([qt.io](https://www.qt.io), [pyside.org](https://www.pyside.org)), used under the
GNU Lesser General Public License v3.0. The repository contains no Qt code. The
converter app ships the unmodified PySide6 / shiboken6 packages of the pinned version
(Qt Widgets only) as separate, replaceable files in its Python folder, with the LGPL-3.0
and GPL-3.0 texts and the download place of the exact source in `licenses/Qt` of the app.

## Converter app

The app bundles the VitaSDK subset above (GCC, binutils: GPL-3.0; GMP, MPFR, MPC:
LGPL-3.0; ISL: MIT; zlib, zstd and the Windows runtime: their licences) and a private
**Python** ([python.org](https://www.python.org), PSF licence) with **pyelftools**
([github.com/eliben/pyelftools](https://github.com/eliben/pyelftools), public domain,
with construct: MIT). Their licence texts are in the app's
`licenses/` folders; the source code of the toolchain (the pinned archives, the build
information) is offered next to every download of the app, for as long as it is
offered. These parts keep their own licences: the PS2RC License's conditions do
not apply to them.
