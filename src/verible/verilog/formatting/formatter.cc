// Copyright 2017-2020 The Verible Authors.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "verible/verilog/formatting/formatter.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "absl/log/die_if_null.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "slang/diagnostics/Diagnostics.h"
#include "slang/parsing/Lexer.h"
#include "slang/parsing/LexerFacts.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxFacts.h"
#include "slang/syntax/SyntaxVisitor.h"
#include "slang/text/SourceManager.h"
#include "slang/util/Bag.h"
#include "slang/util/BumpAllocator.h"
#include "verible/common/formatting/basic-format-style.h"
#include "verible/common/formatting/format-token.h"
#include "verible/common/formatting/layout-optimizer.h"
#include "verible/common/formatting/line-wrap-searcher.h"
#include "verible/common/formatting/token-partition-tree.h"
#include "verible/common/formatting/unwrapped-line.h"
#include "verible/common/formatting/verification.h"
#include "verible/common/strings/diff.h"
#include "verible/common/strings/line-column-map.h"
#include "verible/common/strings/position.h"
#include "verible/common/strings/range.h"
#include "verible/common/text/line-terminator.h"
#include "verible/common/text/symbol.h"
#include "verible/common/text/text-structure.h"
#include "verible/common/text/token-info.h"
#include "verible/common/text/tree-utils.h"
#include "verible/common/util/expandable-tree-view.h"
#include "verible/common/util/interval-set.h"
#include "verible/common/util/interval.h"
#include "verible/common/util/logging.h"
#include "verible/common/util/spacer.h"
#include "verible/common/util/tree-operations.h"
#include "verible/common/util/vector-tree-iterators.h"
#include "verible/common/util/vector-tree.h"
#include "svfmt/list-kinds.h"
#include "lexeq/lex-equivalence.h"
#include "verible/common/strings/utf8.h"
#include "svfmt/slang-analyzer.h"
#include "verible/verilog/formatting/align.h"
#include "verible/verilog/formatting/comment-controls.h"
#include "verible/verilog/formatting/format-style.h"
#include "verible/verilog/parser/verilog-token-classifications.h"
#include "verible/verilog/formatting/token-annotator.h"
#include "verible/verilog/formatting/tree-unwrapper.h"
#include "verible/verilog/parser/verilog-token-enum.h"

namespace verilog {
namespace formatter {
using absl::Status;
using absl::StatusCode;

using verible::ByteOffsetSet;
using verible::ExpandableTreeView;
using verible::LineNumberSet;
using verible::PartitionPolicyEnum;
using verible::TokenPartitionTree;
using verible::TreeViewNodeInfo;
using verible::UnwrappedLine;
using verible::VectorTree;
using verible::VectorTreeLeavesIterator;

using partition_node_type = VectorTree<TreeViewNodeInfo<TokenPartitionTree>>;

// Takes a TextStructureView and FormatStyle, and formats UnwrappedLines.
class Formatter {
 public:
  Formatter(const verible::TextStructureView &text_structure,
            const FormatStyle &style, bool separate_member_subroutines = true)
      : text_structure_(text_structure), style_(style),
        separate_member_subroutines_(separate_member_subroutines) {}

  // Formats the source code
  Status Format(const ExecutionControl &);

  Status Format() { return Format(ExecutionControl()); }

  void SelectLines(const LineNumberSet &lines);

  // Outputs all of the FormattedExcerpt lines to stream.
  // If "include_disabled" is false, does not contain the disabled ranges.
  void Emit(bool include_disabled, std::ostream &stream) const;

 private:
  // Contains structural information about the code to format, such as
  // TokenSequence from lexing, and ConcreteSyntaxTree from parsing
  const verible::TextStructureView &text_structure_;

  // The style configuration for the formatter
  FormatStyle style_;
  const bool separate_member_subroutines_;

  // Ranges of text where formatter is disabled (by comment directives).
  ByteOffsetSet disabled_ranges_;
  bool line_limited_ = false;
  bool formatting_off_at_eof_ = false;

  std::set<int> member_blank_line_offsets_;

  // Set of formatted lines, populated by calling Format().
  std::vector<verible::FormattedExcerpt> formatted_lines_;
};

// TODO(b/148482625): make this public/re-usable for general content comparison.
// A block comment's text with the indentation of its continuation lines
// removed: Emit() shifts those lines along with the comment.
static std::string WithoutLineIndents(std::string_view text) {
  std::string out;
  bool line_start = false;
  for (char c : text) {
    if (line_start && (c == ' ' || c == '\t')) continue;
    line_start = c == '\n';
    out += c;
  }
  return out;
}

static absl::StatusOr<std::unique_ptr<svfmt::SlangAnalyzer>> ParseWithStatus(
    std::string_view text, std::string_view filename, bool preserve_tabs = false) {
  const auto &options = svfmt::GlobalAnalyzerOptions();
  if (!preserve_tabs) return svfmt::SlangAnalyzer::Analyze(text, filename, options);
  auto local = options;
  local.tab_width = 0;
  return svfmt::SlangAnalyzer::Analyze(text, filename, local);
}

// Not declared in any header, but also used in formatter_test
extern Status VerifyFormatting(const verible::TextStructureView &text_structure,
                               std::string_view formatted_output,
                               std::string_view filename, bool preserve_tabs) {
  // Verify that the formatted output creates the same lexical
  // stream (filtered) as the original.  If any tokens were lost, fall back to
  // printing the original source unformatted.
  // Note: We cannot just Tokenize() and compare because Analyze()
  // performs additional transformations like expanding MacroArgs to
  // expression subtrees.
  // svfmt: re-parse with slang, then compare the non-whitespace token
  // sequences of input and output (Verible's FormatEquivalent).
  const auto reanalyzer = ParseWithStatus(formatted_output, filename, preserve_tabs);
  if (!reanalyzer.ok()) {
    return absl::DataLossError(
        absl::StrCat("Error lex/parsing-ing formatted output.  "
                     "Please file a bug.\nFirst error: ",
                     reanalyzer.status().message()));
  }
  {
    auto significant = [](const verible::TokenSequence &tokens) {
      std::vector<const verible::TokenInfo *> out;
      for (const auto &t : tokens) {
        const int e = t.token_enum();
        if (e == TK_SPACE || e == TK_NEWLINE || t.isEOF()) continue;
        out.push_back(&t);
      }
      return out;
    };
    const auto before = significant(text_structure.TokenStream());
    const auto after = significant((*reanalyzer)->Data().TokenStream());
    const size_t n = std::min(before.size(), after.size());
    for (size_t i = 0; i < n; ++i) {
      const bool same_text =
          before[i]->text() == after[i]->text() ||
          (before[i]->token_enum() == TK_COMMENT_BLOCK &&
           WithoutLineIndents(before[i]->text()) == WithoutLineIndents(after[i]->text()));
      if (before[i]->token_enum() != after[i]->token_enum() || !same_text) {
        return absl::DataLossError(absl::StrCat(
            "Formatted output is lexically different from the input.    "
            "Please file a bug.  Details:\nFirst mismatched token [", i, "]: (",
            before[i]->text(), ") vs. (", after[i]->text(), ")"));
      }
    }
    if (before.size() != after.size()) {
      return absl::DataLossError(absl::StrCat(
          "Formatted output is lexically different from the input.    "
          "Please file a bug.  Details:\nToken count ",
          before.size(), " vs. ", after.size()));
    }
  }

  return absl::OkStatus();
}

static Status ReformatVerilogIncrementally(std::string_view original_text,
                                           std::string_view formatted_text,
                                           std::string_view filename,
                                           const FormatStyle &style,
                                           std::ostream &reformat_stream,
                                           const ExecutionControl &control) {
  // Differences from the first formatting.
  const verible::LineDiffs formatting_diffs(original_text, formatted_text);
  // Added lines will be re-applied to incremental re-formatting.
  LineNumberSet formatted_lines(
      verible::DiffEditsToAddedLineNumbers(formatting_diffs.edits));
  // Even if no line were changed by formatting, need to make sure that
  // reformatting does not accidentally reformat the whole file by
  // adding an out-of-range lines interval.  This effectively disables
  // re-formatting on the whole file unless line ranges are specified.
  formatted_lines.Add(formatting_diffs.after_lines.size() + 1);
  VLOG(1) << "formatted changed lines: " << formatted_lines;
  return FormatVerilog(formatted_text, filename, style, reformat_stream,
                       formatted_lines, control);
}

static Status ReformatVerilog(std::string_view original_text,
                              std::string_view formatted_text,
                              std::string_view filename,
                              const FormatStyle &style,
                              std::ostream &reformat_stream,
                              const LineNumberSet &lines,
                              const ExecutionControl &control) {
  // Disable reformat check to terminate recursion.
  ExecutionControl convergence_control(control);
  convergence_control.verify_convergence = false;

  if (lines.empty()) {
    // format whole file
    return FormatVerilog(formatted_text, filename, style, reformat_stream,
                         lines, convergence_control);
  }
  // reformat incrementally
  return ReformatVerilogIncrementally(original_text, formatted_text, filename,
                                      style, reformat_stream,
                                      convergence_control);
}

// Lexical equivalence alone cannot protect line-sensitive macro expansions:
// moving `__LINE__ (or a macro that expands to it) changes the program while
// leaving the source tokens identical. Compare all macro-produced tokens with
// the same source name and preprocessor settings on both sides.
using MacroDefinitions = std::vector<const slang::syntax::DefineDirectiveSyntax *>;
using HeaderDirectives = std::map<size_t, std::vector<const slang::syntax::SyntaxNode *>>;
using LineNumbers = std::vector<std::pair<bool, size_t>>;
using MacroNames = std::set<std::string>;

enum class LineCheck { Sensitive, NonConstant, All };

static LineNumbers IntrinsicLineNumbers(std::string_view text,
                                        const MacroDefinitions &predefines,
                                        const HeaderDirectives &headers,
                                        LineCheck check = LineCheck::Sensitive,
                                        std::vector<std::string_view> *arguments = nullptr);

struct MacroSnapshot {
  std::vector<std::pair<int, std::string>> tokens;
  LineNumbers lines;
  bool operator==(const MacroSnapshot &) const = default;
};

static void CollectBranchConditions(const slang::syntax::SyntaxNode &node,
                                    const slang::SourceManager &manager,
                                    MacroNames &conditions, bool &skipped_include) {
  using namespace slang::syntax;
  const auto has_include = [](const TokenList &tokens) {
    return std::any_of(tokens.begin(), tokens.end(), [](const auto token) {
      return token.kind == slang::parsing::TokenKind::Directive &&
             token.directiveKind() == SyntaxKind::IncludeDirective;
    });
  };
  if (ConditionalBranchDirectiveSyntax::isKind(node.kind)) {
    const auto &branch = node.as<ConditionalBranchDirectiveSyntax>();
    const auto last = branch.expr->getLastToken();
    if (node.kind != SyntaxKind::ElsIfDirective && last && !last.isMissing()) {
      const auto source = manager.getSourceText(last.location().buffer());
      const size_t end = last.location().offset() + last.rawText().size();
      const auto next = source.find_first_not_of(" \t\r\n", end);
      if (next != std::string_view::npos && source.substr(next, 6) == "`endif" &&
          source.substr(next + 6, 1).find_first_of(" \t\r\n") != std::string_view::npos) {
        return;
      }
    }
    AllSyntaxVisitor{[&](const SyntaxNode &expr) {
      if (expr.kind != SyntaxKind::NamedConditionalDirectiveExpression) return;
      const auto name = expr.as<NamedConditionalDirectiveExpressionSyntax>().name;
      if (!name.isMissing()) conditions.emplace(name.rawText());
    }}.visit(*branch.expr);
    skipped_include = skipped_include || has_include(branch.disabledTokens);
  } else if (node.kind == SyntaxKind::ElseDirective) {
    const auto &branch = node.as<UnconditionalBranchDirectiveSyntax>();
    skipped_include = skipped_include || has_include(branch.disabledTokens);
  }
}

static std::string_view MacroName(std::string_view name) {
  if (name.starts_with('`')) name.remove_prefix(1);
  if (name.starts_with('\\')) name.remove_prefix(1);
  while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) {
    name.remove_suffix(1);
  }
  return name;
}

// Both raw scans must agree on where a continued macro definition ends.
static bool StartsLogicalLine(const slang::parsing::Token &token, bool &continuation) {
  using slang::parsing::TokenKind;
  using slang::parsing::TriviaKind;
  bool starts_line = false;
  for (const auto &trivia : token.trivia()) {
    if (trivia.kind == TriviaKind::EndOfLine && !continuation) starts_line = true;
    // Slang also recognizes a trailing backslash in a macro line comment.
    continuation = trivia.kind == TriviaKind::LineComment && trivia.getRawText().ends_with('\\');
  }
  continuation = token.kind == TokenKind::LineContinuation ||
                 (token.kind == TokenKind::Identifier && token.rawText().ends_with('\\'));
  return starts_line;
}

static void AdvanceDelimiterStack(std::vector<slang::parsing::TokenKind> &delims,
                                  slang::parsing::TokenKind kind) {
  if (!delims.empty() && kind == delims.back()) {
    delims.pop_back();
    return;
  }
  const auto close_kind = slang::syntax::SyntaxFacts::getDelimCloseKind(kind);
  if (close_kind != slang::parsing::TokenKind::Unknown) delims.push_back(close_kind);
}

// A definition and its use can be in different buffers or configurations.
struct MacroRisks {
  bool line_sensitive = false;
  bool paste = false;
  bool directive_paste = false;
  bool directive_parameter = false;
  bool risky_argument = false;
  bool definition_only_argument = false;
  bool include_word = false;
  bool stringify = false;

