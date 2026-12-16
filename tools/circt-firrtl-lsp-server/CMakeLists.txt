set(LLVM_LINK_COMPONENTS
  Support
  SupportLSP
)

add_circt_tool(circt-firrtl-lsp-server
  circt-firrtl-lsp-server.cpp
  FirrtlLocations.cpp
)
llvm_update_compile_flags(circt-firrtl-lsp-server)
target_link_libraries(circt-firrtl-lsp-server PRIVATE
  CIRCTImportFIRFile
  CIRCTFIRRTL
  CIRCTSupport
  MLIRIR
  MLIRSupport
)
