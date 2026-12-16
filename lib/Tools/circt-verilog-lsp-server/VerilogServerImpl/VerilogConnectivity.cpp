//===- VerilogConnectivity.cpp - Signal connectivity of a module ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "VerilogConnectivity.h"

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/EvalContext.h"
#include "slang/ast/Expression.h"
#include "slang/ast/TimingControl.h"
#include "slang/ast/expressions/AssignmentExpressions.h"
#include "slang/ast/expressions/CallExpression.h"
#include "slang/ast/expressions/ConversionExpression.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/expressions/OperatorExpressions.h"
#include "slang/ast/statements/ConditionalStatements.h"
#include "slang/ast/statements/MiscStatements.h"
#include "slang/ast/symbols/BlockSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/Type.h"
#include "slang/syntax/AllSyntax.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/Path.h"

#include <mutex>
#include <optional>

using namespace circt::lsp;
namespace ast = slang::ast;

namespace {

using NameSet = llvm::SmallSetVector<llvm::StringRef, 4>;

llvm::StringRef toRef(std::string_view s) { return {s.data(), s.size()}; }

llvm::json::Array toJSON(const NameSet &names) {
  llvm::json::Array out;
  for (auto name : names)
    out.push_back(name.str());
  return out;
}

/// Collects the names of the values an expression refers to. An expression
/// slang could not fully bind, e.g. one with a hierarchical name into a
/// module missing from the compilation, still contributes the names in the
/// parts it did bind.
struct NameCollector
    : ast::ASTVisitor<NameCollector,
                      ast::VisitFlags::AllGood | ast::VisitFlags::Bad> {
  explicit NameCollector(NameSet &names) : names(names) {}
  NameSet &names;

  void handle(const ast::NamedValueExpression &named) {
    if (!named.symbol.name.empty())
      names.insert(toRef(named.symbol.name));
  }
  void handle(const ast::InvalidExpression &invalid) {
    if (invalid.child)
      invalid.child->visit(*this);
  }
};

/// Names of all values an expression refers to.
void collectNames(const ast::Expression &expr, NameSet &names) {
  NameCollector collector(names);
  expr.visit(collector);
}

/// Names written by the left-hand side of an assignment. Selects such as
/// `mem[addr]` write `mem`, not `addr`.
void collectTargets(const ast::Expression &lhs, NameSet &names) {
  if (auto *symbol = lhs.getSymbolReference(); symbol && !symbol->name.empty())
    names.insert(toRef(symbol->name));
  else
    collectNames(lhs, names);
}

llvm::StringRef edgeName(ast::EdgeKind edge) {
  switch (edge) {
  case ast::EdgeKind::PosEdge:
    return "posedge";
  case ast::EdgeKind::NegEdge:
    return "negedge";
  case ast::EdgeKind::BothEdges:
    return "edge";
  case ast::EdgeKind::None:
    break;
  }
  return "";
}

/// The edges of an event control such as `@(posedge clk or negedge rst)`.
void collectEdges(const ast::TimingControl &timing, llvm::json::Array &edges) {
  if (auto *list = timing.as_if<ast::EventListControl>()) {
    for (auto *event : list->events)
      collectEdges(*event, edges);
    return;
  }
  auto *signal = timing.as_if<ast::SignalEventControl>();
  if (!signal || signal->edge == ast::EdgeKind::None)
    return;
  auto *symbol = signal->expr.getSymbolReference();
  if (!symbol || symbol->name.empty())
    return;
  edges.push_back(llvm::json::Object{{"signal", toRef(symbol->name)},
                                     {"edge", edgeName(signal->edge)}});
}

llvm::StringRef directionName(ast::ArgumentDirection direction) {
  switch (direction) {
  case ast::ArgumentDirection::In:
    return "input";
  case ast::ArgumentDirection::Out:
    return "output";
  case ast::ArgumentDirection::InOut:
    return "inout";
  case ast::ArgumentDirection::Ref:
    return "ref";
  }
  return "inout";
}

/// The expression connected to a port. slang wraps the signal connected to an
/// output port in an assignment from the port.
const ast::Expression &connectedExpr(const ast::Expression &expr) {
  if (auto *assign = expr.as_if<ast::AssignmentExpression>();
      assign && assign->isLValueArg())
    return assign->left();
  return expr;
}

/// The signal an expression names, looking through implicit conversions;
/// empty if the expression is anything else.
llvm::StringRef plainName(const ast::Expression &expr) {
  const ast::Expression *e = &expr;
  while (auto *conv = e->as_if<ast::ConversionExpression>()) {
    if (!conv->isImplicit())
      break;
    e = &conv->operand();
  }
  if (auto *named = e->as_if<ast::NamedValueExpression>())
    return toRef(named->symbol.name);
  return {};
}

/// The statement or declaration containing `node`: the generator's location
/// comments end its lines. `fallback` without one.
slang::SourceRange enclosingStatement(const slang::syntax::SyntaxNode *node,
                                      slang::SourceRange fallback) {
  using slang::syntax::SyntaxKind;
  // An expression statement or declaration is at most a few levels up (a
  // declarator sits in a list in its declaration).
  for (unsigned i = 0; node && i < 4; ++i, node = node->parent) {
    switch (node->kind) {
    case SyntaxKind::ExpressionStatement:
    case SyntaxKind::ContinuousAssign:
    case SyntaxKind::DataDeclaration:
    case SyntaxKind::NetDeclaration:
      return node->sourceRange();
    default:
      break;
    }
  }
  return fallback;
}

/// The range of a symbol's name.
slang::SourceRange nameRange(const ast::Symbol &symbol) {
  return {symbol.location,
          symbol.location + std::max<size_t>(symbol.name.size(), 1)};
}

//===----------------------------------------------------------------------===//
// Records of a module's assignments and connections
//===----------------------------------------------------------------------===//

/// An enclosing condition of a procedural statement: an arm of an `if`, or an
/// item group of a `case` (`item == -1` for the default arm).
struct GuardRecord {
  const ast::ConditionalStatement *ifStmt = nullptr;
  bool taken = true;
  const ast::CaseStatement *caseStmt = nullptr;
  int item = -1;
};

/// An assignment, a continuous assignment, or a declaration with an
/// initializer (`lhs` is null then).
struct AssignmentRecord {
  NameSet targets;
  const ast::Expression *lhs = nullptr;
  const ast::Expression *rhs = nullptr;
  slang::SourceRange range;
  /// The whole statement or declaration, whose lines carry its location
  /// comments.
  slang::SourceRange statementRange;
  bool procedural = false;
  llvm::SmallVector<GuardRecord, 2> guards;
  /// The event control of the enclosing procedural block, if any.
  const ast::TimingControl *timing = nullptr;
};

struct PortConnectionRecord {
  llvm::StringRef port;
  ast::ArgumentDirection direction;
  const ast::Expression *expr = nullptr;
};

struct InstanceRecord {
  llvm::StringRef name;
  llvm::StringRef module;
  slang::SourceRange range;
  llvm::SmallVector<PortConnectionRecord, 8> ports;
};

struct PortRecord {
  llvm::StringRef name;
  ast::ArgumentDirection direction;
  slang::SourceRange range;
};

struct ModuleRecords {
  llvm::SmallVector<PortRecord> ports;
  NameSet declared;
  /// The symbol expressions refer to for each declared name.
  llvm::StringMap<const ast::ValueSymbol *> symbols;
  std::vector<AssignmentRecord> assignments;
  std::vector<InstanceRecord> instances;
};

struct RecordCollector
    : ast::ASTVisitor<RecordCollector, ast::VisitFlags::AllGood> {
  explicit RecordCollector(ModuleRecords &records) : records(records) {}

  ModuleRecords &records;
  /// Whether the visit is inside an `always` block.
  bool procedural = false;
  /// The `if`/`case` arms enclosing the current statement.
  llvm::SmallVector<GuardRecord, 4> guards;
  /// The event control of the current procedural block.
  const ast::TimingControl *timing = nullptr;

  void declare(llvm::StringRef name, const ast::ValueSymbol *symbol) {
    records.declared.insert(name);
    if (symbol)
      records.symbols[name] = symbol;
  }

  void addAssignment(const ast::Expression &lhs, const ast::Expression *rhs,
                     slang::SourceRange range,
                     const slang::syntax::SyntaxNode *syntax) {
    AssignmentRecord record;
    collectTargets(lhs, record.targets);
    record.lhs = &lhs;
    record.rhs = rhs;
    record.range = range;
    record.statementRange = enclosingStatement(syntax, range);
    record.procedural = procedural;
    record.guards.assign(guards.begin(), guards.end());
    record.timing = procedural ? timing : nullptr;
    records.assignments.push_back(std::move(record));
  }

  /// Declarations, including `wire x = expr;` initializers, which drive `x`
  /// like a continuous assignment.
  template <typename T>
  void visitDeclaration(const T &symbol, bool isProcedural) {
    if (symbol.name.empty())
      return;
    declare(toRef(symbol.name), &symbol);
    if (auto *init = symbol.getInitializer()) {
      AssignmentRecord record;
      record.targets.insert(toRef(symbol.name));
      record.rhs = init;
      record.range = nameRange(symbol);
      record.statementRange =
          enclosingStatement(symbol.getSyntax(), record.range);
      record.procedural = isProcedural;
      record.timing = isProcedural ? timing : nullptr;
      records.assignments.push_back(std::move(record));
    }
  }

  void visit(const ast::NetSymbol &net) { visitDeclaration(net, false); }
  void visit(const ast::VariableSymbol &var) {
    // Variables declared inside procedural blocks belong to a block scope
    // visited apart from the block body; their automatic lifetime gives them
    // away.
    visitDeclaration(var, procedural ||
                              var.lifetime == ast::VariableLifetime::Automatic);
  }

  void visit(const ast::ContinuousAssignSymbol &assign) {
    if (auto *expr = assign.getAssignment().as_if<ast::AssignmentExpression>())
      addAssignment(expr->left(), &expr->right(), expr->sourceRange,
                    assign.getSyntax());
  }

  void visit(const ast::ProceduralBlockSymbol &block) {
    if (block.procedureKind == ast::ProceduralBlockKind::Initial ||
        block.procedureKind == ast::ProceduralBlockKind::Final)
      return;
    bool wasProcedural = procedural;
    auto *outerTiming = timing;
    procedural = true;
    auto &body = block.getBody();
    auto *timed = body.as_if<ast::TimedStatement>();
    timing = timed ? &timed->timing : nullptr;
    body.visit(*this);
    timing = outerTiming;
    procedural = wasProcedural;
  }

  void visit(const ast::ConditionalStatement &stmt) {
    guards.push_back({&stmt, true});
    stmt.ifTrue.visit(*this);
    if (stmt.ifFalse) {
      guards.back().taken = false;
      stmt.ifFalse->visit(*this);
    }
    guards.pop_back();
  }

  void visit(const ast::CaseStatement &stmt) {
    for (auto [i, item] : llvm::enumerate(stmt.items)) {
      guards.push_back({nullptr, true, &stmt, int(i)});
      item.stmt->visit(*this);
      guards.pop_back();
    }
    if (stmt.defaultCase) {
      guards.push_back({nullptr, true, &stmt, -1});
      stmt.defaultCase->visit(*this);
      guards.pop_back();
    }
  }

  void visit(const ast::AssignmentExpression &expr) {
    // Assignments outside procedural code are continuous assignments and port
    // connections, which are handled by their enclosing symbols.
    if (procedural)
      addAssignment(expr.left(), &expr.right(), expr.sourceRange, expr.syntax);
  }

  /// Child instances: record how each port is connected, without descending
  /// into the child's body, which is a separate module.
  void visit(const ast::InstanceSymbol &inst) {
    InstanceRecord record;
    record.name = toRef(inst.name);
    record.module = toRef(inst.getDefinition().name);
    record.range =
        slang::SourceRange(inst.location, inst.location + inst.name.size());
    for (auto *conn : inst.getPortConnections()) {
      auto *port = conn->port.as_if<ast::PortSymbol>();
      if (!port)
        continue;
      record.ports.push_back(
          {toRef(port->name), port->direction, conn->getExpression()});
    }
    records.instances.push_back(std::move(record));
  }

  template <typename T>
  void visit(const T &node) {
    visitDefault(node);
  }

  template <typename T>
  void visitInvalid(const T &) {}
};

ModuleRecords collectRecords(const ast::InstanceBodySymbol &body) {
  ModuleRecords records;
  RecordCollector collector(records);
  for (auto *symbol : body.getPortList()) {
    auto *port = symbol->as_if<ast::PortSymbol>();
    if (!port || port->name.empty())
      continue;
    records.ports.push_back(
        {toRef(port->name), port->direction, nameRange(*port)});
    collector.declare(toRef(port->name),
                      port->internalSymbol
                          ? port->internalSymbol->as_if<ast::ValueSymbol>()
                          : nullptr);
  }
  for (auto &member : body.members())
    member.visit(collector);
  return records;
}

/// Names read by the conditions of a guard: for a `case`, the selector and
/// all item expressions.
void collectGuardNames(const GuardRecord &guard, NameSet &names) {
  if (guard.ifStmt) {
    for (auto &cond : guard.ifStmt->conditions)
      collectNames(*cond.expr, names);
    return;
  }
  collectNames(guard.caseStmt->expr, names);
  for (auto &item : guard.caseStmt->items)
    for (auto *expr : item.expressions)
      collectNames(*expr, names);
}

/// Names an assignment reads: its right-hand side, and index expressions on
/// its left (`mem[addr] <= x` reads `addr`).
void collectSources(const AssignmentRecord &record, NameSet &names) {
  if (record.rhs)
    collectNames(*record.rhs, names);
  if (!record.lhs)
    return;
  NameSet lhsNames;
  collectNames(*record.lhs, lhsNames);
  for (auto name : lhsNames)
    if (!record.targets.contains(name))
      names.insert(name);
}

struct LocationConverter {
  llvm::function_ref<llvm::lsp::Location(slang::SourceRange)> lspLocation;

