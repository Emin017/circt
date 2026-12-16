//===- VerilogConnectivity.h - Signal connectivity of a module ------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Collects, for one elaborated module body, which signals each assignment
// reads and writes, the conditions it is guarded by, and how child instances
// are connected. Clients combine this per-module information into driver and
// load queries across the hierarchy.
//
//===----------------------------------------------------------------------===//

#ifndef LIB_CIRCT_TOOLS_CIRCT_VERILOG_LSP_SERVER_VERILOGCONNECTIVITY_H_
#define LIB_CIRCT_TOOLS_CIRCT_VERILOG_LSP_SERVER_VERILOGCONNECTIVITY_H_

#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/LSP/Protocol.h"

namespace slang {
class SourceRange;
namespace ast {
class InstanceBodySymbol;
} // namespace ast
} // namespace slang

namespace circt {
namespace lsp {

/// Describe the connectivity of `body` as JSON:
///
///   { "module": name,
///     "ports": [{"name", "direction"}],
///     "declared": [name],
///     "statements": [{"lhs": [name], "rhs": [name], "conditions": [name],
///                     "procedural": bool, "location": Location}],
///     "instances": [{"name", "module", "location",
///                    "ports": [{"port", "direction", "signals": [name],
///                               "location"}]}] }
///
/// `initial` and `final` blocks are left out: they do not describe the
/// circuit's steady-state behavior (generators put randomized register
/// initialization there).
llvm::json::Value collectModuleConnectivity(
    const slang::ast::InstanceBodySymbol &body,
    llvm::function_ref<llvm::lsp::Location(slang::SourceRange)> toLocation);

} // namespace lsp
} // namespace circt

#endif // LIB_CIRCT_TOOLS_CIRCT_VERILOG_LSP_SERVER_VERILOGCONNECTIVITY_H_
