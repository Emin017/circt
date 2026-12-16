//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "LSPServer.h"
#include "Utils/PendingChanges.h"
#include "VerilogServerImpl/VerilogServer.h"
#include "circt/Tools/circt-verilog-lsp-server/CirctVerilogLspServerMain.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/LSP/Protocol.h"
#include "llvm/Support/LSP/Transport.h"

#include <cstdint>
#include <mutex>
#include <optional>

#define DEBUG_TYPE "circt-verilog-lsp-server"

using namespace llvm;
using namespace llvm::lsp;

//===----------------------------------------------------------------------===//
// LSPServer
//===----------------------------------------------------------------------===//

namespace {

/// The words ExportVerilog and the debug info emitters avoid as identifiers,
/// renaming `word` to `word_<n>` (see sv::legalizeName). Clients use them to
/// recognize such renamed names.
json::Array reservedWords() {
  static const char *const words[] = {
#include "circt/Dialect/SV/ReservedWords.def"
  };
  json::Array out;
  for (const char *word : words)
    out.push_back(word);
  return out;
}

/// Parameters of the `circt/moduleConnectivity` request.
struct ModuleConnectivityParams {
  /// The document defining the module.
  TextDocumentIdentifier textDocument;
  /// The module to describe; the document's first module if empty.
  std::string module;
};

bool fromJSON(const json::Value &value, ModuleConnectivityParams &result,
              json::Path path) {
  json::ObjectMapper o(value, path);
  return o && o.map("textDocument", result.textDocument) &&
         o.mapOptional("module", result.module);
}

/// Parameters of the `circt/signalDrivers` request.
struct SignalDriversParams {
  /// The document defining the module.
  TextDocumentIdentifier textDocument;
  /// The module; the document's first module if empty.
  std::string module;
  circt::lsp::SignalDriversQuery query;
};

bool fromJSON(const json::Value &value, SignalDriversParams &result,
              json::Path path) {
  json::ObjectMapper o(value, path);
  if (!o || !o.map("textDocument", result.textDocument) ||
      !o.mapOptional("module", result.module) ||
      !o.mapOptional("signal", result.query.signal))
    return false;
  const auto *object = value.getAsObject();
  if (const auto *port = object->getObject("instancePort")) {
    auto instance = port->getString("instance");
    auto name = port->getString("port");
    if (!instance || !name) {
      path.field("instancePort").report("expected an instance and a port");
      return false;
    }
    result.query.instancePort = {instance->str(), name->str()};
  }
  if (const auto *follow = object->getObject("follow")) {
    if (const auto *prefixes = follow->getArray("prefixes")) {
      result.query.followPrefixes.clear();
      for (const auto &prefix : *prefixes)
        if (auto str = prefix.getAsString())
          result.query.followPrefixes.push_back(str->str());
    }
    if (auto depth = follow->getInteger("depth"))
      result.query.followDepth = unsigned(std::max<int64_t>(0, *depth));
  }
  if (const auto *values = object->getObject("values")) {
    auto &out = result.query.values.emplace();
    for (const auto &[name, value] : *values) {
      auto bits = value.getAsString();
      if (!bits) {
        path.field("values").field(name).report("expected a bit string");
        return false;
      }
      out[name.str()] = bits->str();
    }
  }
  if (result.query.signal.empty() && !result.query.instancePort) {
    path.report("expected a signal or an instancePort");
    return false;
  }
  return true;
}

/// Parameters of the `circt/moduleSymbols`, `circt/signalSources` and
/// `circt/signalsAtSource` requests.
template <circt::lsp::SourceQuery::Kind kind>
struct SourceQueryParams {
  TextDocumentIdentifier textDocument;
  circt::lsp::SourceQuery query;
};

template <circt::lsp::SourceQuery::Kind kind>
bool fromJSON(const json::Value &value, SourceQueryParams<kind> &result,
              json::Path path) {
  using Kind = circt::lsp::SourceQuery::Kind;
  json::ObjectMapper o(value, path);
  auto &query = result.query;
  query.kind = kind;
  if (!o || !o.map("textDocument", result.textDocument))
    return false;
  switch (kind) {
  case Kind::ModuleSymbols:
    return o.mapOptional("module", query.module) &&
           o.mapOptional("names", query.names);
  case Kind::SignalSources:
    return o.mapOptional("module", query.module) &&
           o.map("signal", query.signal) &&
           o.mapOptional("instance", query.instance);
  case Kind::SignalsAtSource: {
    int64_t line = 0;
    if (!o.map("file", query.file) || !o.map("line", line))
      return false;
    if (line < 1) {
      path.field("line").report("expected a 1-based line");
      return false;
    }
    query.line = unsigned(line);
    return true;
  }
  }
  return false;
}

using ModuleSymbolsParams =
    SourceQueryParams<circt::lsp::SourceQuery::Kind::ModuleSymbols>;
using SignalSourcesParams =
    SourceQueryParams<circt::lsp::SourceQuery::Kind::SignalSources>;
using SignalsAtSourceParams =
    SourceQueryParams<circt::lsp::SourceQuery::Kind::SignalsAtSource>;

struct LSPServer {