  llvm::json::Value operator()(slang::SourceRange range) const {
    auto location = lspLocation(range);
    return llvm::json::Object{{"uri", location.uri.uri().str()},
                              {"range", location.range}};
  }
};

} // namespace

//===----------------------------------------------------------------------===//
// Module connectivity
//===----------------------------------------------------------------------===//

llvm::json::Value circt::lsp::collectModuleConnectivity(
    const ast::InstanceBodySymbol &body,
    llvm::function_ref<llvm::lsp::Location(slang::SourceRange)> lspLocation) {
  LocationConverter toLocation{lspLocation};
  auto records = collectRecords(body);

  llvm::json::Array ports;
  for (auto &port : records.ports)
    ports.push_back(llvm::json::Object{
        {"name", port.name}, {"direction", directionName(port.direction)}});

  llvm::json::Array statements;
  for (auto &record : records.assignments) {
    NameSet sources, conditions;
    collectSources(record, sources);
    for (auto &guard : record.guards)
      collectGuardNames(guard, conditions);
    statements.push_back(llvm::json::Object{
        {"lhs", toJSON(record.targets)},
        {"rhs", toJSON(sources)},
        {"conditions", toJSON(conditions)},
        {"procedural", record.procedural},
        {"location", toLocation(record.range)},
    });
  }

  llvm::json::Array instances;
  for (auto &inst : records.instances) {
    llvm::json::Array instPorts;
    for (auto &port : inst.ports) {
      NameSet signals;
      llvm::json::Object entry{{"port", port.port},
                               {"direction", directionName(port.direction)}};
      if (port.expr) {
        collectNames(*port.expr, signals);
        if (port.expr->sourceRange.start().valid())
          entry["location"] = toLocation(port.expr->sourceRange);
      }
      entry["signals"] = toJSON(signals);
      instPorts.push_back(std::move(entry));
    }
    instances.push_back(llvm::json::Object{
        {"name", inst.name},
        {"module", inst.module},
        {"location", toLocation(inst.range)},
        {"ports", std::move(instPorts)},
    });
  }

  return llvm::json::Object{
      {"module", toRef(body.name)},
      {"ports", std::move(ports)},
      {"declared", toJSON(records.declared)},
      {"statements", std::move(statements)},
      {"instances", std::move(instances)},
  };
}

