//===- VerilogConnectivity.cpp - Signal connectivity of a module ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "VerilogConnectivity.h"

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Expression.h"
#include "slang/ast/expressions/AssignmentExpressions.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/statements/ConditionalStatements.h"
#include "slang/ast/symbols/BlockSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"

#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"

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

/// Names of all values an expression refers to.
void collectNames(const ast::Expression &expr, NameSet &names) {
  expr.visit(
      ast::makeVisitor([&](auto &, const ast::NamedValueExpression &named) {
        if (!named.symbol.name.empty())
          names.insert(toRef(named.symbol.name));
      }));
}

/// Names written by the left-hand side of an assignment. Selects such as
/// `mem[addr]` write `mem`, not `addr`.
void collectTargets(const ast::Expression &lhs, NameSet &names) {
  if (auto *symbol = lhs.getSymbolReference(); symbol && !symbol->name.empty())
    names.insert(toRef(symbol->name));
  else
    collectNames(lhs, names);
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

struct ConnectivityCollector
    : ast::ASTVisitor<ConnectivityCollector, ast::VisitFlags::AllGood> {
  using Base = ast::ASTVisitor<ConnectivityCollector, ast::VisitFlags::AllGood>;

  ConnectivityCollector(
      llvm::function_ref<llvm::lsp::Location(slang::SourceRange)> lspLocation)
      : lspLocation(lspLocation) {}

  llvm::function_ref<llvm::lsp::Location(slang::SourceRange)> lspLocation;

  /// The location of `range` as JSON. The URI is copied: converting the
  /// `Location` itself would keep a reference to its URI string, which does
  /// not outlive this call.
  llvm::json::Value toLocation(slang::SourceRange range) {
    auto location = lspLocation(range);
    return llvm::json::Object{{"uri", location.uri.uri().str()},
                              {"range", location.range}};
  }

  NameSet declared;
  llvm::json::Array statements;
  llvm::json::Array instances;

  /// Whether the visit is inside an `always` block.
  bool procedural = false;
  /// Names read by the `if`/`case` conditions enclosing the current statement.
  llvm::SmallVector<NameSet> conditions;

  void addStatement(const ast::Expression &lhs, const ast::Expression *rhs,
                    slang::SourceRange range) {
    NameSet targets, sources, guards;
    collectTargets(lhs, targets);
    if (rhs)
      collectNames(*rhs, sources);
    // Index expressions on the left (`mem[addr] <= x`) are read, not
    // written: they decide which part of the target changes.
    NameSet lhsNames;
    collectNames(lhs, lhsNames);
    for (auto name : lhsNames)
      if (!targets.contains(name))
        sources.insert(name);
    for (auto &level : conditions)
      guards.insert(level.begin(), level.end());
    statements.push_back(llvm::json::Object{
        {"lhs", toJSON(targets)},
        {"rhs", toJSON(sources)},
        {"conditions", toJSON(guards)},
        {"procedural", procedural},
        {"location", toLocation(range)},
    });
  }

  /// Declarations, including `wire x = expr;` initializers, which drive `x`
  /// like a continuous assignment.
  template <typename T>
  void visitDeclaration(const T &symbol, bool isProcedural) {
    if (symbol.name.empty())
      return;
    declared.insert(toRef(symbol.name));
    if (auto *init = symbol.getInitializer()) {
      NameSet targets, sources;
      targets.insert(toRef(symbol.name));
      collectNames(*init, sources);
      statements.push_back(llvm::json::Object{
          {"lhs", toJSON(targets)},
          {"rhs", toJSON(sources)},
          {"conditions", llvm::json::Array{}},
          {"procedural", isProcedural},
          {"location",
           toLocation(slang::SourceRange(
               symbol.location, symbol.location + symbol.name.size()))},
      });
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
      addStatement(expr->left(), &expr->right(), expr->sourceRange);
  }

  void visit(const ast::ProceduralBlockSymbol &block) {
    if (block.procedureKind == ast::ProceduralBlockKind::Initial ||
        block.procedureKind == ast::ProceduralBlockKind::Final)
      return;
    bool wasProcedural = procedural;
    procedural = true;
    block.getBody().visit(*this);
    procedural = wasProcedural;
  }

  void visit(const ast::ConditionalStatement &stmt) {
    NameSet guard;
    for (auto &cond : stmt.conditions)
      collectNames(*cond.expr, guard);
    conditions.push_back(std::move(guard));
    stmt.ifTrue.visit(*this);
    if (stmt.ifFalse)
      stmt.ifFalse->visit(*this);
    conditions.pop_back();
  }

  void visit(const ast::CaseStatement &stmt) {
    NameSet guard;
    collectNames(stmt.expr, guard);
    for (auto &item : stmt.items)
      for (auto *expr : item.expressions)
        collectNames(*expr, guard);
    conditions.push_back(std::move(guard));
    for (auto &item : stmt.items)
      item.stmt->visit(*this);
    if (stmt.defaultCase)
      stmt.defaultCase->visit(*this);
    conditions.pop_back();
  }

  void visit(const ast::AssignmentExpression &expr) {
    // Assignments outside procedural code are continuous assignments and port
    // connections, which are handled by their enclosing symbols.
    if (procedural)
      addStatement(expr.left(), &expr.right(), expr.sourceRange);
  }

  /// Child instances: record how each port is connected, without descending
  /// into the child's body, which is a separate module.
  void visit(const ast::InstanceSymbol &inst) {
    llvm::json::Array ports;
    for (auto *conn : inst.getPortConnections()) {
      auto *port = conn->port.as_if<ast::PortSymbol>();
      if (!port)
        continue;
      NameSet signals;
      slang::SourceRange range;
      if (auto *expr = conn->getExpression()) {
        collectNames(*expr, signals);
        range = expr->sourceRange;
      }
      llvm::json::Object entry{
          {"port", toRef(port->name)},
          {"direction", directionName(port->direction)},
          {"signals", toJSON(signals)},
      };
      if (range.start().valid())
        entry["location"] = toLocation(range);
      ports.push_back(std::move(entry));
    }
    instances.push_back(llvm::json::Object{
        {"name", toRef(inst.name)},
        {"module", toRef(inst.getDefinition().name)},
        {"location", toLocation(slang::SourceRange(
                         inst.location, inst.location + inst.name.size()))},
        {"ports", std::move(ports)},
    });
  }

  template <typename T>
  void visit(const T &node) {
    visitDefault(node);
  }

  template <typename T>
  void visitInvalid(const T &) {}
};

} // namespace

llvm::json::Value circt::lsp::collectModuleConnectivity(
    const ast::InstanceBodySymbol &body,
    llvm::function_ref<llvm::lsp::Location(slang::SourceRange)> toLocation) {
  ConnectivityCollector collector(toLocation);

  llvm::json::Array ports;
  for (auto *symbol : body.getPortList()) {
    auto *port = symbol->as_if<ast::PortSymbol>();
    if (!port || port->name.empty())
      continue;
    ports.push_back(llvm::json::Object{
        {"name", toRef(port->name)},
        {"direction", directionName(port->direction)},
    });
    collector.declared.insert(toRef(port->name));
  }

  for (auto &member : body.members())
    member.visit(collector);

  return llvm::json::Object{
      {"module", toRef(body.name)},
      {"ports", std::move(ports)},
      {"declared", toJSON(collector.declared)},
      {"statements", std::move(collector.statements)},
      {"instances", std::move(collector.instances)},
  };
}