  LineCheck line_check() const {
    if (directive_paste || risky_argument || (directive_parameter && (include_word || paste)) ||
        (paste && definition_only_argument)) {
      return LineCheck::All;
    }
    return line_sensitive || paste ? LineCheck::NonConstant : LineCheck::Sensitive;
  }
};

static void UpdateLineCheck(slang::SourceManager &manager, slang::BufferID id,
                            MacroRisks &risks) {
  using slang::parsing::TokenKind;
  using slang::syntax::SyntaxKind;
  const auto source = manager.getSourceText(id);
  if (source.find('`') == std::string_view::npos &&
      source.find("include") == std::string_view::npos &&
      source.find("__LINE__") == std::string_view::npos) return;
  slang::BumpAllocator allocator;
  slang::Diagnostics diagnostics;
  slang::parsing::LexerOptions options;
  options.languageVersion = slang::LanguageVersion::v1800_2023;
  slang::parsing::Lexer lexer({source, nullptr, id}, allocator, diagnostics, manager, options);
  struct Definition {
    size_t enclosing_depth;
    std::set<std::string_view> formals;
    bool expect_name = true;
    bool after_name = false;
    bool escaped_name = false;
    bool expect_formal = false;
    bool in_formals = false;
  };
  std::vector<Definition> definitions;
  std::vector<TokenKind> formal_delims;
  std::vector<TokenKind> arg_delims;
  bool continuation = false, after_macro = false;
  bool previous_directive = false, previous_paste = false, after_include = false;
  for (auto token = lexer.lex(); token.kind != TokenKind::EndOfFile; token = lexer.lex()) {
    const bool directive = token.kind == TokenKind::Directive;
    const bool directive_or_backtick =
        directive || (token.kind == TokenKind::Unknown && token.rawText() == "`");
    const bool paste = token.kind == TokenKind::MacroPaste;
    if ((paste && previous_directive) || (directive_or_backtick && previous_paste)) {
      // `inc``x can synthesize an include. Ordinary x``y keeps the integer exemption.
      risks.directive_paste = true;
      return;
    }
    previous_directive = directive_or_backtick;
    previous_paste = paste;
    risks.paste |= paste;
    risks.stringify |= token.kind == TokenKind::MacroQuote ||
                       token.kind == TokenKind::MacroTripleQuote;
    if (after_include && token.kind != TokenKind::StringLiteral &&
        token.kind != TokenKind::LessThan) {
      risks.line_sensitive = true;
    }
    after_include = directive && token.directiveKind() == SyntaxKind::IncludeDirective;
    const auto name = MacroName(token.rawText());
    const bool include_word = token.kind == TokenKind::IncludeKeyword ||
                              (token.kind == TokenKind::Identifier && name == "include");
    risks.include_word |= include_word;
    if ((directive || token.kind == TokenKind::Identifier) && name == "__LINE__") {
      risks.line_sensitive = true;
    }

    if (StartsLogicalLine(token, continuation) && formal_delims.empty()) {
      definitions.clear();
    }
    // Record the risk before a comma or closing delimiter can discard an
    // inner definition. No later formal-name match is required.
    const size_t depth = formal_delims.size();
    const bool define = directive && token.directiveKind() == SyntaxKind::DefineDirective;
    const bool formal_name = depth != 0 && !definitions.empty() &&
                             definitions.back().expect_formal;
    if ((!arg_delims.empty() || depth != 0) &&
        (token.rawText().starts_with('`') || (include_word && !formal_name))) {
      // A flat nested definition or a bare include argument in an unused
      // replacement list cannot affect a file that only calls integers.
      if ((define && depth == 1 && arg_delims.empty()) ||
          (include_word && depth == 0 && !definitions.empty())) {
        risks.definition_only_argument = true;
      } else {
        risks.risky_argument = true;
        return;
      }
    }
    if (!arg_delims.empty()) {
      AdvanceDelimiterStack(arg_delims, token.kind);
    } else if (after_macro && token.kind == TokenKind::OpenParenthesis) {
      arg_delims.push_back(TokenKind::CloseParenthesis);
    }
    after_macro = directive && token.directiveKind() == SyntaxKind::MacroUsage;

    // A definition supplied as a default ends at the enclosing separator.
    // Process that separator in the parent so its next formal is collected.
    if (depth != 0 && (token.kind == TokenKind::Comma || token.kind == formal_delims.back())) {
      while (!definitions.empty() && definitions.back().enclosing_depth == depth) {
        definitions.pop_back();
      }
    }
    if (define) {
      definitions.push_back(Definition{depth, {}});
      continue;
    }
    if (definitions.empty()) continue;
    if (directive && std::any_of(definitions.begin(), definitions.end(),
                                 [&](const Definition &def) { return def.formals.contains(name); })) {
      risks.directive_parameter = true;
    }
    auto &def = definitions.back();
    if (def.expect_name) {
      def.escaped_name = token.rawText().starts_with('\\');
      def.expect_name = false;
      def.after_name = true;
    } else if (def.after_name) {
      def.after_name = false;
      const auto trivia = token.trivia();
      if (token.kind == TokenKind::OpenParenthesis &&
          (trivia.empty() ||
           (def.escaped_name && trivia.size() == 1 && trivia[0].getRawText() == " "))) {
        formal_delims.push_back(TokenKind::CloseParenthesis);
        def.in_formals = def.expect_formal = true;
        continue;
      }
    } else if (def.in_formals && depth == def.enclosing_depth + 1) {
      if (def.expect_formal &&
          (token.kind == TokenKind::Identifier ||
           slang::parsing::LexerFacts::isKeyword(token.kind))) {
        def.formals.insert(name);
      }
      def.expect_formal = token.kind == TokenKind::Comma;
      if (token.kind == TokenKind::CloseParenthesis) def.in_formals = false;
    }
    if (depth != 0) AdvanceDelimiterStack(formal_delims, token.kind);
  }
}

static MacroSnapshot ExpandedMacroTokens(std::string_view text, std::string_view filename,
                                         const MacroNames &toggles, MacroNames *conditions,
                                         MacroRisks *fallback = nullptr) {
  slang::SourceManager source_manager;
  slang::BumpAllocator allocator;
  slang::Diagnostics diagnostics;
  slang::Bag bag;
  slang::parsing::PreprocessorOptions options;
  options.languageVersion = slang::LanguageVersion::v1800_2023;
  const auto &analyzer_options = svfmt::GlobalAnalyzerOptions();
  options.predefines = analyzer_options.defines;
  for (const auto &name : toggles) {
    const auto removed = std::erase_if(options.predefines, [&](const auto &definition) {
      return std::string_view(definition).substr(0, definition.find_first_of("=(")) == name;
    });
    if (removed) options.undefines.push_back(name);
    else options.predefines.push_back(name);
  }
  for (const auto &dir : analyzer_options.include_dirs) {
    options.additionalIncludePaths.emplace_back(dir);
  }
  bag.set(options);
  slang::parsing::Preprocessor preprocessor(source_manager, allocator,
                                           diagnostics, bag);
  const auto predefines = toggles.empty() && !options.predefines.empty()
                              ? preprocessor.getDefinedMacros()
                              : MacroDefinitions{};
  const auto main = source_manager.assignText(filename, text);
  preprocessor.pushSource(main);
  HeaderDirectives headers;
  MacroSnapshot snapshot;
  bool uncertain_include = false;
  for (;;) {
    const auto token = preprocessor.next();
    for (const auto &trivia : token.trivia()) {
      using slang::syntax::SyntaxKind;
      const auto *node = trivia.syntax();
      if (!node) continue;
      if (conditions) CollectBranchConditions(*node, source_manager, *conditions, uncertain_include);
      if (!toggles.empty() || (node->kind != SyntaxKind::DefineDirective &&
                               node->kind != SyntaxKind::UndefDirective &&
                               node->kind != SyntaxKind::UndefineAllDirective)) continue;
      auto location = node->getFirstToken().location();
      if (location.buffer() == main.id) continue;
      while (location && location.buffer() != main.id) {
        location = source_manager.getIncludedFrom(location.buffer());
      }
      if (location) headers[location.offset()].push_back(node);
    }
    if (token.kind == slang::parsing::TokenKind::EndOfFile) break;
    if (source_manager.isMacroLoc(token.location())) {
      snapshot.tokens.emplace_back(static_cast<int>(token.kind), token.rawText());
    }
  }
  if (toggles.empty()) {
    snapshot.lines = IntrinsicLineNumbers(text, predefines, headers);
  }
  // Later configurations can expose additional headers and skipped branches.
  if (fallback && fallback->line_check() != LineCheck::All && conditions && !conditions->empty()) {
    fallback->line_sensitive |= uncertain_include;
    for (const auto id : source_manager.getAllBuffers()) {
      if (!toggles.empty() && id == main.id) continue;  // Already lexed the same source.
      UpdateLineCheck(source_manager, id, *fallback);
      if (fallback->line_check() == LineCheck::All) break;
    }
  }
  return snapshot;
}

static bool MacroExpansionsMatch(std::string_view before, std::string_view after,
                                 std::string_view filename) {
  constexpr size_t kMaxConfigurations = 16;
  std::vector<MacroNames> pending(1);
  std::set<MacroNames> seen{{}};
  bool truncated = false;
  MacroRisks risks;
  for (size_t index = 0; index < pending.size(); ++index) {
    MacroNames conditions;
    const auto original = ExpandedMacroTokens(before, filename, pending[index], &conditions,
                                              &risks);
    if (original != ExpandedMacroTokens(after, filename, pending[index], nullptr)) return false;
    for (const auto &name : conditions) {
      auto next = pending[index];
      if (!next.insert(name).second || seen.contains(next)) continue;
      if (pending.size() == kMaxConfigurations) {
        truncated = true;
        break;
      }
      seen.insert(next);
      pending.push_back(std::move(next));
    }
  }
  if (!truncated) return true;
  auto fallback = risks.line_check();
  if (fallback != LineCheck::All && risks.definition_only_argument &&
      !IntrinsicLineNumbers(before, {}, {}, LineCheck::NonConstant).empty()) {
    fallback = LineCheck::All;
  }
  if (fallback == LineCheck::Sensitive && !risks.stringify) return true;
  std::vector<std::string_view> before_args, after_args;
  return IntrinsicLineNumbers(before, {}, {}, fallback, &before_args) ==
             IntrinsicLineNumbers(after, {}, {}, fallback, &after_args) &&
         before_args == after_args;
}

// Raw lexing also sees inactive branches, and keeps comments and strings
// separate from actual macro tokens. Follow definitions visible at each use,
// retaining alternatives when the definition depends on a conditional branch.
static LineNumbers IntrinsicLineNumbers(std::string_view text,
                                        const MacroDefinitions &predefines,
                                        const HeaderDirectives &headers, LineCheck check,
                                        std::vector<std::string_view> *arguments) {
  using slang::parsing::TokenKind;
  using slang::syntax::SyntaxKind;
  if (!arguments && check == LineCheck::Sensitive && predefines.empty() && headers.empty() &&
      text.find("__LINE__") == std::string_view::npos) return {};

  slang::SourceManager source_manager;
  slang::BumpAllocator allocator;
  slang::Diagnostics diagnostics;
  auto buffer = source_manager.assignText("<svfmt-line-check>", text);
  slang::parsing::LexerOptions options;
  options.languageVersion = slang::LanguageVersion::v1800_2023;
  slang::parsing::Lexer lexer(buffer, allocator, diagnostics, source_manager, options);

  std::map<std::string_view, std::set<std::string_view>> dependencies;
  std::set<std::string_view> sensitive{"__LINE__"};
  bool definitions_changed = false;
  auto add_definition = [&](const slang::syntax::DefineDirectiveSyntax &def, bool replace) {
    auto &refs = dependencies[MacroName(def.name.rawText())];
    if (replace) refs.clear();
    const auto collect = [&](const auto &tokens) {
      for (const auto token : tokens) {
        if (token.kind == TokenKind::Directive &&
            token.directiveKind() == SyntaxKind::MacroUsage) {
          refs.insert(MacroName(token.rawText()));
        }
      }
    };
    collect(def.body);
    if (def.formalArguments) {
      for (const auto *arg : def.formalArguments->args) {
        if (arg->defaultValue) collect(arg->defaultValue->tokens);
      }
    }
    definitions_changed = true;
  };
  auto reset_definitions = [&] {
    dependencies.clear();
    for (const auto *def : predefines) add_definition(*def, true);
    definitions_changed = true;
  };
  reset_definitions();
  auto is_sensitive = [&](std::string_view name) {
    if (definitions_changed) {
      std::map<std::string_view, std::vector<std::string_view>> dependents;
      for (const auto &[owner, refs] : dependencies) {
        for (const auto ref : refs) dependents[ref].push_back(owner);
      }
      sensitive = {"__LINE__"};
      std::vector<std::string_view> pending{"__LINE__"};
      while (!pending.empty()) {
        const auto it = dependents.find(pending.back());
        pending.pop_back();
        if (it == dependents.end()) continue;
        for (const auto dependent : it->second) {
          if (sensitive.insert(dependent).second) pending.push_back(dependent);
        }
      }
      definitions_changed = false;
    }
    return sensitive.contains(name);
  };
  std::vector<std::pair<bool, size_t>> lines;
  std::vector<size_t> conditional_resets;
  std::set<std::string_view> integer_constants;
  std::string_view definition;
  bool expect_name = false;
  bool expect_undef = false;
  bool after_name = false;
  bool escaped_name = false;
  int formal_depth = 0;
  bool continuation = false;
  int conditional_depth = 0;
  size_t base_line = 0;
  size_t base_number = 1;
  bool after_macro = false;
  size_t argument_start = 0;
  std::vector<TokenKind> argument_delims;

  for (auto token = lexer.lex(); token.kind != TokenKind::EndOfFile;
       token = lexer.lex()) {
    // An unexplored definition can stringify an argument even when the
    // current definition is object-like. Preserve the entire outer list,
    // tracking (), [], {}, and '{} like slang's macro parser.
    if (arguments) {
      if (!argument_delims.empty()) {
        AdvanceDelimiterStack(argument_delims, token.kind);
        if (argument_delims.empty()) {
          const size_t end = token.location().offset() + token.rawText().size();
          arguments->push_back(text.substr(argument_start, end - argument_start));
        }
      } else if (after_macro && token.kind == TokenKind::OpenParenthesis) {
        argument_start = token.location().offset();
        argument_delims.push_back(TokenKind::CloseParenthesis);
      }
      after_macro = token.kind == TokenKind::Directive &&
                    token.directiveKind() == SyntaxKind::MacroUsage;
    }
    if (StartsLogicalLine(token, continuation) && formal_depth == 0) {
      definition = {};
      expect_name = after_name = expect_undef = false;
    }
    if (expect_name) {
      escaped_name = token.rawText().starts_with('\\');
      definition = MacroName(token.rawText());
      integer_constants.erase(definition);
      if (conditional_depth == 0 && dependencies.erase(definition) != 0) {
        definitions_changed = true;
      }
      expect_name = false;
      after_name = true;
      continue;
    }
    if (expect_undef) {
      if (dependencies.erase(MacroName(token.rawText())) != 0) {
        definitions_changed = true;
      }
      expect_undef = false;
      continue;
    }
    if (check == LineCheck::NonConstant && !definition.empty()) {
      if (after_name && conditional_depth == 0 && token.kind == TokenKind::IntegerLiteral) {
        integer_constants.insert(definition);
      } else {
        integer_constants.erase(definition);
      }
    }
    if (after_name) {
      after_name = false;
      const auto trivia = token.trivia();
      if (token.kind == TokenKind::OpenParenthesis &&
          (trivia.empty() ||
           (escaped_name && trivia.size() == 1 && trivia[0].getRawText() == " "))) {
        formal_depth = 1;
        continue;
      }
    }
    if (formal_depth > 0) {
      if (token.kind == TokenKind::OpenParenthesis) ++formal_depth;
      if (token.kind == TokenKind::CloseParenthesis) --formal_depth;
    }
    if (token.kind != TokenKind::Directive) continue;
    const auto kind = token.directiveKind();
    if (kind == SyntaxKind::MacroUsage) {
      const auto name = MacroName(token.rawText());
      if (definition.empty()) {
        if ((check != LineCheck::Sensitive && !integer_constants.contains(name)) ||
            is_sensitive(name)) {
          // Include only conditional resets that could affect a sensitive use.
          for (const auto reset : conditional_resets) lines.emplace_back(true, reset);
          conditional_resets.clear();
          const size_t line = source_manager.getLineNumber(token.location());
          lines.emplace_back(false, base_number + line - base_line - 1);
        }
      } else {
        if (dependencies[definition].insert(name).second) definitions_changed = true;
      }
    } else if (definition.empty()) {
      switch (kind) {
        case SyntaxKind::DefineDirective:
          expect_name = true;
          break;
        case SyntaxKind::UndefDirective:
          integer_constants.clear();
          expect_undef = conditional_depth == 0;
          break;
        case SyntaxKind::UndefineAllDirective:
          integer_constants.clear();
          if (conditional_depth == 0) reset_definitions();
          break;
        case SyntaxKind::IncludeDirective: {
          integer_constants.clear();
          const auto header = headers.find(token.location().offset());
          if (header == headers.end()) break;
          for (const auto *node : header->second) {
            if (node->kind == SyntaxKind::DefineDirective) {
              add_definition(node->as<slang::syntax::DefineDirectiveSyntax>(),
                             conditional_depth == 0);
            } else if (conditional_depth == 0) {
              if (node->kind == SyntaxKind::UndefineAllDirective) {
                reset_definitions();
              } else {
                const auto name = node->as<slang::syntax::UndefDirectiveSyntax>().name;
                dependencies.erase(MacroName(name.rawText()));
                definitions_changed = true;
              }
            }
          }
          break;
        }
        case SyntaxKind::IfDefDirective:
        case SyntaxKind::IfNDefDirective:
          ++conditional_depth;
          break;
        case SyntaxKind::EndIfDirective:
          if (conditional_depth > 0) --conditional_depth;
          break;
        case SyntaxKind::LineDirective: {
          const size_t line = source_manager.getLineNumber(token.location());
          const auto number = lexer.lex();
          if (number.kind != TokenKind::IntegerLiteral) {
            conditional_resets.push_back(base_number + line - base_line - 1);
            break;
          }
          const auto value = number.intValue().as<size_t>();
          if (!value) break;
          if (conditional_depth == 0) {
            conditional_resets.clear();
            base_line = line;
            base_number = *value;
          } else {
            conditional_resets.push_back(base_number + line - base_line - 1);
          }
          break;
        }
        default:
          break;
      }
    }
  }

  if (!argument_delims.empty()) arguments->push_back(text.substr(argument_start));
  return lines;
}

static verible::LineTerminatorStyle DetermineOutputLineTerminator(
    verible::LineTerminatorOptionStyle from_options, std::string_view text);

static Status FormatParsedVerilog(
    const verible::TextStructureView &text_structure, std::string_view filename,
    const FormatStyle &style, std::string *formatted_text,
    const LineNumberSet &lines, const ExecutionControl &control,
    bool separate_member_subroutines);

// svfmt: an inactive `ifdef / `else branch is kept verbatim when the branches
// cannot be parsed together (e.g. a missing ',' that is an error only once
// both branches are active). Such a branch is formatted on its own, inside a
// wrapper that parses it, and put back. Its lines get the indentation of the
// active code of the same conditional (the alternatives share it). Only
// whitespace changes; the wrapper is checked like any other input.
namespace {

std::string_view TrimSpaces(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
    s.remove_suffix(1);
  }
  return s;
}

std::vector<std::string_view> SplitLines(std::string_view s) {
  std::vector<std::string_view> lines;
  size_t start = 0;
  while (start <= s.size()) {
    size_t nl = s.find('\n', start);
    if (nl == std::string_view::npos) {
      lines.push_back(s.substr(start));
      break;
    }
    lines.push_back(s.substr(start, nl - start));
    start = nl + 1;
  }
  return lines;
}

size_t LeadingSpaces(std::string_view s) {
  size_t n = 0;
  while (n < s.size() && s[n] == ' ') ++n;
  return n;
}

// True if the trimmed line starts with the directive `word` (not a longer name).
bool StartsWithDirective(std::string_view trimmed, std::string_view word) {
  if (trimmed.size() < word.size() + 1 || trimmed[0] != '`') return false;
  if (trimmed.substr(1, word.size()) != word) return false;
  const char next = trimmed.size() > word.size() + 1 ? trimmed[word.size() + 1] : ' ';
  return !std::isalnum(static_cast<unsigned char>(next)) && next != '_';
}

bool IsConditionalOpen(std::string_view t) {
  return StartsWithDirective(t, "ifdef") || StartsWithDirective(t, "ifndef");
}

// Whether a line is a directive of any kind (a `define, `include, `else...).
bool IsAnyDirective(std::string_view t) {
  static constexpr std::string_view kWords[] = {
      "ifdef", "ifndef", "elsif", "else", "endif", "define", "undef", "include", "pragma"};
  for (std::string_view w : kWords) {
    if (StartsWithDirective(t, w)) return true;
  }
  return false;
}

struct Line {
  size_t begin;  // byte offset of the line in the text
  std::string_view text;
};

std::vector<Line> LinesWithOffsets(std::string_view text) {
  std::vector<Line> out;
  size_t offset = 0;
  for (std::string_view line : SplitLines(text)) {
    out.push_back({offset, line});
    offset += line.size() + 1;
  }
  return out;
}

// Indentation of the active code that shares the conditional group of
// `range`: the first code line of the group outside every disabled branch.
std::optional<size_t> GroupIndent(const std::vector<Line> &lines, std::pair<size_t, size_t> range,
                                  const std::vector<std::pair<size_t, size_t>> &disabled) {
  size_t at = 0;
  while (at + 1 < lines.size() && lines[at + 1].begin <= range.first) ++at;
  // The opening directive: walk back over nested groups.
  size_t opener = lines.size();
  int depth = 0;
  for (size_t j = at; j-- > 0;) {
    const std::string_view t = TrimSpaces(lines[j].text);
    if (StartsWithDirective(t, "endif")) {
      ++depth;
    } else if (IsConditionalOpen(t)) {
      if (depth == 0) {
        opener = j;
        break;
      }
      --depth;
    }
  }
  if (opener == lines.size()) return std::nullopt;
  // The matching `endif.
  size_t closer = lines.size();
  depth = 0;
  for (size_t j = opener + 1; j < lines.size(); ++j) {
    const std::string_view t = TrimSpaces(lines[j].text);
    if (IsConditionalOpen(t)) {
      ++depth;
    } else if (StartsWithDirective(t, "endif")) {
      if (depth == 0) {
        closer = j;
        break;
      }
      --depth;
    }
  }
  if (closer == lines.size()) return std::nullopt;
  for (size_t j = opener + 1; j < closer; ++j) {
    const size_t line_end = lines[j].begin + lines[j].text.size();
    bool disabled_line = false;
    for (const auto &d : disabled) {
      if (lines[j].begin < d.second && d.first < line_end) disabled_line = true;
    }
    const std::string_view t = TrimSpaces(lines[j].text);
    if (disabled_line || t.empty() || IsAnyDirective(t) || t.starts_with("//")) continue;
    return LeadingSpaces(lines[j].text);
  }
  return std::nullopt;
}

struct BranchWrapper {
  std::string_view prolog;      // ends with '\n'
  std::string_view second_line;  // expected start of the prolog's last line, if any
  std::string_view closing;     // one line before "endmodule", if any
};

// Module items; port connections of an instance; statements in a block;
// case items.
constexpr BranchWrapper kBranchWrappers[] = {
    {"module __svfmt_branch__;\n", "", ""},
    // The trailing comment keeps the port list on several lines.
    {"module __svfmt_branch__;\nfoo __svfmt_branch_inst__ ( // svfmt\n", "foo __svfmt_branch_inst__ (", ");"},
    {"module __svfmt_branch__;\ninitial begin\n", "initial begin", "end"},
    {"module __svfmt_branch__;\ninitial case (__svfmt_branch__)\n", "initial case", "endcase"},
};

// Formats `branch` (the text of one inactive branch) and returns it with its
// lines at `indent`, or nothing if no wrapper parses it.
std::optional<std::string> FormatBranch(std::string_view branch, std::optional<size_t> indent,
                                        const FormatStyle &style,
                                        std::string_view filename,
                                        std::string_view eol) {
  // A multi-line block comment would have its inner lines shifted: keep it.
  if (branch.find("/*") != std::string_view::npos && branch.find('\n') != std::string_view::npos) {
    return std::nullopt;
  }
  // So would a "\" continued line (a `define body, a string) and a
  // triple-quoted string, whose leading spaces may be content.
  if (branch.find("\\\n") != std::string_view::npos ||
      branch.find("\\\r\n") != std::string_view::npos ||
      branch.find("\"\"\"") != std::string_view::npos) {
    return std::nullopt;
  }
  for (const BranchWrapper &w : kBranchWrappers) {
    std::string wrapped = absl::StrCat(w.prolog, branch, "\n", w.closing,
                                       w.closing.empty() ? "" : "\n", "endmodule\n");
    const auto analyzer = ParseWithStatus(wrapped, filename);
    if (!analyzer.ok()) continue;
    std::ostringstream sink;
    ExecutionControl control;
    control.stream = &sink;
    control.verify_convergence = false;
    std::string formatted;
    const Status status = FormatParsedVerilog(analyzer->get()->Data(), filename,
                                              style, &formatted, {}, control, false);
    if (!status.ok()) {
      continue;
    }

    std::vector<std::string_view> lines = SplitLines(formatted);
    while (!lines.empty() && TrimSpaces(lines.back()).empty()) lines.pop_back();
    const size_t prolog_lines = static_cast<size_t>(std::count(w.prolog.begin(), w.prolog.end(), '\n'));
    const size_t closing_lines = w.closing.empty() ? 0 : 1;
    if (lines.size() < prolog_lines + closing_lines + 2) continue;
    if (TrimSpaces(lines.front()) != "module __svfmt_branch__;") continue;
    if (TrimSpaces(lines.back()) != "endmodule") continue;
    if (!w.second_line.empty() &&
        TrimSpaces(lines[1]).substr(0, w.second_line.size()) != w.second_line) {
      continue;
    }
    if (closing_lines && TrimSpaces(lines[lines.size() - 2]) != w.closing) continue;

    const size_t body_begin = prolog_lines;
    const size_t body_end = lines.size() - 1 - closing_lines;
    if (body_end <= body_begin) continue;
    // Shift the lines after the first from the wrapper's indentation to
    // `indent`. The first line is indented by the formatter itself.
    const size_t base = LeadingSpaces(lines[body_begin]);
    const size_t target = indent.value_or(base);
    const bool shift_right = target >= base;
    const size_t shift = shift_right ? target - base : base - target;

    std::string result;
    for (size_t i = body_begin; i < body_end; ++i) {
      std::string_view line = lines[i];
      if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
      if (i > body_begin) result += eol;
      if (i == body_begin) {
        result += std::string(TrimSpaces(line));
      } else if (TrimSpaces(line).empty()) {
        // Blank line: nothing to shift.
      } else if (shift_right) {
        result.append(shift, ' ');
        result += std::string(line);
      } else {
        result += std::string(line.substr(std::min(shift, LeadingSpaces(line))));
      }
    }
    return result;
  }
  return std::nullopt;
}

// Formats `text` without the branch pre-pass.
std::optional<std::string> FormatPlain(std::string_view text, std::string_view filename,
                                       const FormatStyle &style) {
  const auto analyzer = ParseWithStatus(text, filename);
  if (!analyzer.ok()) return std::nullopt;
  std::ostringstream sink;
  ExecutionControl control;
  control.stream = &sink;
  control.verify_convergence = false;
  std::string formatted;
  if (!FormatParsedVerilog(analyzer->get()->Data(), filename, style, &formatted, {},
                           control, true).ok()) {
    return std::nullopt;
  }
  return formatted;
}

// Returns `text` with each inactive branch formatted. The file is formatted
// once first: the indentation of each branch comes from the formatted active
// code of its conditional, so the result does not depend on the input's
// indentation of the branches.
std::string PreformatDisabledBranchesOnce(std::string_view text, std::string_view filename,
                                          const FormatStyle &style) {
  const auto analyzer = ParseWithStatus(text, filename);
  if (!analyzer.ok()) return std::string(text);
  const auto &disabled_ranges = analyzer->get()->DisabledBranchRanges();
  if (disabled_ranges.empty()) return std::string(text);
  const auto formatted = FormatPlain(text, filename, style);
  if (!formatted) return std::string(text);

  const auto formatted_analyzer = ParseWithStatus(*formatted, filename);
  if (!formatted_analyzer.ok()) return std::string(text);
  std::vector<std::pair<size_t, size_t>> ranges;
  for (const auto &[begin, end] : formatted_analyzer->get()->DisabledBranchRanges()) {
    ranges.emplace_back(static_cast<size_t>(begin), static_cast<size_t>(end));
  }
  const auto lines = LinesWithOffsets(*formatted);
  const std::string_view eol =
      DetermineOutputLineTerminator(style.line_terminator, text) ==
              verible::LineTerminatorStyle::kCRLF
          ? "\r\n"
          : "\n";
  std::vector<std::optional<size_t>> indents;
  for (const auto &range : ranges) indents.push_back(GroupIndent(lines, range, ranges));

  // svfmt: a branch in a "verilog_format: off" range stays as it is.
  const auto format_off =
      DisableFormattingRanges(formatted_analyzer->get()->Data().Contents(),
                              formatted_analyzer->get()->Data().TokenStream());
  std::string out = *formatted;
  // Last first, so that earlier offsets stay valid.
  for (size_t i = ranges.size(); i-- > 0;) {
    const auto [begin, end] = ranges[i];
    if (begin >= end || end > out.size()) continue;
    if (format_off.Contains(static_cast<int>(begin)) ||
        format_off.Contains(static_cast<int>(end - 1))) {
      continue;
    }
    const std::string branch = out.substr(begin, end - begin);
    if (auto replacement = FormatBranch(branch, indents[i], style, filename, eol)) {
      out.replace(begin, end - begin, *replacement);
    }
  }
  return out;
}

// The branches' indentation depends on the formatted active code, which in
// turn depends on the branches' text (alignment), so repeat until stable.
std::string PreformatDisabledBranches(std::string_view text, std::string_view filename,
                                      const FormatStyle &style) {
  std::string current(text);
  for (int round = 0; round < 3; ++round) {
    std::string next = PreformatDisabledBranchesOnce(current, filename, style);
    if (next == current) break;
    current = std::move(next);
  }
  // Keep the change only if formatting the result is stable; otherwise the
  // branches stay as they were.
  const auto once = FormatPlain(current, filename, style);
  const auto twice = once ? FormatPlain(*once, filename, style) : std::nullopt;
  if (!once || !twice || *once != *twice) return std::string(text);
  // Formatting the result runs this pre-pass again: it must change nothing.
  if (PreformatDisabledBranchesOnce(current, filename, style) != current) {
    return std::string(text);
  }
  return current;
}

}  // namespace