//===----------------------------------------------------------------------===//

//===----------------------------------------------------------------------===//
// Signal drivers
//===----------------------------------------------------------------------===//

namespace {

/// The symbols an expression refers to.
void collectSymbols(const ast::Expression &expr,
                    llvm::SmallSetVector<const ast::ValueSymbol *, 4> &out) {
  expr.visit(
      ast::makeVisitor([&](auto &, const ast::NamedValueExpression &named) {
        if (!named.symbol.name.empty())
          out.insert(&named.symbol);
      }));
}

/// The expression without implicit conversions and `$signed`/`$unsigned`.
const ast::Expression &stripConversions(const ast::Expression &expr) {
  const ast::Expression *e = &expr;
  for (;;) {
    if (auto *conv = e->as_if<ast::ConversionExpression>()) {
      e = &conv->operand();
      continue;
    }
    if (auto *call = e->as_if<ast::CallExpression>();
        call && call->isSystemCall() && call->arguments().size() == 1 &&
        (call->getSubroutineName() == "$signed" ||
         call->getSubroutineName() == "$unsigned")) {
      e = call->arguments()[0];
      continue;
    }
    return *e;
  }
}

/// Three-valued truth: 1, 0, or -1 for unknown.
int truth(const slang::ConstantValue &value) {
  if (!value || !value.isInteger())
    return -1;
  auto bit = value.integer().reductionOr();
  return bit.isUnknown() ? -1 : bit.value ? 1 : 0;
}

/// A value for display: the bit for one bit, hex when fully known, else bits.
std::string formatValue(const slang::ConstantValue &value) {
  if (!value || !value.isInteger())
    return "?";
  auto &v = value.integer();
  if (v.getBitWidth() == 1 || v.hasUnknown()) {
    std::string bits;
    for (int32_t i = int32_t(v.getBitWidth()) - 1; i >= 0; --i) {
      auto bit = v[i];
      bits.push_back(bit.value == slang::logic_t::z.value ? 'z'
                     : bit.isUnknown()                    ? 'x'
                     : bit.value                          ? '1'
                                                          : '0');
    }
    return bits;
  }
  return "0x" + v.toString(slang::LiteralBase::Hex, false);
}

/// A waveform value (bits, most significant first) as a value of `type`:
/// truncated or extended as waveform formats do, with x or z if that is the
/// top bit, else 0. Bits other than 0, 1, z are taken as x.
slang::SVInt parseBits(llvm::StringRef bits, const ast::Type &type) {
  auto width = type.getBitWidth();
  std::string digits;
  digits.reserve(width);
  char top = bits.empty() ? 'x' : bits.front();
  char fill =
      (top == 'x' || top == 'X' || top == 'z' || top == 'Z') ? top : '0';
  for (size_t i = bits.size(); i < width; ++i)
    digits.push_back(fill);
  for (char c : bits.take_back(width))
    digits.push_back(c == '0' || c == '1' || c == 'z' || c == 'Z' ? c
                     : c == 'h' || c == 'H'                       ? '1'
                     : c == 'l' || c == 'L'                       ? '0'
                                                                  : 'x');
  auto value = slang::SVInt::fromString(std::to_string(width) + "'b" + digits);
  value.setSigned(type.isSigned());
  return value;
}

} // namespace

