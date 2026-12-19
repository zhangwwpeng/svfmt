#!/usr/bin/env python3
"""Exercise CLI file handling, line selection, and formatting safety."""

import errno
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile


formatter = Path(sys.argv[1])
golden_runner = Path(sys.argv[2])


def format_stdin(source, *flags):
    return subprocess.run([formatter, "--failsafe_success=false", *flags, "-"],
                          input=source, capture_output=True, timeout=10)


wrapping = ("--try_wrap_long_lines", "--column_limit=25")
diagnostics = (*wrapping, "--show_equally_optimal_wrappings")
assignment = b"assign y = " + b" + ".join([b"aaaa"] * 12) + b";\n"
source = b"module m;\n" + assignment + b"endmodule\n"
normal = format_stdin(source, *wrapping)
result = format_stdin(source, *diagnostics)
assert normal.returncode == result.returncode == 0 and normal.stdout == result.stdout
assert b"equally good solutions" in result.stderr, result
result = format_stdin(normal.stdout, *diagnostics, "--verify")
assert result.returncode == 0 and not result.stdout, result
assert b"equally good solutions" in result.stderr, result

inactive = (b"module m;wire a;\n`ifdef ENABLE\n"
            b"localparam int N=`HERE;\n`endif\nendmodule\n")
result = format_stdin(inactive, "--define=HERE=`__LINE__")
assert result.returncode == 1 and result.stdout == inactive, result
assert b"changes a macro expansion" in result.stderr, result

pasted = b"`define GET(x) `__``x\n" + inactive.replace(b"`HERE", b"`GET(LINE__)")
many_flags = b"".join(f"`ifdef FLAG{index}\n".encode() for index in range(6))
for source, flags in (
    (pasted, ()),
    (pasted.replace(b"`ifdef ENABLE", b"`ifndef ENABLE"), ("--define=ENABLE",)),
    (pasted.replace(b"`ifdef ENABLE", b"`ifdef OUTER\n`ifdef ENABLE")
           .replace(b"`endif", b"`endif\n`endif"), ()),
    (pasted.replace(b"`ifdef ENABLE", b"`ifdef (ENABLE && OTHER)"), ()),
    (pasted.replace(b"`ifdef ENABLE\n", many_flags).replace(b"`endif\n", b"`endif\n" * 6), ()),
):
    result = format_stdin(source, *flags)
    assert result.returncode == 1 and result.stdout == source, result
    assert b"changes a macro expansion" in result.stderr, result

stable = pasted.replace(b";wire a;", b";\nwire a;")
result = format_stdin(stable)
assert result.returncode == 0 and b"  wire a;" in result.stdout, result

logical_reset = (b"`define NUM 100\n`define GET(x) `__``x\nmodule m;wire a;\n"
                 b'`line `NUM "test.sv" 0\nwire\nb;\n`ifdef (A && B && C && D && E)\n'
                 b"localparam int N=`GET(LINE__);\n`endif\nendmodule\n")
result = format_stdin(logical_reset)
assert result.returncode == 1 and result.stdout == logical_reset, result
assert b"changes a macro expansion" in result.stderr, result

switches = b"".join(f"`ifdef FLAG{index}\n`endif\n".encode() for index in range(5))
connection = b".d({" + b"a" * 77 + b",\nb})"
for head, tail in ((b"foo u (", b");"), (b"foo #(", b") u ();")):
    source = (b"module m;\n" + head + b"\n.long_port(x),\n" + connection +
              b",\n.y(y)\n" + tail + b"\nendmodule\n")
    result = format_stdin(source)
    assert result.returncode == 0 and b", b})" in result.stdout, result
    assert format_stdin(result.stdout).stdout == result.stdout, result

constants = b"module m;wire a;\nlocalparam int N=`ONE;\nendmodule\n"
active_switches = b"".join(f"`ifdef FLAG{index}\nwire w{index};\n`endif\n".encode()
                           for index in range(5))
source = (b"`define ONE 1\n`define JOIN(x,y) x``y\n" +
          constants.replace(b"wire a;\n", b"wire a;\n" + active_switches))
result = format_stdin(source)
assert result.returncode == 0 and b"  wire a;" in result.stdout, result
# Keep the numeric paste on its original line while ONE moves down.
source = source.replace(b"module m;wire a;", b"module m;\nlocalparam int J=`JOIN(1, 2);wire a;")
result = format_stdin(source)
assert result.returncode == 0 and b"\n  wire a;" in result.stdout, result
# INNER's y must not leak into OUTER's body, even with a bare include token.
source = (b"`define ONE 1\n`define y 0\n`define OUTER(d=`define INNER(y) y) `y\n"
          b"`define KEY(x) x\n`define VALUE `KEY(include)\n" +
          constants.replace(b"wire a;\n", b"wire a;\n" + active_switches))
result = format_stdin(source)
assert result.returncode == 0 and b"  wire a;" in result.stdout, result
for undef in (b"", b"`undef ONE\n"):
    source = (b"`define GET(x) `__``x\n`define ONE 1\n`ifdef (A && B && C && D && E)\n" +
              undef + b"`define ONE `GET(LINE__)\n`endif\n" + constants)
    result = format_stdin(source)
    assert result.returncode == 1 and result.stdout == source, result
    assert b"changes a macro expansion" in result.stderr, result
for name in (b"MY__LINE__COUNT", b"__LINE__VALUE", b"ONE"):
    source = (b"`define " + name + b" 1\n" + switches +
              b"module m;wire a;\nlocalparam int N=`" + name + b";\nendmodule\n")
    result = format_stdin(source)
    assert result.returncode == 0 and b"  wire a;" in result.stdout, result

for gap in (b"\t", b"\t  ", b"  \t"):
    protected = b"/* verilog_format: off */" + gap + b"wire    a;\t\n/* verilog_format: on */"
    source = b"module m;\n" + protected + b"wire c;\nendmodule\n"
    for flags in ((), ("--lines=1-4",)):
        result = format_stdin(source, *flags)
        assert result.returncode == 0 and protected in result.stdout, result
        assert result.stdout != source, result

for newline in (b"\n", b"\r\n", b"\r"):
    for directive in (b"`define A 1", b"`pragma foo", b'`define A \\ab"c',
                      b"`define A \\foo//bar"):
        for marker in (b"// verilog_format: off", b"/* verilog_format: off */"):
            protected = newline.join((b"\twire    a;", b"endmodule"))
            source = newline.join((b"module m;", directive + b" " + marker, protected))
            result = format_stdin(source)
            assert result.returncode == 0 and result.stdout.endswith(protected), result
            assert result.stdout != source, result

for ending in (b"", b"  ", b"\n", b"\r\n"):
    source = b"// verilog_format: off\nmodule   m;endmodule" + ending
    for flags in ((), ("--lines=1-2",)):
        result = format_stdin(source, *flags)
        assert result.returncode == 0 and result.stdout == source, result
        result = format_stdin(source, "--verify", *flags)
        assert result.returncode == 0 and not result.stdout, result