  LSPServer(const circt::lsp::LSPServerOptions &options,
            circt::lsp::VerilogServer &server, JSONTransport &transport)
      : server(server), transport(transport),
        debounceOptions(circt::lsp::DebounceOptions::fromLSPOptions(options)) {}

  //===--------------------------------------------------------------------===//
  // Initialization
  //===--------------------------------------------------------------------===//

  void onInitialize(const InitializeParams &params,
                    Callback<json::Value> reply);
  void onInitialized(const InitializedParams &params);
  void onShutdown(const NoParams &params, Callback<std::nullptr_t> reply);

  //===--------------------------------------------------------------------===//
  // Document Change
  //===--------------------------------------------------------------------===//

  void onDocumentDidOpen(const DidOpenTextDocumentParams &params);
  void onDocumentDidClose(const DidCloseTextDocumentParams &params);
  void onDocumentDidChange(const DidChangeTextDocumentParams &params);

  //===--------------------------------------------------------------------===//
  // Definitions and References
  //===--------------------------------------------------------------------===//

  void onGoToDefinition(const TextDocumentPositionParams &params,
                        Callback<std::vector<Location>> reply);
  void onReference(const ReferenceParams &params,
                   Callback<std::vector<Location>> reply);

  //===--------------------------------------------------------------------===//
  // Connectivity
  //===--------------------------------------------------------------------===//

  void onModuleConnectivity(const ModuleConnectivityParams &params,
                            Callback<json::Value> reply);
  void onSignalDrivers(const SignalDriversParams &params,
                       Callback<json::Value> reply);
  template <circt::lsp::SourceQuery::Kind kind>
  void onSourceQuery(const SourceQueryParams<kind> &params,
                     Callback<json::Value> reply);

  //===--------------------------------------------------------------------===//
  // Fields
  //===--------------------------------------------------------------------===//

  circt::lsp::VerilogServer &server;
  JSONTransport &transport;

  /// A thread-safe version of `publishDiagnostics`
  void sendDiagnostics(const PublishDiagnosticsParams &p) {
    std::scoped_lock<std::mutex> lk(diagnosticsMutex);
    publishDiagnostics(p); // serialize the write
  }

  void
  setPublishDiagnostics(OutgoingNotification<PublishDiagnosticsParams> diag) {
    std::scoped_lock<std::mutex> lk(diagnosticsMutex);
    publishDiagnostics = std::move(diag);
  }

  /// Used to indicate that the 'shutdown' request was received from the
  /// Language Server client.
  bool shutdownRequestReceived = false;

private:
  /// A mutex to serialize access to publishing diagnostics
  std::mutex diagnosticsMutex;
  /// An outgoing notification used to send diagnostics to the client when they
  /// are ready to be processed.
  OutgoingNotification<PublishDiagnosticsParams> publishDiagnostics;

  circt::lsp::PendingChangesMap pendingChanges;
  circt::lsp::DebounceOptions debounceOptions;
};

} // namespace
//===----------------------------------------------------------------------===//
// Initialization
//===----------------------------------------------------------------------===//

void LSPServer::onInitialize(const InitializeParams &params,
                             Callback<json::Value> reply) {
  // Send a response with the capabilities of this server.
  json::Object serverCaps{
      {
          "textDocumentSync",
          llvm::json::Object{
              {"openClose", true},
              {"change", (int)TextDocumentSyncKind::Incremental},
              {"save", true},

          },

      },
      {"definitionProvider", true},
      {"referencesProvider", true},
      {"experimental", json::Object{{"moduleConnectivityProvider", true},
                                    {"signalDriversProvider", true},
                                    {"sourceLocationsProvider", true},
                                    {"reservedWords", reservedWords()}}},
  };

  json::Object result{
      {{"serverInfo", json::Object{{"name", "circt-verilog-lsp-server"},
                                   {"version", "0.0.1"}}},
       {"capabilities", std::move(serverCaps)}}};
  reply(std::move(result));
}
void LSPServer::onInitialized(const InitializedParams &) {}
void LSPServer::onShutdown(const NoParams &, Callback<std::nullptr_t> reply) {
  shutdownRequestReceived = true;
  pendingChanges.abort();
  reply(nullptr);
}

//===----------------------------------------------------------------------===//
// Document Change
//===----------------------------------------------------------------------===//

void LSPServer::onDocumentDidOpen(const DidOpenTextDocumentParams &params) {
  PublishDiagnosticsParams diagParams(params.textDocument.uri,
                                      params.textDocument.version);
  server.addDocument(params.textDocument.uri, params.textDocument.text,
                     params.textDocument.version, diagParams.diagnostics);

  // Publish any recorded diagnostics.
  sendDiagnostics(diagParams);
}