static Status FormatParsedVerilog(
    const verible::TextStructureView &text_structure, std::string_view filename,
    const FormatStyle &style, std::string *formatted_text,
    const LineNumberSet &lines, const ExecutionControl &control,
    bool separate_member_subroutines) {
  Formatter fmt(text_structure, style, separate_member_subroutines);
  fmt.SelectLines(lines);

  // Format code.
  Status format_status = fmt.Format(control);
  if (!format_status.ok()) {
    if (format_status.code() != StatusCode::kResourceExhausted) {
      // Some more fatal error, halt immediately.
      return format_status;
    }
    // Else allow remainder of this function to execute, and print partially
    // formatted code, but force a non-zero exit status in the end.
  }

  // In any diagnostic mode, proceed no further.
  if (control.AnyStop()) {
    return absl::CancelledError("Halting for diagnostic operation.");
  }

  // Render formatted text to the output buffer.
  std::ostringstream output_buffer;
  fmt.Emit(true, output_buffer);
  *formatted_text = output_buffer.str();

  // For now, unconditionally verify.
  if (Status verify_status =
          VerifyFormatting(text_structure, *formatted_text, filename, !lines.empty());
      !verify_status.ok()) {
    return verify_status;
  }

  return format_status;
}

static Status FormatVerified(const verible::TextStructureView &structure,
                             std::string_view original_text, std::string_view filename,
                             const FormatStyle &style, std::string *output,
                             const LineNumberSet &lines, const ExecutionControl &control) {
  if (auto status = FormatParsedVerilog(structure, filename, style, output, lines, control, true);
      !status.ok()) return status;
  const std::string_view formatted_text = *output;
  if (original_text == formatted_text) return absl::OkStatus();
  if (const auto difference = svfmt::LexicalDifference(original_text, formatted_text)) {
    return absl::DataLossError(absl::StrCat(
        "Formatted output is lexically different from the input.    "
        "Please file a bug.  Details:\n",
        *difference));
  }
  if (original_text.find('`') != std::string_view::npos &&
      !MacroExpansionsMatch(original_text, formatted_text, filename)) {
    return absl::DataLossError("Formatting changes a macro expansion or `__LINE__ location.");
  }
  return absl::OkStatus();
}

