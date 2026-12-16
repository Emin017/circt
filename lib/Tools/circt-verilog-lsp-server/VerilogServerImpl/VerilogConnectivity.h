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
// ModuleDriverIndex answers the narrower question of what drives one signal,
// with enough structure (expression trees, conditions, clocks) for a client
// holding signal values, such as a waveform viewer, to tell which driver is
// active.
//
//===----------------------------------------------------------------------===//

#ifndef LIB_CIRCT_TOOLS_CIRCT_VERILOG_LSP_SERVER_VERILOGCONNECTIVITY_H_
#define LIB_CIRCT_TOOLS_CIRCT_VERILOG_LSP_SERVER_VERILOGCONNECTIVITY_H_

#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/LSP/Protocol.h"

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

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

/// A `circt/signalDrivers` query on one module.
struct SignalDriversQuery {
  /// The signal whose drivers to describe.
  std::string signal;
  /// Instead of `signal`: the connection of port `second` of instance
  /// `first`, i.e. what drives an input port of a child.
  std::optional<std::pair<std::string, std::string>> instancePort;
  /// Definitions of names with these prefixes are followed, as a client is
  /// not expected to have their values (simulators do not trace generated
  /// `_` temporaries by default).
  std::vector<std::string> followPrefixes = {"_"};
  /// How many definitions deep to follow.
  unsigned followDepth = 16;
  /// Signal values (bits, most significant first, with x and z), e.g. from
  /// a waveform at some time. When given, the reply says which driver is
  /// active with these values.
  std::optional<llvm::StringMap<std::string>> values;
};

/// What drives each signal of one module, built once and queried per signal.
/// The index refers into the module's AST and must not outlive it.
///
/// A query on a signal yields
///
///   { "signal": {"name", "direction"?},
///     "drivers": [{"lhs": [name], "procedural": bool, "location": Location,
///                  "clock"?: [{"signal", "edge"}]}],
///     "childOutput"?: {"instance", "module", "port", "location"?},
///     "needs": [name], "childPorts": {name: {"instance", "port"}},
///     "evaluation"?: Evaluation }
///
/// and a query on an instance port yields
///
///   { "connection": {"instance", "module", "port", "direction",
///                    "location"?, "signal"?},
///     "needs": [name], "childPorts": {...}, "evaluation"?: Evaluation }
///
/// or null when the signal or port does not exist. `clock` lists the edges
/// of the enclosing procedural block's event control; `signal` of a
/// connection is set when it is a plain name.
///
/// `needs` lists the names whose values decide the drivers: those their
/// conditions and right-hand sides read, and, for names matching
/// `followPrefixes`, those their definitions read in turn. Names in
/// `childPorts` are driven by a child's output port; a client lacking their
/// values can pass the port's value instead.
///
/// With `values`, the expressions are evaluated by slang's constant
/// evaluator: names without a value are computed from their definitions
/// when followed, and are x otherwise. `Evaluation` is
///
///   { "holds": [true | false | null],          // per driver, signal only
///     "active"?: index,                         // signal only
///     "selected"?: {"names": [name], "name"?},  // the selected operand
///     "decisions": [{"name", "value"}],
///     "undecided"?: [{"name", "value"}] }
///
/// The active driver is the last one whose conditions hold, unless a later
/// one's are unknown. `selected` is the operand of its right-hand side that
/// the `?:` conditions select, with its name when it is a plain one;
/// `undecided` holds the values of a `?:` condition that is unknown. With no
/// active driver, `decisions` holds the values of all the conditions.
class ModuleDriverIndex {
public:
  explicit ModuleDriverIndex(const slang::ast::InstanceBodySymbol &body);
  ~ModuleDriverIndex();

  llvm::json::Value
  query(const SignalDriversQuery &query,
        llvm::function_ref<llvm::lsp::Location(slang::SourceRange)> toLocation)
      const;

  /// Implementation detail.
  struct Impl;

private:
  std::unique_ptr<Impl> impl;
};

} // namespace lsp
} // namespace circt

#endif // LIB_CIRCT_TOOLS_CIRCT_VERILOG_LSP_SERVER_VERILOGCONNECTIVITY_H_