for condition in (b"ENABLE", b"(A && B && C && D && E)"):
    source = (b"`define GET(x) `x\n" + inactive.replace(b"ENABLE", condition)
              .replace(b"`HERE", b"`GET(__LINE__)"))
    result = format_stdin(source)
    assert result.returncode == 1 and result.stdout == source, result
    assert b"changes a macro expansion" in result.stderr, result

# Nonempty branches force truncation. A bare include cannot form a directive
# without a backtick parameter. Comments and strings cannot supply its value.
for marker in (b"// ``", b"/* `__LINE__ */", b'localparam string msg = "``";',
               b"// include", b"/* include */", b'localparam string msg = "include";'):
    source = (b"`define GET(x) `x\n`define ONE 1\nmodule m;wire a;\n" + active_switches +
              marker + b"\nlocalparam int N=`ONE;\nendmodule\n")
    result = format_stdin(source)
    assert result.returncode == 0 and b"  wire a;" in result.stdout, result

for marker in (b"wire \\include ;", b"`define KEY(x) x\n`define VALUE `KEY(include)",
               b"`define KEY(include) include"):
    source = (b"`define ONE 1\nmodule m;wire a;\n" + active_switches +
              marker + b"\nlocalparam int N=`ONE;\nendmodule\n")
    result = format_stdin(source)
    assert result.returncode == 0 and b"  wire a;" in result.stdout, result

# These defaults alone trigger the conservative check, even without a
# matching formal reference or an INNER(include) call elsewhere.
for default in (b"`OTHER", b"{`define INNER(y) y}", b"a``b", b"include"):
    setup = b"`define ONE 1\n`define UNUSED(d=" + default + b") d\n"
    result = format_stdin(setup + constants)
    assert result.returncode == 0 and b"  wire a;" in result.stdout, result
    source = setup + constants.replace(b"wire a;\n", b"wire a;\n" + active_switches)
    result = format_stdin(source)
    assert result.returncode == 1 and result.stdout == source, result
    assert b"changes a macro expansion" in result.stderr, result