struct ModuleIndex::Impl {
  const ast::InstanceBodySymbol &body;
  ModuleRecords records;
  /// Signal name -> indices of the assignments writing it.
  llvm::StringMap<llvm::SmallVector<unsigned, 1>> drivers;
  /// Signal name -> (instance, port) of the child output port it is plainly
  /// connected to.
  llvm::StringMap<std::pair<unsigned, unsigned>> childOutputs;

  explicit Impl(const ast::InstanceBodySymbol &body) : body(body) {}

  /// Who reads each name, and the names firtool made from it.
  struct Readers {
    /// Name -> the assignments whose right-hand side, left-hand index or
    /// guards read it.
    llvm::StringMap<llvm::SmallVector<unsigned, 2>> assignments;
    /// Name -> the instance port connections (instance, port) that read it.
    llvm::StringMap<llvm::SmallVector<std::pair<unsigned, unsigned>, 1>>
        connections;
    /// Name -> the declared names `name_<n>`.
    llvm::StringMap<llvm::SmallVector<llvm::StringRef, 1>> renamed;
  };
  /// Built on first use.
  const Readers &getReaders() const;
  mutable std::once_flag readersOnce;
  mutable std::unique_ptr<Readers> readers;

  /// A signal of a statement or connection whose location comments name a
  /// source line.
  struct AtSource {
    llvm::StringRef signal;
    llvm::StringRef role;
    std::optional<llvm::StringRef> instance;
    std::string file;
    int64_t line, column;
  };
  /// Source file name -> line -> what is located there; built on first use
  /// from the location comments, which `comments` reads.
  using AtSourceMap =
      llvm::StringMap<llvm::DenseMap<unsigned, std::vector<AtSource>>>;
  const AtSourceMap &getAtSource(
      llvm::function_ref<llvm::json::Array(slang::SourceRange)> comments) const;
  mutable std::once_flag atSourceOnce;
  mutable std::unique_ptr<AtSourceMap> atSource;

  /// The right-hand side of the single, unconditional, combinational
  /// assignment that defines `name`, if that is how it is driven.
  const ast::Expression *definition(llvm::StringRef name) const {
    auto it = drivers.find(name);
    if (it == drivers.end() || it->second.size() != 1)
      return nullptr;
    auto &record = records.assignments[it->second.front()];
    if (record.procedural || !record.guards.empty() || !record.rhs ||
        record.targets.size() != 1 ||
        (record.lhs && plainName(*record.lhs) != name))
      return nullptr;
    return record.rhs;
  }

  /// Names to follow into their definitions (see `followPrefixes`).
  static bool follows(llvm::StringRef name, const SignalDriversQuery &query) {
    return llvm::any_of(query.followPrefixes, [&](const std::string &p) {
      return name.starts_with(p);
    });
  }