Status FormatVerilog(const verible::TextStructureView &text_structure,
                     std::string_view filename, const FormatStyle &style,
                     std::string *formatted_text, const LineNumberSet &lines,
                     const ExecutionControl &control) {
  std::string candidate;
  auto status = FormatVerified(text_structure, text_structure.Contents(), filename,
                               style, &candidate, lines, control);
  if (status.ok()) *formatted_text = std::move(candidate);
  return status;
}

Status FormatVerilog(std::string_view text, std::string_view filename,
                     const FormatStyle &style, std::ostream &formatted_stream,
                     const LineNumberSet &lines,
                     const ExecutionControl &control) {
  const bool has_bom = text.starts_with(verible::kUtf8Bom);
  if (has_bom) text.remove_prefix(verible::kUtf8Bom.size());
  const std::string_view original_text = text;
  // Whole file only: line-restricted formatting keeps the text as it is.
  std::string prepared;
  if (lines.empty()) {
    prepared = PreformatDisabledBranches(text, filename, style);
    text = prepared;
  }
  const auto analyzer = ParseWithStatus(text, filename, !lines.empty());
  if (!analyzer.ok()) return analyzer.status();

  const verible::TextStructureView &text_structure = analyzer->get()->Data();
  std::string formatted_text;
  Status format_status = FormatVerified(text_structure, original_text, filename, style,
                                        &formatted_text, lines, control);
  // Commit formatted text to the output stream independent of status.
  if (has_bom && (format_status.ok() || !formatted_text.empty())) {
    formatted_stream << verible::kUtf8Bom;
  }
  formatted_stream << formatted_text;
  if (!format_status.ok()) return format_status;
  if (!formatted_stream) return absl::DataLossError("Failed to write formatted output.");

  // When formatting whole-file (no --lines are specified), ensure that
  // the formatting transformation is convergent after one iteration.
  //   format(format(text)) == format(text)
  if (control.verify_convergence) {
    std::ostringstream reformat_stream;
    if (auto reformat_status =
            ReformatVerilog(text, formatted_text, filename, style,
                            reformat_stream, lines, control);
        !reformat_status.ok()) {
      return reformat_status;
    }
    const std::string &reformatted_text(reformat_stream.str());
    return verible::ReformatMustMatch(text, lines, formatted_text,
                                      reformatted_text);
  }
  return format_status;
}

absl::Status FormatVerilogRange(const verible::TextStructureView &structure,
                                const FormatStyle &style,
                                std::string *formatted_text,
                                const verible::Interval<int> &line_range,
                                const ExecutionControl &control) {
  if (line_range.min < 1 || !line_range.valid()) {
    return absl::InvalidArgumentError("Formatting requires a valid 1-based line range.");
  }
  const auto original = structure.Contents();
  const auto &offsets = structure.GetLineColumnMap().GetBeginningOfLineOffsets();
  const size_t first_line = line_range.min - 1;
  if (line_range.empty() || first_line >= offsets.size() ||
      static_cast<size_t>(offsets[first_line]) == original.size()) {
    formatted_text->clear();
    return absl::OkStatus();
  }

  std::string formatted;
  const auto filename = structure.Filename();
  if (auto status = FormatVerilog(structure, filename, style, &formatted, {line_range}, control);
      !status.ok()) {
    return status;
  }
  const size_t end_line = line_range.max - 1;
  const auto prefix = original.substr(0, offsets[first_line]);
  const auto suffix = original.substr(end_line < offsets.size() ? offsets[end_line] : original.size());
  if (formatted.size() < prefix.size() + suffix.size() ||
      !formatted.starts_with(prefix) || !formatted.ends_with(suffix)) {
    return absl::DataLossError("Formatting changed text outside the selected lines.");
  }
  formatted_text->assign(formatted, prefix.size(), formatted.size() - prefix.size() - suffix.size());
  return absl::OkStatus();
}

absl::Status FormatVerilogRange(std::string_view full_content,
                                std::string_view filename,
                                const FormatStyle &style,
                                std::string *formatted_text,
                                const verible::Interval<int> &line_range,
                                const ExecutionControl &control) {
  const auto analyzer = ParseWithStatus(full_content, filename, true);
  if (!analyzer.ok()) return analyzer.status();
  const bool keep_bom = line_range.min == 1 && !line_range.empty() &&
                        full_content.starts_with(verible::kUtf8Bom);
  auto status = FormatVerilogRange(analyzer->get()->Data(), style, formatted_text,
                                   line_range, control);
  if (status.ok() && keep_bom) formatted_text->insert(0, verible::kUtf8Bom);
  return status;
}

static verible::Interval<int> DisableByteOffsetRange(
    std::string_view substring, std::string_view superstring) {
  CHECK(!substring.empty());
  auto range = verible::SubstringOffsets(substring, superstring);
  // +1 so that formatting can still occur on the space before the start
  // of the disabled range, for example allowing for indentation adjustments.
  return {range.first + 1, range.second};
}

// svfmt: Verible's kNetVariableAssignment / kBlockingAssignmentStatement is
// an ExpressionStatement holding an AssignmentExpression ("x = y;"), but not a
// nonblocking assignment.
static bool IsBlockingAssignmentStatement(const verible::Symbol &origin) {
  if (origin.Kind() != verible::SymbolKind::kNode ||
      origin.Tag().tag != static_cast<int>(slang::syntax::SyntaxKind::ExpressionStatement)) {
    return false;
  }
  const auto &node = verible::SymbolCastToNode(origin);
  return !node.empty() && node.front() &&
         node.front()->Tag().tag ==
             static_cast<int>(slang::syntax::SyntaxKind::AssignmentExpression);
}

// svfmt: `uwline` with the original spacing of its tokens (as a line that
// does not fit keeps without try_wrap_long_lines).
static verible::FormattedExcerpt PreservedExcerpt(const UnwrappedLine &uwline) {
  verible::FormattedExcerpt preserved(uwline);
  auto &tokens = preserved.MutableTokens();
  for (size_t i = 1; i < tokens.size(); ++i) {
    if (tokens[i].before.preserved_space_start != verible::string_view_null_iterator()) {
      tokens[i].before.action = verible::SpacingDecision::kPreserve;
    }
  }
  return preserved;
}