with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    (root / "empty.svh").write_bytes(b"")
    source = (b'`define ONE 1\n`ifdef FLAG0\n`include "empty.svh"\n`endif\n' +
              switches + constants)
    result = format_stdin(source, f"--incdir={root}")
    assert result.returncode == 0 and b"  wire a;" in result.stdout, result
    (root / "line.svh").write_bytes(b"`define LINE `__LINE__\n")
    (root / "const.svh").write_bytes(b"`define LINE 0\n")
    # Only the all-defined configuration loads line.svh, beyond the 16 checked.
    # A header can also override a prior integer definition.
    for initial, body, arg in (
        (b"", b"`x", b"include"),
        (b"`define LINE 0\n", b"`x", b"include"),
        (b"`define LINE 0\n", b"`inc``x", b"lude"),
    ):
        source = (initial + b"`define GET(x) " + body + b"\n`ifdef (A && B && C && D && E)\n"
                  b'`define LOAD `GET(' + arg + b') "line.svh"\n'
                  b"`else\n`define LOAD\n`endif\n`LOAD\n"
                  b"module m;wire a;\nlocalparam int N=`LINE;\nendmodule\n")
        result = format_stdin(source, f"--incdir={root}")
        assert result.returncode == 1 and result.stdout == source, result
        assert b"changes a macro expansion" in result.stderr, result
        stable = source.replace(b";wire a;", b";\nwire a;")
        result = format_stdin(stable, f"--incdir={root}")
        assert result.returncode == 0 and b"  wire a;" in result.stdout, result
    default_setup = b'`define OUTER(d=`define INNER(y) `y "line.svh") d\n'
    default_branch = b"`OUTER()\n`define LOAD `INNER(include)"
    # Exercise the expansion directly, without the truncated-search fallback.
    direct = (default_setup + default_branch + b"\n`LOAD\n"
              b"module m;wire a;\nlocalparam int N=`LINE;\nendmodule\n")
    result = format_stdin(direct, f"--incdir={root}")
    assert result.returncode == 1 and result.stdout == direct, result
    assert b"changes a macro expansion" in result.stderr, result
    result = format_stdin(direct.replace(b"line.svh", b"const.svh"), f"--incdir={root}")
    assert result.returncode == 0 and b"  wire a;" in result.stdout, result

    # A closing delimiter or comma can precede the reference to INNER's y.
    # Keep the skipped branch intact so only the later LINE moves.
    for body, declaration in (
        (b"{`define INNER(y) 1'b0} `y \"line.svh\"", b"logic v = "),
        (b"(`define INNER(y) 1'b0) `y \"line.svh\"", b"logic v = "),
        (b"[`define INNER(y) 1'b0] `y \"line.svh\"", b"logic [1:0] bits;\n  logic v = bits"),
        (b"'{`define INNER(y) 1'b0} `y \"line.svh\"", b"logic v [0:0] = "),
        (b"{`define INNER(y) 1'b0, `y \"line.svh\" 1'b1}", b"logic [1:0] v = "),
    ):
        setup = b"`define OUTER(d=" + body + b") d\n"
        branch = (b"module p;\n  " + declaration +
                  b"`OUTER()\n`INNER(include)\n  ;\nendmodule\n")
        tail = b"module m;wire a;\nlocalparam int N=`LINE;\nendmodule\n"
        # Joining OUTER and INNER on one line changes where the definition ends.
        direct = (setup + b"// verilog_format: off\n" + branch +
                  b"// verilog_format: on\n" + tail)
        result = format_stdin(direct, f"--incdir={root}")
        assert result.returncode == 1 and result.stdout == direct, result
        assert b"changes a macro expansion" in result.stderr, result
        result = format_stdin(direct.replace(b"line.svh", b"const.svh"), f"--incdir={root}")
        assert result.returncode == 0 and b"  wire a;" in result.stdout, result
        for initial in (b"", b"`define LINE 0\n"):
            source = (initial + setup + b"`ifdef (A && B && C && D && E)\n" +
                      branch + b"`endif\n" + tail)
            # Limit the edit to module m so the inactive branch stays verbatim.
            line = source.count(b"\n", 0, source.index(tail)) + 1
            result = format_stdin(source, f"--incdir={root}", f"--lines={line}-{line}")
            assert result.returncode == 1 and result.stdout == source, result
            assert b"changes a macro expansion" in result.stderr, result
            stable = source.replace(b";wire a;", b";\nwire a;")
            result = format_stdin(stable, f"--incdir={root}", f"--lines={line}-{line + 1}")
            assert result.returncode == 0 and b"  wire a;" in result.stdout, result
            # Check whole-file formatting with the conditional block protected.
            protected = (initial + setup + b"// verilog_format: off\n"
                         b"`ifdef (A && B && C && D && E)\n" + branch +
                         b"`endif\n// verilog_format: on\n" + tail)
            result = format_stdin(protected, f"--incdir={root}")
            assert result.returncode == 1 and result.stdout == protected, result
            assert b"changes a macro expansion" in result.stderr, result
            stable = protected.replace(b";wire a;", b";\nwire a;")
            result = format_stdin(stable, f"--incdir={root}")
            assert result.returncode == 0 and b"  wire a;" in result.stdout, result

    # R1: generic paste macro receiving a directive argument synthesizes `include.
    for initial, setup, branch in (
        (b"`define LINE 0\n", b"`define JOIN(x,y) x``y\n",
         b'`define LOAD `JOIN(`inc,lude) "line.svh"'),
        (b"`define LINE 0\n", b"`define JOIN(x,y) x``y\n",
         b'`define LOAD `JOIN(`inc, lude) "line.svh"'),
        (b"`define LINE 0\n", b"`define JOIN(x,y) x``y\n`define ID(x) x\n",
         b'`define LOAD `ID(`JOIN(`inc, lude)) "line.svh"'),
        # Keyword formals, including the escaped spelling.
        (b"", b"`define GET(type) `type\n", b'`define LOAD `GET(include) "line.svh"'),
        (b"`define LINE 0\n", b"`define GET(type) `type\n",
         b'`define LOAD `GET(include) "line.svh"'),
        (b"`define LINE 0\n", b"`define GET(\\type ) `\\type \n",
         b'`define LOAD `GET(include) "line.svh"'),
        # Nested definitions can use either outer or inner formals.
        (b"", b'`define MAKE(x) `define LOAD `x "line.svh"\n', b"`MAKE(include)"),
        (b"`define LINE 0\n", b'`define MAKE(x) `define LOAD `x "line.svh"\n',
         b"`MAKE(include)"),
        (b"`define LINE 0\n", b'`define OUTER `define INNER(y) `y "line.svh"\n',
         b"`OUTER\n`define LOAD `INNER(include)"),
        # An empty argument selects a default containing a complete definition.
        (b"`define LINE 0\n", default_setup, default_branch),
        (b"", default_setup, default_branch),
        # Resume OUTER's formal list at the comma after the default.
        (b"`define LINE 0\n", b'`define OUTER(d=`define INNER(y) y, x) `x "line.svh"\n',
         b"`define LOAD `OUTER(,include)"),
    ):
        source = (initial + setup + b"`ifdef (A && B && C && D && E)\n" + branch +
                  b"\n`else\n`define LOAD\n`endif\n`LOAD\n"
                  b"module m;wire a;\nlocalparam int N=`LINE;\nendmodule\n")
        result = format_stdin(source, f"--incdir={root}")
        assert result.returncode == 1 and result.stdout == source, result
        assert b"changes a macro expansion" in result.stderr, result
        stable = source.replace(b";wire a;", b";\nwire a;")
        result = format_stdin(stable, f"--incdir={root}")
        assert result.returncode == 0 and b"  wire a;" in result.stdout, result
    (root / "str.svh").write_bytes(b'`define STR(x) `"x`"\n')
    # In the default configuration STR names a function, so its arguments
    # are formatted as expressions. The unexplored header stringifies them.
    source = (b"`define STR f\n`ifdef (A && B && C && D && E)\n"
              b'`include "str.svh"\n`endif\nmodule m;\n'
              b"localparam N=`STR(a+b);\nendmodule\n")
    result = format_stdin(source, f"--incdir={root}")
    assert result.returncode == 1 and result.stdout == source, result
    assert b"changes a macro expansion" in result.stderr, result
    stable = source.replace(b"a+b", b"a + b")
    result = format_stdin(stable, f"--incdir={root}")
    assert result.returncode == 0 and b"  localparam N = `STR(a + b);" in result.stdout, result
    # R5: standalone stringify (no include), nested parens, and multiline args.
    for call, stable_call in (
        (b"`STR((a+b),(c))", b"`STR((a+b), (c))"),
        (b"`STR(\n  a+b,\n  c+d\n)", b"`STR(a+b, c+d)"),
        (b"`STR(a,\n  b)", b"`STR(a, b)"),
        # Only the comma spacing beyond the mismatched ')' changes.
        (b"`STR({)},a+b)", b"`STR({)}, a+b)"),
        (b"`STR([)],a+b)", b"`STR([)], a+b)"),
    ):
        source = (b"`define STR f\n`ifdef (A && B && C && D && E)\n"
                  b'`define STR(x, y) `"x, y`"\n`endif\nmodule m;\n'
                  b"localparam N=" + call + b";\nendmodule\n")
        result = format_stdin(source)
        assert result.returncode == 1 and result.stdout == source, result
        assert b"changes a macro expansion" in result.stderr, result
        stable = source.replace(call, stable_call)
        result = format_stdin(stable)
        assert result.returncode == 0 and stable_call in result.stdout, result
    for condition in (b"ENABLE", b"(A && B && C && D && E)"):
        for directive, flags in ((b"`ifdef", ()), (b"`ifndef", ("--define=ENABLE",))):
            source = (directive + b" " + condition + b'\n`define HDR "line.svh"\n'
                      b'`else\n`define HDR "const.svh"\n`endif\n`include `HDR\n'
                      b"module m;wire a;\nlocalparam int N=`LINE;\nendmodule\n")
            result = format_stdin(source, f"--incdir={root}", *flags)
            assert result.returncode == 1 and result.stdout == source, result
            assert b"changes a macro expansion" in result.stderr, result
            stable = source.replace(b";wire a;", b";\nwire a;")
            result = format_stdin(stable, f"--incdir={root}", *flags)
            assert result.returncode == 0 and b"  wire a;" in result.stdout, result
    (root / "conditional.svh").write_bytes(
        b"`ifdef ENABLE\n`define HERE `__LINE__\n`else\n`define HERE 0\n`endif\n")
    for source in (
        inactive.replace(b"`ifdef ENABLE", b'`ifdef ENABLE\n`include "line.svh"')
                .replace(b"`HERE", b"`LINE"),
        inactive.replace(b"`ifdef ENABLE", b'`ifdef ENABLE\n`else\n`include "line.svh"')
                .replace(b"`HERE", b"`LINE").replace(b"`ifdef", b"`ifndef"),
        b'`include "conditional.svh"\nmodule m;wire a;\nlocalparam int N=`HERE;\nendmodule\n',
    ):
        result = format_stdin(source, f"--incdir={root}")
        assert result.returncode == 1 and result.stdout == source, result
        assert b"changes a macro expansion" in result.stderr, result
    (root / "alias.svh").write_bytes(b'`include "line.svh"\n`define HERE `LINE\n')
    source = b'`include "alias.svh"\n' + inactive
    result = format_stdin(source, f"--stdin_name={root / 'sample.sv'}")
    assert result.returncode == 1 and result.stdout == source, result
    assert b"changes a macro expansion" in result.stderr, result
    source = b'`include "alias.svh"\n`undef HERE\n`define HERE 1\n' + inactive
    result = format_stdin(source, f"--incdir={root}")
    assert result.returncode == 0 and result.stdout != source, result
    (root / "default.svh").write_bytes(b"`define HERE(x=`__LINE__) x\n")
    source = b'`include "default.svh"\n' + inactive.replace(b"`HERE", b"`HERE()")
    result = format_stdin(source, f"--incdir={root}")
    assert result.returncode == 1 and result.stdout == source, result
    assert b"changes a macro expansion" in result.stderr, result

    concurrent = root / "concurrent.sv"
    initial = b"module m;\n" + assignment * 400 + b"endmodule\n"
    for replace in (False, True):
        concurrent.write_bytes(initial)
        with subprocess.Popen([formatter, "--inplace", *diagnostics, concurrent],
                              stderr=subprocess.PIPE) as process:
            assert b"equally good solutions" in process.stderr.readline()
            if replace:
                replacement = root / "replacement.sv"
                replacement.write_bytes(initial)
                replacement.replace(concurrent)
            else:
                concurrent.write_bytes(initial.replace(b"module m;", b"module n;"))
            saved = concurrent.read_bytes()
            _, errors = process.communicate(timeout=15)
            assert process.returncode == 1 and b"file changed" in errors, errors[-500:]
            assert concurrent.read_bytes() == saved
            assert not list(root.glob(".svfmt-*"))

    target = root / "target.sv"
    link = root / "link.sv"
    original = b"module m;wire a;endmodule\n"
    expected = b"module m;\n  wire a;\nendmodule\n"
    target.write_bytes(original)
    for flags in (("--lines=",), ("--lines=,",), ("--lines=1", "--lines=")):
        result = subprocess.run([formatter, "--inplace", *flags, target], capture_output=True)
        assert result.returncode == 1 and b"--lines" in result.stderr, result
        assert target.read_bytes() == original, result
    target.chmod(0o640)
    link.symlink_to(target)

    result = subprocess.run([formatter, "--failsafe_success=false", "--inplace", link],
                            capture_output=True)
    assert result.returncode == 0, result.stderr
    assert target.read_bytes() == expected
    assert link.is_symlink()
    assert stat.S_IMODE(target.stat().st_mode) == 0o640
    assert not list(root.glob(".svfmt-*"))

    if hasattr(os, "geteuid") and os.geteuid() != 0:
        target.write_bytes(original)
        target.chmod(0o440)
        result = subprocess.run([formatter, "--failsafe_success=false", "--inplace", target],
                                capture_output=True)
        assert result.returncode != 0
        assert target.read_bytes() == original
        assert not list(root.glob(".svfmt-*"))

    long_path = root / ("a" * (os.pathconf(root, "PC_NAME_MAX") - 3) + ".sv")
    long_path.write_bytes(original)
    result = subprocess.run([formatter, "--inplace", long_path], capture_output=True)
    assert result.returncode == 0 and long_path.read_bytes() == expected, result

    hard_link = root / "hard_link.sv"
    shared = root / "shared.sv"
    shared.write_bytes(original)
    os.link(shared, hard_link)
    result = subprocess.run([formatter, "--inplace", shared], capture_output=True)
    assert result.returncode == 1 and b"hard links" in result.stderr, result
    assert os.path.samefile(shared, hard_link)
    assert shared.read_bytes() == original and hard_link.read_bytes() == original
    assert not list(root.glob(".svfmt-*"))

    metadata = root / "metadata.sv"
    metadata.write_bytes(original)
    if sys.platform == "darwin":
        name = "com.svfmt.test"
        subprocess.run(["xattr", "-w", name, "original", metadata], check=True)
        result = subprocess.run([formatter, "--inplace", metadata], capture_output=True)
        assert result.returncode == 0 and metadata.read_bytes() == expected, result
        assert subprocess.check_output(["xattr", "-p", name, metadata]).rstrip() == b"original"
    elif sys.platform == "linux":
        name = "user.svfmt.test"
        try:
            os.setxattr(metadata, name, b"original")
        except OSError as error:
            if error.errno != errno.ENOTSUP:
                raise
        else:
            result = subprocess.run([formatter, "--inplace", metadata], capture_output=True)
            assert result.returncode == 0 and metadata.read_bytes() == expected, result
            assert os.getxattr(metadata, name) == b"original"

    with target.open("rb") as readonly:
        result = subprocess.run([formatter, "--failsafe_success=false", "-"],
                                input=original, stdout=readonly, stderr=subprocess.PIPE)
    assert result.returncode == 1 and b"writing to stdout" in result.stderr, result

    inputs = root / "inputs"
    goldens = root / "goldens"
    inputs.mkdir()
    goldens.mkdir()
    (inputs / "one.sv").write_bytes(original)
    (goldens / "one.sv").write_bytes(expected)
    fake = root / "fake-formatter"
    fake.write_text("#!/bin/sh\nprintf 'module m;\\n  wire a;\\nendmodule\\n\\n'\n")
    fake.chmod(0o755)
    result = subprocess.run([golden_runner, fake, inputs, goldens],
                            capture_output=True)
    assert result.returncode != 0, "golden check accepted an extra final newline"