  /// `reads` plus the names their followed definitions read, recursively;
  /// followed names driven by a child output go to `childPorts`.
  void closeOverCone(NameSet &reads, const SignalDriversQuery &query,
                     llvm::json::Object &childPorts) const {
    llvm::SmallVector<std::pair<llvm::StringRef, unsigned>> work;
    for (auto name : reads)
      work.push_back({name, 0});
    llvm::StringSet<> expanded;
    for (size_t i = 0; i < work.size(); ++i) {
      auto [name, depth] = work[i];
      if (depth >= query.followDepth || !follows(name, query) ||
          !expanded.insert(name).second)
        continue;
      if (auto *def = definition(name)) {
        NameSet next;
        collectNames(*def, next);
        for (auto n : next)
          if (reads.insert(n))
            work.push_back({n, depth + 1});
      } else if (auto it = childOutputs.find(name); it != childOutputs.end()) {
        auto &inst = records.instances[it->second.first];
        childPorts[name] = llvm::json::Object{
            {"instance", inst.name},
            {"port", inst.ports[it->second.second].port},
        };
      }
    }
  }
};

namespace {

/// Evaluates a module's expressions with waveform values, through slang's
/// constant evaluator: the values become locals of the evaluation context,
/// which named values are looked up in.
class Evaluation {
public:
  Evaluation(const ModuleIndex::Impl &index, const SignalDriversQuery &query)
      : index(index), query(query),
        ctx(ast::ASTContext(index.body, ast::LookupLocation::max)) {}

  slang::ConstantValue eval(const ast::Expression &expr) {
    prepare(expr, 0);
    return expr.eval(ctx);
  }

  /// Whether a guard holds: 1, 0, or -1 for unknown.
  int holds(const GuardRecord &guard) {
    if (guard.ifStmt) {
      auto &conds = guard.ifStmt->conditions;
      if (conds.size() != 1 || conds[0].pattern)
        return -1;
      int t = truth(eval(*conds[0].expr));
      return t < 0 ? -1 : (t == 1) == guard.taken;
    }
    auto &stmt = *guard.caseStmt;
    auto selector = eval(stmt.expr);
    // An unknown selector most likely means a value the waveform lacks.
    if (!selector.isInteger() || selector.integer().hasUnknown())
      return -1;
    auto matches = [&](const ast::Expression &item) -> int {
      auto value = eval(item);
      if (!value.isInteger())
        return -1;
      auto &s = selector.integer();
      auto &v = value.integer();
      switch (stmt.condition) {
      case ast::CaseStatementCondition::Normal:
        return exactlyEqual(s, v);
      case ast::CaseStatementCondition::WildcardJustZ:
        return caseZWildcardEqual(s, v);
      case ast::CaseStatementCondition::WildcardXOrZ:
        return caseXWildcardEqual(s, v);
      case ast::CaseStatementCondition::Inside:
        break;
      }
      return -1;
    };
    int matched = 0;
    for (auto [i, group] : llvm::enumerate(stmt.items)) {
      if (guard.item >= 0 && size_t(guard.item) != i)
        continue;
      for (auto *item : group.expressions) {
        int m = matches(*item);
        if (m == 1)
          return guard.item >= 0 ? 1 : 0;
        if (m < 0)
          matched = -1;
      }
    }
    if (matched < 0)
      return -1;
    return guard.item >= 0 ? 0 : 1;
  }

  /// The current value of a name, for display.
  std::string valueOf(const ast::ValueSymbol &symbol) {
    auto *value = ctx.findLocal(&symbol);
    return value ? formatValue(*value) : "?";
  }

private:
  /// Gives every name `expr` reads a value: the client's, else one computed
  /// from its followed definition, else x.
  void prepare(const ast::Expression &expr, unsigned depth) {
    llvm::SmallSetVector<const ast::ValueSymbol *, 4> symbols;
    collectSymbols(expr, symbols);
    for (auto *symbol : symbols)
      ensure(*symbol, depth);
  }

  void ensure(const ast::ValueSymbol &symbol, unsigned depth) {
    if (ctx.findLocal(&symbol))
      return;
    auto &type = symbol.getType();
    if (!type.isIntegral())
      return; // Arrays and the like: evaluation fails, which reads as unknown.
    // An x placeholder first, so that a combinational loop reads x.
    ctx.createLocal(&symbol, slang::SVInt::createFillX(type.getBitWidth(),
                                                       type.isSigned()));
    llvm::StringRef name = toRef(symbol.name);
    if (query.values) {
      if (auto it = query.values->find(name); it != query.values->end()) {
        *ctx.findLocal(&symbol) = parseBits(it->second, type);
        return;
      }
    }
    if (depth >= query.followDepth || !index.follows(name, query))
      return;
    if (auto *def = index.definition(name)) {
      prepare(*def, depth + 1);
      auto value = def->eval(ctx);
      if (value.isInteger())
        *ctx.findLocal(&symbol) = value.integer();
    }
  }