// svfmt: true if `uwline` does not fit, but fits without its trailing EOL
// comment.
static bool OverflowsOnlyByTrailingComment(const UnwrappedLine &uwline,
                                           const FormatStyle &style) {
  const auto tokens = uwline.TokensRange();
  if (tokens.size() < 2 || tokens.back().TokenEnum() != verilog_tokentype::TK_EOL_COMMENT) {
    return false;
  }
  if (verible::FitsOnLine(uwline, style).fits) return false;
  UnwrappedLine trimmed(uwline);
  trimmed.SpanUpToToken(tokens.end() - 1);
  return verible::FitsOnLine(trimmed, style).fits;
}

// Decided at each node in UnwrappedLine partition tree whether or not
// it should be expanded or unexpanded.
static void DeterminePartitionExpansion(
    partition_node_type *node,
    std::vector<verible::PreFormatToken> *preformatted_tokens,
    std::string_view full_text, const ByteOffsetSet &disabled_ranges,
    const FormatStyle &style) {
  auto &node_view = node->Value();
  const UnwrappedLine &uwline = node_view.Value();
  VLOG(3) << "unwrapped line: " << uwline;
  const verible::FormatTokenRange ftoken_range(uwline.TokensRange());
  const auto partition_policy = uwline.PartitionPolicy();

  const auto PreserveSpaces = [&ftoken_range, &full_text,
                               preformatted_tokens]() {
    const ByteOffsetSet new_disable_range{{DisableByteOffsetRange(
        verible::make_string_view_range(ftoken_range.front().Text().begin(),
                                        ftoken_range.back().Text().end()),
        full_text)}};
    verible::PreserveSpacesOnDisabledTokenRanges(preformatted_tokens,
                                                 new_disable_range, full_text);
  };

  // Expand or not, depending on partition policy and other conditions.

  // If this is a leaf partition, there is nothing to expand.
  if (is_leaf(*node)) {
    VLOG(3) << "No children to expand.";
    node_view.Unexpand();
    if (partition_policy == PartitionPolicyEnum::kFitOnLineElseExpand &&
        !style.try_wrap_long_lines &&
        !verible::FitsOnLine(uwline, style).fits) {
      // give-up early and preserve original spacing
      VLOG(3) << "Does not fit (leaf), preserving.";
      PreserveSpaces();
    }
    return;
  }

  // If any children are expanded, then this node must be expanded,
  // regardless of the UnwrappedLine's chosen policy.
  // Thus, this function must be executed with a post-order traversal.
  const auto &children = node->Children();
  if (std::any_of(children.begin(), children.end(),
                  [](const partition_node_type &child) {
                    return child.Value().IsExpanded();
                  })) {
    VLOG(3) << "Child forces parent to expand.";
    node_view.Expand();
    return;
  }

  {
    // If any part of the range is formatting-disabled, expand this partition so
    // that whitespace between subpartitions can be handled accordingly in
    // Formatter::Emit().
    const verible::FormatTokenRange range(uwline.TokensRange());
    const verible::IntervalSet<int> partition_byte_range{
        {range.front().token->left(full_text),
         range.back().token->right(full_text)}};
    // (Same as IntervalSet::Complement without temporary copy.)
    verible::IntervalSet<int> diff(partition_byte_range);
    diff.Difference(disabled_ranges);
    if (partition_byte_range != diff) {
      // Then some sub-interval was removed.
      VLOG(3) << "Partition @bytes " << partition_byte_range
              << " is partially format-disabled, so expand.";
      node_view.Expand();
      return;
    }
  }

  VLOG(3) << "partition policy: " << partition_policy;
  switch (partition_policy) {
    case PartitionPolicyEnum::kUninitialized: {
      LOG(FATAL) << "Got an uninitialized partition policy at: " << uwline;
      break;
    }
    case PartitionPolicyEnum::kAlwaysExpand: {
      if (children.size() > 1) {
        node_view.Expand();
      }
      break;
    }
    case PartitionPolicyEnum::kTabularAlignment: {
      if (uwline.Origin() && uwline.Origin()->Tag().tag ==
          static_cast<int>(svfmt::ListKind::ArgumentList_parameters)) {
        // Check whether the whole function call fits on one line. If possible,
        // unexpand and fit into one line. Otherwise expand argument list with
        // tabular alignment.
        auto &node_view_parent = node->Parent()->Value();
        const UnwrappedLine &uwline_parent = node_view_parent.Value();
        if (verible::FitsOnLine(uwline_parent, style).fits) {
          node_view.Unexpand();
          break;
        }
      }

      if (children.size() > 1) {
        node_view.Expand();
      }
      break;
    }

    case PartitionPolicyEnum::kAlreadyFormatted: {
      // All partitions with this policy should be leafs at this point, which
      // are handled above. Just in case - unexpand.
      node_view.Unexpand();
      break;
    }

    case PartitionPolicyEnum::kInline: {
      // All partitions with this policy should be already applied and removed
      // by calls to ApplyAlreadyFormattedPartitionPropertiesToTokens on their
      // parent partitions.
      LOG(FATAL) << "Unreachable. " << partition_policy;
      break;
    }

    // Try to fit kAppendFittingSubPartitions partition into single line.
    // If it doesn't fit expand to grouped nodes.
    case PartitionPolicyEnum::kAppendFittingSubPartitions: {
      // !style.try_wrap_long_lines was already handled above
      if (verible::FitsOnLine(uwline, style).fits) {
        VLOG(3) << "Fits, un-expanding.";
        node_view.Unexpand();
      } else {
        VLOG(3) << "Does not fit, expanding.";
        node_view.Expand();
      }
      break;
    }

    case PartitionPolicyEnum::kFitOnLineElseExpand: {
      if (uwline.Origin() &&
          (IsBlockingAssignmentStatement(*uwline.Origin()) ||
           uwline.Origin()->Tag().tag ==
               static_cast<int>(svfmt::ListKind::BlockStatement_items))) {
        // Align unnamed parameters in function call. Example:
        // always_comb begin
        //   value = function_name(8'hA, signal,
        //                         signal_1234);
        // end
        const auto &children_tmp = node->Children();
        auto look_for_arglist = [](const partition_node_type &child) {
          const auto &node_view_child = child.Value();
          const UnwrappedLine &uwline_child = node_view_child.Value();
          return (uwline_child.Origin() &&
                  uwline_child.Origin()->Kind() == verible::SymbolKind::kNode &&
                  verible::SymbolCastToNode(*uwline_child.Origin())
                      .MatchesTag(svfmt::ListKind::ArgumentList_parameters));
        };

        // Check if kNetVariableAssignment or kBlockItemStatementList contains
        // kArgumentList node
        if (std::any_of(children_tmp.begin(), children_tmp.end(),
                        look_for_arglist)) {
          node_view.Unexpand();
          break;
        }
      }

      if (verible::FitsOnLine(uwline, style).fits) {
        VLOG(3) << "Fits, un-expanding.";
        node_view.Unexpand();
      } else {
        VLOG(3) << "Does not fit, expanding.";
        node_view.Expand();
      }
      break;
    }

    case PartitionPolicyEnum::kJuxtapositionOrIndentedStack:
    case PartitionPolicyEnum::kJuxtaposition:
    case PartitionPolicyEnum::kStack:
    case PartitionPolicyEnum::kWrap: {
      // The policies are handled (and replaced) in Layout Optimizer.
      LOG(FATAL) << "Unreachable. " << partition_policy;
      break;
    }
  }
}

// Produce a worklist of independently formattable UnwrappedLines.
static std::vector<UnwrappedLine> MakeUnwrappedLinesWorklist(
    const FormatStyle &style, std::string_view full_text,
    const ByteOffsetSet &disabled_ranges,
    const TokenPartitionTree &format_tokens_partitions,
    std::vector<verible::PreFormatToken> *preformatted_tokens) {
  // Initialize a tree view that treats partitions as fully-expanded.
  ExpandableTreeView<TokenPartitionTree> format_tokens_partition_view(
      format_tokens_partitions);

  // For unwrapped lines that fit, don't bother expanding their partitions.
  // Post-order traversal: if a child doesn't 'fit' and needs to be expanded,
  // so must all of its parents (and transitively, ancestors).
  format_tokens_partition_view.ApplyPostOrder(
      [&full_text, &disabled_ranges, &style,
       preformatted_tokens](partition_node_type &node) {
        DeterminePartitionExpansion(&node, preformatted_tokens, full_text,
                                    disabled_ranges, style);
      });

  // Remove trailing blank lines.
  std::vector<UnwrappedLine> unwrapped_lines(
      format_tokens_partition_view.begin(), format_tokens_partition_view.end());
  while (!unwrapped_lines.empty() && unwrapped_lines.back().IsEmpty()) {
    unwrapped_lines.pop_back();
  }
  return unwrapped_lines;
}

static void PrintLargestPartitions(
    std::ostream &stream, const TokenPartitionTree &token_partitions,
    size_t max_partitions, const verible::LineColumnMap &line_column_map,
    std::string_view base_text) {
  stream << "Showing the " << max_partitions
         << " largest (leaf) token partitions:" << std::endl;
  const auto ranked_partitions =
      FindLargestPartitions(token_partitions, max_partitions);
  const verible::Spacer hline(80, '=');
  for (const auto &partition : ranked_partitions) {
    stream << hline << "\n[" << partition->Size() << " tokens";
    if (!partition->IsEmpty()) {
      stream << ", starting at line:col "
             << line_column_map.GetLineColAtOffset(
                    base_text,
                    partition->TokensRange().front().token->left(base_text));
    }
    stream << "]: " << *partition << std::endl;
  }
  stream << hline << std::endl;
}

std::ostream &ExecutionControl::Stream() const {
  return (stream != nullptr) ? *stream : std::cout;
}

void Formatter::SelectLines(const LineNumberSet &lines) {
  line_limited_ = !lines.empty();
  disabled_ranges_ = EnabledLinesToDisabledByteRanges(
      lines, text_structure_.GetLineColumnMap(), text_structure_.Contents().size());
}

// Given control flags and syntax tree, selectively disable some ranges
// of text from formatting.  This provides an easy way to preserve spacing on
// selected syntax subtrees to reduce formatter harm while allowing
// development to progress.
static void DisableSyntaxBasedRanges(ByteOffsetSet *disabled_ranges,
                                     const verible::Symbol &root,
                                     const FormatStyle &style,
                                     std::string_view full_text) {
  /**
  // Basic template:
  if (!style.controlling_flag) {
    for (const auto& match : FindAllSyntaxTreeNodeTypes(root)) {
      // Refine search into specific subtrees, if applicable.
      // Convert the spanning string_views into byte offset ranges to disable.
      const auto inst_text = verible::StringSpanOfSymbol(*match.match);
      VLOG(4) << "disabled: " << inst_text;
      disabled_ranges->Add(DisableByteOffsetRange(inst_text, full_text));
    }
  }
  **/
}

static bool IsSubroutineDefinition(const verible::Symbol *member) {
  using slang::syntax::SyntaxKind;
  const auto *node = verible::MaybeNode(member);
  return node && node->MatchesTagAnyOf(
                     {SyntaxKind::FunctionDeclaration, SyntaxKind::TaskDeclaration});
}

static bool IsMemberSubroutine(const verible::Symbol *member) {
  using slang::syntax::SyntaxKind;
  if (IsSubroutineDefinition(member)) return true;
  const auto *node = verible::MaybeNode(member);
  return node && node->MatchesTag(SyntaxKind::ClassMethodDeclaration) &&
         std::any_of(node->children().begin(), node->children().end(),
                     [](const verible::SymbolPtr &child) {
                       return IsSubroutineDefinition(child.get());
                     });
}

static std::optional<int> MemberBlankLineOffset(
    const verible::TokenInfo &previous, const verible::TokenInfo &next,
    const verible::TokenSequence &tokens, std::string_view text,
    const ByteOffsetSet &disabled_ranges) {
  const int start = previous.right(text);
  const int end = next.left(text);
  if (start > end || next.text().starts_with('`')) {
    return std::nullopt;
  }
  const auto disabled = disabled_ranges.LowerBound(previous.left(text));
  if (disabled != disabled_ranges.end() && disabled->first < next.right(text)) {
    return std::nullopt;
  }

  std::optional<int> leading_trivia;
  int newlines = 0;
  auto token = std::lower_bound(tokens.begin(), tokens.end(), start,
                                [text](const verible::TokenInfo &token, int offset) {
                                  return token.left(text) < offset;
                                });
  for (; token != tokens.end() && token->left(text) < end; ++token) {
    const auto kind = verilog_tokentype(token->token_enum());
    if (kind == TK_SPACE) continue;
    if (kind == TK_NEWLINE) {
      if (++newlines == 2) return std::nullopt;
    } else if (IsComment(kind) || kind == TK_ATTRIBUTE) {
      if (!leading_trivia && (newlines != 0 || kind == TK_ATTRIBUTE)) {
        leading_trivia = token->left(text);
      }
      newlines = 0;
    } else {
      return std::nullopt;
    }
  }
  return leading_trivia.value_or(end);
}