for source in (
    b'module m; initial $display("%d", `__LINE__); endmodule\n',
    b'`define LINE `__LINE__\nmodule m; initial $display("%d", `LINE); endmodule\n',
    b'`ifdef OFF\nmodule m; initial $display("%d", `__LINE__); endmodule\n'
    b'`else\nmodule m; endmodule\n`endif\n',
    b'`define LINE `__LINE__\n`define ALIAS(x) x + \\\n  `LINE\n'
    b'`ifdef OFF\nmodule m; initial $display("%d", `ALIAS(1)); endmodule\n'
    b'`else\nmodule m; endmodule\n`endif\n',
    b'`define ALIAS // continued \\\n  `__LINE__\n'
    b'`ifdef OFF\nmodule m; initial $display(`ALIAS); endmodule\n'
    b'`else\nmodule m; endmodule\n`endif\n',
):
    result = format_stdin(source)
    assert result.returncode == 1, result
    assert b"changes a macro expansion" in result.stderr, result
    assert result.stdout == source, "unsafe formatting was emitted"

source = (b'`define VALUE `__LINE__\n'
          b'`ifdef FIXED\n`undef VALUE\n`define VALUE 1\n`endif\n'
          b'module m; localparam int x = `VALUE; endmodule\n')
result = format_stdin(source, "--define=FIXED")
assert result.returncode == 1 and result.stdout == source, result
assert b"changes a macro expansion" in result.stderr, result

for source, expected in (
    (b"\xef\xbb\xbfmodule m;wire a;endmodule\n",
     b"\xef\xbb\xbfmodule m;\n  wire a;\nendmodule\n"),
    (b'`define VALUE `__LINE__\n`undef VALUE\n`define VALUE 1\n'
     b'module m; localparam int x = `VALUE; endmodule\n',
     b'`define VALUE `__LINE__\n`undef VALUE\n`define VALUE 1\n'
     b'module m;\n  localparam int x = `VALUE;\nendmodule\n'),
    (b'`define VALUE 1\nmodule m; localparam int x = `VALUE; endmodule\n'
     b'`undef VALUE\n`define VALUE `__LINE__\n',
     b'`define VALUE 1\nmodule m;\n  localparam int x = `VALUE;\nendmodule\n'
     b'`undef VALUE\n`define VALUE `__LINE__\n'),
    (b'module m;\ninitial $display("%d", `__LINE__);\nendmodule\n',
     b'module m;\n  initial $display("%d", `__LINE__);\nendmodule\n'),
    (b'module m; string msg = "`__LINE__"; endmodule\n',
     b'module m;\n  string msg = "`__LINE__";\nendmodule\n'),
    (b'module m; /* `__LINE__ */ endmodule\n',
     b'module m;  /* `__LINE__ */\nendmodule\n'),
):
    result = format_stdin(source)
    assert result.returncode == 0, result
    assert result.stdout == expected, result

