# Native Linux and Windows editions

`-compile-target` controls the output of an embedded compiler, not the host
format of LLVM-CLI. The current installed host container is Mach-O and obtains
its embedded pack from a Mach-O section. Its in-process tool modules are
Mach-O bundles loaded with dyld APIs. Neither module format nor loader works
in an ELF or PE executable.

The source container now has an ELF pack-symbol path and a Linux memory-backed
module loader using `memfd_create` and `dlopen`. LLVM-CLI itself compiled
`tools/llvm-memory.cpp` to a Linux ELF object. LLVM-CLI also converted a
small resource to an ELF object and compiled the same resource into a PE
`.res` file. The Windows container reads its pack from a PE resource and
dispatches multicall tools linked into the executable. Standalone Windows
tool modules still require a native loader and their dependency closure.

Darwin libc headers, `libSystem` text stubs, Clang-compatible target metadata,
and Apple Silicon/Intel macOS C++ archives are now staged as embedded target
data. Ordinary macOS C/C++ cross-compilation can reuse these resources when
native Linux and Windows containers become available; it need not discover an
Xcode installation on those hosts. Apple framework SDKs are outside this
libc resource set. This target-data work does not implement the missing host
container or module loaders.

A native edition needs the same source toolchain built for its host, with
platform-specific pack-section access, in-memory module loading, path/file
interposition, and dependency closure. The existing macOS object archives
cannot simply be relinked into ELF or PE. Linux ELF modules could use an
in-memory loader; Windows PE modules need their own equivalent. Both must
avoid shelling out or extracting executables to disk.

The size rule is strict: keep one recovered upstream source tree, one staged
set of target headers/runtimes per genuinely supported target, and reuse
objects/artifacts where the format permits. Build one host edition at a time.
Do not clone the 66 GB recovered LLVM build tree or create another 70 GB
parallel tree. `llvm` can cross-compile portable project sources today, but
that alone cannot convert macOS LLVM objects to Linux/Windows objects.

Current verification:

- The installed CLI linked C source into static Linux ELF, dynamic Linux
  ELF, Windows PE, and WASI executables. File format and dependency tables
  were checked; cross-host execution was not available on this Mac.
- Native macOS C++ and mixed assembly/C++ executables were built and run.
  Both depended only on `libSystem` after static libc++ linking.
- The installed `llvm c++ -compile-target x86_64-linux-musl` compiled
  `tools/pack.cpp` to an ELF object with an empty `PATH`.
- The same compiler cross-compiled `tools/llvm-memory.cpp`, including its
  Linux in-memory loader, to an ELF object.
- The same CLI compiled `tools/dependency-entry.cpp` to a Windows COFF C++
  object, also with an empty `PATH`; this source does not require libc++.
- The Windows C++ equivalent is blocked by the absent embedded libc++
  headers and archives; external headers alone were insufficient without
  target-specific libc++ configuration.
- The x86-64 Linux core candidate ran on Ubuntu 24.04. Built-in Clang
  compiled and linked C and C++ programs that ran on Linux. The same binary
  produced macOS and WASI executables and ran its embedded bitcode tools.
  The checked configuration used an empty `PATH` and system glibc libraries.
  [Native CLI validation](https://github.com/Hexadecimall/LLVM-CLI/actions/runs/45919215950)
- The x86-64 Windows core candidate ran on Windows Server 2022 with an
  empty `PATH`. Both host candidates built and ran C and C++ executables,
  built and loaded a native shared library, cross-linked to the other host,
  and produced macOS and WASI executables. The Windows executable imports
  only system DLLs. Its nested linker jobs run the same embedded CLI image.
  [Combined native validation](https://github.com/Hexadecimall/LLVM-CLI/actions/runs/45922454959)

The [validation pre-release](https://github.com/Hexadecimall/LLVM-CLI/releases/tag/host-probes-23.1.6)
contains the checked Linux and Windows core executables. The full suite
inventory and stable installer assets for those hosts remain pending.

The x86-64 Linux and Windows core prebuilds include `llvm asm`, LLVM MC, and
LLD in one executable. The native runners compiled and ran translations of
ARM64 Linux and Microsoft ARMASM source with an empty `PATH`. They also
cross-linked x86-64 MASM and exercised embedded C/C++ compilation and shared
library linking. [Assembly validation run](https://github.com/Hexadecimall/LLVM-CLI/actions/runs/50503290970)

The host cores import system libraries and ship their target headers and
runtimes in the executable. Full tool inventory parity with macOS and stable
installer assets remain pending on Linux and Windows.

The public installers can install the x86-64 core preview. Both hosts include
the bzip2 commands and bundled license notices. The Linux image also embeds
`llvm-as`, `llvm-dis`, `llvm-link`, `FileCheck`, `clang-format`,
`llvm-bcanalyzer`, `llvm-dwarfdump`, and `llvm-diff` as memory-loaded ELF
modules. [Download the native core preview](https://github.com/Hexadecimall/LLVM-CLI/releases/tag/native-preview-23.1.6-2) · [Native tool validation](https://github.com/Hexadecimall/LLVM-CLI/actions/runs/50512604348)

The [native probe run](https://github.com/Hexadecimall/LLVM-CLI/actions/runs/45874191759)
executed locally cross-built C++ programs on Ubuntu 24.04 and Windows Server
2022. Both passed constructor/destructor, exception, thread, and thread-local
storage checks with an empty `PATH`. Linux also passed the embedded-object
loader probe, including two worker threads with independent TLS and module
deinitialization. GitHub performed no compilation. The downloadable validation
pre-release contains test programs, not installable LLVM-CLI host editions.

The current host bootstrap shares the LLVM 23.1.6 source with the macOS build.
Idle generated macOS inputs can be frozen with verified Zstandard frames to
reserve space for another host without deleting its incremental build inputs.
`tools/prepare_linux_runtime.py` reuses installed Zig glibc headers, import
stubs, and minimal C startup code, then builds LLVM's C++ runtime using
LLVM-CLI. `tools/linux_build.py` cross-builds loader libraries with that
runtime and the existing native table generators. Its initial library-only
profile disables optional compression/XML dependencies; it is a bootstrap
experiment, not a release profile or complete tool inventory.

`tools/prepare_windows_runtime.py` builds Windows libc++, libc++abi, and
libunwind against the retained C headers and import archives. The Linux and
Windows C++ probes link with static C++ runtimes and system C runtime imports;
`tools/check_host_runtime.py` verifies those dependency lists. This does not
yet add automatic GNU/Linux or Windows hosted C++ resources to the installed
macOS edition.

`tools/probe_object_loader.py` verifies an alternative module representation:
precompiled objects and LLVM's existing ORC platform runtime embedded together
in one executable. The macOS probe runs constructors, per-thread TLS, an entry
point, and destructors without external tools at execution time. Linux and
Windows implementations still require native validation before publication.
