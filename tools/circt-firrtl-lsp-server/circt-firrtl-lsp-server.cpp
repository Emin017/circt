//===- circt-firrtl-lsp-server.cpp - FIRRTL source location server --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// A language server over the FIRRTL files given with --fir, for tools such as
// waveform debuggers that map between a design's signals and the source lines
// of the generator (Chisel) that made them:
//
//   circt/firrtlLocations {module, signal, instance?}
//     -> [{"file", "line", "column", "role"}]
//   circt/firrtlSignalsAt {file, line}
//     -> [{"module", "instance"?, "signal", "role"}]
//
// See FirrtlLocations.h.
//
//===----------------------------------------------------------------------===//

#include "FirrtlLocations.h"

#include "circt/Dialect/FIRRTL/FIRParser.h"
#include "circt/Support/Version.h"

#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/Diagnostics.h"
#include "mlir/IR/MLIRContext.h"
#include "mlir/Support/Timing.h"

#include "llvm/Support/CommandLine.h"
#include "llvm/Support/LSP/Logging.h"
#include "llvm/Support/LSP/Protocol.h"
#include "llvm/Support/LSP/Transport.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/PrettyStackTrace.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/SourceMgr.h"

using namespace llvm;
using namespace llvm::lsp;
using circt::firrtl_lsp::FirrtlLocations;

namespace {

struct LocationsParams {
  std::string module;
  std::string signal;
  std::optional<std::string> instance;
};

bool fromJSON(const json::Value &value, LocationsParams &result,
              json::Path path) {
  json::ObjectMapper o(value, path);
  return o && o.map("module", result.module) &&
         o.map("signal", result.signal) &&
         o.mapOptional("instance", result.instance);
}

struct SignalsAtParams {
  std::string file;
  int64_t line = 0;
};

bool fromJSON(const json::Value &value, SignalsAtParams &result,
              json::Path path) {
  json::ObjectMapper o(value, path);
  if (!o || !o.map("file", result.file) || !o.map("line", result.line))
    return false;
  if (result.line < 1) {
    path.field("line").report("expected a 1-based line");
    return false;
  }
  return true;
}

struct LSPServer {
  explicit LSPServer(const FirrtlLocations &locations) : locations(locations) {}

  void onInitialize(const InitializeParams &, Callback<json::Value> reply) {
    json::Object capabilities{
        {"experimental",
         json::Object{{"firrtlLocationsProvider", true},
                      {"firrtlModules", int64_t(locations.size())}}}};
    reply(json::Object{
        {"serverInfo", json::Object{{"name", "circt-firrtl-lsp-server"},
                                    {"version", "0.0.1"}}},
        {"capabilities", std::move(capabilities)}});
  }
  void onInitialized(const InitializedParams &) {}
  void onShutdown(const NoParams &, Callback<std::nullptr_t> reply) {
    shutdownRequestReceived = true;
    reply(nullptr);
  }

  void onLocations(const LocationsParams &params, Callback<json::Value> reply) {
    std::optional<StringRef> instance;
    if (params.instance)
      instance = *params.instance;
    reply(locations.locationsOf(params.module, params.signal, instance));
  }
  void onSignalsAt(const SignalsAtParams &params, Callback<json::Value> reply) {
    reply(locations.signalsAt(params.file, unsigned(params.line)));
  }

  const FirrtlLocations &locations;
  bool shutdownRequestReceived = false;
};

/// Parses `path` and adds its modules to `locations`.
bool load(StringRef path, mlir::MLIRContext &context,
          FirrtlLocations &locations) {
  auto buffer = MemoryBuffer::getFile(path);
  if (!buffer) {
    Logger::error("Cannot read {0}: {1}", path, buffer.getError().message());
    return false;
  }
  SourceMgr sourceMgr;
  sourceMgr.AddNewSourceBuffer(std::move(*buffer), SMLoc());
  mlir::SourceMgrDiagnosticHandler diagnostics(sourceMgr, &context, errs());
  mlir::TimingScope timing;
  circt::firrtl::FIRParserOptions options;
  options.numAnnotationFiles = 0;
  auto circuit =
      circt::firrtl::importFIRFile(sourceMgr, &context, timing, options);
  if (!circuit) {
    Logger::error("Cannot parse {0}", path);
    return false;
  }
  locations.add(*circuit, path);
  return true;
}

} // namespace

int main(int argc, char **argv) {
  setBugReportMsg(circt::circtBugReportMsg);

  cl::list<std::string> firFiles{
      "fir", cl::desc("FIRRTL files to answer about (repeatable)"),
      cl::value_desc("file")};
  cl::opt<Logger::Level> logLevel{
      "log", cl::desc("Verbosity of log messages written to stderr"),
      cl::values(
          clEnumValN(Logger::Level::Error, "error", "Error messages only"),
          clEnumValN(Logger::Level::Info, "info",
                     "High level execution tracing"),
          clEnumValN(Logger::Level::Debug, "verbose", "Low level details")),
      cl::init(Logger::Level::Info)};
  cl::opt<bool> litTest{
      "lit-test",
      cl::desc("Read messages delimited by `// -----` lines and pretty-print "
               "the replies. Intended to simplify lit tests"),
      cl::init(false)};
  cl::ParseCommandLineOptions(argc, argv, "FIRRTL source location server");

  Logger::setLogLevel(litTest ? Logger::Level::Debug : logLevel);

  // Parse everything up front: queries are answered from the index.
  mlir::MLIRContext context;
  FirrtlLocations locations;
  bool loaded = true;
  for (auto &file : firFiles)
    loaded &= load(file, context, locations);
  if (!loaded)
    return 1;

  (void)sys::ChangeStdinToBinary();
  JSONTransport transport(stdin, outs(),
                          litTest ? JSONStreamStyle::Delimited
                                  : JSONStreamStyle::Standard,
                          /*prettyOutput=*/litTest);
  LSPServer server(locations);
  MessageHandler handler(transport);
  handler.method("initialize", &server, &LSPServer::onInitialize);
  handler.notification("initialized", &server, &LSPServer::onInitialized);
  handler.method("shutdown", &server, &LSPServer::onShutdown);
  handler.method("circt/firrtlLocations", &server, &LSPServer::onLocations);
  handler.method("circt/firrtlSignalsAt", &server, &LSPServer::onSignalsAt);

  if (Error error = transport.run(handler)) {
    Logger::error("Transport error: {0}", error);
    consumeError(std::move(error));
    return 1;
  }
  return server.shutdownRequestReceived ? 0 : 1;
}