void LSPServer::onDocumentDidClose(const DidCloseTextDocumentParams &params) {
  pendingChanges.erase(params.textDocument.uri);
  std::optional<int64_t> version =
      server.removeDocument(params.textDocument.uri);
  if (!version)
    return;

  // Empty out the diagnostics shown for this document. This will clear out
  // anything currently displayed by the client for this document (e.g. in the
  // "Problems" pane of VSCode).
  sendDiagnostics(PublishDiagnosticsParams(params.textDocument.uri, *version));
}

void LSPServer::onDocumentDidChange(const DidChangeTextDocumentParams &params) {
  pendingChanges.debounceAndUpdate(
      params, debounceOptions,
      [this, params](std::unique_ptr<circt::lsp::PendingChanges> result) {
        if (!result)
          return; // obsolete

        PublishDiagnosticsParams diagParams(params.textDocument.uri,
                                            result->version);
        server.updateDocument(params.textDocument.uri, result->changes,
                              result->version, diagParams.diagnostics);

        sendDiagnostics(diagParams);
      });
}

//===----------------------------------------------------------------------===//
// Definitions and References
//===----------------------------------------------------------------------===//

void LSPServer::onGoToDefinition(const TextDocumentPositionParams &params,
                                 Callback<std::vector<Location>> reply) {
  std::vector<Location> locations;
  server.getLocationsOf(params.textDocument.uri, params.position, locations);
  reply(std::move(locations));
}

void LSPServer::onReference(const ReferenceParams &params,
                            Callback<std::vector<Location>> reply) {
  std::vector<Location> locations;
  server.findReferencesOf(params.textDocument.uri, params.position, locations);
  reply(std::move(locations));
}

//===----------------------------------------------------------------------===//
// Connectivity
//===----------------------------------------------------------------------===//

void LSPServer::onModuleConnectivity(const ModuleConnectivityParams &params,
                                     Callback<json::Value> reply) {
  reply(server.getModuleConnectivity(params.textDocument.uri, params.module));
}

void LSPServer::onSignalDrivers(const SignalDriversParams &params,
                                Callback<json::Value> reply) {
  reply(server.getSignalDrivers(params.textDocument.uri, params.module,
                                params.query));
}

template <circt::lsp::SourceQuery::Kind kind>
void LSPServer::onSourceQuery(const SourceQueryParams<kind> &params,
                              Callback<json::Value> reply) {
  reply(server.getSources(params.textDocument.uri, params.query));
}

//===----------------------------------------------------------------------===//
// Entry Point
//===----------------------------------------------------------------------===//

LogicalResult
circt::lsp::runVerilogLSPServer(const circt::lsp::LSPServerOptions &options,
                                VerilogServer &server,
                                JSONTransport &transport) {
  LSPServer lspServer(options, server, transport);
  MessageHandler messageHandler(transport);

  // Diagnostics
  lspServer.setPublishDiagnostics(
      messageHandler.outgoingNotification<PublishDiagnosticsParams>(
          "textDocument/publishDiagnostics"));

  // Initialization
  messageHandler.method("initialize", &lspServer, &LSPServer::onInitialize);
  messageHandler.notification("initialized", &lspServer,
                              &LSPServer::onInitialized);
  messageHandler.method("shutdown", &lspServer, &LSPServer::onShutdown);

  // Document Changes
  messageHandler.notification("textDocument/didOpen", &lspServer,
                              &LSPServer::onDocumentDidOpen);
  messageHandler.notification("textDocument/didClose", &lspServer,
                              &LSPServer::onDocumentDidClose);

  messageHandler.notification("textDocument/didChange", &lspServer,
                              &LSPServer::onDocumentDidChange);
  // Definitions and References
  messageHandler.method("textDocument/definition", &lspServer,
                        &LSPServer::onGoToDefinition);
  messageHandler.method("textDocument/references", &lspServer,
                        &LSPServer::onReference);

  // Connectivity
  messageHandler.method("circt/moduleConnectivity", &lspServer,
                        &LSPServer::onModuleConnectivity);
  messageHandler.method("circt/signalDrivers", &lspServer,
                        &LSPServer::onSignalDrivers);
  messageHandler.method(
      "circt/moduleSymbols", &lspServer,
      &LSPServer::onSourceQuery<circt::lsp::SourceQuery::Kind::ModuleSymbols>);
  messageHandler.method(
      "circt/signalSources", &lspServer,
      &LSPServer::onSourceQuery<circt::lsp::SourceQuery::Kind::SignalSources>);
  messageHandler.method("circt/signalsAtSource", &lspServer,
                        &LSPServer::onSourceQuery<
                            circt::lsp::SourceQuery::Kind::SignalsAtSource>);

  // Run the main loop of the transport.
  if (Error error = transport.run(messageHandler)) {
    Logger::error("Transport error: {0}", error);
    consumeError(std::move(error));
    return failure();
  }

  return success(lspServer.shutdownRequestReceived);
}
