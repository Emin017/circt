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
// ModuleIndex answers narrower questions about one module: what drives a
// signal, with enough structure (conditions, clocks) for a client holding
// signal values, such as a waveform viewer, to tell which driver is active;
// and which source locations the generator's location comments give for its
// declarations and statements, in either direction.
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

/// How to describe source ranges of a module's document.
struct SourceMapper {
  /// The LSP location of a range.
  llvm::function_ref<llvm::lsp::Location(slang::SourceRange)> location;
  /// The source locations in the location comments on the lines of a range
  /// (see LocationComments.h), as [{"file", "line", "column"}].
  llvm::function_ref<llvm::json::Array(slang::SourceRange)> comments;
};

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

/// A source location query on a document: `circt/moduleSymbols`,
/// `circt/signalSources` or `circt/signalsAtSource` (see ModuleIndex).
struct SourceQuery {
  enum class Kind { ModuleSymbols, SignalSources, SignalsAtSource };
  Kind kind = Kind::ModuleSymbols;
  /// ModuleSymbols, SignalSources: the module; the document's first module
  /// if empty.
  std::string module;
  /// SignalSources: the signal, or with `instance`, the port of that child
  /// instance.
  std::string signal;
  std::optional<std::string> instance;
  /// SignalsAtSource: the source file (only its name is compared) and its
  /// 1-based line. Covers every module of the document.
  std::string file;
  unsigned line = 0;
  /// ModuleSymbols: the declarations to describe (see ModuleIndex::symbols);
  /// all of them if unset.
  std::optional<std::vector<std::string>> names;
};

/// What one module declares, drives and connects, built once and queried per
/// signal or source line. The index refers into the module's AST and must not
/// outlive it.
///
/// In the replies below, `sources` lists the source locations of an item's
/// location comments, as [{"file", "line", "column"}].
///
/// A `circt/signalDrivers` query on a signal yields
///
///   { "signal": {"name", "direction"?},
///     "drivers": [{"lhs": [name], "procedural": bool, "location": Location,
///                  "sources", "clock"?: [{"signal", "edge"}]}],
///     "childOutput"?: {"instance", "module", "port", "location"?,
///                      "sources"?},
///     "needs": [name], "childPorts": {name: {"instance", "port"}},
///     "evaluation"?: Evaluation }
///
/// and a query on an instance port yields
///
///   { "connection": {"instance", "module", "port", "direction",
///                    "location"?, "sources"?, "signal"?},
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
class ModuleIndex {
public:
  explicit ModuleIndex(const slang::ast::InstanceBodySymbol &body);
  ~ModuleIndex();

  /// A `circt/signalDrivers` query, as described above.
  llvm::json::Value query(const SignalDriversQuery &query,
                          const SourceMapper &mapper) const;

  /// The module's ports and other declarations:
  ///
  ///   { "module": name,
  ///     "ports": [{"name", "direction", "location", "sources"}],
  ///     "declarations": [{"name", "location", "sources"}] }
  ///
  /// With `names`, only the declarations of those names and of the names
  /// firtool makes from them to keep names unique or legal (`name_<n>`);
  /// a large module has too many to send them all.
  llvm::json::Value symbols(std::optional<llvm::ArrayRef<std::string>> names,
                            const SourceMapper &mapper) const;

  /// Where `signal` is assigned (`driven`), read (`used`) or connected to a
  /// child instance (`connected`). With `instance`, `signal` is a port of
  /// that child instance, and the answer is its connection here.
  ///
  ///   { "uses": [{"location", "role", "sources"}] }
  ///
  /// or null when the signal or instance does not exist.
  llvm::json::Value signalSources(llvm::StringRef signal,
                                  std::optional<llvm::StringRef> instance,
                                  const SourceMapper &mapper) const;

  /// Appends to `out` the signals that the statements and instance port
  /// connections whose location comments name `line` of a file named
  /// `fileName` (compared by file name, without directories) assign or
  /// read:
  ///
  ///   {"module", "instance"?, "signal", "role", "source"}
  ///
  /// `role` is `driven` for the target of a statement or the port of a
  /// connection, `used` for what they read; `source` is the matching
  /// location, for the client to compare the full path.
  void signalsAtSource(llvm::StringRef fileName, unsigned line,
                       const SourceMapper &mapper,
                       llvm::json::Array &out) const;

  /// Implementation detail.
  struct Impl;

private:
  std::unique_ptr<Impl> impl;
};

} // namespace lsp
} // namespace circt

#endif // LIB_CIRCT_TOOLS_CIRCT_VERILOG_LSP_SERVER_VERILOGCONNECTIVITY_H_