static void FindMemberBlankLineOffsets(
    const verible::SyntaxTreeNode &node, const verible::TokenSequence &tokens,
    std::string_view text, const ByteOffsetSet &disabled_ranges,
    std::set<int> *offsets) {
  using svfmt::ListKind;
  if (node.MatchesTagAnyOf({ListKind::ClassDeclaration_items,
                           ListKind::ModuleDeclaration_members,
                           ListKind::CheckerDeclaration_members})) {
    const verible::SyntaxTreeLeaf *previous = nullptr;
    for (const auto &member : node.children()) {
      if (!IsMemberSubroutine(member.get())) {
        previous = nullptr;
        continue;
      }
      const auto *first = verible::GetLeftmostLeaf(*member);
      if (previous && first) {
        const auto offset = MemberBlankLineOffset(previous->get(), first->get(),
                                                  tokens, text, disabled_ranges);
        if (offset) offsets->insert(*offset);
      }
      previous = verible::GetRightmostLeaf(*member);
    }
  }
  for (const auto &child : node.children()) {
    if (const auto *child_node = verible::MaybeNode(child.get())) {
      FindMemberBlankLineOffsets(*child_node, tokens, text, disabled_ranges, offsets);
    }
  }
}

static std::optional<std::string> ShiftedBlockComment(
    const verible::FormattedExcerpt &line, std::string_view full_text,
    const ByteOffsetSet &disabled_ranges);

// Keeps multi-line EOL comments aligned to the same column.
//
// When a line containing nothing else than a single EOL comment follows a line
// containing any tokens and an EOL comment, starting columns (from original,
// unformatted source code) of both comments are compared. If the columns differ
// no more than kMaxColumnDifference, the comment in the comment-only line is
// considered to be a continuation comment. The same check is performed on all
// following comment-only lines. The process of continuation detection ends when
// currently handled line has any tokens other than EOL comment, a blank line
// separates the comments, or their starting columns differ too much.
// All continuation comments are placed in the same column as their starting
// comment's column in formatted output.
class ContinuationCommentAligner {
  // Maximum accepted difference between continuation and starting comments'
  // starting columns
  static constexpr int kMaxColumnDifference = 1;

 public:
  ContinuationCommentAligner(const verible::LineColumnMap &line_column_map,
                             std::string_view base_text,
                             const ByteOffsetSet &disabled_ranges)
      : line_column_map_(line_column_map),
        base_text_(base_text),
        disabled_ranges_(disabled_ranges) {}

  void Reset() {
    formatted_column_ = kInvalidColumn;
    original_column_ = kInvalidColumn;
    skip_next_ = true;
  }

  // Takes the next line that has to be formatted and a vector of already
  // formatted lines.
  //
  // Continuation comment lines are formatted and appended to
  // already_formatted_lines. In case of all other lines neither the line nor
  // already_formatted_lines are modified.
  // Return value informs whether the line has been formatted and added
  // to already_formatted_lines.
  bool HandleLine(
      const UnwrappedLine &uwline,
      std::vector<verible::FormattedExcerpt> *already_formatted_lines) {
    VLOG(4) << __FUNCTION__ << ": " << uwline;

    if (already_formatted_lines->empty()) {
      VLOG(4) << "Not a continuation comment line: first line";
      return false;
    }
    if (skip_next_) {
      skip_next_ = false;
      return false;
    }

    if (uwline.Size() != 1 || uwline.TokensRange().back().TokenEnum() !=
                                  verilog_tokentype::TK_EOL_COMMENT) {
      VLOG(4) << "Not a continuation comment line: "
              << "does not consist of a single EOL comment.";
      formatted_column_ = kInvalidColumn;
      original_column_ = kInvalidColumn;
      return false;
    }

    const auto &previous_line = already_formatted_lines->back();
    VLOG(4) << __FUNCTION__ << ": previous line: " << previous_line;
    const auto *comment = uwline.TokensRange().back().token;
    if (!previous_line.Tokens().empty()) {
      const auto *previous_token = previous_line.Tokens().back().token;
      const auto previous_end = line_column_map_.GetLineColAtOffset(
          base_text_, previous_token->right(base_text_));
      const auto comment_start = line_column_map_.GetLineColAtOffset(
          base_text_, comment->left(base_text_));
      if (comment_start.line - previous_end.line > 1) {
        formatted_column_ = kInvalidColumn;
        original_column_ = kInvalidColumn;
        return false;
      }
    }
    if (original_column_ == kInvalidColumn) {
      if (previous_line.Tokens().size() <= 1) {
        VLOG(4) << "Not a continuation comment line: "
                << "too few tokens in previous line.";
        return false;
      }
      // svfmt: a comment after a directive line ("`else  // c") does not
      // continue it; otherwise a comment that lands within a column of it
      // becomes a continuation on the next pass and moves (no convergence).
      if (IsPreprocessorKeyword(verilog_tokentype(
              previous_line.Tokens().front().token->token_enum()))) {
        VLOG(4) << "Not a continuation comment line: previous line is a directive.";
        return false;
      }
      const auto *previous_comment = previous_line.Tokens().back().token;
      if (previous_comment->token_enum() != verilog_tokentype::TK_EOL_COMMENT) {
        VLOG(4) << "Not a continuation comment line: "
                << "no EOL comment in previous line.";
        return false;
      }
      original_column_ = GetTokenColumn(previous_comment);
    }

    const int comment_column = GetTokenColumn(comment);

    VLOG(4) << "Original column: " << original_column_ << " vs. "
            << comment_column;

    if (std::abs(original_column_ - comment_column) > kMaxColumnDifference) {
      // svfmt: if the comment would land within a column of the previous
      // EOL comment, the next pass sees a continuation and moves it; align
      // it now so that formatting converges.
      const int previous_column = CalculateEolCommentColumn(previous_line);
      if (formatted_column_ != kInvalidColumn ||
          std::abs(uwline.IndentationSpaces() - previous_column) > kMaxColumnDifference) {
        VLOG(4) << "Not a continuation comment line: "
                << "starting column difference is too big";
        original_column_ = kInvalidColumn;
        return false;
      }
      original_column_ = comment_column;
    }

    VLOG(4) << "Continuation comment line - finalizing formatting";
    if (formatted_column_ == kInvalidColumn) {
      formatted_column_ = CalculateEolCommentColumn(previous_line);
    }
    UnwrappedLine aligned_uwline(uwline);
    aligned_uwline.SetIndentationSpaces(formatted_column_);
    already_formatted_lines->emplace_back(aligned_uwline);

    return true;
  }

 private:
  int GetTokenColumn(const verible::TokenInfo *token) {
    CHECK_NOTNULL(token);
    const int column =
        line_column_map_.GetLineColAtOffset(base_text_, token->left(base_text_))
            .column;
    CHECK_GE(column, 0);
    return column;
  }

  static void AdjustColumnUsingTokenSpacing(
      const verible::FormattedToken &token, int *column) {
    switch (token.before.action) {
      case verible::SpacingDecision::kPreserve: {
        if (token.before.preserved_space_start !=
            verible::string_view_null_iterator()) {
          const std::string_view leading = token.OriginalLeadingSpaces();
          const auto last_nl = leading.find_last_of('\n');
          if (last_nl == std::string_view::npos) {
            *column += leading.length();
          } else {
            // Reset column after the last newline, same as FormattedToken
            // emit (GitHub issue 2542).
            *column = static_cast<int>(leading.length() - last_nl - 1);
          }
        } else {
          *column += token.before.spaces;
        }
        break;
      }
      case verible::SpacingDecision::kWrap:
        // Newline then only the wrap indent (same as FormattedToken emit).
        *column = token.before.spaces;
        break;
      case verible::SpacingDecision::kAlign:
      case verible::SpacingDecision::kAppend:
        *column += token.before.spaces;
        break;
    }
  }

  // svfmt: a token that spans lines ("/* l1\n  l2 */") leaves the column at
  // the width of its last line.
  static void AddTokenWidth(std::string_view text, int *column) {
    const auto last_nl = text.find_last_of('\n');
    if (last_nl == std::string_view::npos) {
      *column += verible::utf8_len(text);
    } else {
      *column = verible::utf8_len(text.substr(last_nl + 1));
    }
  }

  int CalculateEolCommentColumn(const verible::FormattedExcerpt &line) const {
    // Compute the starting column of the trailing EOL comment the same way
    // FormattedExcerpt::FormattedText emits spaces, including:
    //   * wrap indents (SpacingDecision::kWrap), and
    //   * preserved leading whitespace that may contain newlines (common when
    //     an original line break is kept). Counting those newlines as width
    //     made continuation comments land on the wrong column and fail to
    //     converge on re-format (GitHub issue 2542).
    if (line.Tokens().empty()) return 0;

    int column = 0;
    const auto &front = line.Tokens().front();

    if (front.before.action != verible::SpacingDecision::kPreserve) {
      column += line.IndentationSpaces();
    }
    if (front.before.action == verible::SpacingDecision::kAlign) {
      column += front.before.spaces;
    }
    // svfmt: in characters, as the original column it is compared with
    // (GetTokenColumn counts UTF-8 code points).
    const auto shifted = ShiftedBlockComment(line, base_text_, disabled_ranges_);
    AddTokenWidth(shifted ? std::string_view(*shifted) : front.token->text(),
                  &column);

    const auto &tokens = line.Tokens();
    for (size_t i = 1; i < tokens.size(); ++i) {
      const auto &ftoken = tokens[i];
      AdjustColumnUsingTokenSpacing(ftoken, &column);
      // Do not add the last token's length: that is the EOL comment whose
      // starting column we want.
      if (i + 1 < tokens.size()) {
        AddTokenWidth(ftoken.token->text(), &column);
      }
    }

    CHECK_GE(column, 0);
    return column;
  }

  const verible::LineColumnMap &line_column_map_;
  const std::string_view base_text_;
  const ByteOffsetSet &disabled_ranges_;

  // Used when the most recenly handled line can't have a continuation comment.
  static constexpr int kInvalidColumn = -1;

  // Starting column of current comment group in original source code.
  int original_column_ = kInvalidColumn;
  // Starting column of current comment group in formatted source code.
  int formatted_column_ = kInvalidColumn;
  bool skip_next_ = false;
};

