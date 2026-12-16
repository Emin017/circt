//===- FirrtlLocations.h - Source locations of FIRRTL statements ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Which source lines (the `@[...]` locators of a FIRRTL file) write or read
// which signals, in either direction. firtool drops the locator of a plain
// connection such as `connect alu.input.rs1, x @[EXU.scala 76:28]` when it
// lowers it to an instance operand, so neither the Verilog nor the debug info
// carry that line; the FIRRTL does.
//
// Signals are named the way firtool names the Verilog signal of a static
// path: `a.b[0]` is `a_b_0`. A dynamic index ends the path, and the names it
// uses count as read.
//
//===----------------------------------------------------------------------===//

#ifndef TOOLS_CIRCT_FIRRTL_LSP_SERVER_FIRRTLLOCATIONS_H
#define TOOLS_CIRCT_FIRRTL_LSP_SERVER_FIRRTLLOCATIONS_H

#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/JSON.h"

#include <optional>
#include <string>
#include <vector>

namespace mlir {
class ModuleOp;
} // namespace mlir

namespace circt {
namespace firrtl_lsp {

/// A signal of a module, or a port of one of its child instances.
struct Ref {
  /// The child instance, when the reference is `inst.port...`.
  std::optional<std::string> instance;
  /// The flattened name: `input.bits.rs1` is `input_bits_rs1`.
  std::string signal;
};

struct SourceLocation {
  std::string file;
  unsigned line = 0;
  unsigned column = 0;
};

/// A statement: a declaration, a connection, or a `when` condition.
struct Statement {
  std::vector<Ref> writes;
  std::vector<Ref> reads;
  std::vector<SourceLocation> locations;
};

struct Module {
  std::string name;
  std::vector<Statement> statements;
  /// Node name -> what the node reads, to look through compiler temporaries.
  llvm::StringMap<std::vector<Ref>> nodeReads;
};

/// The statements of the modules of one or more FIRRTL circuits.
class FirrtlLocations {
public:
  /// Adds the modules of a parsed circuit. Locations in `firFile`, which the
  /// parser gives statements without a locator, are left out.
  void add(mlir::ModuleOp circuit, llvm::StringRef firFile);

  /// Statements of `module` that write or read `signal`, or with `instance`,
  /// that port of that child instance:
  ///
  ///   [{"file", "line", "column", "role": "driven" | "used"}]
  ///
  /// Exact names are preferred. Without an exact match, a name that `signal`
  /// extends counts: an aggregate (`regs` for `regs_1`, written with a
  /// dynamic index) or a name firtool made unique (`xor` for `xor_0`). Reads
  /// through compiler temporaries (nodes whose name starts with `_`) count.
  llvm::json::Array locationsOf(llvm::StringRef module, llvm::StringRef signal,
                                std::optional<llvm::StringRef> instance) const;

  /// Signals that statements located at `line` of `file` write or read:
  ///
  ///   [{"module", "instance"?, "signal", "role"}]
  ///
  /// Files are matched on their longest common path suffix.
  llvm::json::Array signalsAt(llvm::StringRef file, unsigned line) const;

  size_t size() const { return modules.size(); }

private:
  /// `reads` and what the compiler temporaries among them read.
  std::vector<Ref> expandReads(const Module &module,
                               const std::vector<Ref> &reads,
                               unsigned depth = 0) const;

  llvm::StringMap<Module> modules;
};

} // namespace firrtl_lsp
} // namespace circt

#endif // TOOLS_CIRCT_FIRRTL_LSP_SERVER_FIRRTLLOCATIONS_H
