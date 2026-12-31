# Native x86-64 builds

The development disk contains an interactive krnl system, its full Rivr toolset,
sources under `/src`, and build commands exported from the host Makefile. Once
booted it needs no host filesystem, network, Python, GNU make, GCC, Clang or LLVM.
The compiler uses krnl's own headers, C and C++ libraries and math routines.

## Prepare the seed on Linux

Run the host commands from the krnl repository root. Install the usual krnl
image build dependencies, GNU make, Git, Python 3, e2fsprogs and QEMU.

### Select the full Rivr toolchain

The default submodule pin predates the native build tools. Use a full Rivr
checkout in `rivr/` containing the [PE linker](https://github.com/rxrbln/rivr/pull/90),
[ELF linker](https://github.com/rxrbln/rivr/pull/91),
[assembler](https://github.com/rxrbln/rivr/pull/92),
[binary utilities](https://github.com/rxrbln/rivr/pull/93),
[freestanding compiler](https://github.com/rxrbln/rivr/pull/94) and
[Linux runtime](https://github.com/rxrbln/rivr/pull/95).
Apply [the integration changes](https://github.com/rxrbln/rivr/pull/96)
last. The integration branch alone lacks the six components.

If your checkout already contains all seven changes, skip to the seed build.
To reproduce the tested combination in a fresh checkout, run the following
with a Git identity configured for local merges. The commands stop if a PR
head has changed. They leave the submodule on a detached HEAD.

```sh
(
    set -e
    git submodule update --init rivr
    cd rivr
    git fetch origin main
    git switch --detach aa9a47ff2ac65adb97daeda70c3df29aa10e2137
    while read -r number revision; do
        git fetch origin "refs/pull/$number/head"
        test "$(git rev-parse FETCH_HEAD)" = "$revision"
        git merge --no-edit "$revision"
    done <<'REVISIONS'
90 acb553235078069ba64c04ae43e1de93fd4d1883
91 b17a8a88281805e448b78bb8a71be81c1606df90
92 d8b528e73bc220d3264eb9284c372e2bfeb853f1
93 1d00e2fb27e80e812ec13cdd5d4f01c1951892e8
94 0d742abf32ae585e252c396fdaa62fad95aa5cbb
95 ae309eedd33c2bf6421209a99fddbcdab4aaf004
96 d7a00cecdfd5812fdb7460f4a4c600c02e74cd7c
REVISIONS
)
```

### Build and boot the development disk

Start with a host compiler built from that checkout at `rivr/build/rivr`.
For a fresh checkout, `make -C rivr -j8` builds it with the host C++ compiler.
To use an existing Rivr seed instead, follow the Linux bootstrap instructions
in Rivr's README. The krnl build script reuses an existing compiler, so
rebuild it after switching revisions.

```sh
rivr/scripts/krnl-x86-64.sh -j8 INTERACTIVE=1 \
    DISK_IMG=build/x86_64/test-disk.img all build/x86_64/test-disk.img
python3 scripts/selfhost/prepare.py build/selfhost/dev.img
scripts/selfhost/run.sh build/selfhost/dev.img build/x86_64-efi/krnl.bzImage
```

The launcher uses KVM when accessible and TCG otherwise. It attaches the
writable 1 GiB raw ext2 volume as `/dev/blk0`. Use only one VM per disk.
The seed copies tracked krnl files from the working tree, the selfhost scripts
and the Rivr compiler, library and tool sources. It starts without compiler
objects, archives or boot payloads in the source build directory.

## Build in krnl

```sh
export PATH=/bin:/boot TMPDIR=/tmp
cd /src/krnl
make all
sync
```

Run serially. These phases can also be run individually in order.

* `make bootstrap` builds the runtime libraries and command runner using
  `/bin/rivr`. It builds `build/stage1`, uses that to build `build/stage2`,
  compares them byte for byte and prints the host target. Running
  `make selfhost` from `/src/rivr` does the same thing.
* `make userspace` uses stage 2 to rebuild the shell, services, drivers,
  tools, libraries and embedded boot programs. It compares the new compiler
  with stage 2 before proceeding.
* `make kernel` uses those boot programs and stage 2 to build the kernel,
  32-bit setup code, EFI application and native image packager. The EFI
  image uses the uncompressed boot modules and needs more RAM to load.
* `make rootfs` uses a temporary loop device on tmpfs to create
  `build/x86_64/root.img`. This 64 MiB runtime volume contains the new
  binaries and headers. Keep the development volume for source builds.

The boot outputs are `build/x86_64-efi/krnl.bzImage`, `krnl64.elf` and
`esp/EFI/BOOT/BOOTX64.EFI` under the same directory. The boot launcher accepts
the root image as its first argument and the bzImage as its second.

The native makefile runs fixed command lists. Edit existing sources in the
guest and rerun the relevant phases. Changes to source lists, host build rules
or flags require regenerating the plans with `scripts/selfhost/recipes.py`
on Linux. The original makefile is saved as `Makefile.host`. This configuration
uses the default firmware settings and the full x86-64 interactive toolset.

## Verify from Linux

With the VM stopped, use a disposable development disk and a new output path.

```sh
python3 scripts/selfhost/test-recipes.py
scripts/selfhost/test-mkbz.sh
python3 scripts/selfhost/test.py build/selfhost/dev.img build/selfhost/result
```

The test modifies the development disk, checks both compiler stages, extracts
the boot and root images, checks ext2, then boots the newly built bzImage and
root together. It runs the hello and dynamic linking tests and compiles and
executes a Rivr program importing the crypto library. Allow extra time for
software emulation with `--timeout SECONDS`.