result = format_stdin(b"\xef\xbb\xbfmodule m;\n  wire a;\nendmodule\n", "--verify")
assert result.returncode == 0 and result.stdout == b"", result
result = format_stdin(b"\xef\xbb\xbfmodule m;wire a;endmodule\n", "--dump_cst")
assert result.returncode == 0 and result.stdout.startswith(b"CompilationUnit"), result

for flag, prefix in (("--show_token_partition_tree", b"Full token partition tree:"),
                     ("--show_largest_token_partitions=1", b"Showing the 1 largest")):
    source = b"module m;wire a;endmodule\n"
    result = format_stdin(source, flag)
    assert result.returncode == 0 and result.stdout.startswith(prefix), result
    assert source not in result.stdout and not result.stderr, result

for flag in ("--dump_cst", "--show_token_partition_tree",
             "--show_largest_token_partitions=1"):
    result = format_stdin(b"module m;wire a;endmodule\n", "--verify", flag)
    assert result.returncode == 1 and b"--verify cannot be combined" in result.stderr, result
    assert result.stdout == b"", result

source = b"module m;\nwire  a;\nendmodule"
for invalid in ("2147483647", "1-2147483647", "1-2-3", "0", "", ",", "1,", ",2", "1,,2"):
    result = format_stdin(source, "--lines=" + invalid)
    assert result.returncode == 1 and b"--lines" in result.stderr, result
    assert result.stdout == b"", result

for flags in (("--lines=1,2",), ("--lines=1", "--lines=2")):
    result = format_stdin(source, *flags)
    assert result.returncode == 0 and result.stdout == b"module m;\n  wire a;\nendmodule", result

source = b"module m(input logic a, output logic b);\nendmodule\n"
for flag in ("--indentation_spaces", "--wrap_spaces"):
    result = format_stdin(source, flag + "=-1")
    assert result.returncode == 1 and flag.encode() in result.stderr, result
    assert result.stdout == b"", result

result = format_stdin(source, "--show_largest_token_partitions=-1")
assert result.returncode == 1 and b"--show_largest_token_partitions" in result.stderr, result
assert result.stdout == b"", result

for limit in ("0", "-1"):
    result = format_stdin(source, "--column_limit=" + limit)
    assert result.returncode == 1 and b"--column_limit must be positive" in result.stderr, result
    assert result.stdout == b"", result

