#include "symbol_completion.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

#include <ptx_frontend/base/ptx_special_register.hpp>
#include <ptx_frontend/binding/ptx_symbol_table.hpp>
#include <ptx_frontend/resolved_ir/ptx_resolved_ir_foundation.hpp>

#include "document_syntax.hpp"

namespace plangd {
namespace {

namespace binding = ptx_frontend::binding;
namespace base = ptx_frontend::base;
namespace checker = ptx_frontend::resolved_ir::checker;
using ptx_frontend::SourcePos;

// Compact register groups can describe billions of members without expanding.
constexpr std::size_t kMaxSymbolCandidates = 256;

/// Orders one-based positions as line and byte column.
auto coordinates(SourcePos position) {
  return std::pair{position.line, position.column};
}

/// Finds the innermost scope at the opcode before any incomplete operand.
const binding::Scope* scopeAt(const binding::SymbolTable& table,
                             SourcePos opcode) {
  const binding::Scope* selected = nullptr;
  const auto point = coordinates(opcode);
  for (const auto& scope : table.scopes()) {
    if (scope.range && coordinates(scope.range->start) <= point &&
        point < coordinates(scope.range->end) &&
        (!selected || coordinates(selected->range->start) <
                          coordinates(scope.range->start))) {
      selected = &scope;
    }
  }
  return selected;
}

/// Enumerates only indices whose decimal spelling matches the typed prefix.
bool completeRegisterGroup(std::string_view name, std::uint32_t count,
                           std::string_view prefix, auto&& append) {
  std::size_t expanded = 0;
  const auto emitRange = [&](std::uint64_t first, std::uint64_t last) {
    for (auto index = first; index < last; ++index) {
      if (expanded == kMaxSymbolCandidates ||
          !append(std::string(name) + std::to_string(index))) {
        return false;
      }
      ++expanded;
    }
    return true;
  };
  if (name.starts_with(prefix)) {
    return emitRange(0, count);
  }
  if (!prefix.starts_with(name)) {
    return true;
  }

  const auto digits = prefix.substr(name.size());
  std::uint32_t value = 0;
  const auto end = digits.data() + digits.size();
  const auto [next, error] = std::from_chars(digits.data(), end, value);
  if (error != std::errc{} || next != end ||
      (digits.size() > 1 && digits.front() == '0')) {
    return true;
  }
  if (value == 0) {
    return emitRange(0, std::min(count, 1u));
  }
  for (std::uint64_t first = value, last = first + 1; first < count;
       first *= 10, last *= 10) {
    if (!emitRange(first, std::min(last, static_cast<std::uint64_t>(count)))) {
      return false;
    }
  }
  return true;
}

struct SpecialRegister {
  std::string spelling;
  std::string declaration;
  base::Info info;
};

/// The SDK exposes exact lookup. Keep only spellings and family bounds here.
const std::vector<SpecialRegister>& specialRegisterCatalog() {
  static const auto catalog = [] {
    constexpr std::array<std::string_view, 27> scalars{
        "%laneid", "%warpid", "%nwarpid", "%smid", "%nsmid", "%gridid",
        "%is_explicit_cluster", "%cluster_ctarank", "%cluster_nctarank",
        "%lanemask_eq", "%lanemask_le", "%lanemask_lt", "%lanemask_ge",
        "%lanemask_gt", "%clock", "%clock_hi", "%clock64", "%globaltimer",
        "%globaltimer_lo", "%globaltimer_hi", "%reserved_smem_offset_begin",
        "%reserved_smem_offset_end", "%reserved_smem_offset_cap",
        "%total_smem_size", "%aggr_smem_size", "%dynamic_smem_size",
        "%current_graph_exec",
    };
    constexpr std::array<std::string_view, 8> vectors{
        "%tid", "%ntid", "%ctaid", "%nctaid", "%clusterid", "%nclusterid",
        "%cluster_ctaid", "%cluster_nctaid",
    };
    std::vector<SpecialRegister> registers;
    const auto append = [&registers](std::string spelling) {
      const auto info = base::lookup(spelling);
      if (!info) {
        return;
      }
      const auto* type = base::find_scalar_type_metadata(info->element_type);
      if (!type) {
        return;
      }
      std::string declaration = ".sreg ";
      if (info->vector_width > 1) {
        declaration += ".v" + std::to_string(info->vector_width) + ' ';
      }
      declaration += type->source_spelling;
      declaration += ' ' + spelling + ';';
      registers.push_back({std::move(spelling), std::move(declaration), *info});
    };
    for (const auto name : scalars) {
      append(std::string(name));
    }
    for (const auto name : vectors) {
      append(std::string(name));
      for (const auto component : std::string_view{"xyz"}) {
        append(std::string(name) + '.' + component);
      }
    }
    for (unsigned index = 0; index < 8; ++index) {
      const auto name = "%pm" + std::to_string(index);
      append(name);
      append(name + "_64");
    }
    for (unsigned index = 0; index < 32; ++index) {
      append("%envreg" + std::to_string(index));
    }
    for (unsigned index = 0; index < 2; ++index) {
      append("%reserved_smem_offset_" + std::to_string(index));
    }
    std::ranges::sort(registers, {}, &SpecialRegister::spelling);
    return registers;
  }();
  return catalog;
}

}  // namespace

SymbolCandidates completeSymbols(const binding::SymbolTable& table,
                                 const SymbolCompletion& completion) {
  SymbolCandidates result;
  const auto* scope = scopeAt(table, completion.instruction);
  if (!scope) {
    return result;
  }

  std::vector<binding::ScopeId> visible;
  const binding::Scope* function = nullptr;
  for (const auto* current = scope; current;
       current = current->parent ? &table.scope(*current->parent) : nullptr) {
    visible.push_back(current->id);
    if (current->kind == binding::ScopeKind::Function) {
      function = current;
    }
  }
  if (!function) {
    return result;
  }

  for (const auto& declaration : table.symbols()) {
    if (completion.kind == OperandSymbolKind::BranchLabel) {
      if (declaration.kind != binding::SymbolKind::Label ||
          declaration.scope != function->id) {
        continue;
      }
    } else if (!(completion.kind == OperandSymbolKind::CallTarget &&
                 deviceFunctionTarget(table, declaration)) &&
               (declaration.state_space != base::DeclarationStateSpace::Register ||
                !std::ranges::contains(visible, declaration.scope))) {
      continue;
    }

    const auto append = [&](std::string spelling) {
      // Follow the binder's lexical shadowing and predefined-register precedence.
      const auto lookup = table.lookup(scope->id, spelling);
      if (lookup && lookup->symbol == declaration.id &&
          (completion.kind == OperandSymbolKind::BranchLabel ||
           !binding::isSpecialRegister(spelling))) {
        if (result.items.size() == kMaxSymbolCandidates) {
          return false;
        }
        result.items.push_back({std::move(spelling), &declaration});
      }
      return true;
    };
    bool finished = true;
    if (declaration.parameterized_count) {
      finished = completeRegisterGroup(
          declaration.name, *declaration.parameterized_count, completion.prefix,
          append);
    } else if (declaration.name.starts_with(completion.prefix)) {
      finished = append(declaration.name);
    }
    if (!finished) {
      result.incomplete = true;
      if (result.items.size() == kMaxSymbolCandidates) {
        break;
      }
    }
  }
  std::ranges::sort(result.items, {}, &SymbolCandidate::spelling);
  return result;
}

std::vector<SpecialRegisterCandidate> completeSpecialRegisters(
    std::string_view prefix, const checker::TargetInfo* target) {
  const auto& catalog = specialRegisterCatalog();
  std::vector<SpecialRegisterCandidate> result;
  for (auto it = std::ranges::lower_bound(catalog, prefix, {}, &SpecialRegister::spelling);
       it != catalog.end() && it->spelling.starts_with(prefix); ++it) {
    const auto& info = it->info;
    if (target &&
        (target->ptx_version < checker::PtxVersion{info.minimum_ptx_major,
                                                   info.minimum_ptx_minor} ||
         target->sm_version < info.minimum_sm ||
         (!info.required_capability.empty() &&
          !std::ranges::contains(target->capabilities, info.required_capability)))) {
      continue;
    }
    result.push_back({it->spelling, it->declaration});
  }
  return result;
}

std::vector<std::string_view> completeRegisterComponents(
    const binding::SymbolTable* table, const RegisterComponentCompletion& completion,
    const checker::TargetInfo* target) {
  std::vector<std::string_view> components;
  if (base::lookup(completion.name)) {
    if (completion.writable) {
      return components;
    }
    const auto stem = completion.name + '.';
    for (const auto& candidate : completeSpecialRegisters(stem + completion.prefix, target)) {
      components.push_back(candidate.spelling.substr(stem.size()));
    }
    return components;
  }
  const auto* scope = table ? scopeAt(*table, completion.instruction) : nullptr;
  if (!scope) {
    return components;
  }
  const auto lookup = table->lookup(scope->id, completion.name);
  if (!lookup) {
    return components;
  }
  const auto& symbol = table->symbol(lookup->symbol);
  const auto width = symbol.vector_width.value_or(0);
  if (symbol.state_space != base::DeclarationStateSpace::Register ||
      (width != 2 && width != 4)) {
    return components;
  }
  constexpr std::array<std::string_view, 4> coordinates{"x", "y", "z", "w"};
  constexpr std::array<std::string_view, 4> colors{"r", "g", "b", "a"};
  for (const auto& selectors : {coordinates, colors}) {
    for (const auto name : std::span(selectors).first(width)) {
      if (name.starts_with(completion.prefix)) {
        components.push_back(name);
      }
    }
  }
  return components;
}

}  // namespace plangd