  const ModuleIndex::Impl &index;
  const SignalDriversQuery &query;
  ast::EvalContext ctx;
};

/// Follows the `?:` operators of `expr` as the values select them. Fills
/// `decided` with the conditions' symbols, and returns the selected operand
/// and the condition that could not be decided, if any.
std::pair<const ast::Expression *, const ast::Expression *>
selectOperand(const ast::Expression &expr, Evaluation &evaluation,
              llvm::SmallSetVector<const ast::ValueSymbol *, 4> &decided) {
  const ast::Expression *e = &stripConversions(expr);
  while (auto *cond = e->as_if<ast::ConditionalExpression>()) {
    if (cond->conditions.size() != 1 || cond->conditions[0].pattern)
      break;
    auto &c = *cond->conditions[0].expr;
    int t = truth(evaluation.eval(c));
    if (t < 0)
      return {e, &c};
    collectSymbols(c, decided);
    e = &stripConversions(t ? cond->left() : cond->right());
  }
  return {e, nullptr};
}

/// What an evaluated expression selects: the names its selected operand
/// reads, that operand's name if it is a plain name, and the deciding values.
llvm::json::Object
selection(const ast::Expression &expr, Evaluation &evaluation,
          llvm::SmallSetVector<const ast::ValueSymbol *, 4> &decided) {
  auto [leaf, undecided] = selectOperand(expr, evaluation, decided);
  NameSet names;
  collectNames(*leaf, names);
  llvm::json::Object selected{{"names", toJSON(names)}};
  if (auto name = plainName(*leaf); !name.empty() && !undecided)
    selected["name"] = name;
  llvm::json::Object out{{"selected", std::move(selected)}};
  auto valuesOf = [&](auto &symbols) {
    llvm::json::Array array;
    for (auto *symbol : symbols)
      array.push_back(
          llvm::json::Object{{"name", toRef(symbol->name)},
                             {"value", evaluation.valueOf(*symbol)}});
    return array;
  };
  if (undecided) {
    llvm::SmallSetVector<const ast::ValueSymbol *, 4> symbols;
    collectSymbols(*undecided, symbols);
    out["undecided"] = valuesOf(symbols);
  }
  out["decisions"] = valuesOf(decided);
  return out;
}

} // namespace

ModuleIndex::ModuleIndex(const ast::InstanceBodySymbol &body)
    : impl(std::make_unique<Impl>(body)) {
  impl->records = collectRecords(body);
  for (auto [i, record] : llvm::enumerate(impl->records.assignments))
    for (auto name : record.targets)
      impl->drivers[name].push_back(i);
  for (auto [i, inst] : llvm::enumerate(impl->records.instances))
    for (auto [j, port] : llvm::enumerate(inst.ports))
      if (port.expr && port.direction == ast::ArgumentDirection::Out)
        if (auto name = plainName(connectedExpr(*port.expr)); !name.empty())
          impl->childOutputs[name] = {unsigned(i), unsigned(j)};
}

ModuleIndex::~ModuleIndex() = default;

llvm::json::Value ModuleIndex::query(const SignalDriversQuery &query,
                                     const SourceMapper &mapper) const {
  LocationConverter toLocation{mapper.location};
  auto &records = impl->records;
  llvm::json::Object reply;
  NameSet needs;
  std::optional<Evaluation> evaluation;
  if (query.values)
    evaluation.emplace(*impl, query);

  if (query.instancePort) {
    auto &[instName, portName] = *query.instancePort;
    auto inst = llvm::find_if(records.instances, [&](const InstanceRecord &i) {
      return i.name == instName;
    });
    if (inst == records.instances.end())
      return nullptr;
    auto port = llvm::find_if(inst->ports, [&](const PortConnectionRecord &p) {
      return p.port == portName;
    });
    if (port == inst->ports.end())
      return nullptr;
    llvm::json::Object conn{{"instance", inst->name},
                            {"module", inst->module},
                            {"port", port->port},
                            {"direction", directionName(port->direction)}};
    if (port->expr) {
      auto &expr = connectedExpr(*port->expr);
      if (expr.sourceRange.start().valid()) {
        conn["location"] = toLocation(expr.sourceRange);
        conn["sources"] = mapper.comments(expr.sourceRange);
      }
      if (auto name = plainName(expr); !name.empty())
        conn["signal"] = name;
      collectNames(expr, needs);
      if (evaluation) {
        llvm::SmallSetVector<const ast::ValueSymbol *, 4> decided;
        reply["evaluation"] = selection(expr, *evaluation, decided);
      }
    }
    reply["connection"] = std::move(conn);
  } else {
    llvm::StringRef name = query.signal;
    if (!records.declared.contains(name))
      return nullptr;
    llvm::json::Object signal{{"name", name}};
    for (auto &port : records.ports)
      if (port.name == name)
        signal["direction"] = directionName(port.direction);
    reply["signal"] = std::move(signal);

    llvm::ArrayRef<unsigned> driverIds;
    if (auto it = impl->drivers.find(name); it != impl->drivers.end())
      driverIds = it->second;
    llvm::json::Array drivers;
    for (auto i : driverIds) {
      auto &record = records.assignments[i];
      llvm::json::Object driver{
          {"lhs", toJSON(record.targets)},
          {"procedural", record.procedural},
          {"location", toLocation(record.range)},
          {"sources", mapper.comments(record.statementRange)}};
      if (record.timing) {
        llvm::json::Array edges;
        collectEdges(*record.timing, edges);
        if (!edges.empty())
          driver["clock"] = std::move(edges);
      }
      drivers.push_back(std::move(driver));
      collectSources(record, needs);
      for (auto &guard : record.guards)
        collectGuardNames(guard, needs);
    }
    reply["drivers"] = std::move(drivers);

    if (auto it = impl->childOutputs.find(name);
        it != impl->childOutputs.end()) {
      auto &inst = records.instances[it->second.first];
      auto &port = inst.ports[it->second.second];
      llvm::json::Object out{{"instance", inst.name},
                             {"module", inst.module},
                             {"port", port.port}};
      auto &expr = connectedExpr(*port.expr);
      if (expr.sourceRange.start().valid()) {
        out["location"] = toLocation(expr.sourceRange);
        out["sources"] = mapper.comments(expr.sourceRange);
      }
      reply["childOutput"] = std::move(out);
    }

    if (evaluation) {
      // In a procedural block the last assignment that runs wins; an unknown
      // condition after it leaves the active driver undecided.
      llvm::json::Array holds;
      std::optional<size_t> active;
      bool ambiguous = false;
      for (auto [i, id] : llvm::enumerate(driverIds)) {
        int h = 1;
        for (auto &guard : records.assignments[id].guards) {
          int g = evaluation->holds(guard);
          if (g == 0) {
            h = 0;
            break;
          }
          if (g < 0)
            h = -1;
        }
        holds.push_back(h < 0 ? llvm::json::Value(nullptr)
                              : llvm::json::Value(h == 1));
        if (h == 1) {
          active = i;
          ambiguous = false;
        } else if (h < 0) {
          ambiguous = true;
        }
      }
      llvm::json::Object result{{"holds", std::move(holds)}};
      if (active && !ambiguous) {
        auto &record = records.assignments[driverIds[*active]];
        llvm::SmallSetVector<const ast::ValueSymbol *, 4> decided;
        for (auto &guard : record.guards) {
          if (guard.ifStmt) {
            for (auto &cond : guard.ifStmt->conditions)
              collectSymbols(*cond.expr, decided);
          } else {
            collectSymbols(guard.caseStmt->expr, decided);
          }
        }
        if (record.rhs) {
          auto selected = selection(*record.rhs, *evaluation, decided);
          for (auto &[key, value] : selected)
            result[key] = std::move(value);
        }
        result["active"] = int64_t(*active);
      } else {
        // The guards' values, to explain why no driver could be chosen.
        llvm::SmallSetVector<const ast::ValueSymbol *, 4> symbols;
        for (auto id : driverIds)
          for (auto &guard : records.assignments[id].guards) {
            if (guard.ifStmt) {
              for (auto &cond : guard.ifStmt->conditions)
                collectSymbols(*cond.expr, symbols);
            } else {
              collectSymbols(guard.caseStmt->expr, symbols);
            }
          }
        llvm::json::Array decisions;
        for (auto *symbol : symbols)
          decisions.push_back(
              llvm::json::Object{{"name", toRef(symbol->name)},
                                 {"value", evaluation->valueOf(*symbol)}});
        result["decisions"] = std::move(decisions);
      }
      reply["evaluation"] = std::move(result);
    }
  }

  llvm::json::Object childPorts;
  impl->closeOverCone(needs, query, childPorts);
  reply["needs"] = toJSON(needs);
  reply["childPorts"] = std::move(childPorts);
  return reply;
}