for source, flags, expected in (
    (b"module sample;\n"
     b"  always_ff @(posedge clk) begin\n"
     b"    {first_destination, second_destination} <= {first_value, second_value} +\n"
     b"        (32 + SOME_WIDTH)'({input_high, input_low});\n"
     b"  end\n"
     b"endmodule\n",
     ('--column_limit=68',),
     b"module sample;\n"
     b"  always_ff @(posedge clk) begin\n"
     b"    {first_destination, second_destination} <=\n"
     b"        {first_value, second_value} +\n"
     b"        (32 + SOME_WIDTH)'({input_high, input_low});\n"
     b"  end\n"
     b"endmodule\n"),
    (b"package sample;\n"
     b"  typedef struct packed {int a; int b;} item;\n"
     b"  typedef item [6:0] items;\n"
     b"  function automatic items f(int n);\n"
     b"    case(n)\n"
     b"      1: return '{'{LongFirstIdentifier, 0}, '{LongSecondIdentifier, 1}, '{LongThirdIdentifier, 2},\n"
     b"                  '{LongFourthIdentifier, 3}, '{LongFifthIdentifier, 4}, '{LongSixthIdentifier, 5},\n"
     b"                  '{LongSeventhIdentifier, 6}};\n"
     b"      default: return '0;\n"
     b"    endcase\n"
     b"  endfunction\n"
     b"endpackage\n",
     ('--column_limit=85',),
     b"package sample;\n"
     b"  typedef struct packed {\n"
     b"    int a;\n"
     b"    int b;\n"
     b"  } item;\n"
     b"  typedef item [6:0] items;\n"
     b"  function automatic items f(int n);\n"
     b"    case (n)\n"
     b"      1:\n"
     b"        return '{\n"
     b"            '{LongFirstIdentifier, 0},\n"
     b"            '{LongSecondIdentifier, 1},\n"
     b"            '{LongThirdIdentifier, 2},\n"
     b"            '{LongFourthIdentifier, 3},\n"
     b"            '{LongFifthIdentifier, 4},\n"
     b"            '{LongSixthIdentifier, 5},\n"
     b"            '{LongSeventhIdentifier, 6}\n"
     b"        };\n"
     b"      default: return '0;\n"
     b"    endcase\n"
     b"  endfunction\n"
     b"endpackage\n"),
    (b"module m;\n"
     b"  initial begin\n"
     b"    assert (expected_value == read_response.data[0]) else\n"
     b"      `uvm_error(get_type_name(),\n"
     b"        $sformatf(\"A long error message with expected and actual values %0h %0h\",\n"
     b"          expected_value,read_response.data[0]));\n"
     b"  end\n"
     b"endmodule\n",
     ('--column_limit=80',),
     b"module m;\n"
     b"  initial begin\n"
     b"    assert (expected_value == read_response.data[0]) else\n"
     b"      `uvm_error(get_type_name(),\n"
     b"                 $sformatf(\"A long error message with expected and actual values %0h %0h\",\n"
     b"          expected_value,read_response.data[0]));\n"
     b"  end\n"
     b"endmodule\n"),
    (b"module m;\n"
     b"child bus[4]();\n"
     b"child #(.W(4)) bus2[4](.a(a));\n"
     b"virtual interface ifc endpoints[2];\n"
     b"endmodule\n",
     (),
     b"module m;\n"
     b"  child bus[4] ();\n"
     b"  child #(.W(4)) bus2[4] (.a(a));\n"
     b"  virtual interface ifc endpoints[2];\n"
     b"endmodule\n"),
    (b"module m (\n"
     b"  input logic a,\n"
     b"`ifdef A\n"
     b"`ifndef B\n"
     b"`ifndef C\n"
     b"  input logic b,\n"
     b"`endif\n"
     b"  input logic c,\n"
     b"`endif\n"
     b"`endif\n"
     b"`ifndef X\n"
     b"  output logic d\n"
     b"`else\n"
     b"  output logic e\n"
     b"`endif\n"
     b");\n"
     b"endmodule\n",
     (),
     b"module m (\n"
     b"    input  logic a,\n"
     b"`ifdef A\n"
     b"`ifndef B\n"
     b"`ifndef C\n"
     b"  input logic b,\n"
     b"`endif\n"
     b"  input logic c,\n"
     b"`endif\n"
     b"`endif\n"
     b"`ifndef X\n"
     b"    output logic d\n"
     b"`else\n"
     b"    output logic e\n"
     b"`endif\n"
     b");\n"
     b"endmodule\n"),
    (b"class sample;\n"
     b"task sample_op();\n"
     b"  record_event();\n"
     b"  if (control.get_auto_predict())\n"
     b"    // Update expected model.\n"
     b"    do_predict(rw, PREDICT_WRITE);\n"
     b"endtask\n"
     b"endclass\n",
     ('--indentation_spaces=4',),
     b"class sample;\n"
     b"    task sample_op();\n"
     b"        record_event();\n"
     b"        if (control.get_auto_predict())\n"
     b"            // Update expected model.\n"
     b"            do_predict(rw, PREDICT_WRITE);\n"
     b"    endtask\n"
     b"endclass\n"),
    (b"`define N 32\n"
     b"module m;\n"
     b"localparam int LANES=`N/8;\n"
     b"wire [`N/8-1:0] w;\n"
     b"initial for(i=0;i<`N/8;i++) one();\n"
     b"endmodule\n",
     (),
     b"`define N 32\n"
     b"module m;\n"
     b"  localparam int LANES = `N / 8;\n"
     b"  wire [`N/8-1:0] w;\n"
     b"  initial for (i = 0; i < `N / 8; i++) one();\n"
     b"endmodule\n"),
    (b"module m;\n"
     b"  l: assert property (ready)\n"
     b"    else `uvm_error (\"protocol\", \"long error message identifying the failed ready assertion\");\n"
     b"endmodule\n",
     ('--column_limit=80',),
     b"module m;\n"
     b"  l : assert property (ready) else\n"
     b"    `uvm_error (\"protocol\",\n"
     b"                \"long error message identifying the failed ready assertion\");\n"
     b"endmodule\n"),
    (b"`define WIDTH(a) $clog2(a)\n"
     b"module sample;\n"
     b"always_comb begin\n"
     b"  if (condition)\n"
     b"    out = (num_groups > 1) ? base_addr + pointer[LONG_HI_SYMBOL +: (num_groups > 1 ? `WIDTH(num_groups) : 1)] : base_addr;\n"
     b"  else\n"
     b"    out = '0;\n"
     b"end\n"
     b"endmodule\n",
     ('--column_limit=85',),
     b"`define WIDTH(a) $clog2(a)\n"
     b"module sample;\n"
     b"  always_comb begin\n"
     b"    if (condition)\n"
     b"      out = (num_groups > 1) ? base_addr + pointer[LONG_HI_SYMBOL+:(num_groups > 1\n"
     b"          ? `WIDTH(num_groups)\n"
     b"          : 1)] : base_addr;\n"
     b"    else out = '0;\n"
     b"  end\n"
     b"endmodule\n"),
    (b"class sample;\n"
     b"  rand int r;\n"
     b"  constraint c_small { r > 0; };\n"
     b"  constraint c_dist { r dist {1:=5, 2:=5}; };\n"
     b"endclass\n",
     (),
     b"class sample;\n"
     b"  rand int r;\n"
     b"  constraint c_small {r > 0;};\n"
     b"  constraint c_dist {\n"
     b"    r dist {\n"
     b"      1 := 5,\n"
     b"      2 := 5\n"
     b"    };\n"
     b"  };\n"
     b"endclass\n"),
    (b"`define EXT(a,b) (a)\n"
     b"module sample;\n"
     b"  always_comb begin\n"
     b"    out = (reason_code == 2)\n"
     b"               ? `EXT(first_signal_with_long_name, width_parameter_symbol)\n"
     b"               : `EXT(second_signal_with_long_name, width_parameter_symbol);\n"
     b"  end\n"
     b"endmodule\n",
     ('--column_limit=78',),
     b"`define EXT(a,b) (a)\n"
     b"module sample;\n"
     b"  always_comb begin\n"
     b"    out = (reason_code == 2)\n"
     b"        ? `EXT(first_signal_with_long_name, width_parameter_symbol)\n"
     b"        : `EXT(second_signal_with_long_name, width_parameter_symbol);\n"
     b"  end\n"
     b"endmodule\n"),
    (b"module sample;\n"
     b"enum logic [1:0] {A,B,C,D} state, next_state;\n"
     b"struct packed { logic a; logic b; } current_state, future_state;\n"
     b"enum {One, Two} single_state;\n"
     b"endmodule\n",
     (),
     b"module sample;\n"
     b"  enum logic [1:0] {\n"
     b"    A,\n"
     b"    B,\n"
     b"    C,\n"
     b"    D\n"
     b"  } state, next_state;\n"
     b"  struct packed {\n"
     b"    logic a;\n"
     b"    logic b;\n"
     b"  } current_state, future_state;\n"
     b"  enum {\n"
     b"    One,\n"
     b"    Two\n"
     b"  } single_state;\n"
     b"endmodule\n"),
    (b"module m;\n"
     b"  covergroup cg;\n"
     b"    cp: coverpoint (a.x()[15]);\n"
     b"  endgroup\n"
     b"endmodule\n",
     (),
     b"module m;\n"
     b"  covergroup cg;\n"
     b"    cp: coverpoint (a.x()[15]);\n"
     b"  endgroup\n"
     b"endmodule\n"),
    (b"module m(input logic clk,a,b);\n"
     b"  assert property (@(posedge clk) (a) [->1:2] |-> (b) [*2]);\n"
     b"endmodule\n",
     (),
     b"module m (\n"
     b"    input logic clk,\n"
     b"    a,\n"
     b"    b\n"
     b");\n"
     b"  assert property (@(posedge clk) (a)[->1:2] |-> (b)[*2]);\n"
     b"endmodule\n"),
    (b"module m;\ninitial begin\n"
     b"a = T '{x:1};\nb = pkg::T '{default:0};\nc = a + '{default:0};\n"
     b"end\nendmodule\n",
     (),
     b"module m;\n  initial begin\n"
     b"    a = T'{x: 1};\n    b = pkg::T'{default: 0};\n"
     b"    c = a + '{default: 0};\n  end\nendmodule\n"),
    (b"module m;\nalways_ff @(posedge clk) begin\n"
     b"@(negedge rst) // reset\nbegin\nx=0;\nend\nend\nendmodule\n",
     (),
     b"module m;\n  always_ff @(posedge clk) begin\n"
     b"    @(negedge rst)  // reset\n    begin\n      x = 0;\n    end\n"
     b"  end\nendmodule\n"),
    (b"module m;\ncovergroup cg;\n"
     b"coverpoint x { bins b = (1=>2[*3:5]=>3[=2]=>4[->2]); }\n"
     b"endgroup\nendmodule\n",
     (),
     b"module m;\n  covergroup cg;\n"
     b"    coverpoint x {bins b = (1 => 2[*3:5] => 3[=2] => 4[->2]);}\n"
     b"  endgroup\nendmodule\n"),
    (b"module m;\nalways @(posedge clk) fork\nx=0;\njoin_none\n"
     b"initial #5 // keep\nfork\nx=2;\njoin_any\nendmodule\n",
     (),
     b"module m;\n  always @(posedge clk) fork\n    x = 0;\n  join_none\n"
     b"  initial\n    #5  // keep\n    fork\n      x = 2;\n    join_any\nendmodule\n"),
    (b"module m;\nwire a; // first\n        // next\n\n"
     b"        // independent\nwire b;\nendmodule\n",
     (),
     b"module m;\n  wire a;  // first\n           // next\n\n"
     b"  // independent\n  wire b;\nendmodule\n"),
    (b"module m;\n`ifdef A\nlogic b; logic c;\n`endif\nendmodule\n",
     ("--line_terminator=CRLF",),
     b"module m;\r\n`ifdef A\r\n  logic b;\r\n  logic c;\r\n`endif\r\nendmodule\r\n"),
    (b'`define STR(x) `"x`"\nmodule m;\n'
     b'string s=`STR /* comment */ (hello\tworld);\nendmodule\n',
     (),
     b'`define STR(x) `"x`"\nmodule m;\n'
     b'  string s = `STR  /* comment */ (hello\tworld);\nendmodule\n'),
    (b'module m;\ntypedef struct {\nlogic [7:0] a;\n'
     b'`line 10 "very_long_filename_path.sv" 0\nlogic bbb;\n} s_t;\nendmodule\n',
     ("--struct_union_members_alignment=align",),
     b'module m;\n  typedef struct {\n    logic [7:0] a;\n'
     b'`line 10 "very_long_filename_path.sv" 0\n    logic       bbb;\n  } s_t;\nendmodule\n'),
    (b"module m;\n    /* l1\n       l2 */ int x = 1;  // c1\n"
     b"                         // c2\nendmodule\n",
     (),
     b"module m;\n  /* l1\n     l2 */ int x = 1;  // c1\n"
     b"                       // c2\nendmodule\n"),
    (b"module m (\ninput logic /* line 1\n"
     b"                 line 2 */ [7:0] a,\ninput logic [3:0] bbb\n);\nendmodule\n",
     ("--port_declarations_alignment=align",),
     b"module m (\n    input logic /* line 1\n"
     b"                 line 2 */ [7:0] a,\n    input logic [3:0] bbb\n);\nendmodule\n"),
    (b"module m;\r// verilog_format: off\rwire    a;\r"
     b"// verilog_format: on\rwire    b;\rendmodule\r",
     (),
     b"module m;\n  // verilog_format: off\nwire    a;\r"
     b"// verilog_format: on\n  wire    b;\nendmodule\n"),
    (b"module m;\r\rwire  b;\nendmodule\n", ("--lines=2",),
     b"module m;\r\r\nwire  b;\nendmodule\n"),
    (b"module m; assign abc = ddddddddddd + eeeeeeeeeeeee + ffffffffffff; endmodule\n",
     ("--line_terminator=CRLF", "--column_limit=28", "--try_wrap_long_lines"),
     b"module m;\r\n  assign abc = ddddddddddd +\r\n"
     b"      eeeeeeeeeeeee +\r\n      ffffffffffff;\r\nendmodule\r\n"),
    (b"module m;\nreg plain;\nreg [3:0] wide;\n"
     b"(* anyconst *) reg flag;\n(* anyconst *) reg [3:0] attr;\nreg tail;\nendmodule\n",
     ("--module_net_variable_alignment=align",),
     b"module m;\n  reg       plain;\n  reg [3:0] wide;\n"
     b"  (* anyconst *) reg       flag;\n  (* anyconst *) reg [3:0] attr;\n"
     b"  reg tail;\nendmodule\n"),
    (b"module m;\nwire  a;\nendmodule  ", ("--lines=2",),
     b"module m;\n  wire a;\nendmodule  "),
    (b"module m;\nwire  a;\nendmodule", ("--lines=2",),
     b"module m;\n  wire a;\nendmodule"),
    (b"module m;\nwire  a;\nendmodule", ("--lines=99",),
     b"module m;\nwire  a;\nendmodule"),
    (b"module m;\r\nwire  a;\r\nendmodule  \r\n", ("--lines=2",),
     b"module m;\r\n  wire a;\r\nendmodule  \r\n"),
    (b"module m;\rwire  a;\r\nwire  b;\nendmodule\n", ("--lines=2",),
     b"module m;\r  wire  a;\nwire  b;\nendmodule\n"),
    (b"module m;\rwire  a;\rendmodule\r", ("--lines=2",),
     b"module m;\r  wire a;\nendmodule\r"),
    (b"module m;\n/* comment\n * keep\n */\nendmodule\n", ("--lines=2",),
     b"module m;\n  /* comment\n * keep\n */\nendmodule\n"),
    (b"module m;\n  foo #(\n      .a(1)\n  )\n  // c\n  bar();\nendmodule\n",
     ("--lines=5",),
     b"module m;\n  foo #(\n      .a(1)\n  )\n  // c\n  bar();\nendmodule\n"),
):
    result = format_stdin(source, *flags)
    assert result.returncode == 0 and result.stdout == expected, result

