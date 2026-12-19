# LLVM-CLI

Host status: the current single-file executable runs on macOS 27+/Apple Silicon.
Its cross-compilation targets produce Linux, Windows, and WebAssembly output;
they do **not** make this Mach-O executable itself run on those hosts. Native
Linux and Windows editions require host-specific rebuilds of the container and
embedded LLVM tools. See [Portability](PORTABILITY.md) for the remaining work
and the disk-space constraints.

`LLVM` is an in-process LLVM multicall command. The installed `LLVM` and
`llvm` names refer to the same binary. Tools, headers, and packaged runtimes
are read from the binary's virtual `/__llvm` root.
LLVM-prefixed tools accept the shorter command name too: `llvm nm`,
`llvm ar`, and `llvm objdump` invoke their embedded `llvm-*` counterparts.
For Neovim and other LSP editors, use the embedded `llvm clangd`; see
[Editor integration](docs/editors.md).

For development commands, build prerequisites, and the storage layout, see
[Building and storage](docs/building.md). Run `make check` before rebuilding;
it reports missing native inputs without changing files.

## Install from a release

Install the native macOS/Apple Silicon edition with:

```sh
curl -fsSL https://raw.githubusercontent.com/Hexadecimall/LLVM-CLI/main/install/install.sh | sh
```

On Windows, once a native Windows edition exists, the corresponding command is:

```powershell
irm https://raw.githubusercontent.com/Hexadecimall/LLVM-CLI/main/install/install.ps1 | iex
```

Inspect a remote installer before piping it into a shell. The scripts pin the
resolved release tag, verify every downloaded part and the assembled binary
against the release manifest's SHA-256 hashes, then install one executable.
If the installed executable already matches the release size and SHA-256, the
installer skips the binary downloads entirely.
It also keeps a newer installed version instead of silently downgrading it;
use `--force` or `-Force` only when an intentional downgrade is wanted.
Release v2 assets are gzip-compressed for transfer and expand to the same
single executable after verification.
These hashes detect transfer errors and tampering relative to the manifest;
they are not an independent publisher signature. The macOS installer also
checks the executable's code signature. Set `LLVM_CLI_VERSION` to a release
tag or `LLVM_CLI_INSTALL_DIR` to an absolute directory to override defaults.
The shell script also accepts `--version`, `--install-dir`, and `--force`
when downloaded and run as a file; PowerShell accepts `-Version`,
`-InstallDir`, and `-Force`. An existing unrelated `llvm` is not replaced
unless replacement is explicitly forced.

