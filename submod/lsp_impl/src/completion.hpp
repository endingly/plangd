#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <ptx_frontend/common/source_loc.hpp>

namespace ptx_frontend::resolved_ir::checker {
struct TargetInfo;
}

namespace plangd {

/// An opcode prefix and the full single-line mnemonic range it can replace.
struct MnemonicCompletion {
  std::string prefix;
  ptx_frontend::SourceRange range;
};

/// A written modifier before the fragment under the cursor.
struct WrittenModifier {
  std::string spelling;
  ptx_frontend::SourceRange range;
};

/// The instruction and modifier fragment at the cursor in the current text.
struct ModifierCompletion {
  std::string opcode;
  std::vector<WrittenModifier> preceding;
  std::string prefix;
  ptx_frontend::SourceRange range;
};

enum class OperandSymbolKind { Register, WritableRegister, BranchLabel, CallTarget };

constexpr bool isRegisterOperand(OperandSymbolKind kind) {
  return kind == OperandSymbolKind::Register || kind == OperandSymbolKind::WritableRegister;
}

/// An operand spelling and the instruction position identifying its scope.
struct SymbolCompletion {
  OperandSymbolKind kind;
  ptx_frontend::SourcePos instruction;
  std::string prefix;
  ptx_frontend::SourceRange range;
  std::optional<ptx_frontend::SourceRange> special_register_range{};
};

/// The selector under the cursor, where the leading period stays in the source.
struct RegisterComponentCompletion {
  std::string name;
  ptx_frontend::SourcePos instruction;
  std::string prefix;
  ptx_frontend::SourceRange range;
  bool writable = false;
};

/// A modifier spelling from the generated table and the source it replaces.
struct ModifierCandidate {
  std::string_view spelling;
  ptx_frontend::SourceRange range;
};

using InstructionCompletion =
    std::variant<MnemonicCompletion, ModifierCompletion, SymbolCompletion,
                 RegisterComponentCompletion>;

/// Finds a position to complete in an instruction, even in unfinished code.
std::optional<InstructionCompletion> instructionCompletionAt(
    std::string_view text, std::string_view cursor_line,
    ptx_frontend::SourcePos cursor);

/// Reports if any form of an opcode is available for the active known target.
bool mnemonicAvailable(
    std::string_view opcode, const ptx_frontend::resolved_ir::checker::TargetInfo* target);

/// Returns the sorted next spellings accepted by the available modifier orders.
std::vector<ModifierCandidate> modifierCandidates(
    const ModifierCompletion& context, std::string_view cursor_line,
    const ptx_frontend::resolved_ir::checker::TargetInfo* target);

}  // namespace plangd