Status Formatter::Format(const ExecutionControl &control) {
  const std::string_view full_text(text_structure_.Contents());
  const auto &token_stream(text_structure_.TokenStream());

  // Initialize auxiliary data needed for TreeUnwrapper.
  UnwrapperData unwrapper_data(token_stream);

  // Partition input token stream into hierarchical set of UnwrappedLines.
  TreeUnwrapper tree_unwrapper(text_structure_, style_,
                               unwrapper_data.preformatted_tokens);

  const TokenPartitionTree *format_tokens_partitions = nullptr;
  // TODO(fangism): The following block could be parallelized because
  // full-partitioning does not depend on format annotations.
  {
    // Annotate inter-token information between all adjacent PreFormatTokens.
    // This must be done before any decisions about ExpandableTreeView
    // can be made because they depend on minimum-spacing, and must-break.
    AnnotateFormattingInformation(style_, text_structure_,
                                  &unwrapper_data.preformatted_tokens);

    // Determine ranges of disabling the formatter, based on comment controls.
    disabled_ranges_.Union(DisableFormattingRanges(full_text, token_stream,
                                                  &formatting_off_at_eof_));

    // Find disabled formatting ranges for specific syntax tree node types.
    // These are typically temporary workarounds for sections that users
    // habitually prefer to format themselves.
    if (const auto &root = text_structure_.SyntaxTree()) {
      DisableSyntaxBasedRanges(&disabled_ranges_, *root, style_, full_text);
    }

    // Disable formatting ranges.
    verible::PreserveSpacesOnDisabledTokenRanges(
        &unwrapper_data.preformatted_tokens, disabled_ranges_, full_text);

    // Partition PreFormatTokens into candidate unwrapped lines.
    format_tokens_partitions = tree_unwrapper.Unwrap();
  }

  {
    // For debugging only: identify largest leaf partitions, and stop.
    if (control.show_token_partition_tree) {
      control.Stream() << "Full token partition tree:\n"
                       << verible::TokenPartitionTreePrinter(
                              *format_tokens_partitions,
                              control.show_inter_token_info)
                       << std::endl;
    }
    if (control.show_largest_token_partitions != 0) {
      PrintLargestPartitions(control.Stream(), *format_tokens_partitions,
                             control.show_largest_token_partitions,
                             text_structure_.GetLineColumnMap(), full_text);
    }
    if (control.AnyStop()) {
      return absl::OkStatus();
    }
  }

  if (separate_member_subroutines_) {
    if (const auto *root = verible::MaybeNode(text_structure_.SyntaxTree().get())) {
      FindMemberBlankLineOffsets(*root, token_stream, full_text, disabled_ranges_,
                                 &member_blank_line_offsets_);
      if (!member_blank_line_offsets_.empty() &&
          !IntrinsicLineNumbers(full_text, {}, {}).empty()) {
        member_blank_line_offsets_.clear();
      }
    }
  }

  // svfmt: a line-oriented directive ("`line `N `f(x) 1", "`include `F(x)")
  // stays on its input line: its macro calls may have become partitions of
  // their own.
  tree_unwrapper.ApplyPreOrder([&](TokenPartitionTree &node) {
    auto &children = node.Children();
    for (size_t i = 0; i + 1 < children.size(); ++i) {
      if (!is_leaf(children[i])) continue;
      const auto tokens = children[i].Value().TokensRange();
      if (tokens.empty()) continue;
      const std::string_view first = tokens.front().Text();
      if (first != "`line" && first != "`include" && first != "`timescale" &&
          first != "`default_nettype") {
        continue;
      }
      bool merged_macro = false;
      int open_parens = 0;
      for (const auto &t : tokens) {
        if (t.TokenEnum() == '(') ++open_parens;
        if (t.TokenEnum() == ')' && open_parens > 0) --open_parens;
        if (t.TokenEnum() == verilog_tokentype::MacroIdentifier ||
            t.TokenEnum() == verilog_tokentype::MacroCallId) {
          merged_macro = true;
        }
      }
      while (i + 1 < children.size()) {
        auto &next = children[i + 1];
        const auto next_tokens = next.Value().TokensRange();
        // Only the directive's own pieces: its arguments come from macros
        // ("`N", "`f(x)") with plain numbers or strings after them. A
        // following item on the same line ("`timescale 1ns/1ps module m;",
        // "`include "f.svh" import p::*;") is not part of it.
        const auto is_macro_token = [](const verible::PreFormatToken &t) {
          return t.TokenEnum() == verilog_tokentype::MacroIdentifier ||
                 t.TokenEnum() == verilog_tokentype::MacroCallId ||
                 t.TokenEnum() == verilog_tokentype::MacroIdItem;
        };
        const auto is_literal = [](const verible::PreFormatToken &t) {
          return t.TokenEnum() == verilog_tokentype::TK_DecNumber ||
                 t.TokenEnum() == verilog_tokentype::TK_StringLiteral;
        };
        const bool macro_piece = !next_tokens.empty() && is_macro_token(next_tokens.front());
        const bool literal_piece =
            merged_macro && is_leaf(next) && !next_tokens.empty() &&
            std::all_of(next_tokens.begin(), next_tokens.end(), is_literal);
        if (next_tokens.empty() || (!macro_piece && !literal_piece && open_parens == 0) ||
            next_tokens.front().OriginalLeadingSpaces().find('\n') != std::string_view::npos) {
          break;
        }
        merged_macro = true;
        // Inside a macro call's arguments until its ')'.
        for (const auto &t : next_tokens) {
          if (t.TokenEnum() == '(') ++open_parens;
          if (t.TokenEnum() == ')' && open_parens > 0) --open_parens;
        }
        next.Children().clear();
        verible::MergeConsecutiveSiblings(&node, i);
      }
    }
  });

  // svfmt: comment lines before a macro without arguments ("// c" then
  // "`ASSERT ($stable(a));", the macro expanding to "assert") are lines of
  // their own (the macro partition ends up as comment leaves and the macro
  // name): they go before the whole statement, which keeps its layout.
  tree_unwrapper.ApplyPreOrder([&](TokenPartitionTree &node) {
    auto &children = node.Children();
    if (children.size() < 2 || is_leaf(children.front())) return;
    const auto policy = node.Value().PartitionPolicy();
    if (policy != PartitionPolicyEnum::kFitOnLineElseExpand &&
        policy != PartitionPolicyEnum::kAppendFittingSubPartitions) {
      return;
    }
    auto &macro = children.front().Children();
    if (macro.size() < 2 || !is_leaf(macro.back())) return;
    const auto name = macro.back().Value().TokensRange();
    if (name.empty() || name.front().TokenEnum() != verilog_tokentype::MacroIdentifier) return;
    const bool comments = std::all_of(macro.begin(), macro.end() - 1, [](const auto &c) {
      const auto tokens = c.Value().TokensRange();
      return is_leaf(c) && !tokens.empty() &&
             std::all_of(tokens.begin(), tokens.end(), [](const verible::PreFormatToken &t) {
               return IsComment(verilog_tokentype(t.TokenEnum()));
             });
    });
    if (!comments) return;
    const size_t count = macro.size() - 1;
    UnwrappedLine rest = macro.back().Value();
    rest.SpanUpToToken(node.Value().TokensRange().end());
    rest.SetPartitionPolicy(policy);
    TokenPartitionTree group(rest);
    group.Children().push_back(TokenPartitionTree(macro.back().Value()));
    for (size_t i = 1; i < children.size(); ++i) {
      group.Children().push_back(std::move(children[i]));
    }
    std::vector<TokenPartitionTree> lines;
    for (size_t i = 0; i < count; ++i) lines.push_back(std::move(macro[i]));
    children.clear();
    for (auto &line : lines) children.push_back(std::move(line));
    children.push_back(std::move(group));
    node.Value().SetPartitionPolicy(PartitionPolicyEnum::kAlwaysExpand);
  });

  // svfmt: a macro name and a "(" written right after it ("`ASSERT((a)"),
  // possibly split into partitions when the macro is unknown, stay together:
  // a line break there would no longer read as a call.
  tree_unwrapper.ApplyPreOrder([&](TokenPartitionTree &node) {
    auto &children = node.Children();
    for (size_t i = 0; i + 1 < children.size(); ++i) {
      if (!is_leaf(children[i])) continue;
      const auto tokens = children[i].Value().TokensRange();
      if (tokens.empty() || tokens.back().TokenEnum() != verilog_tokentype::MacroIdentifier) {
        continue;
      }
      const auto next = verible::LeftmostDescendant(children[i + 1]).Value().TokensRange();
      // svfmt: also "`ASSERT ($stable(a));" on one line (the macro expands
      // to "assert"): the statement continues on the macro's line.
      if (next.empty() || next.front().TokenEnum() != '(' ||
          next.front().OriginalLeadingSpaces().find('\n') != std::string_view::npos) {
        continue;
      }
      verible::MergeLeafIntoNextLeaf(&children[i]);
    }
  });

  // svfmt: "x.randomize(a) with {": a short argument list stays on the line
  // of the call and "with {" (the constraint block below always expands, which
  // would otherwise put "a" and ") with {" on lines of their own).
  tree_unwrapper.ApplyPreOrder([&](TokenPartitionTree &node) {
    auto &children = node.Children();
    for (size_t i = 0; i + 2 < children.size(); ++i) {
      // The arguments may be one partition per argument.
      const auto &args = children[i + 1].Children();
      const bool flat_args = std::all_of(args.begin(), args.end(),
                                         [](const TokenPartitionTree &a) { return is_leaf(a); });
      if (!is_leaf(children[i]) || !flat_args || !is_leaf(children[i + 2])) continue;
      const auto open = children[i].Value().TokensRange();
      const auto close = children[i + 2].Value().TokensRange();
      if (open.empty() || close.size() < 3 || open.back().TokenEnum() != '(' ||
          close.front().TokenEnum() != ')' || close.back().TokenEnum() != '{' ||
          close[close.size() - 2].TokenEnum() != verilog_tokentype::TK_with) {
        continue;
      }
      const UnwrappedLine &first = children[i].Value();
      UnwrappedLine joined(first.IndentationSpaces(), open.begin(), first.PartitionPolicy());
      joined.SpanUpToToken(close.end());
      if (!verible::FitsOnLine(joined, style_).fits) continue;
      children[i + 1].Children().clear();
      verible::MergeConsecutiveSiblings(&node, i);
      verible::MergeConsecutiveSiblings(&node, i);
    }
  });

  {  // In this pass, perform additional modifications to the partitions and
     // spacings.
    tree_unwrapper.ApplyPreOrder([&](TokenPartitionTree &node) {
      const auto &uwline = node.Value();
      const auto partition_policy = uwline.PartitionPolicy();

      switch (partition_policy) {
        case PartitionPolicyEnum::kAppendFittingSubPartitions:
          // Reshape partition tree with kAppendFittingSubPartitions policy
          verible::ReshapeFittingSubpartitions(style_, &node);
          break;
        case PartitionPolicyEnum::kJuxtaposition:
        case PartitionPolicyEnum::kStack:
        case PartitionPolicyEnum::kWrap:
        case PartitionPolicyEnum::kJuxtapositionOrIndentedStack:
          verible::OptimizeTokenPartitionTree(style_, &node);
          break;
        case PartitionPolicyEnum::kTabularAlignment:
          // TODO(b/145170750): Adjust inter-token spacing to achieve alignment,
          // but leave partitioning intact.
          // This relies on inter-token spacing having already been annotated.
          TabularAlignTokenPartitions(style_, full_text, disabled_ranges_,
                                      &node);
          break;
        default:
          break;
      }
    });
  }

  // Apply token spacing from partitions to tokens. This is permanent, so it
  // must be done after all reshaping is done.
  {
    auto *root = tree_unwrapper.CurrentTokenPartition();
    auto node_iter = VectorTreeLeavesIterator(&LeftmostDescendant(*root));
    const auto end = ++VectorTreeLeavesIterator(&RightmostDescendant(*root));

    // Iterate over leaves. kAlreadyFormatted partitions are either leaves
    // themselves or parents of leaf partitions with kInline policy.
    for (; node_iter != end; ++node_iter) {
      const auto partition_policy = node_iter->Value().PartitionPolicy();

      if (partition_policy == PartitionPolicyEnum::kAlreadyFormatted) {
        verible::ApplyAlreadyFormattedPartitionPropertiesToTokens(
            &(*node_iter), &unwrapper_data.preformatted_tokens);
      } else if (partition_policy == PartitionPolicyEnum::kInline) {
        auto *parent = node_iter->Parent();
        CHECK_NOTNULL(parent);
        CHECK_EQ(parent->Value().PartitionPolicy(),
                 PartitionPolicyEnum::kAlreadyFormatted);
        // This removes the node pointed to by node_iter (and all other
        // siblings)
        verible::ApplyAlreadyFormattedPartitionPropertiesToTokens(
            parent, &unwrapper_data.preformatted_tokens);
        // Move to the parent which is now a leaf
        node_iter = verible::VectorTreeLeavesIterator(parent);
      }
    }
  }

  // Produce sequence of independently operable UnwrappedLines.
  const auto unwrapped_lines = MakeUnwrappedLinesWorklist(
      style_, full_text, disabled_ranges_, *format_tokens_partitions,
      &unwrapper_data.preformatted_tokens);

  // For each UnwrappedLine: minimize total penalty of wrap/break decisions.
  // TODO(fangism): This could be parallelized if results are written
  // to their own 'slots'.
  std::vector<const UnwrappedLine *> partially_formatted_lines;
  formatted_lines_.reserve(unwrapped_lines.size());
  ContinuationCommentAligner continuation_comment_aligner(
      text_structure_.GetLineColumnMap(), full_text, disabled_ranges_);
  for (const auto &uwline : unwrapped_lines) {
    // TODO(fangism): Use different formatting strategies depending on
    // uwline.PartitionPolicy().
    // svfmt: a line kept as it is (outside --lines) is not formatted like
    // the continuation aligner computes; comments after it start anew.
    const auto in_disabled_range = [&](const verible::FormattedExcerpt &line) {
      return !line.Tokens().empty() &&
             disabled_ranges_.Contains(line.Tokens().front().token->left(full_text));
    };
    const bool starts_after_member_blank_line =
        !uwline.IsEmpty() && member_blank_line_offsets_.contains(
                                 uwline.TokensRange().front().token->left(full_text));
    if (starts_after_member_blank_line ||
        (!formatted_lines_.empty() && in_disabled_range(formatted_lines_.back()))) {
      continuation_comment_aligner.Reset();
    }
    // svfmt: the first token of the previous line gets its indentation now
    // (see below), so that the aligner computes its comment column as it is
    // printed (a line kept as it is by try_wrap_long_lines).
    if (!formatted_lines_.empty()) {
      auto &tokens = formatted_lines_.back().MutableTokens();
      if (!tokens.empty() &&
          tokens.front().before.action == verible::SpacingDecision::kPreserve &&
          !disabled_ranges_.Contains(tokens.front().token->left(full_text))) {
        tokens.front().before.action = verible::SpacingDecision::kAppend;
        tokens.front().before.spaces = 0;
      }
    }
    if (continuation_comment_aligner.HandleLine(uwline, &formatted_lines_)) {
    } else if (uwline.PartitionPolicy() ==
               PartitionPolicyEnum::kAlreadyFormatted) {
      // For partitions that were successfully aligned, do not search
      // line-wrapping, but instead accept the adjusted padded spacing.
      formatted_lines_.emplace_back(uwline);
    } else {
      // svfmt: with try_wrap_long_lines, a line that overflows only because
      // of its trailing comment is kept as it is (as without the flag);
      // wrapping the code to make room for a comment is not worth it.
      if (style_.try_wrap_long_lines &&
          uwline.PartitionPolicy() == PartitionPolicyEnum::kFitOnLineElseExpand &&
          OverflowsOnlyByTrailingComment(uwline, style_)) {
        formatted_lines_.push_back(PreservedExcerpt(uwline));
        continue;
      }
      // In other case, default to searching for optimal line wrapping.
      const auto optimal_solutions =
          verible::SearchLineWraps(uwline, style_, control.max_search_states);
      if (control.show_equally_optimal_wrappings &&
          optimal_solutions.size() > 1) {
        verible::DisplayEquallyOptimalWrappings(control.Stream(), uwline,
                                                optimal_solutions);
      }
      // Arbitrarily choose the first solution, if there are multiple.
      formatted_lines_.push_back(optimal_solutions.front());
      // svfmt: with try_wrap_long_lines, a line that the search could not
      // wrap (search limit) or could not make fit (an unbreakable token or a
      // long comment) keeps its original spacing, as without the flag: the
      // wrapped layout of such a line is not stable between passes.
      bool over_limit = false;
      // A token that spans lines (a block comment shifted with the code)
      // changes its width between passes: such a line is not kept for it.
      const auto range = uwline.TokensRange();
      const bool multiline_token = std::any_of(range.begin(), range.end(), [](const auto &t) {
        return t.Text().find('\n') != std::string_view::npos;
      });
      if (style_.try_wrap_long_lines && !multiline_token &&
          formatted_lines_.back().CompletedFormatting()) {
        const std::string rendered = formatted_lines_.back().Render();
        for (std::string_view line : absl::StrSplit(rendered, '\n')) {
          if (static_cast<int>(line.size()) > style_.column_limit) over_limit = true;
        }
      }
      if ((!formatted_lines_.back().CompletedFormatting() || over_limit) &&
          style_.try_wrap_long_lines) {
        formatted_lines_.back() = PreservedExcerpt(uwline);
      }
      if (!formatted_lines_.back().CompletedFormatting()) {
        // Copy over any lines that did not finish wrap searching.
        partially_formatted_lines.push_back(&uwline);
      }
    }
  }

  // When layout joins tokens into one excerpt, Emit() no longer handles the
  // whitespace between them. Keep any such gap that overlaps a disabled
  // line, including the newline before a selected line.
  if (!disabled_ranges_.empty()) {
    const ByteOffsetSet &disabled_ranges = disabled_ranges_;
    for (auto &line : formatted_lines_) {
      auto &tokens = line.MutableTokens();
      for (size_t i = 1; i < tokens.size(); ++i) {
        const int start = tokens[i - 1].token->right(full_text);
        const int end = tokens[i].token->left(full_text);
        const auto disabled = disabled_ranges.LowerBound(start);
        if (start < end && disabled != disabled_ranges.end() &&
            disabled->first < end) {
          tokens[i].before.action = verible::SpacingDecision::kPreserve;
          tokens[i].before.preserved_space_start = full_text.begin() + start;
        }
      }
    }
  }

  // svfmt: nothing may follow an EOL comment on its line; otherwise it
  // becomes comment text. Some layouts (e.g. comments between a case label
  // and its statement, merged by append-fitting) can still do that, as in
  // Verible; force a line break there.
  for (auto &line : formatted_lines_) {
    auto &tokens = line.MutableTokens();
    for (size_t i = 1; i < tokens.size(); ++i) {
      if (tokens[i - 1].token->token_enum() != verilog_tokentype::TK_EOL_COMMENT) continue;
      auto &before = tokens[i].before;
      if (before.action == verible::SpacingDecision::kWrap) continue;
      if (before.action == verible::SpacingDecision::kPreserve &&
          tokens[i].OriginalLeadingSpaces().find_first_of("\r\n") != std::string_view::npos) {
        continue;
      }
      before.action = verible::SpacingDecision::kWrap;
      before.spaces = line.IndentationSpaces();
    }
  }
  // svfmt: outside a format-off range, the first token of a line is printed
  // after the line's indentation; a preserved spacing decision there would
  // drop the indentation (e.g. the right side of "a ->" moved to its own
  // line lands in column 0).
  for (auto &line : formatted_lines_) {
    auto &tokens = line.MutableTokens();
    if (tokens.empty()) continue;
    auto &front = tokens.front();
    if (front.before.action == verible::SpacingDecision::kPreserve &&
        !disabled_ranges_.Contains(front.token->left(full_text))) {
      front.before.action = verible::SpacingDecision::kAppend;
      front.before.spaces = 0;
    }
  }
  // svfmt: alignment never pads between a macro name and its arguments
  // ("`M(a)" in an aligned parameter list): the padding would read as the
  // input's spacing on the next pass and grow.
  for (auto &line : formatted_lines_) {
    auto &tokens = line.MutableTokens();
    for (size_t i = 1; i < tokens.size(); ++i) {
      if (tokens[i - 1].token->token_enum() != verilog_tokentype::MacroCallId ||
          tokens[i].token->token_enum() != '(') {
        continue;
      }
      auto &before = tokens[i].before;
      if (before.action == verible::SpacingDecision::kAlign) {
        before.action = verible::SpacingDecision::kAppend;
        before.spaces = tokens[i].OriginalLeadingSpaces().empty() ? 0 : 1;
      }
    }
  }
  // svfmt: an escaped identifier ends at whitespace; "\\a ," must not
  // become "\\a,". Alignment can drop that space.
  for (auto &line : formatted_lines_) {
    auto &tokens = line.MutableTokens();
    for (size_t i = 1; i < tokens.size(); ++i) {
      const auto text = tokens[i - 1].token->text();
      // Also an escaped macro name ("`\\FOO ,").
      if (!text.starts_with('\\') && !text.starts_with("`\\")) continue;
      auto &before = tokens[i].before;
      if ((before.action == verible::SpacingDecision::kAppend ||
           before.action == verible::SpacingDecision::kAlign) &&
          before.spaces == 0) {
        before.spaces = 1;
      }
    }
  }

  // Report any unwrapped lines that failed to complete wrap searching.
  if (!partially_formatted_lines.empty()) {
    std::ostringstream err_stream;
    err_stream << "*** Some token partitions failed to complete within the "
                  "search limit:"
               << std::endl;
    for (const auto *line : partially_formatted_lines) {
      err_stream << *line << std::endl;
    }
    err_stream << "*** end of partially formatted partition list" << std::endl;
    // Treat search state limit like a limited resource.
    return absl::ResourceExhaustedError(err_stream.str());
  }

  return absl::OkStatus();
}

