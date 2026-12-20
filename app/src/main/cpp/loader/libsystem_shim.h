// A tiny libSystem replacement: the handful of C functions the Stage 3 test
// programs need. Everything here is a plain C-ABI function; Darwin and Linux
// AArch64 agree on the calling convention for non-variadic calls.
#pragma once

#include "loader.h"

namespace ilayer::loader {

class LibSystemShim : public SymbolResolver {
public:
    void* resolve(const std::string& library, const std::string& symbol) override;
    // Names (with the leading underscore) of every provided symbol.
    static std::vector<std::string> providedSymbols();
};

}  // namespace ilayer::loader
