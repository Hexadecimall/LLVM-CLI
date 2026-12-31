#!/usr/bin/env python3
"""End-to-end tests for target aliases and the embedded incremental builder."""

from pathlib import Path
import os
import platform
import subprocess
import struct
import sys
import tempfile
import unittest


PROJECT = Path(__file__).resolve().parent.parent
BINARY = os.environ.get("LLVM_CLI_BINARY")


@unittest.skipUnless(BINARY, "set LLVM_CLI_BINARY to the built host executable")
class IncrementalBuildTests(unittest.TestCase):
    def test_compile_target_is_documented_on_supported_help(self):
        available = subprocess.check_output([BINARY, "list"], text=True, timeout=30).splitlines()
        for tool in ("cc", "c++", "cpp", "clang", "clang-cl", "flang", "llc", "asm", "mc", "llvm-mc"):
            if tool not in available:
                continue
            with self.subTest(tool=tool):
                help_text = subprocess.check_output([BINARY, tool, "--help"], text=True, timeout=30)
                self.assertIn("-target <arch-os[-abi]>", help_text)
                self.assertIn("x86_64-linux-musl", help_text)
                if tool == "asm":
                    self.assertIn("-input-target <arch-os[-abi]>", help_text)
                    self.assertIn("aarch64-windows-msvc", help_text)
        help_text = subprocess.check_output([BINARY, "nm", "--help"], text=True, timeout=30)
        self.assertNotIn("-target", help_text)
        overview = subprocess.check_output([BINARY, "--help"], text=True, timeout=30)
        self.assertIn("-input-target <arch-os[-abi]>", overview)
        self.assertIn("-Omax", overview)
        self.assertNotIn("--optimize", overview)
        self.assertNotIn("--input-target", overview)
        clang = subprocess.check_output([BINARY, "help", "cc"], text=True, timeout=30)
        self.assertIn("-target <arch-os[-abi]>", clang)
        self.assertIn("-incremental", clang)
        repeated = subprocess.run([BINARY, "cc", "-target", "arm64-macos",
                                   "-compile-target=x86_64-linux-musl"],
                                  capture_output=True, text=True, timeout=30)
        self.assertEqual(repeated.returncode, 2)
        self.assertIn("-target may be specified only once", repeated.stderr)
        asm = subprocess.check_output([BINARY, "help", "asm"], text=True, timeout=30)
        for flag in ("-fasm-entry=LABEL", "-masm=DIALECT", "-defsym=NAME=VALUE",
                     "-e SYMBOL", "-Xlinker ARG", "-emit-llvm", "-fno-lto"):
            self.assertIn(flag, asm)
        for old_flag in ("-source-entry", "-linker-arg", "-optimize", "-lto="):
            self.assertNotIn(old_flag, asm)

    def test_assembler_targets_and_lld_flavor(self):
        cases = (
            ("x86_64-linux-musl", b".text\nret\n", b"\x7fELF"),
            ("arm64-macos", b".text\nret\n", b"\xcf\xfa\xed\xfe"),
            ("x86_64-windows-msvc", b".text\nret\n", b"\x64\x86"),
            ("wasm32-wasi", b".text\n.functype f () -> ()\nf:\n"
                           b" .functype f () -> ()\n end_function\n", b"\0asm"),
        )
        for target, source, magic in cases:
            with self.subTest(target=target):
                compiled = subprocess.run(
                    [BINARY, "asm", "-target", target, "-o", "-", "--", "-"],
                    input=source, capture_output=True, timeout=30)
                self.assertEqual(compiled.returncode, 0, compiled.stderr.decode())
                self.assertTrue(compiled.stdout.startswith(magic))

        assembled = subprocess.run(
            [BINARY, "asm", "-target", "x86_64-linux-musl", "-c", "-march=skylake",
             "-masm=intel", "-fno-lto", "-o", "-", "-"],
            input=b".text\nmov eax, 1\nret\n", capture_output=True, timeout=30)
        self.assertEqual(assembled.returncode, 0, assembled.stderr.decode())
        self.assertTrue(assembled.stdout.startswith(b"\x7fELF"))

        expected = subprocess.check_output([BINARY, "ld.lld", "--version"],
                                           text=True, timeout=30)
        for flags in (["-flavor", "gnu"], ["-flavor=gnu"]):
            actual = subprocess.check_output([BINARY, "lld", *flags, "--version"],
                                             text=True, timeout=30)
            self.assertEqual(actual, expected)

    def test_assembler_links_directly_and_interoperates_with_mc_and_lld(self):
        validation = PROJECT / "validation"
        validation.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=validation) as scratch:
            root = Path(scratch)
            source = root / "exit.s"
            source.write_text(".intel_syntax noprefix\n.global _start\n_start:\n"
                              "mov eax, 60\nxor edi, edi\nsyscall\n")
            target = "x86_64-linux-musl"
            direct = root / "direct"
            subprocess.run([BINARY, "asm", "-target", target, "-nostdlib", "-static",
                            "-e", "_start", source, "-o", direct], check=True, timeout=30)
            self.assertFalse(list(root.glob("*.o")))
            obj = root / "exit.o"
            subprocess.run([BINARY, "mc", "-target", target, "--filetype=obj",
                            source, "-o", obj], check=True, timeout=30)
            linked = root / "linked"
            subprocess.run([BINARY, "lld", "-target", target, "-e", "_start",
                            obj, "-o", linked], check=True, timeout=30)
            for executable in (direct, linked):
                with executable.open("rb") as image:
                    header = image.read(20)
                self.assertEqual(header[:4], b"\x7fELF")
                self.assertEqual(struct.unpack_from("<HH", header, 16), (2, 62))
            streamed = root / "streamed"
            assembled = subprocess.run([BINARY, "asm", "-target", target, "-o", streamed, "-"],
                                      input=".globl main\nmain:\nxor %eax, %eax\nret\n",
                                      capture_output=True, text=True, timeout=30)
            self.assertEqual(assembled.returncode, 0, assembled.stderr[:4000])
            self.assertTrue(streamed.is_file())

            arm_source = root / "windows-arm.s"
            arm_source.write_text(".text\n.globl start\nstart:\n  mov w0, #7\n  ret\n")
            arm_executable = root / "windows-arm.exe"
            subprocess.run([BINARY, "asm", "-target", "arm64-windows-msvc", "-nostdlib",
                            "-e", "start", "-Xlinker", "/subsystem:console",
                            arm_source, "-o", arm_executable], check=True, timeout=30)
            pe = arm_executable.read_bytes()
            self.assertEqual(pe[:2], b"MZ")
            pe_offset = struct.unpack_from("<I", pe, 0x3c)[0]
            self.assertEqual(pe[pe_offset:pe_offset + 6], b"PE\0\0\x64\xaa")

    def test_portable_arm64_and_windows_inputs(self):
        programs = (
            ("aarch64-linux-musl", "unified", """
.text
.globl _start
_start:
    mov x0, #STARTING_VALUE
    bl double_value
    cmp x0, #6
    b.ne fail
    stp x29, x30, [sp, #-32]!
    mov w9, #12
    str w9, [sp, #16]
    ldr w10, [sp, #16]
    ldp x29, x30, [sp], #32
    tbnz w10, #2, 1f
    b fail
1:  mov x0, #1
    adrp x1, message
    add x1, x1, :lo12:message
    mov x2, #length
    mov x8, #64
    svc #0
    cmp x0, #length
    cset w0, ne
    mov x8, #93
    svc #0
fail:
    mov x0, #19
    mov x8, #93
    svc #0
double_value:
    lsl x0, x0, #1
    ret
.section .rodata
message: .ascii "portable asm\\n"
.equ length, .-message
"""),
            ("x86_64-windows-msvc", "masm", """
OPTION CASEMAP:NONE
EXTERN GetStdHandle:PROC
EXTERN WriteFile:PROC
EXTERN ExitProcess:PROC
.data
message BYTE "portable asm", 10
.data?
written DWORD ?
.code
entry_point PROC
    sub rsp, 40
    mov ecx, -11
    call GetStdHandle
    mov rcx, rax
    lea rdx, message
    mov r8d, LENGTHOF message
    lea r9, written
    mov QWORD PTR [rsp+32], 0
    call WriteFile
    cmp DWORD PTR [written], LENGTHOF message
    setne cl
    movzx ecx, cl
    call ExitProcess
entry_point ENDP
END entry_point
"""),
            ("aarch64-windows-gnu", "unified", """
.text
.globl _start
_start:
    mov w0, #-11
    bl GetStdHandle
    adrp x1, message
    add x1, x1, :lo12:message
    mov x2, #length
    sub sp, sp, #16
    mov x3, sp
    mov x4, #0
    bl WriteFile
    ldr w9, [sp], #16
    cmp w9, #length
    cset w0, ne
    adrp x8, __imp_ExitProcess
    ldr x8, [x8, :lo12:__imp_ExitProcess]
    blr x8
.section .rdata,"dr"
message: .ascii "portable asm\\n"
.equ length, .-message
"""),
            ("arm64-macos", "unified", """
.section __TEXT,__text
_start:
    mov x0, #1
    adrp x1, message@PAGE
    add x1, x1, message@PAGEOFF
    mov x2, #length
    mov x16, #4
    svc #0x80
    cmp x0, #length
    cset w0, ne
    mov x16, #1
    svc #0x80
.section __TEXT,__const
message: .ascii "portable asm\\n"
.equ length, .-message
"""),
            ("aarch64-windows-msvc", "armasm", """
        AREA |.rdata|, DATA, READONLY, ALIGN=3
message DCB "portable asm", 10
messageEnd
length  EQU messageEnd-message
        AREA |.bss|, DATA, READWRITE, NOINIT, ALIGN=2
written SPACE 4
        AREA |.text|, CODE, ARM64
        IMPORT GetStdHandle
        IMPORT WriteFile
        IMPORT |ExitProcess|
        EXPORT |entry_point|
        MOV w0, #99
        BL |ExitProcess|
        ENTRY
|entry_point| PROC
        MOV w0, #-11
        BL GetStdHandle
        LDR x1, =message
        MOV x2, #length
        LDR x3, =written
        MOV x4, #0
        BL WriteFile
        LDR x9, =written
        LDR w9, [x9]
        CMP w9, #length
        CSET w0, NE
        BL |ExitProcess|
        ENDP
        END
"""),
        )
        validation = PROJECT / "validation"
        validation.mkdir(exist_ok=True)
        arm_host = platform.machine().lower() in ("arm64", "aarch64")
        native_program = {
            "darwin": "program" if arm_host else "program-intel",
            "linux": "program-linux-arm" if arm_host else "program-linux",
            "win32": "program.exe",
        }.get(sys.platform)
        with tempfile.TemporaryDirectory(dir=validation) as scratch:
            root = Path(scratch)
            for source_target, syntax, program in programs:
                with self.subTest(source_target=source_target):
                    source = root / (source_target + ".s")
                    source.write_text(program)
                    command = [BINARY, "asm", "-input-target", source_target,
                               f"-masm={syntax}", "-defsym=STARTING_VALUE=3", "-Omax", source]
                    for target, name, magic in (
                        ("arm64-macos", "program", b"\xcf\xfa\xed\xfe"),
                        ("x86_64-macos", "program-intel", b"\xcf\xfa\xed\xfe"),
                        ("x86_64-linux-musl", "program-linux", b"\x7fELF"),
                        ("aarch64-linux-musl", "program-linux-arm", b"\x7fELF"),
                        ("x86_64-windows-gnu", "program.exe", b"MZ"),
                        ("wasm32-wasi", "program.wasm", b"\0asm"),
                    ):
                        output = root / name
                        built = subprocess.run([*command, "-target", target, "-o", output],
                                               capture_output=True, text=True, timeout=40)
                        self.assertEqual(built.returncode, 0, built.stderr[:4000])
                        with output.open("rb") as image:
                            self.assertEqual(image.read(len(magic)), magic)
                    if native_program:
                        self.assertEqual(subprocess.check_output([root / native_program], timeout=10),
                                         b"portable asm\n")
            result = root / "translated.ll"
            translate = [BINARY, "asm", "-input-target", "arm64-macos", "-fasm-entry=_start",
                         "-mcpu=apple-m1", "-g", "-target", "arm64-macos",
                         root / "arm64-macos.s"]
            emit_ir = [*translate, "-S", "-emit-llvm", "-o", result]
            subprocess.run([*emit_ir, "-O0"], check=True, timeout=40)
            self.assertIn("optnone", result.read_text())
            subprocess.run([*emit_ir, "-Omax"], check=True, timeout=40)
            optimized = result.read_text()
            self.assertNotIn("optnone", optimized)
            self.assertIn("!DILocation", optimized)
            bitcode = root / "translated.bc"
            subprocess.run([*translate, "-c", "-emit-llvm", "-o", bitcode], check=True, timeout=40)
            self.assertIn(bitcode.read_bytes()[:4], (b"BC\xc0\xde", b"\xde\xc0\x17\x0b"))

            plan = [BINARY, "asm", "-input-target", "arm64-macos", "-target", "arm64-macos",
                    "-Omax", root / "arm64-macos.s", "-###"]
            for options, full_lto in (([], True), (["-fno-lto"], False), (["-flto=thin"], False),
                                      (["-c"], False),
                                      (["-O3"], False)):
                trace = subprocess.run([*plan, *options], capture_output=True, text=True,
                                       check=True, timeout=30).stderr
                self.assertEqual("-flto=full" in trace, full_lto, trace)

            wrong_entry = subprocess.run([BINARY, "asm", "-input-target", "arm64-macos",
                                          "-e", "_start", root / "arm64-macos.s", "-o", root / "bad"],
                                         capture_output=True, text=True, timeout=30)
            self.assertEqual(wrong_entry.returncode, 2)
            self.assertIn("-fasm-entry=_start", wrong_entry.stderr)

    @unittest.skipUnless(sys.platform == "darwin", "execute a native Darwin translation")
    def test_assembler_translates_linux_program_and_links_each_format(self):
        validation = PROJECT / "validation"
        validation.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=validation) as scratch:
            root = Path(scratch)
            source = root / "portable.s"
            source.write_text('''
.att_syntax prefix
.section .rodata
message: .ascii "embedded asm\\n"
.equ length, .-message
.bss
result: .zero 8
.text
.globl _start
_start:
    movl $3, %eax
    call twice
    pushq %rax
    popq %rbx
    cmpl $6, %ebx
    jne fail
    leaq result(%rip), %r8
    movq $4, (%r8)
    movl $2, %ecx
1:  incq (%r8)
    decl %ecx
    jne 1b
    cmpq $6, (%r8)
    jne fail
    leaq inline_alias(%rip), %r8
    cmpb $65, (%r8)
    jne fail
    cmpb $0, 1(%r8)
    jne fail
    leaq following(%rip), %r8
    cmpb $66, (%r8)
    jne fail
    movl $1, %eax
    movl $1, %edi
    leaq message(%rip), %rsi
    movl $length, %edx
    syscall
    cmpq $length, %rax
    jne fail
    xorl %edi, %edi
    jmp finish
fail:
    movl $91, %edi
finish:
    movl $60, %eax
    syscall
twice:
    imull $2, %eax, %eax
    retq
inline_alias:
inline_string: .asciz "A"
following: .ascii "B"
''')
            cases = (("arm64-macos", b"\xcf\xfa\xed\xfe"),
                     ("aarch64-linux-musl", b"\x7fELF"),
                     ("x86_64-windows-gnu", b"MZ"), ("wasm32-wasi", b"\0asm"))
            for target, magic in cases:
                with self.subTest(target=target):
                    output = root / (target + (".exe" if magic == b"MZ" else ""))
                    built = subprocess.run([BINARY, "asm", "--input-target=x86_64-linux-gnu",
                                            "-target", target, "-Omax", source, "-o", output],
                                           capture_output=True, text=True, timeout=40)
                    self.assertEqual(built.returncode, 0, built.stderr[:4000])
                    with output.open("rb") as image:
                        self.assertEqual(image.read(len(magic)), magic)
            self.assertEqual(subprocess.check_output([root / "arm64-macos"], timeout=10), b"embedded asm\n")
            reverse = root / "reverse-macos"
            subprocess.run([BINARY, "asm", "-input-target=x86_64-apple-macosx13.0",
                            "-target", "arm64-macos", "-o", reverse, "-"],
                           input=".section __TEXT,__text\n.globl _start\n_start:\n"
                                 "movq $0x2000001, %rax\nmovl $23, %edi\nsyscall\n",
                           text=True, check=True, timeout=30)
            self.assertEqual(subprocess.run([reverse], timeout=10).returncode, 23)
            error = subprocess.run([BINARY, "asm", "-input-target=x86_64-linux", "-"],
                                   input="unknown_instruction\n", capture_output=True, text=True, timeout=10)
            self.assertNotEqual(error.returncode, 0)
            self.assertIn("-:1:1: error: unsupported instruction", error.stderr)

    @unittest.skipUnless(sys.platform == "darwin", "embedded Darwin resources")
    def test_darwin_c_headers_and_linker_without_xcode_discovery(self):
        validation = PROJECT / "validation"
        validation.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=validation) as scratch:
            root = Path(scratch)
            source = root / "main.c"
            source.write_text('#include <stdio.h>\nint main(void) { return puts("embedded") < 0; }\n')
            environment = os.environ.copy()
            environment.pop("SDKROOT", None)
            environment.update(PATH="/nonexistent", DEVELOPER_DIR="/nonexistent")
            configured = subprocess.run([BINARY, "env"], env=environment, text=True,
                                        capture_output=True, timeout=180)
            self.assertIn("SDKROOT=/__llvm/targets/macos", configured.stdout)
            built = subprocess.run([BINARY, "cc", "-O3", "-Werror", "-Wall", "-Wextra",
                                    str(source), "-o", str(root / "app")], env=environment,
                                   text=True, capture_output=True, timeout=180)
            self.assertEqual(built.returncode, 0, built.stderr)
            self.assertEqual(subprocess.check_output([str(root / "app")], text=True), "embedded\n")
            for target_args in (["-compile-target", "aarch64-macos-gnu"],
                                ["-target", "arm64-macos"],
                                ["--target=arm64-macos15.0-gnu"]):
                with self.subTest(target_args=target_args):
                    built = subprocess.run([BINARY, "cc", *target_args, "-Werror=incompatible-sysroot",
                                            str(source), "-o", str(root / "app")], env=environment,
                                           capture_output=True, text=True, timeout=40)
                    self.assertEqual(built.returncode, 0, built.stderr)

    def test_compiler_end_of_options(self):
        validation = PROJECT / "validation"
        validation.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=validation) as scratch:
            root = Path(scratch)
            source = root / "main.c"
            source.write_text("#include <stddef.h>\nint main(void) { return 0; }\n")
            output = root / "app"
            result = subprocess.run([BINARY, "clang", "-o", str(output), "--", str(source)],
                                    text=True, capture_output=True, timeout=180)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(subprocess.run([str(output)], timeout=10).returncode, 0)

    @unittest.skipUnless(sys.platform == "darwin", "embedded cross-target C++ runtimes")
    def test_hosted_cxx_runtime_for_arm_linux_and_windows(self):
        validation = PROJECT / "validation"
        validation.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=validation) as scratch:
            root = Path(scratch)
            source = root / "runtime.cpp"
            source.write_text('#include <iostream>\n#include <stdexcept>\n#include <thread>\n'
                              'int main() { std::thread worker([] { try { throw std::runtime_error("ok"); }'
                              ' catch (const std::exception &error) { std::cout << error.what(); } });'
                              ' worker.join(); }\n')
            for target, output, magic, libraries in (
                ("aarch64-linux-musl", root / "runtime", b"\x7fELF", []),
                ("x86_64-windows-gnu", root / "runtime.exe", b"MZ", ["-lws2_32", "-ladvapi32"]),
            ):
                with self.subTest(target=target):
                    compiled = subprocess.run([BINARY, "c++", "-target", target, "-std=c++20",
                                               source, "-o", output, *libraries],
                                              capture_output=True, text=True, timeout=40)
                    self.assertEqual(compiled.returncode, 0, compiled.stderr)
                    self.assertTrue(output.read_bytes().startswith(magic))

    def test_renamed_binary_remains_a_dispatcher(self):
        validation = PROJECT / "validation"
        validation.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=validation) as scratch:
            renamed = Path(scratch) / "custom-compiler-suite"
            renamed.symlink_to(Path(BINARY).resolve())
            result = subprocess.run([str(renamed), "--version"], text=True,
                                    capture_output=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("LLVM-CLI", result.stdout)

    @unittest.skipUnless(sys.platform == "darwin", "Mach-O static linking limitation")
    def test_static_request_never_silently_links_system_runtime(self):
        validation = PROJECT / "validation"
        validation.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=validation) as scratch:
            source = Path(scratch) / "main.c"
            source.write_text("int main(void) { return 0; }\n")
            output = Path(scratch) / "app"
            result = subprocess.run([BINARY, "clang", "-static", str(source), "-o", str(output)],
                                    text=True, capture_output=True, timeout=30)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("refusing to produce a dynamically linked executable", result.stderr)
            self.assertFalse(output.exists())

    def test_windows_static_request_never_silently_imports_runtime(self):
        validation = PROJECT / "validation"
        validation.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=validation) as scratch:
            source = Path(scratch) / "main.c"
            source.write_text("int main(void) { return 0; }\n")
            output = Path(scratch) / "app.exe"
            result = subprocess.run(
                [BINARY, "clang", "-target", "x86_64-windows-gnu", "-static",
                 str(source), "-o", str(output)],
                text=True, capture_output=True, timeout=30)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("import-free Windows executable", result.stderr)
            self.assertFalse(output.exists())

    @unittest.skipUnless(sys.platform == "darwin", "macOS static C++ runtime")
    def test_native_static_cpp_filesystem(self):
        validation = PROJECT / "validation"
        validation.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=validation) as scratch:
            root = Path(scratch)
            source = root / "filesystem.cpp"
            source.write_text(
                '#include <filesystem>\n#include <iostream>\n'
                '#if __cplusplus != 201703L\n#error expected C++17 default\n#endif\n'
                'int main() { std::cout << std::filesystem::current_path().string(); }\n')
            output = root / "filesystem"
            built = subprocess.run([BINARY, "clang++", str(source), "-o", str(output)],
                                   text=True, capture_output=True, timeout=180)
            self.assertEqual(built.returncode, 0, built.stderr)
            result = subprocess.run([str(output)], cwd=root, text=True,
                                    capture_output=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(Path(result.stdout).resolve(), root.resolve())
            dependencies = subprocess.check_output(["otool", "-L", str(output)], text=True)
            self.assertNotIn("libc++", dependencies)
            self.assertNotIn("libunwind", dependencies)

    @unittest.skipUnless(sys.platform == "darwin", "macOS cross C++ runtime")
    def test_x86_macos_cpp_uses_embedded_runtime(self):
        validation = PROJECT / "validation"
        validation.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=validation) as scratch:
            root = Path(scratch)
            source = root / "main.cpp"
            source.write_text('#include <iostream>\nint main() { std::cout << "cross"; }\n')
            output = root / "app"
            environment = os.environ.copy()
            environment.pop("SDKROOT", None)
            environment.update(PATH="/nonexistent", DEVELOPER_DIR="/nonexistent")
            built = subprocess.run([BINARY, "c++", "-target", "x86_64-macos",
                                    "-Werror", str(source), "-o", str(output)],
                                   env=environment, text=True, capture_output=True, timeout=180)
            self.assertEqual(built.returncode, 0, built.stderr)
            with output.open("rb") as image:
                self.assertEqual(struct.unpack("<II", image.read(8)), (0xFEEDFACF, 0x01000007))
            dependencies = subprocess.check_output(["otool", "-L", str(output)], text=True)
            self.assertNotIn("libc++", dependencies)
            self.assertIn("/usr/lib/libSystem.B.dylib", dependencies)

    def test_direct_clang_incremental_reuses_unchanged_objects(self):
        validation = PROJECT / "validation"
        validation.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=validation) as scratch:
            root = Path(scratch)
            header = root / "answer.h"
            source = root / "main.c"
            header.write_text("#define ANSWER 42\n")
            source.write_text('#include "answer.h"\nint main(void) { return ANSWER - 42; }\n')
            command = [BINARY, "clang", "-incremental", "-build-dir",
                       str(root / "objects"), "-I", str(root), str(source),
                       "-O2", "-o", str(root / "app")]
            first = subprocess.run(command, text=True, capture_output=True,
                                   timeout=180)
            self.assertEqual(first.returncode, 0, first.stderr)
            self.assertIn("build: compile", first.stdout)
            self.assertEqual(subprocess.run([str(root / "app")], timeout=5).returncode, 0)

            second = subprocess.run(command, text=True, capture_output=True,
                                    timeout=180)
            self.assertEqual(second.returncode, 0, second.stderr)
            self.assertNotIn("build: compile", second.stdout)
            self.assertIn("build: up to date", second.stdout)

            header.write_text("#define ANSWER 43\n")
            third = subprocess.run(command, text=True, capture_output=True,
                                   timeout=180)
            self.assertEqual(third.returncode, 0, third.stderr)
            self.assertIn("build: compile", third.stdout)
            self.assertEqual(subprocess.run([str(root / "app")], timeout=5).returncode, 1)

    def test_direct_clang_incremental_object(self):
        validation = PROJECT / "validation"
        validation.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=validation) as scratch:
            root = Path(scratch)
            source = root / "main.c"
            source.write_text("int answer(void) { return 42; }\n")
            command = [BINARY, "clang", "-incremental", "-build-dir",
                       str(root / "objects"), "-c", str(source), "-o",
                       str(root / "main.o")]
            first = subprocess.run(command, text=True, capture_output=True,
                                   timeout=180)
            self.assertEqual(first.returncode, 0, first.stderr)
            self.assertTrue((root / "main.o").is_file())
            second = subprocess.run(command, text=True, capture_output=True,
                                    timeout=180)
            self.assertEqual(second.returncode, 0, second.stderr)
            self.assertIn("build: unchanged", second.stdout)

    def test_only_changed_header_dependents_recompile(self):
        validation = PROJECT / "validation"
        validation.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=validation) as scratch:
            root = Path(scratch)
            main = root / "main.cpp"
            helper = root / "helper.cpp"
            header = root / "message.hpp"
            main.write_text("int answer();\nint main() { return answer() - 42; }\n")
            helper.write_text('#include "message.hpp"\nint answer() { return value; }\n')
            header.write_text("constexpr int value = 42;\n")
            command = [BINARY, "build", "-build-dir", str(root / "build"),
                       "-o", str(root / "app"), str(main), str(helper)]

            first = subprocess.run(command, text=True, capture_output=True,
                                   timeout=180)
            self.assertEqual(first.returncode, 0, first.stderr)
            self.assertEqual(first.stdout.count("build: compile"), 2)
            self.assertEqual(subprocess.run([str(root / "app")], timeout=5).returncode, 0)

            second = subprocess.run(command, text=True, capture_output=True,
                                    timeout=180)
            self.assertEqual(second.returncode, 0, second.stderr)
            self.assertNotIn("build: compile", second.stdout)
            self.assertIn("build: up to date", second.stdout)

            header.write_text("constexpr int value = 43;\n")
            third = subprocess.run(command, text=True, capture_output=True,
                                   timeout=180)
            self.assertEqual(third.returncode, 0, third.stderr)
            self.assertIn(f"build: compile {helper}", third.stdout)
            self.assertNotIn(f"build: compile {main}", third.stdout)
            self.assertIn("build: link", third.stdout)
            self.assertEqual(subprocess.run([str(root / "app")], timeout=5).returncode, 1)

    def test_common_triple_uses_embedded_musl_runtime(self):
        validation = PROJECT / "validation"
        validation.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=validation) as scratch:
            output = Path(scratch) / "linux-app"
            result = subprocess.run(
                [BINARY, "cc", "-target", "x86_64-unknown-linux-musl",
                 str(PROJECT / "tests/smoke.c"), "-o", str(output)],
                text=True, capture_output=True, timeout=180,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(output.read_bytes()[:4], b"\x7fELF")


if __name__ == "__main__":
    unittest.main()