// From options, extract the line terminator style. If 'auto' was chosen,
// attempt to determine from text.
static verible::LineTerminatorStyle DetermineOutputLineTerminator(
    verible::LineTerminatorOptionStyle from_options, std::string_view text) {
  static constexpr int32_t kCountAtMost = 100;  // sufficient stats
  switch (from_options) {
    case verible::LineTerminatorOptionStyle::kCRLF:
      return verible::LineTerminatorStyle::kCRLF;
    case verible::LineTerminatorOptionStyle::kLF:
      return verible::LineTerminatorStyle::kLF;
    case verible::LineTerminatorOptionStyle::kAuto:
      return verible::GuessLineTerminator(text, kCountAtMost);
  }
  return verible::LineTerminatorStyle::kLF;
}

// If `line` starts with a multi-line block comment that was alone at the start
// of its original line and now starts at another column, returns the comment
// with every continuation line shifted by the same number of columns. Returns
// nothing when a line would lose non-space characters or uses tabs.
static std::optional<std::string> ShiftedBlockComment(
    const verible::FormattedExcerpt &line, std::string_view full_text,
    const ByteOffsetSet &disabled_ranges) {
  const verible::FormattedToken &front = line.Tokens().front();
  const std::string_view comment = front.token->text();
  if (front.token->token_enum() != TK_COMMENT_BLOCK ||
      comment.find('\n') == std::string_view::npos ||
      front.before.action == verible::SpacingDecision::kPreserve) {
    return std::nullopt;
  }
  const size_t offset = front.token->left(full_text);
  const auto disabled = disabled_ranges.LowerBound(offset);
  if (disabled != disabled_ranges.end() &&
      disabled->first < front.token->right(full_text)) {
    return std::nullopt;
  }
  const size_t line_begin = offset == 0 ? 0 : full_text.rfind('\n', offset - 1) + 1;
  const std::string_view prefix = full_text.substr(line_begin, offset - line_begin);
  if (prefix.find_first_not_of(' ') != std::string_view::npos) return std::nullopt;
  const int old_column = static_cast<int>(prefix.size());
  const int new_column =
      line.IndentationSpaces() +
      (front.before.action == verible::SpacingDecision::kAlign ? front.before.spaces : 0);
  const int delta = new_column - old_column;
  if (delta == 0) return std::nullopt;

  std::string out;
  size_t begin = 0;
  bool first = true;
  while (begin <= comment.size()) {
    size_t end = comment.find('\n', begin);
    if (end == std::string_view::npos) end = comment.size();
    std::string_view text = comment.substr(begin, end - begin);
    if (!first && text.find_first_not_of(" \r") != std::string_view::npos) {
      const size_t spaces = std::min(text.find_first_not_of(' '), text.size());
      if (text.substr(0, spaces + 1).find('\t') != std::string_view::npos) return std::nullopt;
      if (delta > 0) {
        out.append(delta, ' ');
      } else if (static_cast<int>(spaces) >= -delta) {
        text.remove_prefix(-delta);
      } else {
        return std::nullopt;
      }
    }
    out.append(text);
    if (end == comment.size()) break;
    out += '\n';
    begin = end + 1;
    first = false;
  }
  return out;
}

void Formatter::Emit(bool include_disabled, std::ostream &stream) const {
  const std::string_view full_text(text_structure_.Contents());
  std::function<bool(const verible::TokenInfo &)> include_token_p;
  if (include_disabled) {
    include_token_p = [](const verible::TokenInfo &) { return true; };
  } else {
    include_token_p = [this, &full_text](const verible::TokenInfo &tok) {
      return !disabled_ranges_.Contains(tok.left(full_text));
    };
  }

  const verible::LineTerminatorStyle out_terminator =
      DetermineOutputLineTerminator(style_.line_terminator, full_text);
  int position = 0;  // tracks with the position in the original full_text
  const verible::TokenInfo *previous_token = nullptr;
  bool previous_closes_block = false;
  bool previous_closes_macro = false;
  bool macro_open_pending = false;
  int macro_depth = 0;
  const auto closes_block = [](const verible::FormattedToken &token) {
    const auto kind = static_cast<verilog_tokentype>(token.token->token_enum());
    return IsEndKeyword(kind) || kind == TK_join || kind == TK_join_any ||
           kind == TK_join_none;
  };
  for (const verible::FormattedExcerpt &line : formatted_lines_) {
    // TODO(fangism): The handling of preserved spaces before tokens is messy:
    // some of it is handled here, some of it is inside FormattedToken.
    // TODO(mglb): Test empty line handling when this method becomes testable.
    const auto front_offset =
        line.Tokens().empty() ? position
                              : line.Tokens().front().token->left(full_text);
    const std::string_view leading_whitespace(
        full_text.substr(position, front_offset - position));
    // An inline semicolon after a block or macro can be a separate empty
    // statement. Keep it on its original line when the formatter built a
    // separate excerpt for it.
    const bool attach_semicolon =
        (previous_closes_block || previous_closes_macro) &&
        !line.Tokens().empty() &&
        line.Tokens().front().token->token_enum() == ';' &&
        leading_whitespace.find_first_of("\r\n") == std::string_view::npos &&
        !disabled_ranges_.Contains(previous_token->left(full_text)) &&
        !disabled_ranges_.Contains(front_offset);
    if (!attach_semicolon) {
      if (!line.Tokens().empty() && member_blank_line_offsets_.contains(front_offset)) {
        verible::EmitLineTerminator(out_terminator, stream);
      }
      FormatWhitespaceWithDisabledByteRanges(full_text, leading_whitespace,
                                             disabled_ranges_, include_disabled,
                                             stream, out_terminator);
    }

    // When front of first token is format-disabled, the previous call will
    // already cover the space up to the front token, in which case,
    // the left-indentation for this line should be suppressed to avoid
    // being printed twice.
    if (!line.Tokens().empty()) {
      const bool indent = !attach_semicolon && !disabled_ranges_.Contains(front_offset);
      const auto shifted = indent
                               ? ShiftedBlockComment(line, full_text, disabled_ranges_)
                               : std::nullopt;
      if (shifted) {
        // The line starts with a multi-line block comment that moved: its
        // continuation lines move with it.
        std::ostringstream rendered;
        line.FormattedText(rendered, indent, include_token_p, out_terminator);
        std::string text = rendered.str();
        const std::string_view comment = line.Tokens().front().token->text();
        const size_t at = text.find(comment);
        if (at != std::string::npos) text.replace(at, comment.size(), *shifted);
        stream << text;
      } else {
        line.FormattedText(stream, indent, include_token_p, out_terminator);
      }
      const auto &tokens = line.Tokens();
      for (const auto &token : tokens) {
        const int kind = token.token->token_enum();
        previous_closes_macro = false;
        if (kind == '(' && (macro_open_pending || macro_depth > 0)) {
          ++macro_depth;
        } else if (kind == ')' && macro_depth > 0) {
          previous_closes_macro = --macro_depth == 0;
        }
        macro_open_pending = kind == MacroCallId ||
            (macro_open_pending && IsComment(verilog_tokentype(kind)));
      }
      previous_closes_block =
          closes_block(tokens.back()) || tokens.back().token->token_enum() == '}' ||
          (tokens.size() >= 3 && tokens[tokens.size() - 2].token->token_enum() == ':' &&
           closes_block(tokens[tokens.size() - 3]));
      previous_token = tokens.back().token;
      position = previous_token->right(full_text);
    }
  }

  // Handle trailing spaces after last token.
  const std::string_view trailing_whitespace(full_text.substr(position));
  if ((line_limited_ || formatting_off_at_eof_) && trailing_whitespace.empty() && position > 0 &&
      disabled_ranges_.Contains(position - 1)) {
    return;
  }
  FormatWhitespaceWithDisabledByteRanges(full_text, trailing_whitespace,
                                         disabled_ranges_, include_disabled,
                                         stream, out_terminator);
}

}  // namespace formatter
}  // namespace verilog
