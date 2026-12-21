#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
"""Build-time code generation helper for j2s Meson targets."""

import argparse
import os
import re
import subprocess
import sys
import tempfile

LINEMARKER_RE = re.compile(r'^#(?:line)?\s+\d+\s+"((?:[^"\\]|\\.)*)"(.*)$')


def unescape_c_path(raw):
    return re.sub(r'\\([\\"])', r'\1', raw)


def escape_dep(path):
    """Escape a path for Make/Ninja depfiles (matching GCC libcpp mkdeps.cc)."""
    out = []
    slashes = 0
    for ch in path:
        if ch == "\\":
            slashes += 1
            continue
        if ch in (" ", "\t"):
            out.append("\\" * (2 * slashes + 1) + ch)
        elif ch == "#":
            out.append("\\" * slashes + "\\#")
        elif ch == "$":
            out.append("\\" * slashes + "$$")
        else:
            out.append("\\" * slashes + ch)
        slashes = 0
    out.append("\\" * (2 * slashes))
    return "".join(out)


def write_depfile(depfile, target, deps):
    ordered = sorted(set(deps))
    line = f"{escape_dep(target)}: " + " ".join(escape_dep(d) for d in ordered) + "\n"
    os.makedirs(os.path.dirname(os.path.abspath(depfile)), exist_ok=True)
    with open(depfile, "w", encoding="utf-8") as f:
        f.write(line)


def advance_comment_state(line, in_block):
    """Advance C block-comment state across one line (outside preprocessor directives)."""
    i = 0
    n = len(line)
    in_str = None
    while i < n:
        if in_block:
            end = line.find("*/", i)
            if end < 0:
                return True
            in_block = False
            i = end + 2
        elif in_str:
            if line[i] == "\\":
                i += 2
                continue
            if line[i] == in_str:
                in_str = None
            i += 1
        else:
            if line.startswith("//", i):
                break
            if line.startswith("/*", i):
                in_block = True
                i += 2
                continue
            if line[i] in ('"', "'"):
                in_str = line[i]
            i += 1
    return in_block


def m4_is_gnu(m4_exe):
    try:
        proc = subprocess.run(
            [m4_exe, "--version"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=5,
        )
        return proc.returncode == 0 and b"GNU M4" in proc.stdout
    except (OSError, subprocess.SubprocessError):
        return False


def cmd_m4(args):
    abs_inputs = [os.path.abspath(inp) for inp in args.inputs]
    deps = list(abs_inputs)

    src_dir = os.path.abspath(args.src_dir)
    desc_sh = os.path.join(src_dir, "desc.sh")
    if os.path.exists(desc_sh):
        deps.append(desc_sh)

    env = os.environ.copy()
    extra_dirs = [src_dir] + [os.path.abspath(d) for d in args.extra_path]
    env["PATH"] = os.pathsep.join(extra_dirs + [env.get("PATH", "")])

    m4_cmd = [args.m4]
    if m4_is_gnu(args.m4):
        m4_cmd.append("-E")
    m4_cmd.extend(abs_inputs)

    proc = subprocess.run(
        m4_cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        cwd=src_dir,
        env=env,
    )
    if proc.returncode != 0:
        sys.stderr.buffer.write(proc.stderr)
        return proc.returncode

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "wb") as f:
        f.write(proc.stdout)

    if args.depfile:
        write_depfile(args.depfile, args.depfile_target or args.out, deps)
    return 0


