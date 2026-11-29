# kernel-lp64

The kernel side of the Phorepoc 64-bit (LP64) port that both 64-bit architectures share: the changes the 2010
EKA2 kernel needs for 64-bit pointers, the kernel's reader of the 64-bit image format, and the ROM builder the
64-bit bootstraps include.

Nothing here is architecture code. The nanokernel back ends, the MMU code, the bootstraps and the board drivers
live in the architecture repositories, which build the kernel with this repository laid over the Symbian source.

## Layout

- `os/kernel/eka/` -- whole-file overlays of `kernel/eka` files of the pinned Symbian kernel source
  (`oss.FCL.sf.os.kernelhwsrv` at 0c3208650587ac0230aed8a74e9bddb5288023eb, core `sources.lock`), same relative
  paths. A 64-bit kernel build compiles a file from here when it exists, else the upstream file. The 32-bit builds
  never see this tree. The files are the upstream files with the LP64 changes applied once; each change carries an
  `LP64` comment. They cover:
  - `include/kernel`, `include/nkern`, `include/nkernsmp`, `include/memmodel`, `include/slab.h`,
    `include/dispchannel.inl`: pointer-sized fields, the 64-bit exec tables, `TPhysAddr` as 64 bits, the 64-bit
    trap and message argument slots;
  - `kernel/`, `klib/`, `nkern/`, `nkernsmp/`: casts and fields that held a pointer in 32 bits;
  - `memmodel/epoc/...` (the flexible memory model): virtual addresses and page-table indexes in `TLinAddr`, the
    address-space allocator's slab masks, the code-segment export directory with 8-byte entries;
  - `drivers/` (local media, ECOMM, EDISP, the shared-chunk sound LDD) and `ewsrv/`: the same kind of casts;
    `drivers/display/display.cpp` (the RDisplayChannel LDD): its physical addresses as `TPhysAddr`, not `TUint32`.
- `os/kernel/lp64/p64loader.cpp`, `p64loader.h` -- the kernel-side reader of P64Image (the LP64 variant of
  E32Image that the pdk's `tools/emitter/p64image.py` writes): header checks, the 64-bit relocations, the 8-byte
  export directory, import resolution.
- `os/kernel/lp64/p64rom.inc` -- the ROM builder: it turns the PORF file list (the pdk's `tools/p64rom.py`) into the
  ROM header, the XIP-relocated images and the ROM file system. A bootstrap includes it and provides the ROM area,
  the console output and `Die()`; a board with devices linked into the kernel defines `Lp64BuiltinDevice()`.

The user-visible kernel headers (`include/e32*.h`, `u32*.h`), `common/` and `euser/` are not here: they belong to
the user-side type model in core (`os/toolchain/shims/lp64_eka`), and the kernel build takes them from there.

## Known limits

- `Kern::ChunkCommitContiguous` and `DChunk::Commit` return a contiguous commit's physical address in a `TUint32`
  (the 2010 API). The sound LDD keeps that 32-bit local, so a contiguous buffer above 4 GiB would be truncated. The
  64-bit boards keep Symbian's RAM below 4 GiB; widening the API is open work.
- `memmodel/epoc/flexible/mkernel.cpp` gives a user thread stack request below two pages 0x5000 bytes (the floor the
  32-bit x86 kernel already has): stack sizes in the source are sized for 32-bit frames.
- `drivers/soundsc/soundldd.cpp` frees a completed play request before it wakes the client. That is a race fix
  that applies to every architecture; the 32-bit kernels do not have it yet.

## Licence

The overlays are Nokia's files with Phorepoc's changes and keep Nokia's notice; see `NOTICE` and `LICENSES/`.
Phorepoc's own files are EPL-2.0 OR GPL-2.0-or-later.
