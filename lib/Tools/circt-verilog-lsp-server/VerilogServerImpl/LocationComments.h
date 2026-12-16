//===- LocationComments.h - Source locations in Verilog comments ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// ExportVerilog ends lines with comments naming the source locations of what
// they emit, in one of two styles:
//
//   // a.scala:1:2, :3:4, b.scala:5:{6,7}
//   // @[a.scala:1:2, :3:4, b.scala:5:{6,7}]
//
// An empty file name repeats the previous one; `{6,7}` lists several columns
// on the same line.
//
//===----------------------------------------------------------------------===//

#ifndef LIB_CIRCT_TOOLS_CIRCT_VERILOG_LSP_SERVER_LOCATIONCOMMENTS_H_
#define LIB_CIRCT_TOOLS_CIRCT_VERILOG_LSP_SERVER_LOCATIONCOMMENTS_H_

#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"

namespace circt {
namespace lsp {

/// One source location named by a comment.
struct LocationCommentEntry {
  /// The file, as written in the comment.
  llvm::StringRef file;
  /// 1-based line and column.
  unsigned line = 0;
  unsigned column = 0;
  /// The characters of the comment that name this location: the whole
  /// `file:line:column` for the first column of an entry, the column alone
  /// for the others.
  llvm::StringRef text;
};

/// The source locations in `comment`, the text after `//`. Comments that are
/// not location comments yield nothing.
llvm::SmallVector<LocationCommentEntry, 2>
parseLocationComment(llvm::StringRef comment);

/// Calls `fn` with the text after `//` of each line comment in `text`.
/// Comments inside string literals are skipped.
void forEachLineComment(llvm::StringRef text,
                        llvm::function_ref<void(llvm::StringRef)> fn);

} // namespace lsp
} // namespace circt

#endif // LIB_CIRCT_TOOLS_CIRCT_VERILOG_LSP_SERVER_LOCATIONCOMMENTS_H_
