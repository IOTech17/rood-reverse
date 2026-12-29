#!/usr/bin/env python3
"""Compiler launcher for the game sources: applies the game's text encoding.

The decompiled sources mark blocks with `#pragma vsstring(start)` / `(end)`.
Inside them, string and character literals are in the game's own font
encoding, not ASCII (e.g. '\\f' is 0xE5 there). The PS1 build converts them
between the preprocessor and the compiler with tools/etc/textTransformer.py
(see tools/make/compile.mk). Without that step, text drawing code compares
characters against ASCII values and prints nothing.

CMake runs this as the C compiler launcher of the game object libraries:
    vs_cc.py [--ptr32 | --long32] <compiler> <args...> -o <out.o> -c <src.c>
It runs the same command with -E (dependency flags kept, so Ninja still
tracks headers), encodes the literals, and compiles the result as
preprocessed C. With --ptr32 (the 64-bit build) the preprocessed text also
goes through port/tools/ptr32.py: PS1 sizes for `long` and pointers. The
platform layer is compiled with --long32: only `long` respelled, so the PsyQ
types it shares with the game keep their sizes while its own pointers stay
host pointers.
"""
import os
import re
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
sys.path.insert(0, ROOT)
from tools.etc.textTransformer import PRAGMA_RE, process_lines  # noqa: E402

# Options that only matter to the preprocessor and take a separate value.
PREPROCESSOR_WITH_VALUE = {"-MF", "-MT", "-MQ", "-include", "-imacros"}
PREPROCESSOR_FLAGS = {"-MD", "-MMD", "-MP"}

# How ptr32.py parses the preprocessed text (the same language as the compile).
PTR32_PARSE_ARGS = ["-m64", "-fms-extensions", "-std=gnu89", "-funsigned-char",
                    "-fwrapv", "-w", "-Wno-return-type"]

# `# <line> "<file>" <flags>` as written by gcc -E.
LINE_MARKER_PARTS = re.compile(r'#\s*(\d+)\s+"((?:[^"\\]|\\.)*)"')
MARKER_REF = re.compile(r"#__vs_cc_marker_(\d+)__\n")


def encode_blocks(lines):
    """Encodes the literals of each `#pragma vsstring` block.

    Line markers (`# 123 "file.c"`) are set aside while a block is encoded:
    their file name is a string literal too and must stay readable. The
    transformer drops the pragma lines and joins continued strings, so after
    each block a fresh line marker puts the following lines back at their
    real line number (for diagnostics and debug info).
    """
    out, block, markers = [], None, []
    line_no, file_name = 1, None  # position of the next source line

    for line in lines:
        m = LINE_MARKER_PARTS.match(line)
        if m:
            line_no, file_name = int(m.group(1)), m.group(2)
        if block is None:
            p = PRAGMA_RE.match(line)
            if p and p.group(2) == "start":
                block, markers = [line], []
            else:
                out.append(line)
            if not m:
                line_no += 1
            continue
        # Inside a block.
        if m:
            markers.append(line)
            block.append("#__vs_cc_marker_%d__\n" % (len(markers) - 1))
        else:
            block.append(line)
            line_no += 1
        p = PRAGMA_RE.match(line)
        if p and p.group(2) == "end":
            done = "".join(process_lines(block))
            out.append(MARKER_REF.sub(lambda r: markers[int(r.group(1))], done))
            if not done.endswith("\n"):
                out.append("\n")
            if file_name is not None:
                out.append('# %d "%s"\n' % (line_no, file_name))
            block = None
    if block is not None:  # unterminated block: let the transformer decide
        done = "".join(process_lines(block))
        out.append(MARKER_REF.sub(lambda r: markers[int(r.group(1))], done))
    return "".join(out)


def main(argv):
    mode = argv[0] if argv and argv[0] in ("--ptr32", "--long32") else None
    if mode:
        argv = argv[1:]
    if len(argv) < 2:
        sys.exit("usage: vs_cc.py [--ptr32 | --long32] <compiler> <args...>")
    compiler, args = argv[0], argv[1:]
    if "-c" not in args:
        # Not a compile step (e.g. CMake probing the compiler): run as is.
        return subprocess.call([compiler] + args)

    # 1. Preprocess with the exact same flags, writing to stdout.
    pre_args, i = [], 0
    while i < len(args):
        if args[i] == "-o":
            pre_args += ["-o", "-"]
            i += 2
            continue
        pre_args.append(args[i])
        i += 1
    pre = subprocess.run([compiler, "-E"] + pre_args, stdout=subprocess.PIPE)
    if pre.returncode != 0:
        return pre.returncode
    text = pre.stdout.decode("utf-8", errors="surrogateescape")

    # 2. Encode the marked literals, like the PS1 build.
    encoded = encode_blocks(text.splitlines(keepends=True))
    if mode:
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import ptr32  # --ptr32 needs libclang's Python bindings
        if mode == "--long32":
            encoded = ptr32.respell_long(encoded, host=True)
        else:
            encoded = ptr32.rewrite(encoded, PTR32_PARSE_ARGS)
            if encoded is None:
                return 1

    # 3. Compile the result as preprocessed C read from stdin.
    cc_args, source, i = [], None, 0
    while i < len(args):
        a = args[i]
        if a in PREPROCESSOR_WITH_VALUE:
            i += 2
            continue
        if a in PREPROCESSOR_FLAGS:
            i += 1
            continue
        if a == "-c" and i + 1 < len(args):
            source = args[i + 1]
            cc_args += ["-c"]
            i += 2
            continue
        cc_args.append(a)
        i += 1
    if source is None:
        sys.exit("vs_cc.py: no source file after -c")
    # Keep the source name in diagnostics and debug info (line markers in
    # the preprocessed text already point at the original files; clang also
    # needs it as the compile unit's name, which it would take from "-").
    name_args = []
    if mode:
        name_args = ["-Xclang", "-main-file-name", "-Xclang", source]
    result = subprocess.run(
        [compiler] + cc_args + name_args + ["-x", "cpp-output", "-"],
        input=encoded.encode("utf-8", errors="surrogateescape"),
    )
    return result.returncode


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