# One long default value must not cancel alignment of the parameter list.
parameter_list = (
    b"module eth_mac_10g_fifo #(\n"
    b"    parameter DATA_WIDTH = 64,\n"
    b"    parameter TX_PTP_TS_CTRL_IN_TUSER = 0,\n"
    b"    parameter TX_USER_WIDTH = (PTP_TS_ENABLE ? (TX_PTP_TAG_ENABLE ? "
    b"PTP_TAG_WIDTH : 0) + (TX_PTP_TS_CTRL_IN_TUSER ? 1 : 0) : 0) + 1,\n"
    b"    parameter RX_USER_WIDTH = (PTP_TS_ENABLE ? PTP_TS_WIDTH : 0) + 1\n"
    b") ();\n"
    b"endmodule\n"
)
parameter_flags = ("--column_limit=120", "--indentation_spaces=4",
                   "--formal_parameters_alignment=align")
result = format_stdin(parameter_list, *parameter_flags)
assert result.returncode == 0, result.stderr
parameter_lines = [line for line in result.stdout.splitlines()
                   if line.lstrip().startswith(b"parameter ")]
assert len(parameter_lines) == 4, result.stdout
assert {line.index(b"=") for line in parameter_lines} == {38}, result.stdout
reformatted = format_stdin(result.stdout, *parameter_flags)
assert reformatted.returncode == 0 and reformatted.stdout == result.stdout, reformatted

# Comma alignment composes with equals alignment, including long defaults.
parameter_comma_flags = (*parameter_flags, "--module_parameter_align_commas")
result = format_stdin(parameter_list, *parameter_comma_flags)
assert result.returncode == 0, result.stderr
parameter_lines = [line for line in result.stdout.splitlines()
                   if line.lstrip().startswith(b"parameter ")]
assert len(parameter_lines) == 4, result.stdout
assert {line.index(b"=") for line in parameter_lines} == {38}, result.stdout
assert all(line.endswith(b",") for line in parameter_lines[:-1]), result.stdout
assert len({len(line) for line in parameter_lines[:-1]}) == 1, result.stdout
assert b"," not in parameter_lines[-1], result.stdout
reformatted = format_stdin(result.stdout, *parameter_comma_flags)
assert reformatted.returncode == 0 and reformatted.stdout == result.stdout, reformatted

