//===- FirrtlLocations.cpp - Source locations of FIRRTL statements --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "FirrtlLocations.h"

#include "circt/Dialect/FIRRTL/FIRRTLOps.h"

#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/Location.h"

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringSet.h"

#include <algorithm>

using namespace circt;
using namespace circt::firrtl;
using namespace circt::firrtl_lsp;

namespace {

/// Builds the statements of one module.
struct ModuleBuilder {
  // Op handles are cheap value types whose accessors are not const.
  mutable FModuleOp op;
  llvm::StringRef firFile;
  Module &module;

  /// The static path `value` refers to, with the index values of dynamic
  /// accesses on the way; false if `value` is not a reference (an expression,
  /// a constant).
  bool resolve(mlir::Value value, Ref &ref,
               llvm::SmallVectorImpl<mlir::Value> &indices) const {
    // Path components from the leaf up.
    llvm::SmallVector<std::string, 4> parts;
    mlir::Value v = value;
    for (;;) {
      if (auto arg = llvm::dyn_cast<mlir::BlockArgument>(v)) {
        if (arg.getOwner()->getParentOp() != op)
          return false;
        parts.push_back(op.getPortName(arg.getArgNumber()).str());
        break;
      }
      auto *def = v.getDefiningOp();
      if (!def)
        return false;
      if (auto field = llvm::dyn_cast<SubfieldOp>(def)) {
        parts.push_back(field.getFieldName().str());
        v = field.getInput();
      } else if (auto index = llvm::dyn_cast<SubindexOp>(def)) {
        parts.push_back(std::to_string(index.getIndex()));
        v = index.getInput();
      } else if (auto access = llvm::dyn_cast<SubaccessOp>(def)) {
        // Past a dynamic index there is no single signal: the reference
        // stands for the enclosing aggregate.
        parts.clear();
        indices.push_back(access.getIndex());
        v = access.getInput();
      } else if (auto inst = llvm::dyn_cast<InstanceOp>(def)) {
        auto result = llvm::cast<mlir::OpResult>(v);
        parts.push_back(inst.getPortName(result.getResultNumber()).str());
        ref.instance = inst.getName().str();
        break;
      } else if (auto named = llvm::dyn_cast<FNamableOp>(def)) {
        parts.push_back(named.getName().str());
        break;
      } else {
        return false;
      }
    }
    std::string signal;
    for (auto &part : llvm::reverse(parts)) {
      if (!signal.empty())
        signal += '_';
      signal += part;
    }
    ref.signal = std::move(signal);
    return true;
  }

  /// The references an expression reads.
  void collectReads(mlir::Value value, std::vector<Ref> &out,
                    llvm::DenseSet<mlir::Value> &seen) const {
    if (!seen.insert(value).second)
      return;
    Ref ref;
    llvm::SmallVector<mlir::Value, 1> indices;
    if (resolve(value, ref, indices)) {
      out.push_back(std::move(ref));
      for (auto index : indices)
        collectReads(index, out, seen);
      return;
    }
    if (auto *def = value.getDefiningOp())
      for (auto operand : def->getOperands())
        collectReads(operand, out, seen);
  }

  std::vector<Ref> reads(llvm::ArrayRef<mlir::Value> values) const {
    std::vector<Ref> out;
    llvm::DenseSet<mlir::Value> seen;
    for (auto value : values)
      collectReads(value, out, seen);
    return out;
  }

  /// The source locators of an operation; the locations the parser makes up
  /// in the FIRRTL file itself are left out.
  std::vector<SourceLocation> locations(mlir::Operation *op) const {
    std::vector<SourceLocation> out;
    op->getLoc()->walk([&](mlir::Location loc) {
      if (auto file = llvm::dyn_cast<mlir::FileLineColLoc>(loc)) {
        auto name = file.getFilename().getValue();
        if (name != firFile)
          out.push_back({name.str(), file.getLine(), file.getColumn()});
      }
      return mlir::WalkResult::advance();
    });
    return out;
  }

  void add(mlir::Operation *op, std::vector<Ref> writes,
           std::vector<Ref> reads) {
    auto locs = locations(op);
    if (locs.empty())
      return;
    module.statements.push_back(
        {std::move(writes), std::move(reads), std::move(locs)});
  }

