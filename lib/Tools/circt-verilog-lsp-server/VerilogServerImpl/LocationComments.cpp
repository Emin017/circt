//===- LocationComments.cpp - Source locations in Verilog comments --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "LocationComments.h"

#include <algorithm>

using namespace circt::lsp;

llvm::SmallVector<LocationCommentEntry, 2>
circt::lsp::parseLocationComment(llvm::StringRef comment) {
  llvm::SmallVector<LocationCommentEntry, 2> out;
  llvm::StringRef text = comment.trim();
  if (text.consume_front("@[")) {
    auto end = text.find(']');
    if (end == llvm::StringRef::npos)
      return out;
    text = text.take_front(end);
  }

  llvm::StringRef file;
  while (!text.empty()) {
    // One entry, up to the next comma outside braces.
    size_t end = 0;
    int depth = 0;
    for (; end < text.size(); ++end) {
      char c = text[end];
      if (c == '{')
        ++depth;
      else if (c == '}')
        --depth;
      else if (c == ',' && depth == 0)
        break;
    }
    llvm::StringRef entry = text.take_front(end).trim();
    text = text.drop_front(std::min(end + 1, text.size())).ltrim();

    // `[file]:line:column` or `[file]:line:{column, ...}`.
    auto [rest, columns] = entry.rsplit(':');
    auto [filePart, lineText] = rest.rsplit(':');
    if (columns.empty() || rest == entry || filePart == rest)
      continue;
    unsigned line;
    if (lineText.trim().getAsInteger(10, line))
      continue;
    if (!filePart.trim().empty())
      file = filePart.trim();
    if (file.empty())
      continue;

    columns = columns.trim();
    bool several = columns.starts_with("{") && columns.ends_with("}");
    if (several)
      columns = columns.drop_front().drop_back();
    bool first = true;
    while (!columns.empty()) {
      auto [columnText, next] =
          several ? columns.split(',')
                  : std::pair<llvm::StringRef, llvm::StringRef>(columns, "");
      columns = next;
      columnText = columnText.trim();
      unsigned column;
      if (columnText.getAsInteger(10, column))
        continue;
      const char *start = first ? entry.data() : columnText.data();
      out.push_back({file, line, column,
                     llvm::StringRef(start, columnText.end() - start)});
      first = false;
    }
  }
  return out;
}

void circt::lsp::forEachLineComment(
    llvm::StringRef text, llvm::function_ref<void(llvm::StringRef)> fn) {
  bool inString = false;
  for (size_t i = 0; i < text.size(); ++i) {
    char c = text[i];
    if (c == '\n') {
      inString = false;
    } else if (inString) {
      if (c == '\\')
        ++i;
      else if (c == '"')
        inString = false;
    } else if (c == '"') {
      inString = true;
    } else if (c == '/' && i + 1 < text.size() && text[i + 1] == '*') {
      auto end = text.find("*/", i + 2);
      i = end == llvm::StringRef::npos ? text.size() : end + 1;
    } else if (c == '/' && i + 1 < text.size() && text[i + 1] == '/') {
      auto end = text.find('\n', i);
      if (end == llvm::StringRef::npos)
        end = text.size();
      fn(text.slice(i + 2, end));
      i = end - 1;
    }
  }
}
