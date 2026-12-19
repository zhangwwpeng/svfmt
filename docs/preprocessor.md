# Preprocessor handling

Verible never preprocesses. Its grammar accepts macro calls and conditional
directives in many positions. slang is a compiler front end and runs the
preprocessor first. This page describes how svfmt reconciles the two. The
code is in `src/svfmt/slang-analyzer.cc`.

## Macro calls

slang attaches a `MacroUsage` directive to the first token of the expansion.
The expansion tokens are in the tree but have macro locations. The bridge
drops expansion tokens, which are never at the cursor, and emits the call
itself as a `MacroUsage` node at the position where the expansion starts. The
annotator and unwrapper treat it like Verible's `kMacroCall`.

`` `define `` bodies are a single `PP_define_body` token, emitted verbatim, as
in Verible.

## Undefined macros

When a macro is used but its definition is not visible (it is typically in a
missing `` `include ``), slang reports `unknown macro`. It still skips the
argument list and expands the macro to nothing. svfmt handles this in two
steps:

1. Unknown-macro errors on their own are ignored. The empty expansion is
   correct for statement-level and item-level calls such as
   `` `uvm_info(...) `` or `` `uvm_object_utils(T) ``.
2. If the empty expansion breaks the parse, svfmt parses again with
   **stub definitions**:
   - the arity comes from the call;
   - an unknown macro in a default clocking skew or immediately after the
     `input` or `output` direction of a clocking signal declaration can
     expand to `#0`. When the same unknown macro occurs in multiple
     contexts, the default and per-signal skew calls use separate same-length
     aliases in the parser's copy. The formatter emits the original macro
     names and arguments;
   - an object-like macro, or a call in expression position, expands to the
     placeholder `__svfmt_macro__`;
   - other calls expand to nothing.

   Expression position is decided by the previous character (`= ( , [ { ?`,
   operators, `return`).

`--incdir` and `--define` give slang the real definitions when available.

## `ifdef / `ifndef / `elsif / `else / `endif

Verible formats every branch. svfmt does the same with a two-step strategy:

1. **All-branches parse.** A lexical pre-scan finds the conditional
   directives, skipping comments, strings and `` `define `` bodies. In the
   copy given to slang, each directive is replaced by spaces of the same
   length. slang then parses all branches as one stream with offsets
   unchanged. The builder matches trivia against that copy and re-inserts
   each directive from the original text as a node (`IfDefDirective`, ...)
   containing `PP_ifdef` and `PP_Identifier` tokens. This works whenever the
   concatenated branches are syntactically valid, which is the case for
   conditionals between items, ports, statements or connections. Those are
   exactly the placements Verible's grammar supports.
2. **Fallback.** If the all-branches text does not parse (for example two
   alternative module headers, or an `` `ifdef `` inside an expression),
   svfmt uses normal preprocessing. Inactive branches then become one
   verbatim `TK_SVFMT_DISABLED_TEXT` token each.

## Macro safety across configurations

Before emitting changed text, svfmt compares macro expansions under the
requested defines and include paths. It also tracks references to
`` `__LINE__ `` through local definitions, command-line definitions and
loaded headers, including uses in inactive branches.

When slang encounters conditional directives, svfmt checks alternative
combinations of the condition names even if the current configuration
contains no visible reference to `` `__LINE__ ``. A different configuration
can select another header through a macro or expand a macro argument
into a directive.
Each run can reveal further conditions in nested branches and headers.
The check compares the input and output under the same settings for up to
16 configurations, including the original. Empty `ifdef` and `ifndef`
blocks containing only whitespace can be skipped to conserve this budget.

If combinations remain, svfmt scans the main file and headers seen in any
checked configuration. Skipped or macro-selected includes, token pasting
and exact `__LINE__` identifiers trigger a comparison of logical macro call
lines in the main file. A macro-supplied `` `line `` number also makes the
directive's position significant.

Normally, an unconditional single-integer definition is exempt until a
redefinition, an undef or an include could change it. An ordinary paste
such as ``` x``y ``` with numeric arguments keeps that exemption unless
one of the following conditions holds anywhere in the scanned files.
In each case svfmt checks every macro call because an expansion could
produce an include that redefines the integer.

- A paste touches a directive or a lone backtick, as in ``` `inc``x ```.
- A backtick-prefixed formal occurs together with a bare `include` token
  or any paste. This includes formals of macros defined in defaults.
- A macro argument or parameter default contains a backtick token
  (including a nested definition or paste) or the word `include`.
  For example, `` `JOIN(`inc, lude) `` can produce `` `include ``.
  The scan records this risk even inside `{...}`, `(...)`, `[...]` or
  `'{...}`. A comma or closing delimiter before a later parameter
  reference does not undo it.

Conditions can combine across macros and files. A bare `include` outside
arguments and defaults does not by itself cancel the exemption. Comments
and string literals are ignored.

There is a narrow exception for a nested definition directly at the
top level of a default or a bare `include` argument inside a macro body.
If these are the only argument risks, there is no paste or other reason
to check every call, and the main file calls only unconditional integer
macros, those integers remain exempt.

This rule applies only when the 16-configuration search is truncated.
It can reject a safe line change even if a risky default is never used.
For example, a default containing a definition inside braces makes the
line of a later integer macro significant. Indentation changes that
preserve call lines and argument text can still pass.

When this fallback runs, or when a truncated search encounters macro
stringification, svfmt also compares the exact text inside parenthesized
macro calls in the main file, including nested expressions and whitespace.
An unexplored header could turn an object-like macro into a stringifying
one, making `a+b` and `a + b` observably different on the same line.
This conservative check can reject safe edits. It cannot infer the
contents of missing headers or verify every possible macro expansion.

`FormatVerilogRange` checks the full file with the selected lines formatted
before returning replacement text. The replacement includes any protected
text inside the selection. If verification fails, the caller receives an
error and the output string stays unchanged.

## Excerpt parse modes

As in Verible, `// verilog_syntax: parse-as-module-body` (also `class-body`,
`package-body`, `statements`) in the leading comments makes svfmt parse the
file as that kind of excerpt. The wrapper is passed as separate slang source
buffers, so offsets are untouched. The CST is then re-rooted at the body
list. A plain parse that fails is retried as a module body, like Verible's
automatic mode.