  void build() {
    op.walk([&](mlir::Operation *child) {
      if (auto node = llvm::dyn_cast<NodeOp>(child)) {
        auto r = reads({node.getInput()});
        module.nodeReads[node.getName()] = r;
        add(child, {Ref{std::nullopt, node.getName().str()}}, std::move(r));
      } else if (auto wire = llvm::dyn_cast<WireOp>(child)) {
        add(child, {Ref{std::nullopt, wire.getName().str()}}, {});
      } else if (auto reg = llvm::dyn_cast<RegOp>(child)) {
        add(child, {Ref{std::nullopt, reg.getName().str()}}, {});
      } else if (auto reg = llvm::dyn_cast<RegResetOp>(child)) {
        // The clock, reset and reset value feed the register.
        add(child, {Ref{std::nullopt, reg.getName().str()}},
            reads({reg.getClockVal(), reg.getResetSignal(),
                   reg.getResetValue()}));
      } else if (auto connect = llvm::dyn_cast<FConnectLike>(child)) {
        // `invalidate x` only says that x has no value.
        if (connect.getSrc().getDefiningOp<InvalidValueOp>())
          return;
        std::vector<Ref> writes;
        Ref dest;
        llvm::SmallVector<mlir::Value, 1> indices;
        if (resolve(connect.getDest(), dest, indices))
          writes.push_back(std::move(dest));
        // An index on the left (`connect r[addr], d`) is read, not written.
        llvm::SmallVector<mlir::Value, 2> readValues(indices.begin(),
                                                     indices.end());
        readValues.push_back(connect.getSrc());
        add(child, std::move(writes), reads(readValues));
      } else if (auto when = llvm::dyn_cast<WhenOp>(child)) {
        add(child, {}, reads({when.getCondition()}));
      }
    });
  }
};

llvm::SmallVector<llvm::StringRef> splitPath(llvm::StringRef path) {
  llvm::SmallVector<llvm::StringRef> parts;
  path.split(parts, '/', -1, false);
  llvm::SmallVector<llvm::StringRef> out;
  for (auto part : parts) {
    llvm::SmallVector<llvm::StringRef> pieces;
    part.split(pieces, '\\', -1, false);
    for (auto piece : pieces)
      if (piece != ".")
        out.push_back(piece);
  }
  return out;
}

unsigned commonSuffix(llvm::ArrayRef<llvm::StringRef> a,
                      llvm::ArrayRef<llvm::StringRef> b) {
  unsigned n = 0;
  while (n < a.size() && n < b.size() &&
         a[a.size() - 1 - n] == b[b.size() - 1 - n])
    ++n;
  return n;
}

llvm::json::Object refJSON(llvm::StringRef module, const Ref &ref,
                           llvm::StringRef role) {
  llvm::json::Object out{
      {"module", module}, {"signal", ref.signal}, {"role", role}};
  if (ref.instance)
    out["instance"] = *ref.instance;
  return out;
}

} // namespace

void FirrtlLocations::add(mlir::ModuleOp circuit, llvm::StringRef firFile) {
  circuit.walk([&](FModuleOp op) {
    // A module of the same name can appear once only; keep the last one.
    auto &module = modules[op.getModuleName()];
    module = Module{op.getModuleName().str(), {}, {}};
    ModuleBuilder{op, firFile, module}.build();
  });
}

std::vector<Ref> FirrtlLocations::expandReads(const Module &module,
                                              const std::vector<Ref> &reads,
                                              unsigned depth) const {
  std::vector<Ref> out;
  for (auto &ref : reads) {
    out.push_back(ref);
    // Compiler temporaries (`_T`, `_view__x_T`). Named nodes are user
    // `val`s: reading one is not reading what it was computed from.
    if (ref.instance || !llvm::StringRef(ref.signal).starts_with("_") ||
        depth >= 8)
      continue;
    auto it = module.nodeReads.find(ref.signal);
    if (it == module.nodeReads.end())
      continue;
    auto inner = expandReads(module, it->second, depth + 1);
    out.insert(out.end(), inner.begin(), inner.end());
  }
  return out;
}

llvm::json::Array
FirrtlLocations::locationsOf(llvm::StringRef moduleName, llvm::StringRef signal,
                             std::optional<llvm::StringRef> instance) const {
  llvm::json::Array out;
  auto it = modules.find(moduleName);
  if (it == modules.end())
    return out;
  auto &module = it->second;
  auto sameInstance = [&](const Ref &ref) {
    return ref.instance.has_value() == instance.has_value() &&
           (!instance || *ref.instance == *instance);
  };
  auto exact = [&](const Ref &ref) {
    return sameInstance(ref) && ref.signal == signal;
  };
  auto containing = [&](const Ref &ref) {
    return sameInstance(ref) && signal.starts_with(ref.signal + "_");
  };
  auto search = [&](auto &&matches) {
    llvm::json::Array found;
    llvm::StringSet<> seen;
    for (auto &statement : module.statements) {
      llvm::StringRef role;
      if (llvm::any_of(statement.writes, matches))
        role = "driven";
      else if (llvm::any_of(expandReads(module, statement.reads), matches))
        role = "used";
      else
        continue;
      for (auto &loc : statement.locations) {
        auto key = (role + ":" + loc.file + ":" + llvm::Twine(loc.line)).str();
        if (!seen.insert(key).second)
          continue;
        found.push_back(llvm::json::Object{{"file", loc.file},
                                           {"line", int64_t(loc.line)},
                                           {"column", int64_t(loc.column)},
                                           {"role", role}});
      }
    }
    return found;
  };
  out = search(exact);
  if (out.empty())
    out = search(containing);
  return out;
}

llvm::json::Array FirrtlLocations::signalsAt(llvm::StringRef file,
                                             unsigned line) const {
  auto query = splitPath(file);
  unsigned best = 0;
  llvm::json::Array out;
  for (auto &entry : modules) {
    auto &module = entry.getValue();
    for (auto &statement : module.statements) {
      for (auto &loc : statement.locations) {
        if (loc.line != line)
          continue;
        unsigned score = commonSuffix(query, splitPath(loc.file));
        if (score == 0 || score < best)
          continue;
        if (score > best) {
          best = score;
          out.clear();
        }
        for (auto &ref : statement.writes)
          out.push_back(refJSON(module.name, ref, "driven"));
        for (auto &ref : expandReads(module, statement.reads))
          out.push_back(refJSON(module.name, ref, "used"));
      }
    }
  }
  return out;
}