macOS and Linux install one lowercase `llvm` executable with an uppercase
`LLVM` alias on case-sensitive filesystems. Windows installs `llvm.exe`. On
x86-64 Linux and Windows, the default installers use the core preview if the
latest stable release lacks that host. The preview includes the embedded
C/C++ toolchain, assembly tools, and bzip2 commands. [Native installer preview](https://github.com/Hexadecimall/LLVM-CLI/releases/tag/native-preview-23.1.6-2)

Starting with 1.8.0, `llvm update --check` checks GitHub for a newer native
release; `llvm update` downloads, verifies, and atomically replaces the
installed executable. Networking, TLS certificates, decompression, and hashing
use embedded resources. It does not launch an installer, shell, or external
download tool. A failed verification leaves the installed executable intact.
The embedded updater requires the Python bundle. For the Linux and Windows
core previews, rerun the installer to install a newer package.

For release preparation, run `python3 tools/prepare_release.py --gzip
--output-dir release-assets --binary darwin-arm64=PATH_TO_NATIVE_LLVM` and upload every
file in `release-assets` to the same GitHub Release. `ghx api` creates and
publishes the release; `python3 tools/upload_release_asset.py RELEASE_ID FILE`
streams each asset using the existing `ghx` credential without printing or
storing it. Keep the release in draft until every uploaded size and digest has
been checked against the manifest. The release packer audits source and binary
paths before packaging. Gzip parts are capped at 256 MiB by default for
reliable uploads; the installed executable remains an ordinary signed binary.
Add Linux or Windows binaries only after those editions are built and verified
on their native hosts.
For a bounded-space publication, `tools/publish_release.py` accepts a pushed
commit, tag, notes file, and native binaries. It keeps a draft release until
every uploaded part and manifest has a matching server-side SHA-256. It stages
and retires one part at a time instead of duplicating the full executable.
Use `--gzip` for compressed 256 MiB transfer parts, or raw 1 GiB parts otherwise.

## Cross compilation

The command form is `llvm <compiler> -compile-target <target> [arguments]`.
`-compile-target` accepts Zig-style `arch-os-abi` names; `native` selects the
host target. Run `llvm extras [tool]` to see LLVM-CLI commands and added flags.
Quoted Ghidra processor IDs from `llvm compile-targets ghidra` are also
accepted for verified freestanding object/assembly targets:

```sh
llvm cc -compile-target 'MIPS:BE:32:default' source.c -c -o source.o
llvm cc -compile-target 'RISCV:LE:64:RV64GC' source.c -S -o source.s
```

These Ghidra IDs do not include an OS, ABI, C runtime, or linker environment.
LLVM-CLI reports listed profiles without a verified LLVM code-generation
mapping as unsupported; they are not silently reduced to a generic CPU.

```sh
llvm cc -compile-target x86_64-linux-musl source.c -c -o source.o
llvm c++ -compile-target aarch64-linux-gnu source.cpp -c -o source.o
llvm fortran -O2 -compile-target riscv64-linux-musl source.f90 -c -o source.o
llvm llc -compile-target wasm32-wasi module.ll -filetype=obj -o module.o
llvm cc -compile-target x86_64-macos source.c -o app
llvm cc -compile-target x86_64-linux-musl source.c -o app
llvm cc -compile-target x86_64-linux-musl -dynamic source.c -o dynamic-app
llvm c++ -compile-target x86_64-linux-musl source.cpp -o app
llvm cc -compile-target aarch64-linux-musl source.c -o app
llvm cc -compile-target aarch64-linux-musl -dynamic source.c -o dynamic-app
llvm cc -compile-target x86_64-linux-gnu -fPIC -shared source.c -o library.so
llvm cc -compile-target wasm32-wasi source.c -o app.wasm
llvm cc -compile-target wasm32-wasi -fPIC -shared source.c -o module.wasm
llvm cc -compile-target x86_64-windows-gnu source.c -o app.exe
llvm cc -compile-target x86_64-windows-gnu -shared source.c -o library.dll
llvm ld --version
llvm lld --version
llvm lld -flavor gnu --version
llvm wasm-ld --version
```

`llvm ld` and `llvm lld` use embedded LLD. They infer ELF, Mach-O, COFF, or
WebAssembly from input objects and recognized linker flags. Use `--target`
to select the linker's format when inputs are ambiguous. The selected linker
uses its own options for entry points, architecture, and platform versions.
`-flavor gnu`, `-flavor darwin`, `-flavor link`, and `-flavor wasm` also select
the format. The format-specific `ld.lld`, `ld64.lld`, `lld-link`, and `wasm-ld`
commands remain available directly.

### Assembly

`llvm asm` assembles and links an executable in one invocation. Use `-c` or
an `.o` or `.obj` output name to keep an object, or `--link` to link regardless
of the suffix. LLVM's integrated assembler handles native source and
preprocessed `.S` files. Linking accepts Clang driver options such as `-shared`,
`-nostdlib`, `-L`, `-l`, and `-Wl,`. `--entry` selects a custom link entry point.

The assembly command runs on macOS and on the x86-64 Linux and Windows core
prebuilds. [Host validation pre-release](https://github.com/Hexadecimall/LLVM-CLI/releases/tag/host-probes-23.1.6)

```sh
llvm asm -compile-target arm64-macos main.s -o main
llvm asm -compile-target x86_64-linux-musl -nostdlib --entry _start exit.s -o exit-linux
llvm asm --input-target x86_64-linux-gnu -compile-target arm64-macos exit.s -o exit-mac
llvm asm --input-target aarch64-linux-musl -compile-target x86_64-windows-gnu arm.s -o exit.exe
llvm asm --input-target x86_64-windows-msvc --syntax masm -compile-target arm64-macos win.asm -o win-mac
llvm asm --input-target aarch64-windows-msvc --syntax armasm -compile-target aarch64-linux-musl win-arm.asm -o win-arm-linux
llvm asm --input-target x86_64-macos -compile-target wasm32-wasi main.s -o main.wasm
llvm mc -compile-target x86_64-linux-musl --filetype=obj exit.s -o exit.o
llvm lld --target x86_64-linux-musl -e _start exit.o -o exit-linux
```

`--input-target <arch-os[-abi]>` describes the source CPU and ABI. For example,
use `x86_64-linux-gnu` for x86-64 GNU/Linux assembly and
`aarch64-windows-msvc` for Windows ARM64 assembly. `-compile-target <arch-os[-abi]>`
selects the output, such as `arm64-macos`. Translation accepts x86-64
and ARM64 Linux, macOS, and Windows assembly. Use Intel or AT&T syntax on
x86-64, MASM for Windows x86-64, and unified syntax or `--syntax armasm` on
ARM64. The ARMASM dialect supports common directives such as `AREA`, `EQU`,
`DCB`, `PROC`, and `ENTRY`. `--source-entry`
selects a starting label and `--define NAME=INTEGER` supplies assembly
constants. The translator covers scalar integer and memory operations,
branches, calls, stacks, and common data directives. Its Unix runtime handles
read, write, close, seek, getpid, and exit. Windows standard-handle I/O,
process exit, and a set of common imported calls are supported. SIMD,
arbitrary OS imports and syscalls, and specialized instruction sets remain
in native assembly mode or require source changes.

To link raw assembly with your own entry point, use `-nostdlib --entry SYMBOL`.
Translations use `--source-entry LABEL` and link against the destination
runtime. Embedded LLD also supports shared-library output with `-shared`.

Translation defaults to `-O2`. Use `-O0` through `-O3`, `-Os`, `-Oz`, or
`--optimize LEVEL` to choose the optimizer setting. `-Omax` and `--optimize max`
select `-O3` and full LTO when linking a translation. Use `--lto=thin` or
`--lto=off` to override the LTO mode. `--cpu` picks
the destination CPU for tuning and instruction selection. Use `-g` to map
translated instructions to source lines. `--emit=assembly` or
`--emit=llvm-ir` writes an intermediate representation. `--linker-arg` and
`-Wl,` pass options to the embedded linker.

`llvm mc` provides encoding, lexing, and disassembly controls and accepts the
same `-compile-target` syntax. `llvm as` assembles LLVM IR into bitcode, and
`llvm llc` lowers LLVM IR to assembly or a native object. Clang also covers
Objective-C and Objective-C++. Run `llvm compile-targets` for the installed
support summary.

The LLVM backends produce assembly and objects for their supported CPUs and
object formats. macOS C/C++ compilation uses embedded Darwin libc headers and
`libSystem` text stubs reused from Zig, with the embedded Mach-O linker.
Ordinary C/C++ programs need no installed Xcode SDK. These resources cover
the C library, not Apple's framework SDKs; framework applications can select
an explicit external SDK using `SDKROOT` or `-isysroot`. The same embedded
Darwin resources can be used by future Linux and Windows host editions.
The x86-64 and AArch64 Linux musl targets include Zig's
libc headers, startup objects, libc, and compiler runtimes; normal C programs
link as static executables. The x86-64 Linux musl target also embeds libc++
headers, libc++abi, and libunwind for static C++ standard-library linking.
Linux shared libraries link without pulling in the static musl archive; libc
symbols they reference must be supplied by the target system at load time.
The two embedded Linux musl targets also include a shared libc and PIE startup
object. `-dynamic` selects a dynamically linked executable with the target's
musl interpreter path; that loader and `libc.so` must exist on the machine
running the output. Other Linux targets need `--sysroot` with a compatible
dynamic libc and loader for dynamically linked executables.
The WASI target includes the corresponding libc
and links `.wasm` commands. `-shared` creates an experimental WebAssembly
shared module; loading and resolving its imports depend on the WASM host.
For other systems, an executable can be linked with
`-nostdlib` when the program provides its own entry point and runtime;
alternatively, pass an explicit `--sysroot` with the target's runtime. The
compiler reports the missing runtime before attempting a normal link.

Windows GNU includes Zig's MinGW headers, COFF startup objects, and UCRT/Win32
import libraries. It produces console executables and DLLs that dynamically
import the appropriate Windows system libraries. The LLVM-CLI binary itself
continues to link only to macOS `libSystem`.
Because this embedded Windows runtime imports system DLLs, Windows `-static`
links are rejected rather than mislabeled as fully static. An import-free
freestanding PE requires `-nostdlib` and an explicit entry point.

On the native Apple Silicon host, `llvm c++` uses the embedded static libc++,
libc++abi, and libunwind archives by default; a normal C++ executable imports
only `libSystem`. Intel Mac C++ cross-compilation uses separately cross-built
archives of those same LLVM 23.1.6 runtimes. For an explicit `-nodefaultlibs`/`-nostdlib` macOS link,
LLVM-CLI still adds `libSystem`, which macOS requires to load the executable.
Clang's default C++ language mode is C++17 (`__cplusplus=201703L`); select
C++26 with `-std=c++26` (`__cplusplus=202400L` in Clang 23).

Windows C++ standard-library headers and libraries are not yet embedded, so
`llvm c++ -compile-target x86_64-windows-gnu` is not a complete hosted C++
toolchain. C and freestanding C++ remain available.

`-compile-target` selects the target for Clang, Flang, `llc`, `asm`, or `mc`. Flang 23 has
target-specific lowering for fewer architectures than Clang, so some valid
Clang targets cannot compile Fortran. The embedded Fortran link runtime and
intrinsic modules currently cover the native Apple Silicon/macOS target;
cross-target Fortran executables need their corresponding runtime libraries.

Common LLVM triples such as `x86_64-unknown-linux-musl` are accepted as
aliases of `x86_64-linux-musl`. `linux-arm64` selects the embedded
`aarch64-linux-musl` target. Run `llvm compile-targets TARGET` to see a
normalization. A GNU/Linux target such as `x86_64-unknown-linux-gnu` is not
silently changed into musl: executable linking needs a matching glibc
`--sysroot`. `-target` remains Clang's raw triple flag; use either it or
`-compile-target`, not both.

## Incremental builds

`llvm build` compiles C, C++, Objective-C, Objective-C++, and assembly sources
with the same embedded Clang and linker. It keeps objects and dependency files
in a durable `.llvm-cli-build` directory in the current project, checks local
header dependencies, and links again only when inputs or flags changed:

```sh
llvm build --output app src/main.cpp src/helper.cpp
llvm build --target x86_64-linux-musl --output app-linux src/main.c
llvm build --release --output app src/main.cpp --cflag=-Iinclude --ldflag=-lm
llvm clang -incremental src/main.c -o app
llvm c++ -incremental -compile-target x86_64-linux-musl src/main.cpp -o app-linux
```

`-incremental` also works on direct `llvm clang`, `llvm clang++`, `llvm cc`,
and `llvm c++` invocations. It accepts ordinary source, optimization,
include, library, and linker flags; `-build-dir PATH` changes the durable
object location. With `-c`, use one source per command. Unsupported driver
options report an error instead of changing compilation semantics; omit
`-incremental` to pass those invocations straight to Clang.

Use `--build-dir PATH` to choose another project-local build directory, and
add `.llvm-cli-build/` to the project's `.gitignore`. `--release` enables
`-O3 -flto=thin`; debug-oriented builds default to `-O0`. `--cflag` and
`--ldflag` are repeatable. External libraries remain explicit: adding a
header search path does not link its library. For example, Homebrew fmt needs
`--ldflag=-lfmt` and, if outside the default search path, a suitable
`--ldflag=-L...`; `-DFMT_HEADER_ONLY` is an alternative when fmt's header-only
mode is appropriate. This build command does not yet orchestrate Fortran.

## Source and licensing

LLVM-CLI's original source uses Apache-2.0 WITH LLVM-exception; see
[LICENSE](LICENSE). Bundled upstream components retain their own licenses,
collected under [licenses](licenses). The source tree deliberately excludes
recovered toolchains, object files, generated images, and local test output.
`llvm licenses` lists embedded notices; `llvm licenses llvm` reads LLVM's notice.
The upstream changes needed for embedded-header lookup in `clangd` live in
[`patches/llvm-embedded-vfs.patch`](patches/llvm-embedded-vfs.patch) and
[`patches/clangd-embedded-resource-dir.patch`](patches/clangd-embedded-resource-dir.patch).
The pinned LLVM 23.1.6 macOS workflow preserves these embedding changes and
applies the additional static-dependency patches automatically. See
[the build guide](docs/building.md) for the capped workspace, reusable build
stages, and candidate verification steps.
Run `python3 tools/audit_public.py` before publishing source; pass a release
binary path as an argument to check it for local home/project paths too.