//===----------------------------------------------------------------------===//
// Source locations
//===----------------------------------------------------------------------===//

/// `name` without the `_<n>` firtool appends to keep names unique or legal,
/// or empty if it has none.
static llvm::StringRef baseName(llvm::StringRef name) {
  auto [base, suffix] = name.rsplit('_');
  if (base == name || base.empty() || suffix.empty() ||
      !llvm::all_of(suffix, [](char c) { return llvm::isDigit(c); }))
    return {};
  return base;
}

const ModuleIndex::Impl::Readers &ModuleIndex::Impl::getReaders() const {
  std::call_once(readersOnce, [&] {
    readers = std::make_unique<Readers>();
    for (auto [i, record] : llvm::enumerate(records.assignments)) {
      NameSet reads;
      collectSources(record, reads);
      for (auto &guard : record.guards)
        collectGuardNames(guard, reads);
      for (auto name : reads)
        if (!record.targets.contains(name))
          readers->assignments[name].push_back(i);
    }
    for (auto [i, inst] : llvm::enumerate(records.instances)) {
      for (auto [j, port] : llvm::enumerate(inst.ports)) {
        if (!port.expr)
          continue;
        NameSet names;
        collectNames(connectedExpr(*port.expr), names);
        for (auto name : names)
          readers->connections[name].push_back({unsigned(i), unsigned(j)});
      }
    }
    for (auto name : records.declared)
      if (auto base = baseName(name); !base.empty())
        readers->renamed[base].push_back(name);
  });
  return *readers;
}

const ModuleIndex::Impl::AtSourceMap &ModuleIndex::Impl::getAtSource(
    llvm::function_ref<llvm::json::Array(slang::SourceRange)> comments) const {
  std::call_once(atSourceOnce, [&] {
    atSource = std::make_unique<AtSourceMap>();
    auto add = [&](slang::SourceRange range,
                   llvm::function_ref<void(llvm::SmallVectorImpl<AtSource> &)>
                       signals) {
      // Each line a statement's comments name, once.
      llvm::SmallVector<AtSource, 4> entries;
      llvm::StringSet<> seen;
      for (auto &source : comments(range)) {
        auto *object = source.getAsObject();
        auto file = object ? object->getString("file") : std::nullopt;
        auto line = object ? object->getInteger("line") : std::nullopt;
        auto column = object ? object->getInteger("column") : std::nullopt;
        if (!file || !line || !column)
          continue;
        auto name = llvm::sys::path::filename(*file);
        if (!seen.insert((name + ":" + llvm::Twine(*line)).str()).second)
          continue;
        entries.clear();
        signals(entries);
        auto &at = (*atSource)[name][unsigned(*line)];
        for (auto &entry : entries) {
          entry.file = file->str();
          entry.line = *line;
          entry.column = *column;
          at.push_back(entry);
        }
      }
    };
    for (auto &record : records.assignments) {
      add(record.statementRange, [&](llvm::SmallVectorImpl<AtSource> &out) {
        for (auto target : record.targets)
          out.push_back({target, "driven", std::nullopt, {}, 0, 0});
        NameSet reads;
        collectSources(record, reads);
        for (auto name : reads)
          out.push_back({name, "used", std::nullopt, {}, 0, 0});
      });
    }
    for (auto &inst : records.instances) {
      for (auto &port : inst.ports) {
        if (!port.expr)
          continue;
        auto &expr = connectedExpr(*port.expr);
        if (!expr.sourceRange.start().valid())
          continue;
        add(expr.sourceRange, [&](llvm::SmallVectorImpl<AtSource> &out) {
          out.push_back({port.port, "driven", inst.name, {}, 0, 0});
          NameSet names;
          collectNames(expr, names);
          for (auto name : names)
            out.push_back({name, "used", std::nullopt, {}, 0, 0});
        });
      }
    }
  });
  return *atSource;
}

