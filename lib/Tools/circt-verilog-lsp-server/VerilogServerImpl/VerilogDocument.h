//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// VerilogDocument.h
//
// This header declares the VerilogDocument class, which models a single open
// Verilog/SystemVerilog source file within the CIRCT Verilog LSP server. It
// owns a Slang driver and compilation unit for that file, provides diagnostic
// and indexing functionality, and exposes utilities for translating between
// LSP and Slang locations.
//
//===----------------------------------------------------------------------===//

#ifndef LIB_CIRCT_TOOLS_CIRCT_VERILOG_LSP_SERVER_VERILOGDOCUMENT_H_
#define LIB_CIRCT_TOOLS_CIRCT_VERILOG_LSP_SERVER_VERILOGDOCUMENT_H_

#include "slang/ast/Compilation.h"
#include "slang/driver/Driver.h"
#include "slang/text/SourceManager.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/LSP/Protocol.h"

#include "VerilogConnectivity.h"
#include "VerilogIndex.h"

#include <mutex>

namespace circt {
namespace lsp {

struct VerilogServerContext;

class VerilogDocument {
public:
  VerilogDocument(
      VerilogServerContext &globalContext, const llvm::lsp::URIForFile &uri,
      llvm::StringRef contents, std::vector<llvm::lsp::Diagnostic> &diagnostics,
      const slang::driver::Driver *projectDriver = nullptr,
      const std::vector<std::string> &projectIncludeDirectories = {});
  VerilogDocument(const VerilogDocument &) = delete;
  VerilogDocument &operator=(const VerilogDocument &) = delete;

  const llvm::lsp::URIForFile &getURI() const { return uri; }

  const slang::SourceManager &getSlangSourceManager() const {
    return driver.sourceManager;
  }

  // Return LSP location from slang location.
  llvm::lsp::Location getLspLocation(slang::SourceLocation loc) const;
  llvm::lsp::Location getLspLocation(slang::SourceRange range) const;

  slang::BufferID getMainBufferID() const { return mainBufferId; }

  //===--------------------------------------------------------------------===//
  // Definitions and References
  //===--------------------------------------------------------------------===//

  void getLocationsOf(const llvm::lsp::URIForFile &uri,
                      const llvm::lsp::Position &defPos,
                      std::vector<llvm::lsp::Location> &locations);

  void findReferencesOf(const llvm::lsp::URIForFile &uri,
                        const llvm::lsp::Position &pos,
                        std::vector<llvm::lsp::Location> &references);

  //===--------------------------------------------------------------------===//
  // Connectivity
  //===--------------------------------------------------------------------===//

  /// Describe the connectivity of module `moduleName` defined in this
  /// document (see collectModuleConnectivity), or of its first module when
  /// `moduleName` is empty. Returns null if there is no such module.
  llvm::json::Value getModuleConnectivity(llvm::StringRef moduleName);

  /// Describe what drives a signal of module `moduleName` (see
  /// ModuleIndex), or of the document's first module when `moduleName` is
  /// empty. Returns null if there is no such module, signal or port.
  /// Thread-safe.
  llvm::json::Value getSignalDrivers(llvm::StringRef moduleName,
                                     const SignalDriversQuery &query);

  /// Answer a source location query (see SourceQuery). Returns null if there
  /// is no such module or signal. Thread-safe.
  llvm::json::Value getSources(const SourceQuery &query);

  std::optional<uint32_t> lspPositionToOffset(const llvm::lsp::Position &pos);
  const char *getPointerFor(const llvm::lsp::Position &pos);

private:
  std::optional<std::pair<slang::BufferID, llvm::SmallString<128>>>
  getOrOpenFile(llvm::StringRef filePath);

  /// The body of module `moduleName` defined in this document, or of its
  /// first module when `moduleName` is empty.
  const slang::ast::InstanceBodySymbol *findModule(llvm::StringRef moduleName);

  /// The index of a module of this document, built on first use.
  /// Thread-safe.
  const ModuleIndex &getModuleIndex(const slang::ast::InstanceBodySymbol &body);

  /// The source locations in the location comments on the lines of `range`
  /// (see SourceMapper::comments).
  llvm::json::Array getLocationComments(slang::SourceRange range) const;

  /// Indices of this document's modules, built on first use.
  std::mutex moduleIndexMutex;
  llvm::StringMap<std::unique_ptr<ModuleIndex>> moduleIndices;

  VerilogServerContext &globalContext;

  slang::BufferID mainBufferId;

  // A map from a file name to the corresponding buffer ID in the LLVM
  // source manager.
  llvm::StringMap<std::pair<slang::BufferID, llvm::SmallString<128>>>
      filePathMap;

  // The compilation result.
  llvm::FailureOr<std::unique_ptr<slang::ast::Compilation>> compilation;

  // The slang driver.
  slang::driver::Driver driver;

  /// The index of the parsed module.
  std::unique_ptr<circt::lsp::VerilogIndex> index;

  /// The precomputed line offsets for faster lookups
  std::vector<uint32_t> lineOffsets;
  void computeLineOffsets(std::string_view text);

  // The URI of the document.
  llvm::lsp::URIForFile uri;
};

} // namespace lsp
} // namespace circt

#endif