def cmd_gen(args):
    if not args.cc:
        sys.stderr.write("j2s_codegen.py gen: missing compiler command after --\n")
        return 2

    cc_cmd = list(args.cc)
    if cc_cmd and cc_cmd[0] == "--":
        cc_cmd = cc_cmd[1:]
    if not cc_cmd:
        sys.stderr.write("j2s_codegen.py gen: empty compiler command\n")
        return 2

    input_path = os.path.abspath(args.input)
    pp_cmd = cc_cmd + ["-E", "-C"]
    for inc in args.incdir:
        pp_cmd.append("-I" + inc)
    for dfn in args.define:
        pp_cmd.append("-D" + dfn)
    pp_cmd.append(input_path)

    pp = subprocess.run(pp_cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if pp.returncode != 0:
        sys.stderr.buffer.write(pp.stderr)
        return pp.returncode

    keep = True
    in_block = False
    filtered = []
    deps = {input_path}
    local_roots = [os.path.dirname(input_path)] + [
        os.path.abspath(d) for d in args.incdir
    ]

    def is_local_file(fname):
        if not fname or fname.startswith("<"):
            return False
        abs_f = os.path.abspath(fname)
        if abs_f == input_path:
            return True
        for root in local_roots:
            try:
                if os.path.commonpath([abs_f, root]) == root:
                    return True
            except ValueError:
                pass
        return False

    for raw_line in pp.stdout.decode("utf-8", errors="replace").splitlines(True):
        if not in_block:
            m = LINEMARKER_RE.match(raw_line)
            if m:
                fname = unescape_c_path(m.group(1))
                flags = set(m.group(2).split())
                local = is_local_file(fname)
                if local:
                    keep = True
                    if os.path.exists(fname):
                        deps.add(os.path.abspath(fname))
                else:
                    is_system = (
                        ("3" in flags)
                        or fname.startswith("<")
                        or fname.startswith("/usr/")
                        or fname.startswith("/lib/")
                        or fname.startswith("/lib64/")
                    )
                    keep = not is_system
                    if keep and fname and os.path.exists(fname):
                        deps.add(os.path.abspath(fname))
                continue
            if raw_line.lstrip().startswith("#"):
                continue
        if keep:
            in_block = advance_comment_state(raw_line, in_block)
            filtered.append(raw_line)

    out_dir = os.path.dirname(os.path.abspath(args.out))
    os.makedirs(out_dir, exist_ok=True)

    tmp_fd, tmp_path = tempfile.mkstemp(prefix=".j2s_pp_", suffix=".h", dir=out_dir)
    try:
        with os.fdopen(tmp_fd, "w", encoding="utf-8") as tf:
            tf.writelines(filtered)

        parse = subprocess.run(
            [args.parser, tmp_path],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        if parse.returncode != 0:
            sys.stderr.buffer.write(parse.stderr)
            return parse.returncode
    finally:
        if os.path.exists(tmp_path):
            os.unlink(tmp_path)

    with open(args.out, "wb") as out_f:
        out_f.write(f'#include "{args.include_name}"\n'.encode("utf-8"))
        out_f.write(parse.stdout)

    if args.depfile:
        write_depfile(args.depfile, args.depfile_target or args.out, deps)
    return 0


def cmd_template(args):
    if args.input:
        with open(args.input, "rb") as f:
            data = f.read()
    elif args.dump:
        proc = subprocess.run(
            [args.dump, "--template"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        if proc.returncode != 0:
            sys.stderr.buffer.write(proc.stderr)
            return proc.returncode
        data = proc.stdout
    else:
        sys.stderr.write("j2s_codegen.py template: --input or --dump is required\n")
        return 2

    lines = [
        "#if 0 // Template JSON:\n",
        data.decode("ascii", errors="backslashreplace"),
    ]
    if not data.endswith(b"\n"):
        lines.append("\n")
    lines.append("#endif\n\n")
    lines.append("static const unsigned char _j2s_template_json[] = {\n")

    if not data:
        lines.append("  0x00\n")
    else:
        for i in range(0, len(data), 12):
            chunk = data[i : i + 12]
            hex_bytes = ", ".join(f"0x{b:02x}" for b in chunk)
            comma = "," if i + 12 < len(data) else ""
            lines.append(f"  {hex_bytes}{comma}\n")

    lines.append("};\n")
    lines.append(f"static const unsigned int _j2s_template_json_len = {len(data)};\n")

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "w", encoding="ascii") as out_f:
        out_f.writelines(lines)
    return 0


def main():
    ap = argparse.ArgumentParser(description="j2s Meson codegen helper")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_m4 = sub.add_parser("m4", help="Expand m4 template header")
    p_m4.add_argument("--m4", required=True)
    p_m4.add_argument("--src-dir", required=True)
    p_m4.add_argument("--out", required=True)
    p_m4.add_argument("--depfile")
    p_m4.add_argument("--depfile-target")
    p_m4.add_argument("--extra-path", action="append", default=[])
    p_m4.add_argument("inputs", nargs="+")

    p_gen = sub.add_parser("gen", help="Preprocess header and run j2s-parser")
    p_gen.add_argument("--parser", required=True)
    p_gen.add_argument("--input", required=True)
    p_gen.add_argument("--include-name", required=True)
    p_gen.add_argument("--out", required=True)
    p_gen.add_argument("--depfile")
    p_gen.add_argument("--depfile-target")
    p_gen.add_argument("--incdir", action="append", default=[])
    p_gen.add_argument("--define", action="append", default=[])
    p_gen.add_argument("cc", nargs=argparse.REMAINDER)

    p_tpl = sub.add_parser("template", help="Generate template JSON C header")
    p_tpl.add_argument("--input")
    p_tpl.add_argument("--dump")
    p_tpl.add_argument("--out", required=True)

    args = ap.parse_args()
    if args.cmd == "m4":
        return cmd_m4(args)
    if args.cmd == "gen":
        return cmd_gen(args)
    if args.cmd == "template":
        return cmd_template(args)
    return 2


if __name__ == "__main__":
    sys.exit(main())
