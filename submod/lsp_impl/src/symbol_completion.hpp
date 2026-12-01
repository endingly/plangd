#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "completion.hpp"

namespace ptx_frontend::binding {
class SymbolTable;
struct Symbol;
}

namespace plangd {

/// A visible spelling and its declaration, borrowed from the snapshot's table.
struct SymbolCandidate {
  std::string spelling;
  const ptx_frontend::binding::Symbol* declaration;
};

/// The matches found within the per-request completion budget.
struct SymbolCandidates {
  std::vector<SymbolCandidate> items;
  bool incomplete = false;
};

/// A predefined register and its SDK-derived declaration.
struct SpecialRegisterCandidate {
  std::string_view spelling;
  std::string_view declaration;
};

/// Finds matching registers or direct-branch labels visible at the instruction.
SymbolCandidates completeSymbols(const ptx_frontend::binding::SymbolTable& table,
                                 const SymbolCompletion& completion);

/// Finds predefined registers matching the prefix and any known target.
std::vector<SpecialRegisterCandidate> completeSpecialRegisters(
    std::string_view prefix, const ptx_frontend::resolved_ir::checker::TargetInfo* target);

/// Finds valid selectors for a predefined or locally declared vector register.
std::vector<std::string_view> completeRegisterComponents(
    const ptx_frontend::binding::SymbolTable* table,
    const RegisterComponentCompletion& completion,
    const ptx_frontend::resolved_ir::checker::TargetInfo* target);

}  // namespace plangd
