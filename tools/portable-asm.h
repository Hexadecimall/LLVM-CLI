#pragma once

#include <iosfwd>
#include <span>
#include <string>
#include <string_view>

enum class AssemblyISA { X86_64, AArch64 };
enum class AssemblyOS { Linux, Darwin, Windows };
enum class AssemblySyntax { Auto, Intel, ATT, MASM, Unified, ARMASM };

struct AssemblySource {
  AssemblyISA ISA;
  AssemblyOS OS;
  AssemblySyntax Syntax = AssemblySyntax::Auto;
  std::string_view Entry;
  std::span<const std::string_view> Defines;
  bool DebugLines = false;
};

// Lower assembly and its supported OS operations into a Clang translation unit.
bool lowerPortableAssembly(std::istream &input, std::string_view filename,
                           const AssemblySource &configuration, std::string &source,
                           std::ostream &diagnostics);
