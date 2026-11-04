#ifndef KIRN_LSP_LSP_H
#define KIRN_LSP_LSP_H

#include <iosfwd>
#include <string>

namespace kirn::lsp {

// Runs one JSON-RPC/LSP session over the supplied streams.  The transport is
// deliberately independent of the compiler so it can be reused by later
// compiler-service phases without adding another executable.
int runStdio(std::istream& in, std::ostream& out, const std::string& logPath = {});

}  // namespace kirn::lsp

#endif