# Align the outer parentheses of named connections, including empty ports.
named_ports = (
    b"module m;\n"
    b"  ptp_clock_cdc cdc (\n"
    b"      .output_clk(rx_clk),\n"
    b"      .sample_clk(ptp_sample_clk),\n"
    b"      .input_ts(select_ts(ptp_ts_96)),\n"
    b"      .locked()\n"
    b"  );\n"
    b"endmodule\n"
)
port_flags = ("--named_port_alignment=align",
              "--named_port_align_closing_parentheses")
result = format_stdin(named_ports, *port_flags)
assert result.returncode == 0, result.stderr
port_lines = [line for line in result.stdout.splitlines()
              if line.lstrip().startswith(b".")]
assert len(port_lines) == 4, result.stdout
assert len({line.index(b"(") for line in port_lines}) == 1, result.stdout
assert len({line.rindex(b")") for line in port_lines}) == 1, result.stdout
reformatted = format_stdin(result.stdout, *port_flags)
assert reformatted.returncode == 0 and reformatted.stdout == result.stdout, reformatted

named_parameters = (
    b"module m;\n"
    b"  axis_async_fifo_adapter #(\n"
    b"      .DEPTH(RX_FIFO_DEPTH),\n"
    b"      .USER_BAD_FRAME_VALUE(1'b1),\n"
    b"      .DROP_OVERSIZE_FRAME(RX_DROP_OVERSIZE_FRAME)\n"
    b"  ) rx_fifo ();\n"
    b"endmodule\n"
)
named_parameter_flags = ("--named_parameter_alignment=align",
                         "--named_parameter_align_closing_parentheses")
result = format_stdin(named_parameters, *named_parameter_flags)
assert result.returncode == 0, result.stderr
assert b"      .USER_BAD_FRAME_VALUE(1'b1                  ),\n" in result.stdout, result.stdout
assert b"      .DROP_OVERSIZE_FRAME (RX_DROP_OVERSIZE_FRAME)\n" in result.stdout, result.stdout
reformatted = format_stdin(result.stdout, *named_parameter_flags)
assert reformatted.returncode == 0 and reformatted.stdout == result.stdout, reformatted

for source, flags in ((named_ports, port_flags),
                      (named_parameters, named_parameter_flags)):
    flags = (*flags, "--named_connection_min_spacing=4")
    result = format_stdin(source, *flags)
    assert result.returncode == 0, result.stderr
    connections = [line for line in result.stdout.splitlines()
                   if line.lstrip().startswith(b".")]
    name_columns = [line.split(b"(", 1)[0] for line in connections]
    assert min(len(name) - len(name.rstrip(b" ")) for name in name_columns) == 4, result.stdout
    assert len({len(name) for name in name_columns}) == 1, result.stdout
    assert len({line.rindex(b")") for line in connections}) == 1, result.stdout
    reformatted = format_stdin(result.stdout, *flags)
    assert reformatted.returncode == 0 and reformatted.stdout == result.stdout, reformatted

# Only ANSI module port lists align existing comma separators.
port_list = (
    b"    output wire [7:0] data, // payload\n"
    b"    output wire valid_signal, // handshake\n"
    b"    input wire ready\n"
)
port_declarations = (b"module m (\n" + port_list + b");\nendmodule\n"
                     b"interface i (\n" + port_list + b");\nendinterface\n")
declaration_flags = ("--indentation_spaces=4",
                     "--port_declarations_indentation=indent",
                     "--port_declarations_alignment=align")
baseline = format_stdin(port_declarations, *declaration_flags)
comma_flags = (*declaration_flags, "--module_port_align_commas")
result = format_stdin(port_declarations, *comma_flags)
assert baseline.returncode == 0 and result.returncode == 0, result.stderr
module, interface = result.stdout.split(b"interface i (", 1)
assert interface == baseline.stdout.split(b"interface i (", 1)[1], interface
comma_columns = [line.index(b",") for line in module.splitlines() if b"," in line]
assert len(comma_columns) == 2 and comma_columns[0] == comma_columns[1], module
assert b"data        ," in module and b"ready\n);" in module, module
reformatted = format_stdin(result.stdout, *comma_flags)
assert reformatted.returncode == 0 and reformatted.stdout == result.stdout, reformatted

# Limit padding inside dimensions while keeping their right edges aligned.
dimension_source = (
    b"module m;\n"
    b"    wire [AXIS_DATA_WIDTH-1:0] m_axis_tdata;\n"
    b"    wire [           7:0] m_axis_tid;\n"
    b"    wire [           7:0] m_axis_tdest;\n"
    b"endmodule\n"
)
dimension_flags = ("--indentation_spaces=4", "--module_net_variable_alignment=align",
                   "--max_dimension_padding=3")
result = format_stdin(dimension_source, *dimension_flags)
assert result.returncode == 0, result.stderr
dimension_lines = [line for line in result.stdout.splitlines() if b"wire " in line]
assert len(dimension_lines) == 3, result.stdout
assert all(b"[   7:0]" in line for line in dimension_lines[1:]), result.stdout
assert len({line.index(b"]") for line in dimension_lines}) == 1, result.stdout
reformatted = format_stdin(result.stdout, *dimension_flags)
assert reformatted.returncode == 0 and reformatted.stdout == result.stdout, reformatted

# Wrap a long property at operators while keeping its short calls intact.
property_header = b"module m;\n    property signals_are_stable;\n"
property_prefix = (
    b"        @(posedge aclk) disable iff (!aresetn) "
    b"(awvalid == 1 && awready == 0) |=>"
)
property_suffix = b"    endproperty : signals_are_stable\nendmodule\n"
property_source = (
    property_header + property_prefix +
    b" ($stable(awid) && $stable(awaddr) && $stable(awlen) && "
    b"$stable(awsize) && $stable(awburst) && $stable(awlock) && "
    b"$stable(awcache) && $stable(awprot));\n" + property_suffix
)
property_expected = (
    property_header + property_prefix + b"\n"
    b"            ($stable(awid) && $stable(awaddr) && $stable(awlen) && "
    b"$stable(awsize) && $stable(awburst) &&\n"
    b"             $stable(awlock) && $stable(awcache) && $stable(awprot));\n" +
    property_suffix
)
property_flags = ("--column_limit=120", "--indentation_spaces=4")
result = format_stdin(property_source, *property_flags)
assert result.returncode == 0 and result.stdout == property_expected, result
reformatted = format_stdin(result.stdout, *property_flags)
assert reformatted.returncode == 0 and reformatted.stdout == result.stdout, reformatted

# Check an untouched comment ending in bare CR inside a formatted excerpt
# that spans several lines of a parameter list.
fixture = (golden_runner.parent / "inputs" / "param_macro_alignment.sv").read_bytes()
terminators = (b"\r\n", b"\r", b"\n")
mixed = b"".join(line + terminators[i % 3] for i, line in enumerate(fixture.splitlines()))
lines = mixed.splitlines(keepends=True)
index = next(i for i, line in enumerate(lines) if line.strip() == b"} s_t;")
result = format_stdin(mixed, f"--lines={index + 1}")
assert result.returncode == 0, result
assert result.stdout.startswith(b"".join(lines[:index])), result
assert result.stdout.endswith(b"".join(lines[index + 1:])), result
