#include "documents.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <lsp/error.h>
#include <lsp/server_endpoint.h>
#include <ptx_frontend/binding/ptx_symbol_table.hpp>
#include <ptx_frontend/cst/ptx_cst_parser.hpp>
#include <ptx_frontend/semantic/ptx_declaration_semantics.hpp>
#include <ptx_frontend/syntax/ptx_syntax_lower.hpp>

#include "completion.hpp"
#include "completion_target.hpp"
#include "document_syntax.hpp"
#include "instruction_docs.hpp"
#include "request_logging.hpp"
#include "symbol_completion.hpp"
#include "symbol_rename.hpp"

namespace plangd {
namespace {

namespace binding = ptx_frontend::binding;
namespace cst = ptx_frontend::syntax_cst;
namespace declaration = ptx_frontend::declaration_semantics;

/// Byte span of one line in the document text, excluding its terminator.
struct SourceLine {
  std::size_t offset;
  std::size_t length;
};

/// A snapshot of the editor buffer at the last accepted document version.
struct Document {
  std::string text;
  lsp::Int version;
  std::vector<SourceLine> lines{};
  std::vector<InstructionOccurrence> instructions{};
  std::vector<CompletionTargetRegion> completion_targets{};
  lsp::Array<lsp::DocumentSymbol> outline{};
  std::optional<ptx_frontend::binding::SymbolTable> symbols{};
  DocumentSyntax syntax{};
};

/// A local symbol identity and the exact token selected under the cursor.
struct SymbolSelection {
  binding::SymbolLookup lookup;
  ptx_frontend::SourceRange range;
};

/// Indexes the text by line, treating CRLF as one line break.
std::vector<SourceLine> indexLines(std::string_view text) {
  std::vector<SourceLine> lines;
  std::size_t start = 0;
  auto end = text.find_first_of("\r\n", start);
  while (end != std::string_view::npos) {
    lines.push_back({start, end - start});
    start = end + (text.substr(end).starts_with("\r\n") ? 2 : 1);
    end = text.find_first_of("\r\n", start);
  }
  lines.push_back({start, text.size() - start});
  return lines;
}

/// Borrows the bytes of an indexed line, excluding its line break.
std::string_view lineText(const Document& document, std::size_t line_index) {
  const auto& line = document.lines[line_index];
  return std::string_view(document.text).substr(line.offset, line.length);
}

/// Counts the UTF-16 units contributed by one byte of UTF-8 text.
lsp::Uint utf16Width(char value) {
  const auto byte = static_cast<unsigned char>(value);
  if ((byte & 0xc0) == 0x80) {
    return 0;
  }
  return byte >= 0xf0 ? 2 : 1;
}

/// Converts the frontend's one-based byte position into a UTF-16 LSP position.
lsp::Position toLspPosition(const Document& document,
                            ptx_frontend::SourcePos source) {
  const auto line_index = std::min(
      static_cast<std::size_t>(std::max(source.line, 1) - 1),
      document.lines.size() - 1);
  const auto line = lineText(document, line_index);
  auto byte_column = std::min(
      static_cast<std::size_t>(std::max(source.column, 1) - 1), line.size());
  // A lexer error may land inside a code point. Use its starting boundary.
  while (byte_column != 0 && byte_column < line.size() &&
         utf16Width(line[byte_column]) == 0) {
    --byte_column;
  }

  lsp::Uint utf16_column = 0;
  for (char value : line.substr(0, byte_column)) {
    utf16_column += utf16Width(value);
  }
  return {.line = static_cast<lsp::Uint>(line_index), .character = utf16_column};
}

/// Converts a UTF-16 cursor to a one-based byte position in the same buffer.
std::optional<ptx_frontend::SourcePos> toSourcePosition(
    const Document& document, lsp::Position position) {
  if (position.line >= document.lines.size()) {
    return std::nullopt;
  }
  const auto line = lineText(document, position.line);
  std::size_t byte_column = 0;
  lsp::Uint utf16_column = 0;
  for (char value : line) {
    const auto width = utf16Width(value);
    if (utf16_column + width > position.character) {
      break;
    }
    utf16_column += width;
    ++byte_column;
  }
  return ptx_frontend::SourcePos{static_cast<std::int32_t>(position.line) + 1,
                                 static_cast<std::int32_t>(byte_column) + 1};
}

/// Converts a frontend range using the current document snapshot.
lsp::Range toLspRange(const Document& document, ptx_frontend::SourceRange range) {
  return {.start = toLspPosition(document, range.start),
          .end = toLspPosition(document, range.end)};
}

/// Collects module declarations from the CST, including recovered functions.
lsp::Array<lsp::DocumentSymbol> indexDocumentSymbols(
    const Document& document, const cst::CstFile& file) {
  lsp::Array<lsp::DocumentSymbol> outline;
  const auto* module = file.module();
  if (!module) {
    return outline;
  }

  const auto append = [&](cst::TokenId name, cst::CstTokenRange range,
                          lsp::SymbolKind kind, const std::string& detail) {
    const auto& token = file.token(name);
    outline.push_back({
        .name = token.text,
        .kind = kind,
        .range = toLspRange(document, file.sourceRange(range)),
        .selectionRange = toLspRange(document, token.range),
        .detail = detail,
    });
  };
  for (const auto& item : module->items) {
    if (const auto* function = std::get_if<cst::CstFunction>(&item)) {
      append(function->name, function->token_range, lsp::SymbolKind::Function,
             file.token(function->directive).text);
      continue;
    }
    const auto* storage = std::get_if<cst::CstVariableDeclaration>(&item);
    if (!storage) {
      continue;
    }
    const auto& state_space = file.token(storage->state_space);
    if (state_space.kind != ptx_frontend::TokenKind::DotGlobal &&
        state_space.kind != ptx_frontend::TokenKind::DotConst) {
      continue;
    }
    const auto kind = state_space.kind == ptx_frontend::TokenKind::DotConst
                          ? lsp::SymbolKind::Constant
                          : lsp::SymbolKind::Variable;
    for (const auto& declarator : storage->declarators) {
      // A shared declaration gets a distinct source range for each name.
      const auto range = storage->declarators.size() == 1 ? storage->token_range
                                                         : declarator.token_range;
      append(declarator.name, range, kind, state_space.text);
    }
  }
  return outline;
}

/// Orders frontend positions by line and byte column.
auto coordinates(ptx_frontend::SourcePos point) {
  return std::pair{point.line, point.column};
}

/// Tests a frontend range with an exclusive end position.
bool contains(ptx_frontend::SourceRange range, ptx_frontend::SourcePos point) {
  const auto cursor = coordinates(point);
  return coordinates(range.start) <= cursor && cursor < coordinates(range.end);
}

bool isUnresolvedRegister(const binding::SymbolReference& reference) {
  using Kind = binding::ReferenceKind;
  if (reference.classification != binding::ReferenceClassification::Unresolved ||
      !reference.spelling.starts_with('%')) {
    return false;
  }
  return reference.kind == Kind::InstructionOperand || reference.kind == Kind::Predicate ||
         reference.kind == Kind::CallArgument || reference.kind == Kind::CallReturnParameter ||
         reference.kind == Kind::CallTarget;
}

/// Converts a frontend error to a diagnostic for the current editor snapshot.
lsp::Diagnostic documentDiagnostic(const Document& document,
                                   ptx_frontend::SourceRange range,
                                   std::string message) {
  return {
      .range = toLspRange(document, range),
      .message = std::move(message),
      .severity = lsp::DiagnosticSeverity::Error,
      .source = "plangd",
  };
}

/// Checks a function body and its nested blocks for parser recovery markers.
bool recoveredBody(const std::vector<cst::CstFunctionBodyItem>& body) {
  return std::ranges::any_of(body, [](const auto& item) {
    if (std::holds_alternative<cst::CstRecoveryNode>(item)) {
      return true;
    }
    const auto* block = std::get_if<std::unique_ptr<cst::CstBlock>>(&item);
    return block && *block && recoveredBody((*block)->body);
  });
}

/// Adds semantic errors where the parser retained a reliable declaration context.
void appendSemanticDiagnostics(lsp::PublishDiagnosticsParams& params,
                               const Document& document, const cst::CstFile& file,
                               const ptx_frontend::syntax_ast::AstModule& ast,
                               const binding::SymbolBinding& bound,
                               bool syntax_errors, bool related_information) {
  std::vector<ptx_frontend::SourceRange> recovered_functions;
  if (syntax_errors) {
    const auto* module = file.module();
    for (const auto& item : module->items) {
      if (std::holds_alternative<cst::CstRecoveryNode>(item)) {
        // A missing module declaration can change lookup in any function.
        return;
      }
      if (const auto* function = std::get_if<cst::CstFunction>(&item);
          function && recoveredBody(function->body)) {
        recovered_functions.push_back(file.sourceRange(function->token_range));
      }
    }
  }

  const auto range_key = [](ptx_frontend::SourceRange range) {
    return std::pair{coordinates(range.start), coordinates(range.end)};
  };
  using RangeKey = decltype(range_key({}));
  const auto declarations = declaration::checkDeclarations(ast, bound.table);
  using DeclarationKind = declaration::DeclarationDiagnosticKind;
  std::vector<ptx_frontend::SourceRange> invalid_integers;
  for (const auto& error : declarations) {
    if (error.kind == DeclarationKind::InvalidIntegerLiteral) {
      invalid_integers.push_back(error.range);
    }
  }
  const auto start_key = [](auto range) { return coordinates(range.start); };
  std::ranges::sort(invalid_integers, {}, start_key);

  std::set<std::tuple<RangeKey, std::optional<RangeKey>, std::string_view>> seen;
  const auto append = [&](const auto& error, const char* related_message,
                          std::string_view code = {}) {
    if (std::ranges::any_of(recovered_functions, [&](auto range) {
          return contains(range, error.range.start);
        })) {
      return;
    }
    const auto previous = error.previous_range.transform(range_key);
    if (!seen.emplace(range_key(error.range), previous, error.message).second) {
      return;
    }
    auto diagnostic = documentDiagnostic(document, error.range, error.message);
    if (!code.empty()) {
      diagnostic.code = std::string(code);
    }
    if (related_information && error.previous_range) {
      diagnostic.relatedInformation.emplace().push_back({
          .location = {params.uri, toLspRange(document, *error.previous_range)},
          .message = related_message,
      });
    }
    params.diagnostics.push_back(std::move(diagnostic));
  };
  std::set<RangeKey> unresolved_registers;
  for (const auto& reference : bound.table.references()) {
    if (isUnresolvedRegister(reference)) {
      unresolved_registers.insert(range_key(reference.range));
    }
  }
  for (const auto& error : bound.diagnostics) {
    const bool unresolved_register =
        error.kind == binding::BindDiagnosticKind::UnresolvedReference &&
        unresolved_registers.contains(range_key(error.range));
    append(error, "Previous declaration is here.",
           unresolved_register ? "unresolved-register" : "");
  }
  for (const auto& error : declarations) {
    if (error.kind == DeclarationKind::InvalidArrayDimension ||
        error.kind == DeclarationKind::InvalidInitializerExpression) {
      const auto literal = std::ranges::lower_bound(
          invalid_integers, coordinates(error.range.start), {}, start_key);
      // The literal diagnostic explains why this expression could not be evaluated.
      if (literal != invalid_integers.end() &&
          coordinates(literal->end) <= coordinates(error.range.end)) {
        continue;
      }
    }
    append(error, "Related source location.");
  }
}

/// Analyzes the editor snapshot and replaces its diagnostics, even when empty.
void publishDiagnostics(lsp::ServerEndpoint& endpoint,
                        const lsp::DocumentUri& uri, Document& document,
                        bool related_information) {
  document.lines = indexLines(document.text);
  auto result = ptx_frontend::PtxCstParser(document.text).parseModule();
  lsp::PublishDiagnosticsParams params{
      .uri = uri, .diagnostics = {}, .version = document.version};
  params.diagnostics.reserve(result.diagnostics.size());
  for (auto& error : result.diagnostics) {
    params.diagnostics.push_back(documentDiagnostic(document, error.range,
                                                   std::move(error.message)));
  }
  if (result) {
    document.instructions = indexInstructions(*result);
    document.completion_targets = indexCompletionTargets(*result);
    document.outline = indexDocumentSymbols(document, *result);
    auto ast = ptx_frontend::lowerSyntaxModule(*result);
    for (auto& error : ast.diagnostics) {
      params.diagnostics.push_back(documentDiagnostic(document, error.range,
                                                     std::move(error.message)));
    }
    if (ast) {
      auto bound = binding::bindSymbols(*ast);
      if (ast.diagnostics.empty()) {
        appendSemanticDiagnostics(params, document, *result, *ast, bound,
                                  !result.diagnostics.empty(), related_information);
      }
      document.symbols = std::move(bound.table);
    }
    document.syntax = indexDocumentSyntax(*result, document.symbols ? &*document.symbols : nullptr);
  }
  endpoint.textDocumentPublishDiagnostics(params);
}

/// Identifies the local symbols used by hover, highlight and rename.
bool isNavigable(const binding::Symbol& symbol) {
  return symbol.kind == binding::SymbolKind::Label ||
         symbol.state_space == ptx_frontend::base::DeclarationStateSpace::Register;
}

bool isModuleData(const binding::SymbolTable& symbols, const binding::Symbol& symbol) {
  using StateSpace = ptx_frontend::base::DeclarationStateSpace;
  return symbol.kind == binding::SymbolKind::Variable &&
         symbol.scope == symbols.moduleScope() &&
         (symbol.state_space == StateSpace::Global ||
          symbol.state_space == StateSpace::Constant);
}

/// Borrows the bound reference covering the cursor, if one exists.
const binding::SymbolReference* referenceAt(const binding::SymbolTable& symbols,
                                            ptx_frontend::SourcePos source) {
  const auto& references = symbols.references();
  const auto reference = std::ranges::find_if(references, [&](const auto& ref) {
    return ref.target && contains(ref.range, source);
  });
  return reference == references.end() ? nullptr : &*reference;
}

/// Selects a bound reference or a declaration at the cursor.
std::optional<SymbolSelection> symbolAt(
    const binding::SymbolTable& symbols, ptx_frontend::SourcePos source,
    bool include_module_symbols = false) {
  const auto supported = [&](const binding::Symbol& symbol) {
    return isNavigable(symbol) ||
           (include_module_symbols &&
            (isModuleData(symbols, symbol) || deviceFunctionTarget(symbols, symbol)));
  };
  if (const auto* reference = referenceAt(symbols, source)) {
    const auto target = *reference->target;
    if (supported(symbols.symbol(target.symbol))) {
      return SymbolSelection{target, reference->range};
    }
    return std::nullopt;
  }
  for (const auto& symbol : symbols.symbols()) {
    if (!supported(symbol)) {
      continue;
    }
    // Selecting a group declaration covers all of its numbered members.
    const binding::SymbolLookup lookup{symbol.id, std::nullopt};
    if (contains(symbol.declaration_range, source)) {
      return SymbolSelection{lookup, symbol.declaration_range};
    }
    for (const auto& declaration : symbols.declarationOccurrences(symbol.id)) {
      if (contains(declaration.range, source)) {
        return SymbolSelection{lookup, declaration.range};
      }
    }
  }
  return std::nullopt;
}

/// Collects the selected declaration and use sites in source order.
std::vector<ptx_frontend::SourceRange> symbolOccurrences(
    const binding::SymbolTable& symbols, binding::SymbolLookup target,
    bool include_declaration) {
  std::vector<ptx_frontend::SourceRange> ranges;
  const auto* function = deviceFunctionTarget(symbols, symbols.symbol(target.symbol));
  const auto matches = [&](binding::SymbolId id) {
    return function ? deviceFunctionTarget(symbols, symbols.symbol(id)) == function
                    : id == target.symbol;
  };
  const auto append_declarations = [&](binding::SymbolId id) {
    const auto declarations = symbols.declarationOccurrences(id);
    if (declarations.empty()) {
      ranges.push_back(symbols.symbol(id).declaration_range);
    }
    for (const auto& declaration : declarations) {
      ranges.push_back(declaration.range);
    }
  };
  if (include_declaration) {
    if (function) {
      for (const auto& symbol : symbols.symbols()) {
        if (matches(symbol.id)) {
          append_declarations(symbol.id);
        }
      }
    } else {
      append_declarations(target.symbol);
    }
  }
  for (const auto& reference : symbols.references()) {
    if (reference.target &&
        (!function || reference.kind == binding::ReferenceKind::CallTarget) &&
        matches(reference.target->symbol) &&
        (!target.parameterized_index ||
         reference.target->parameterized_index == target.parameterized_index)) {
      ranges.push_back(reference.range);
    }
  }
  std::ranges::sort(ranges, {}, [](const auto& range) {
    return std::pair{coordinates(range.start), coordinates(range.end)};
  });
  const auto duplicates = std::ranges::unique(ranges);
  ranges.erase(duplicates.begin(), duplicates.end());
  return ranges;
}

/// Finds bound references in the current snapshot, including declarations on request.
lsp::TextDocumentReferencesResult findReferences(
    const Document& document, const lsp::DocumentUri& uri, lsp::Position position,
    bool include_declaration) {
  const auto source = toSourcePosition(document, position);
  if (!source) {
    return nullptr;
  }
  const auto& symbols = document.symbols;
  if (!symbols) {
    return nullptr;
  }
  const auto target = symbolAt(*symbols, *source, true);
  if (!target) {
    return nullptr;
  }

  const auto ranges = symbolOccurrences(*symbols, target->lookup, include_declaration);
  lsp::Array<lsp::Location> locations;
  locations.reserve(ranges.size());
  for (const auto& range : ranges) {
    locations.push_back({.uri = uri, .range = toLspRange(document, range)});
  }
  return locations;
}

/// Highlights the occurrences of the selected local register, group member or label.
lsp::TextDocumentDocumentHighlightResult highlightSymbol(
    const Document& document, lsp::Position position) {
  const auto source = toSourcePosition(document, position);
  if (!source || !document.symbols) {
    return nullptr;
  }
  const auto target = symbolAt(*document.symbols, *source);
  if (!target) {
    return nullptr;
  }
  const auto ranges = symbolOccurrences(*document.symbols, target->lookup, true);
  lsp::Array<lsp::DocumentHighlight> highlights;
  highlights.reserve(ranges.size());
  for (const auto& range : ranges) {
    highlights.push_back({.range = toLspRange(document, range)});
  }
  return highlights;
}

/// A selected local register, register group, or label in the current snapshot.
struct RenameTarget {
  const binding::SymbolTable& symbols;
  SymbolSelection selection;
};

/// Resolves a rename target, requiring the declaration for a register group.
std::optional<RenameTarget> renameTargetAt(const Document& document,
                                          lsp::Position position) {
  const auto source = toSourcePosition(document, position);
  if (!source) {
    return std::nullopt;
  }
  const auto& symbols = document.symbols;
  if (!symbols) {
    return std::nullopt;
  }
  const auto selection = symbolAt(*symbols, *source);
  if (!selection) {
    return std::nullopt;
  }
  const auto& symbol = symbols->symbol(selection->lookup.symbol);
  if (selection->lookup.parameterized_index ||
      symbol.linkage != binding::SymbolLinkage::None ||
      binding::isSpecialRegister(symbol.name)) {
    return std::nullopt;
  }
  return RenameTarget{*symbols, *selection};
}

/// Reports the selected spelling and its exact range for the editor input box.
lsp::TextDocumentPrepareRenameResult prepareRename(const Document& document,
                                                   lsp::Position position) {
  const auto target = renameTargetAt(document, position);
  if (!target) {
    return nullptr;
  }
  return lsp::PrepareRenameResult{lsp::PrepareRenamePlaceholder{
      .range = toLspRange(document, target->selection.range),
      .placeholder = target->symbols.symbol(target->selection.lookup.symbol).name,
  }};
}

/// Computes a complete rename edit from the current buffer without mutating it.
lsp::TextDocumentRenameResult renameSymbol(const Document& document,
                                          const lsp::DocumentUri& uri,
                                          lsp::Position position,
                                          const std::string& new_name,
                                          bool versioned_edits) {
  const auto target = renameTargetAt(document, position);
  if (!target) {
    throw lsp::RequestError(
        lsp::MessageError::RequestFailed,
        "Select a PTX register, register group declaration, or branch label to rename.");
  }
  const auto& symbol = target->symbols.symbol(target->selection.lookup.symbol);
  if (symbol.name == new_name) {
    return nullptr;
  }

  auto ranges = symbolOccurrences(target->symbols, target->selection.lookup, true);
  if (symbol.parameterized_count) {
    const auto base_width = static_cast<std::int32_t>(symbol.name.size());
    for (auto& range : ranges) {
      // A group's declaration is already just its base; references add an index.
      if (range.start.line == range.end.line &&
          range.end.column - range.start.column > base_width) {
        range.end.column = range.start.column + base_width;
      }
    }
  }
  std::vector<RenameOccurrence> occurrences;
  occurrences.reserve(ranges.size());
  for (const auto& range : ranges) {
    const auto& line = document.lines.at(static_cast<std::size_t>(range.start.line - 1));
    occurrences.push_back(
        {range, line.offset + static_cast<std::size_t>(range.start.column - 1)});
  }
  if (const auto error = validateSymbolRename(document.text, target->symbols, symbol,
                                               occurrences, new_name)) {
    throw lsp::RequestError(lsp::MessageError::RequestFailed, std::string(*error));
  }

  lsp::WorkspaceEdit result;
  if (versioned_edits) {
    lsp::TextDocumentEdit edit;
    edit.textDocument.uri = uri;
    edit.textDocument.version = document.version;
    edit.edits.reserve(ranges.size());
    for (const auto& range : ranges) {
      edit.edits.emplace_back(lsp::TextEdit{toLspRange(document, range), new_name});
    }
    result.documentChanges.emplace().emplace_back(std::move(edit));
  } else {
    auto& edits = result.changes.emplace()[uri];
    edits.reserve(ranges.size());
    for (const auto& range : ranges) {
      edits.push_back({toLspRange(document, range), new_name});
    }
  }
  return result;
}

/// Resolves local references and prefers a device function's body when present.
lsp::TextDocumentDefinitionResult findDefinition(const Document& document,
                                                 const lsp::DocumentUri& uri,
                                                 lsp::Position position) {
  const auto source = toSourcePosition(document, position);
  if (!source || !document.symbols) {
    return nullptr;
  }
  const auto* reference = referenceAt(*document.symbols, *source);
  if (!reference) {
    return nullptr;
  }
  const auto& symbol = document.symbols->symbol(reference->target->symbol);
  auto range = symbol.declaration_range;
  const auto* function = reference->kind == binding::ReferenceKind::CallTarget
                             ? deviceFunctionTarget(*document.symbols, symbol) : nullptr;
  if (function) {
    range = function->declaration_range;
    if (const auto declaration = document.syntax.functions.find(function->id.value);
        declaration != document.syntax.functions.end()) {
      range = declaration->second.name_range;
    }
  } else if (!isNavigable(symbol) && !isModuleData(*document.symbols, symbol)) {
    return nullptr;
  }
  return lsp::Definition{lsp::Location{.uri = uri, .range = toLspRange(document, range)}};
}

/// Converts brace spans to folding ranges for the client's supported granularity.
lsp::Array<lsp::FoldingRange> foldingRanges(const Document& document, bool line_only) {
  lsp::Array<lsp::FoldingRange> folds;
  for (const auto& source : document.syntax.folds) {
    const auto range = toLspRange(document, source);
    if (line_only) {
      // Keep the closing brace visible and retain the outermost fold on a shared line.
      if (range.end.line > range.start.line + 1 &&
          (folds.empty() || folds.back().startLine != range.start.line)) {
        folds.push_back({.startLine = range.start.line, .endLine = range.end.line - 1});
      }
    } else {
      folds.push_back({.startLine = range.start.line,
                       .endLine = range.end.line,
                       .startCharacter = range.start.character,
                       .endCharacter = range.end.character});
    }
  }
  return folds;
}

/// Delta-encodes ordered UTF-16 ranges according to the advertised token legend.
lsp::SemanticTokens semanticTokens(const Document& document) {
  lsp::SemanticTokens result;
  lsp::Position previous{};
  lsp::Uint previous_end = 0;
  for (const auto& token : document.syntax.tokens) {
    const auto range = toLspRange(document, token.range);
    const auto line = range.start.line;
    const auto column = range.start.character;
    if (line != range.end.line || column >= range.end.character ||
        (line == previous.line && column < previous_end)) {
      continue;
    }
    const auto delta_line = line - previous.line;
    const auto delta_start = delta_line == 0 ? column - previous.character : column;
    result.data.append_range(std::array{
        delta_line, delta_start, range.end.character - column,
        static_cast<lsp::Uint>(token.kind), lsp::Uint{0}});
    previous = range.start;
    previous_end = range.end.character;
  }
  return result;
}

/// Maps a call-list cursor to a formal parameter in the single displayed signature.
lsp::TextDocumentSignatureHelpResult signatureHelp(const Document& document,
                                                  lsp::Position position) {
  const auto source = toSourcePosition(document, position);
  if (!source) {
    return nullptr;
  }
  const auto cursor = coordinates(*source);
  const auto call = std::ranges::find_if(document.syntax.calls, [&](const auto& item) {
    return contains(item.range, *source) || item.range.end == *source;
  });
  if (call == document.syntax.calls.end()) {
    return nullptr;
  }
  const auto declaration = document.syntax.functions.find(call->callee.value);
  if (declaration == document.syntax.functions.end()) {
    return nullptr;
  }
  const auto& function = declaration->second;
  lsp::SignatureHelp help{.signatures = {function.signature}, .activeSignature = 0};
  const auto select = [&](const std::optional<CallArguments>& arguments,
                          lsp::Uint offset, std::size_t limit) {
    if (!arguments || cursor < coordinates(arguments->contents.start) ||
        coordinates(arguments->contents.end) < cursor) {
      return;
    }
    const auto comma = std::ranges::upper_bound(arguments->comma_ends, cursor, {}, coordinates);
    const auto index = offset + static_cast<lsp::Uint>(comma - arguments->comma_ends.begin());
    if (index < limit) {
      help.activeParameter = index;
      help.signatures.front().activeParameter = index;
    }
  };
  select(call->returns, 0, function.return_count);
  select(call->inputs, function.return_count, function.signature.parameters->size());
  return help;
}

/// Formats a label, register or module storage declaration for display.
std::string describeSymbol(const ptx_frontend::binding::Symbol& symbol) {
  if (symbol.kind == ptx_frontend::binding::SymbolKind::Label) {
    return symbol.name + ':';
  }
  using StateSpace = ptx_frontend::base::DeclarationStateSpace;
  const auto state = symbol.state_space;
  std::string declaration = state == StateSpace::Global ? ".global " :
                            state == StateSpace::Constant ? ".const " : ".reg ";
  if (symbol.vector_width) {
    declaration += ".v" + std::to_string(*symbol.vector_width) + ' ';
  }
  if (symbol.type) {
    declaration += *symbol.type + ' ';
  }
  declaration += symbol.name;
  if (symbol.parameterized_count) {
    declaration += '<' + std::to_string(*symbol.parameterized_count) + '>';
  }
  declaration += ';';
  return declaration;
}

/// The definition's signature takes precedence over any forward declaration.
const FunctionDeclaration* functionDeclarationFor(
    const Document& document, const binding::Symbol& symbol) {
  const auto* target = deviceFunctionTarget(*document.symbols, symbol);
  if (!target) {
    return nullptr;
  }
  const auto entry = document.syntax.functions.find(target->id.value);
  return entry == document.syntax.functions.end() ? nullptr : &entry->second;
}

std::string_view sourceText(const Document& document, ptx_frontend::SourceRange range) {
  const auto offset = [&document](ptx_frontend::SourcePos position) {
    return document.lines[position.line - 1].offset + position.column - 1;
  };
  const auto start = offset(range.start);
  return std::string_view(document.text).substr(start, offset(range.end) - start);
}

/// Uses PTX code fences when the client requested Markdown hover content.
std::string formatCode(std::string_view text, lsp::MarkupKind kind) {
  if (kind == lsp::MarkupKind::Markdown) {
    return "```ptx\n" + std::string(text) + "\n```";
  }
  return std::string(text);
}

/// Combines documented forms, keeping each syntax next to its description.
std::string describeInstruction(std::span<const InstructionDoc> forms,
                                lsp::MarkupKind kind) {
  std::string text;
  const auto append = [&text](std::string_view paragraph) {
    if (paragraph.empty()) {
      return;
    }
    if (!text.empty()) {
      text += "\n\n";
    }
    text += paragraph;
  };
  for (const auto& form : forms) {
    if (!form.syntax.empty()) {
      append(formatCode(form.syntax, kind));
    }
    append(form.description);
  }
  return text;
}

/// Builds a hover response whose highlight matches the symbol or mnemonic.
lsp::Hover makeHover(const Document& document, ptx_frontend::SourceRange range,
                     std::string text, lsp::MarkupKind kind) {
  return lsp::Hover{
      .contents = lsp::MarkupContent{.kind = kind, .value = std::move(text)},
      .range = toLspRange(document, range),
  };
}

/// Looks up mnemonics first, then bound references in the editor snapshot.
lsp::TextDocumentHoverResult findHover(const Document& document, lsp::Position position,
                                      lsp::MarkupKind kind) {
  const auto source = toSourcePosition(document, position);
  if (!source) {
    return nullptr;
  }

  const auto cursor = coordinates(*source);
  const auto instruction = std::ranges::upper_bound(
      document.instructions, cursor, {}, [](const InstructionOccurrence& entry) {
        return coordinates(entry.range.end);
      });
  if (instruction != document.instructions.end() &&
      coordinates(instruction->range.start) <= cursor) {
    return makeHover(document, instruction->range,
                     describeInstruction(instruction->forms, kind), kind);
  }
  if (!document.symbols) {
    return nullptr;
  }
  const auto* reference = referenceAt(*document.symbols, *source);
  if (!reference) {
    return nullptr;
  }
  const auto& symbol = document.symbols->symbol(reference->target->symbol);
  if (reference->kind == binding::ReferenceKind::CallTarget) {
    if (const auto* function = functionDeclarationFor(document, symbol)) {
      return makeHover(document, reference->range, formatCode(function->signature.label, kind),
                       kind);
    }
  }
  if (isModuleData(*document.symbols, symbol)) {
    const auto storage = document.syntax.module_storage.find(symbol.id.value);
    if (storage != document.syntax.module_storage.end()) {
      return makeHover(document, reference->range,
                       formatCode(sourceText(document, storage->second), kind), kind);
    }
  } else if (!isNavigable(symbol)) {
    return nullptr;
  }
  return makeHover(document, reference->range,
                   formatCode(describeSymbol(symbol), kind), kind);
}

/// Builds a completion item that replaces the requested single-line range.
lsp::CompletionItem completionItem(
    std::string_view spelling, lsp::Range range,
    lsp::CompletionItemKind kind = lsp::CompletionItemKind::Keyword) {
  return {
      .label = std::string(spelling),
      .kind = kind,
      .textEdit = lsp::TextEdit{.range = range, .newText = std::string(spelling)},
  };
}

/// Completes instruction heads and symbolic operands in the current snapshot.
lsp::TextDocumentCompletionResult completeInstruction(const Document& document,
                                                      lsp::Position position) {
  const auto source = toSourcePosition(document, position);
  if (!source) {
    return nullptr;
  }
  const auto line = lineText(document, position.line);
  const auto context = instructionCompletionAt(document.text, line, *source);
  if (!context) {
    return nullptr;
  }

  lsp::Array<lsp::CompletionItem> items;
  const auto* target = completionTargetAt(document.completion_targets, *source);
  if (const auto* component = std::get_if<RegisterComponentCompletion>(&*context)) {
    const auto& table = document.symbols;
    const auto range = toLspRange(document, component->range);
    for (const auto name : completeRegisterComponents(table ? &*table : nullptr,
                                                       *component, target)) {
      items.push_back(completionItem(name, range, lsp::CompletionItemKind::Field));
    }
    if (items.empty()) {
      return nullptr;
    }
    return items;
  }
  if (const auto* symbol = std::get_if<SymbolCompletion>(&*context)) {
    const auto& table = document.symbols;
    const auto candidates = table ? completeSymbols(*table, *symbol) : SymbolCandidates{};
    const auto range = toLspRange(document, symbol->range);
    const auto kind = symbol->kind == OperandSymbolKind::BranchLabel
                          ? lsp::CompletionItemKind::Reference
                          : lsp::CompletionItemKind::Variable;
    for (const auto& candidate : candidates.items) {
      auto item = completionItem(candidate.spelling, range, kind);
      if (const auto* function = functionDeclarationFor(document, *candidate.declaration)) {
        item.kind = lsp::CompletionItemKind::Function;
        item.detail = function->signature.label;
      } else {
        item.detail = describeSymbol(*candidate.declaration);
      }
      items.push_back(std::move(item));
    }
    if (symbol->kind == OperandSymbolKind::Register) {
      const auto special_range =
          toLspRange(document, symbol->special_register_range.value_or(symbol->range));
      for (const auto& candidate : completeSpecialRegisters(symbol->prefix, target)) {
        auto item = completionItem(candidate.spelling, special_range, kind);
        item.detail = std::string(candidate.declaration);
        items.push_back(std::move(item));
      }
      std::ranges::sort(items, {}, &lsp::CompletionItem::label);
    }
    if (candidates.incomplete) {
      return lsp::CompletionList{.isIncomplete = true, .items = std::move(items)};
    }
    if (items.empty()) {
      return nullptr;
    }
    return items;
  }

  if (const auto* modifier = std::get_if<ModifierCompletion>(&*context)) {
    for (const auto& candidate : modifierCandidates(*modifier, line, target)) {
      items.push_back(completionItem(candidate.spelling,
                                     toLspRange(document, candidate.range)));
    }
    return items;
  }

  const auto& mnemonic = std::get<MnemonicCompletion>(*context);
  const auto range = toLspRange(document, mnemonic.range);
  const auto opcodes = instructionOpcodes();
  const std::string_view prefix = mnemonic.prefix;
  for (auto it = std::ranges::lower_bound(opcodes, prefix);
       it != opcodes.end() && it->starts_with(prefix); ++it) {
    if (!mnemonicAvailable(*it, target)) {
      continue;
    }
    auto item = completionItem(*it, range);
    const auto forms = findInstructionDocs(*it);
    if (!forms.empty()) {
      item.documentation = describeInstruction(forms, lsp::MarkupKind::PlainText);
    }
    items.push_back(std::move(item));
  }
  return items;
}

}  // namespace

void registerDocumentHandlers(lsp::ServerEndpoint& endpoint,
                              std::shared_ptr<const DocumentClientOptions> options,
                              Logger logger) {
  namespace notifications = lsp::notifications;
  namespace requests = lsp::requests;
  using Documents = std::unordered_map<lsp::DocumentUri, Document>;
  auto documents = std::make_shared<Documents>();
  endpoint.onTextDocumentDidOpen(withRequestLogging<notifications::TextDocumentDidOpen>(
      logger, [&endpoint, documents, options](lsp::DidOpenTextDocumentParams&& params) {
        auto& item = params.textDocument;
        if (item.languageId != "ptx" && !item.uri.path().ends_with(".ptx")) {
          return;
        }
        auto [entry, inserted] = documents->try_emplace(
            std::move(item.uri), Document{std::move(item.text), item.version});
        if (inserted) {
          publishDiagnostics(endpoint, entry->first, entry->second,
                             options->diagnostic_related_information);
        }
      }));

  endpoint.onTextDocumentDidChange(withRequestLogging<notifications::TextDocumentDidChange>(
      logger, [&endpoint, documents, options](lsp::DidChangeTextDocumentParams&& params) {
        const auto& item = params.textDocument;
        auto entry = documents->find(item.uri);
        if (entry == documents->end() || item.version <= entry->second.version ||
            params.contentChanges.empty()) {
          return;
        }
        // The final whole-document change supersedes all preceding changes.
        auto* change = std::get_if<lsp::TextDocumentContentChangeWholeDocument>(
            &params.contentChanges.back());
        if (change == nullptr) {
          return;
        }
        entry->second = Document{std::move(change->text), item.version};
        publishDiagnostics(endpoint, entry->first, entry->second,
                           options->diagnostic_related_information);
      }));

  endpoint.onTextDocumentDidClose(withRequestLogging<notifications::TextDocumentDidClose>(
      logger, [&endpoint, documents](lsp::DidCloseTextDocumentParams&& params) {
        auto& uri = params.textDocument.uri;
        if (documents->erase(uri) != 0) {
          endpoint.textDocumentPublishDiagnostics(
              {.uri = std::move(uri), .diagnostics = {}});
        }
      }));

  endpoint.onTextDocumentDocumentSymbol(withRequestLogging<requests::TextDocumentDocumentSymbol>(
      logger, [documents, options](lsp::DocumentSymbolParams&& params)
          -> lsp::TextDocumentDocumentSymbolResult {
        const auto entry = documents->find(params.textDocument.uri);
        if (entry == documents->end()) {
          return nullptr;
        }
        if (options->hierarchical_document_symbols) {
          return entry->second.outline;
        }
        lsp::Array<lsp::SymbolInformation> symbols;
        symbols.reserve(entry->second.outline.size());
        for (const auto& symbol : entry->second.outline) {
          symbols.push_back({
              {.name = symbol.name, .kind = symbol.kind},
              {.uri = entry->first, .range = symbol.selectionRange},
          });
        }
        return symbols;
      }));

  endpoint.onTextDocumentDefinition(withRequestLogging<requests::TextDocumentDefinition>(
      logger, [documents](lsp::DefinitionParams&& params)
          -> lsp::TextDocumentDefinitionResult {
        const auto entry = documents->find(params.textDocument.uri);
        if (entry == documents->end()) {
          return nullptr;
        }
        return findDefinition(entry->second, entry->first, params.position);
      }));

  endpoint.onTextDocumentReferences(withRequestLogging<requests::TextDocumentReferences>(
      logger, [documents](lsp::ReferenceParams&& params)
          -> lsp::TextDocumentReferencesResult {
        const auto entry = documents->find(params.textDocument.uri);
        if (entry == documents->end()) {
          return nullptr;
        }
        return findReferences(entry->second, entry->first, params.position,
                              params.context.includeDeclaration);
      }));

  endpoint.onTextDocumentDocumentHighlight(
      withRequestLogging<requests::TextDocumentDocumentHighlight>(
          logger, [documents](lsp::DocumentHighlightParams&& params)
                      -> lsp::TextDocumentDocumentHighlightResult {
            const auto entry = documents->find(params.textDocument.uri);
            if (entry == documents->end()) {
              return nullptr;
            }
            return highlightSymbol(entry->second, params.position);
          }));

  endpoint.onTextDocumentFoldingRange(withRequestLogging<requests::TextDocumentFoldingRange>(
      logger, [documents, options](lsp::FoldingRangeParams&& params)
          -> lsp::TextDocumentFoldingRangeResult {
        const auto entry = documents->find(params.textDocument.uri);
        if (entry == documents->end()) {
          return nullptr;
        }
        return foldingRanges(entry->second, options->line_folding_only);
      }));

  endpoint.onTextDocumentSemanticTokensFull(
      withRequestLogging<requests::TextDocumentSemanticTokensFull>(
          logger, [documents](lsp::SemanticTokensParams&& params)
                      -> lsp::TextDocumentSemanticTokensFullResult {
            const auto entry = documents->find(params.textDocument.uri);
            if (entry == documents->end()) {
              return nullptr;
            }
            return semanticTokens(entry->second);
          }));

  endpoint.onTextDocumentSignatureHelp(withRequestLogging<requests::TextDocumentSignatureHelp>(
      logger, [documents](lsp::SignatureHelpParams&& params)
          -> lsp::TextDocumentSignatureHelpResult {
        const auto entry = documents->find(params.textDocument.uri);
        if (entry == documents->end()) {
          return nullptr;
        }
        return signatureHelp(entry->second, params.position);
      }));

  endpoint.onTextDocumentPrepareRename(withRequestLogging<requests::TextDocumentPrepareRename>(
      logger, [documents](lsp::PrepareRenameParams&& params)
          -> lsp::TextDocumentPrepareRenameResult {
        const auto entry = documents->find(params.textDocument.uri);
        if (entry == documents->end()) {
          return nullptr;
        }
        return prepareRename(entry->second, params.position);
      }));

  endpoint.onTextDocumentRename(withRequestLogging<requests::TextDocumentRename>(
      logger, [documents, options](lsp::RenameParams&& params)
          -> lsp::TextDocumentRenameResult {
        const auto entry = documents->find(params.textDocument.uri);
        if (entry == documents->end()) {
          throw lsp::RequestError(lsp::MessageError::RequestFailed,
                                  "The PTX document is not open.");
        }
        return renameSymbol(entry->second, entry->first, params.position,
                            params.newName, options->versioned_edits);
      }));

  endpoint.onTextDocumentCompletion(withRequestLogging<requests::TextDocumentCompletion>(
      logger, [documents](lsp::CompletionParams&& params)
          -> lsp::TextDocumentCompletionResult {
        const auto entry = documents->find(params.textDocument.uri);
        if (entry == documents->end()) {
          return nullptr;
        }
        return completeInstruction(entry->second, params.position);
      }));

  endpoint.onTextDocumentHover(withRequestLogging<requests::TextDocumentHover>(
      logger, [documents, options = std::move(options)](lsp::HoverParams&& params)
          -> lsp::TextDocumentHoverResult {
        const auto entry = documents->find(params.textDocument.uri);
        if (entry == documents->end()) {
          return nullptr;
        }
        return findHover(entry->second, params.position, options->hover_kind);
      }));
}

}  // namespace plangd
