#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

#include "svfmt/slang-analyzer.h"
#include "verible/verilog/formatting/formatter.h"

int main() {
  using verilog::formatter::FormatVerilogRange;
  const std::string_view source = "module m;\nwire a;\nendmodule\n";
  const std::string_view tabs = "module m;\n\twire    a;\nwire b;\nendmodule\n";
  for (bool verify : {true, false}) {
    verilog::formatter::ExecutionControl control;
    control.verify_convergence = verify;
    std::ostringstream stream;
    const auto status = verilog::formatter::FormatVerilog(
        tabs, "range.sv", {}, stream, {{3, 4}}, control);
    if (!status.ok() || stream.str() != "module m;\n\twire    a;\n  wire b;\nendmodule\n") {
      std::cerr << "Stream formatting changed unselected lines: " << status << '\n';
      return 1;
    }
  }
  // The branches share a semicolon, so parsing both at once fails and
  // the inactive declaration (including its internal tab) stays verbatim.
  const std::string prefix = "module m;\n`ifdef OFF\nwire\ta\n`else\nwire c\n`endif\n;\n";
  const std::string inactive = prefix + "wire b;\nendmodule\n";
  std::ostringstream selected;
  const auto selected_status = verilog::formatter::FormatVerilog(
      inactive, "range.sv", {}, selected, {{8, 9}});
  std::string replacement;
  const auto range_status = FormatVerilogRange(inactive, "range.sv", {}, &replacement, {8, 9});
  if (!selected_status.ok() || !range_status.ok() || replacement != "  wire b;\n" ||
      selected.str() != prefix + "  wire b;\nendmodule\n") {
    std::cerr << "Inactive branch tab broke range formatting: " << selected_status
              << " / " << range_status << '\n' << selected.str() << replacement;
    return 1;
  }
  std::ostream failed(nullptr);
  const auto write_status = verilog::formatter::FormatVerilog(source, "range.sv", {}, failed);
  if (write_status.ok()) {
    std::cerr << "Failed output stream reported success\n";
    return 1;
  }
  std::string output = "old output";
  const auto beyond_eof = FormatVerilogRange(
      source, "range.sv", {}, &output, {1000000000, 1000000001});
  if (!beyond_eof.ok() || !output.empty()) {
    std::cerr << "Expected an empty result for a range past EOF: " << beyond_eof << '\n';
    return 1;
  }
  const auto zero = FormatVerilogRange(source, "range.sv", {}, &output, {0, 1});
  if (!absl::IsInvalidArgument(zero)) {
    std::cerr << "Expected a validation error for a zero-based line: " << zero << '\n';
    return 1;
  }
  const auto normal = FormatVerilogRange(source, "range.sv", {}, &output, {2, 3});
  if (!normal.ok() || output != "  wire a;\n") {
    std::cerr << "Unexpected output for the second line: " << normal << '\n' << output;
    return 1;
  }
  const std::string_view protected_source =
      "module m;\n// verilog_format: off\n\twire     a;\n// verilog_format: on\nwire b;\nendmodule\n";
  const auto protected_line = FormatVerilogRange(
      protected_source, "range.sv", {}, &output, {3, 4});
  if (!protected_line.ok() || output != "\twire     a;\n") {
    std::cerr << "Protected line changed: " << protected_line << '\n' << output;
    return 1;
  }
  const auto mixed = FormatVerilogRange(protected_source, "range.sv", {}, &output, {2, 6});
  if (!mixed.ok() || output != "  // verilog_format: off\n\twire     a;\n"
                               "// verilog_format: on\n  wire b;\n") {
    std::cerr << "Mixed selection lost protected text: " << mixed << '\n' << output;
    return 1;
  }
  verilog::formatter::FormatStyle style;
  style.line_terminator = verible::LineTerminatorOptionStyle::kAuto;
  const auto crlf = FormatVerilogRange(
      "module m;\r\nwire a;wire b;\r\nendmodule", "range.sv", style, &output, {2, 3});
  if (!crlf.ok() || output != "  wire a;\r\n  wire b;\r\n") {
    std::cerr << "Unexpected CRLF replacement: " << crlf << '\n' << output;
    return 1;
  }
  const auto bom = FormatVerilogRange(
      "\xef\xbb\xbfmodule m;wire a;\nendmodule\n", "range.sv", {}, &output, {1, 2});
  if (!bom.ok() || output != "\xef\xbb\xbfmodule m;\n  wire a;\n") {
    std::cerr << "Unexpected first-line replacement: " << bom << '\n' << output;
    return 1;
  }
  const auto last = FormatVerilogRange(
      "module m;\nwire a;\n  endmodule", "range.sv", {}, &output, {3, 100});
  if (!last.ok() || output != "endmodule\n") {
    std::cerr << "Unexpected last-line replacement: " << last << '\n' << output;
    return 1;
  }
  const std::string_view sensitive = "module m;wire a;\nlocalparam int N=`__LINE__;\nendmodule\n";
  const std::string_view indirect =
      "`define L `__LINE__\nmodule m;wire a;\nlocalparam int N=`L;\nendmodule\n";
  for (const auto input : {sensitive, indirect, source}) {
    const auto parsed = svfmt::SlangAnalyzer::Analyze(input, "range.sv");
    if (!parsed.ok()) return 1;
    output = "unchanged";
    std::ostringstream stream;
    const auto raw_status = verilog::formatter::FormatVerilog(input, "range.sv", {}, stream);
    const auto parsed_status = verilog::formatter::FormatVerilog(
        (*parsed)->Data(), "range.sv", {}, &output);
    if (input == source) {
      if (!raw_status.ok() || !parsed_status.ok() || output != stream.str()) {
        std::cerr << "Formatting APIs disagree on safe input\n";
        return 1;
      }
    } else if (!absl::IsDataLoss(raw_status) || !absl::IsDataLoss(parsed_status) ||
               output != "unchanged") {
      std::cerr << "Unsafe macro expansion accepted: " << raw_status << " / "
                << parsed_status << '\n';
      return 1;
    }
  }
  const auto analyzer = svfmt::SlangAnalyzer::Analyze(sensitive, "range.sv");
  if (!analyzer.ok()) return 1;
  for (const bool parsed : {false, true}) {
    output = "unchanged";
    const auto unsafe = parsed
        ? FormatVerilogRange((*analyzer)->Data(), {}, &output, {1, 2})
        : FormatVerilogRange(sensitive, "range.sv", {}, &output, {1, 2});
    if (!absl::IsDataLoss(unsafe) || output != "unchanged") {
      std::cerr << "Unsafe replacement returned: " << unsafe << '\n' << output;
      return 1;
    }
  }
}