llvm::json::Value
ModuleIndex::symbols(std::optional<llvm::ArrayRef<std::string>> names,
                     const SourceMapper &mapper) const {
  LocationConverter toLocation{mapper.location};
  auto &records = impl->records;
  llvm::json::Array ports;
  llvm::StringSet<> portNames;
  for (auto &port : records.ports) {
    portNames.insert(port.name);
    ports.push_back(
        llvm::json::Object{{"name", port.name},
                           {"direction", directionName(port.direction)},
                           {"location", toLocation(port.range)},
                           {"sources", mapper.comments(port.range)}});
  }
  llvm::json::Array declarations;
  llvm::StringSet<> described;
  auto describe = [&](llvm::StringRef name) {
    auto it = records.symbols.find(name);
    if (portNames.contains(name) || it == records.symbols.end() ||
        !described.insert(name).second)
      return;
    auto &symbol = *it->second;
    auto range = nameRange(symbol);
    declarations.push_back(llvm::json::Object{
        {"name", name},
        {"location", toLocation(range)},
        {"sources",
         mapper.comments(enclosingStatement(symbol.getSyntax(), range))}});
  };
  if (names) {
    auto &renamed = impl->getReaders().renamed;
    for (auto &name : *names) {
      describe(name);
      if (auto it = renamed.find(name); it != renamed.end())
        for (auto other : it->second)
          describe(other);
    }
  } else {
    for (auto name : records.declared)
      describe(name);
  }
  return llvm::json::Object{{"module", toRef(impl->body.name)},
                            {"ports", std::move(ports)},
                            {"declarations", std::move(declarations)}};
}

llvm::json::Value
ModuleIndex::signalSources(llvm::StringRef signal,
                           std::optional<llvm::StringRef> instance,
                           const SourceMapper &mapper) const {
  LocationConverter toLocation{mapper.location};
  auto &records = impl->records;
  llvm::json::Array uses;
  auto add = [&](slang::SourceRange location, slang::SourceRange statement,
                 llvm::StringRef role) {
    uses.push_back(llvm::json::Object{{"location", toLocation(location)},
                                      {"role", role},
                                      {"sources", mapper.comments(statement)}});
  };

  if (instance) {
    auto inst = llvm::find_if(records.instances, [&](const InstanceRecord &i) {
      return i.name == *instance;
    });
    if (inst == records.instances.end())
      return nullptr;
    auto port = llvm::find_if(inst->ports, [&](const PortConnectionRecord &p) {
      return p.port == signal;
    });
    if (port == inst->ports.end())
      return nullptr;
    if (port->expr) {
      auto &expr = connectedExpr(*port->expr);
      if (expr.sourceRange.start().valid())
        add(expr.sourceRange, expr.sourceRange, "connected");
    }
    return llvm::json::Object{{"uses", std::move(uses)}};
  }

  if (!records.declared.contains(signal))
    return nullptr;
  // In statement order: the assignments writing the signal or reading it.
  llvm::SmallVector<std::pair<unsigned, llvm::StringRef>> statements;
  if (auto it = impl->drivers.find(signal); it != impl->drivers.end())
    for (auto i : it->second)
      statements.push_back({i, "driven"});
  auto &readers = impl->getReaders();
  if (auto it = readers.assignments.find(signal);
      it != readers.assignments.end())
    for (auto i : it->second)
      statements.push_back({i, "used"});
  llvm::sort(statements, [](auto &a, auto &b) { return a.first < b.first; });
  for (auto [i, role] : statements) {
    auto &record = records.assignments[i];
    add(record.range, record.statementRange, role);
  }
  if (auto it = readers.connections.find(signal);
      it != readers.connections.end()) {
    for (auto [i, j] : it->second) {
      auto &expr = connectedExpr(*records.instances[i].ports[j].expr);
      if (expr.sourceRange.start().valid())
        add(expr.sourceRange, expr.sourceRange, "connected");
    }
  }
  return llvm::json::Object{{"uses", std::move(uses)}};
}

void ModuleIndex::signalsAtSource(llvm::StringRef fileName, unsigned line,
                                  const SourceMapper &mapper,
                                  llvm::json::Array &out) const {
  auto &atSource = impl->getAtSource(mapper.comments);
  auto file = atSource.find(fileName);
  if (file == atSource.end())
    return;
  auto at = file->second.find(line);
  if (at == file->second.end())
    return;
  for (auto &entry : at->second) {
    llvm::json::Object object{
        {"module", toRef(impl->body.name)},
        {"signal", entry.signal},
        {"role", entry.role},
        {"source", llvm::json::Object{{"file", entry.file},
                                      {"line", entry.line},
                                      {"column", entry.column}}}};
    if (entry.instance)
      object["instance"] = *entry.instance;
    out.push_back(std::move(object));
  }
}
