#!/usr/bin/env python3
# Copyright (c) 2026-present, Marco Tusa.
"""Generates the system and status variable reference of the DUCKDB_SE manual.

Facts come from the code and a running server, so the reference cannot drift
from them; the descriptions are ours, in docs/reference/data/*.yml.

  dump   (needs a running server with the plugin, fresh start)
         gen_reference.py dump --mysql "<mysql client command>" --out data/
         writes server_variables.tsv (name, min, max, value) and
         server_status.tsv (name, value).
  build  gen_reference.py build
         writes docs/reference/variables.md and status.md; fails when the
         code, the server dump and the YAML files do not list the same names.
"""

import argparse
import re
import subprocess
import sys
from pathlib import Path

import yaml

HERE = Path(__file__).resolve().parent
MANUAL = HERE.parent
DATA = MANUAL / "docs" / "reference" / "data"
CODE = MANUAL.parent.parent / "storage" / "duckdb" / "ha_duckdb.cc"


# ----------------------------------------------------------------- the code
def c_strings(text):
    """Concatenates the C string literals of a macro argument."""
    return "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', text)).replace('\\"', '"')


def split_args(body):
    """Splits a macro argument list at top-level commas."""
    args, depth, cur, in_str = [], 0, "", False
    i = 0
    while i < len(body):
        ch = body[i]
        if in_str:
            cur += ch
            if ch == "\\":
                cur += body[i + 1]
                i += 1
            elif ch == '"':
                in_str = False
        elif ch == '"':
            in_str = True
            cur += ch
        elif ch in "([{":
            depth += 1
            cur += ch
        elif ch in ")]}":
            depth -= 1
            cur += ch
        elif ch == "," and depth == 0:
            args.append(cur.strip())
            cur = ""
        else:
            cur += ch
        i += 1
    if cur.strip():
        args.append(cur.strip())
    return args


def code_variables(src):
    """name -> facts from the MYSQL_SYSVAR_* / MYSQL_THDVAR_* declarations."""
    typelibs = {}
    for m in re.finditer(r"const char \*(\w+)_names\[\]\s*=\s*\{([^}]*)\}", src):
        typelibs[m.group(1) + "_typelib"] = re.findall(r'"([^"]*)"', m.group(2))
    out = {}
    for m in re.finditer(r"MYSQL_(SYS|THD)VAR_(\w+)\(", src):
        start = m.end()
        depth, i = 1, start
        while depth:
            ch = src[i]
            if ch == '"':  # skip a string literal
                i += 1
                while src[i] != '"':
                    i += 2 if src[i] == "\\" else 1
            elif ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
            i += 1
        args = split_args(src[start:i - 1])
        kind, ctype = m.group(1), m.group(2)
        name = args[0]
        flags = args[2] if kind == "SYS" else args[1]
        comment = c_strings(args[3] if kind == "SYS" else args[2])
        values = None
        if ctype in ("ENUM", "SET"):
            lib = args[-1].lstrip("&").strip()
            values = typelibs.get(lib)
        out["duckdb_" + name] = {
            "session": kind == "THD",
            "dynamic": "PLUGIN_VAR_READONLY" not in flags,
            "hint": "PLUGIN_VAR_HINTUPDATEABLE" in flags,
            "persist": "PLUGIN_VAR_NOPERSIST" not in flags,
            "cmdline": "PLUGIN_VAR_NOCMDOPT" not in flags,
            "ctype": ctype,
            "values": values,
            "comment": comment,
        }
    return out


def code_status(src):
    m = re.search(r"SHOW_VAR duckdb_status_variables\[\] = \{(.*?)\{nullptr", src,
                  re.S)
    out = {}
    for e in re.finditer(r'\{"(duckdb_\w+)",[^}]*?(SHOW_\w+),\s*SHOW_SCOPE_(\w+)\}',
                         m.group(1), re.S):
        out[e.group(1)] = {"show": e.group(2), "scope": e.group(3).lower()}
    return out


# --------------------------------------------------------------- the server
def read_tsv(path, cols):
    rows = {}
    for line in Path(path).read_text().splitlines():
        parts = line.split("\t")
        parts += [""] * (cols - len(parts))
        rows[parts[0]] = parts[1:cols]
    return rows


def dump(args):
    out = Path(args.out)
    q_vars = ("SELECT i.VARIABLE_NAME, i.MIN_VALUE, i.MAX_VALUE, g.VARIABLE_VALUE "
              "FROM performance_schema.variables_info i JOIN "
              "performance_schema.global_variables g USING (VARIABLE_NAME) "
              "WHERE i.VARIABLE_NAME LIKE 'duckdb%' ORDER BY 1")
    q_status = "SHOW GLOBAL STATUS LIKE 'duckdb%'"
    for q, f in ((q_vars, "server_variables.tsv"), (q_status, "server_status.tsv")):
        res = subprocess.run(args.mysql + ' -N -e "' + q + '"', shell=True,
                             check=True, capture_output=True, text=True)
        (out / f).write_text("".join(public_row(l) for l in
                                     res.stdout.splitlines(keepends=True)))


# Paths of the server the dump ran on are not published: we write what
# they are on any server.
PUBLIC_PATHS = {"duckdb_lake_path": "<datadir>/duckdb_data",
                "duckdb_data_path": "<datadir>/duckdb_data",
                "duckdb_tmp_path": "<duckdb_data_path>/tmp"}


def public_row(line):
    cols = line.rstrip("\n").split("\t")
    if cols[0] in PUBLIC_PATHS and cols[-1].startswith("/"):
        cols[-1] = PUBLIC_PATHS[cols[0]]
    return "\t".join(cols) + "\n"


# ------------------------------------------------------------------ building
MANDATORY = {"duckdb_memory_limit", "duckdb_threads"}


def human_bytes(v):
    try:
        n = int(v)
    except ValueError:
        return v
    for unit, shift in (("GiB", 30), ("MiB", 20), ("KiB", 10)):
        if n >= 1 << shift and n % (1 << shift) == 0:
            return f"{n} ({n >> shift} {unit})"
    return str(n)


def type_of(c, name):
    t = c["ctype"]
    if t == "BOOL":
        return "Boolean"
    if t in ("ENUM", "SET"):
        return "Enumeration"
    if t == "STR":
        return "String"
    if any(k in name for k in ("_bytes", "memory_limit", "stack_size",
                               "threshold", "history_size")):
        return "Integer (bytes)"
    return "Integer"


def cmd_format(name, c):
    opt = "--" + name.replace("_", "-")
    if c["ctype"] == "BOOL":
        return opt + "[={OFF|ON}]"
    if c["ctype"] in ("ENUM", "SET"):
        return opt + "=value"
    if c["ctype"] == "STR":
        return opt + "=value"
    return opt + "=#"


def clean(text):
    return re.sub(r"\s*\((?:DWL#?\d+[^)]*)\)", "", text)


def build(args):
    src = CODE.read_text()
    cvars, cstatus = code_variables(src), code_status(src)
    svars = read_tsv(DATA / "server_variables.tsv", 4)
    sstatus = read_tsv(DATA / "server_status.tsv", 2)
    yvars = yaml.safe_load((DATA / "variables.yml").read_text()) or {}
    ystatus = yaml.safe_load((DATA / "status.yml").read_text()) or {}

    problems = []
    for what, a, b in (("variables: code vs server", cvars, svars),
                       ("variables: code vs variables.yml", cvars, yvars),
                       ("status: code vs server", cstatus, sstatus),
                       ("status: code vs status.yml", cstatus, ystatus)):
        for n in sorted(set(a) - set(b)):
            problems.append(f"{what}: {n} missing on the right")
        for n in sorted(set(b) - set(a)):
            problems.append(f"{what}: {n} missing on the left")
    if problems:
        print("\n".join(problems), file=sys.stderr)
        if not args.allow_missing:
            sys.exit(1)

    yes = lambda b: "Yes" if b else "No"
    # ---- variables.md
    out = ["# System variables", "",
           "<!-- Generated by tools/gen_reference.py: edit the descriptions in "
           "docs/reference/data/variables.yml, not this page. -->", "",
           "The plugin's system variables, in the format of the MySQL "
           "[server system variable reference]"
           "(https://dev.mysql.com/doc/refman/9.7/en/server-system-variable-reference.html). "
           "Every variable is a plugin variable: in an option file use the "
           "`loose-` prefix (`loose-duckdb_memory_limit = 4G`), so that the "
           "server still starts when the plugin is not loaded. Scope, type, "
           "default and range are taken from the code and a running server. "
           "SET_VAR: the variable can be set for one statement with the "
           "`SET_VAR` optimizer hint on Percona Server; MySQL never lets "
           "`SET_VAR` set a plugin variable, so there the guard refuses such "
           "a statement and `SET SESSION` is the way "
           "([Queries](../using/queries.md#set_var-on-percona-server-and-mysql)).",
           "", "## Summary", "",
           "| Name | Cmd-Line | Option File | System Var | Var Scope | Dynamic | SET_VAR |",
           "|---|---|---|---|---|---|---|"]
    for n in sorted(cvars):
        c = cvars[n]
        out.append(f"| [`{n}`](#{n}) | {yes(c['cmdline'])} | {yes(c['cmdline'])} "
                   f"| Yes | {'Both' if c['session'] else 'Global'} "
                   f"| {yes(c['dynamic'])} | {yes(c['hint'])} |")
    out += ["", "## Variables", ""]
    for n in sorted(cvars):
        c, s = cvars[n], svars.get(n, ["", "", ""])
        mn, mx, val = s
        default = "none (mandatory: the plugin does not load without it)" \
            if n in MANDATORY else (f"`{val}`" if val != "" else "empty")
        if c["ctype"] not in ("STR", "ENUM", "SET", "BOOL") and n not in MANDATORY:
            default = human_bytes(val) if "bytes" in type_of(c, n) else f"`{val}`"
        rows = [("Command-Line Format", f"`{cmd_format(n, c)}`" if c["cmdline"] else "—"),
                ("System Variable", f"`{n}`"),
                ("Scope", "Global, Session" if c["session"] else "Global"),
                ("Dynamic", yes(c["dynamic"])),
                ("SET_VAR Hint Applies",
                 "Yes (Percona Server; not on MySQL)" if c["hint"] else "No"),
                ("Persistable", yes(c["persist"])),
                ("Type", type_of(c, n)),
                ("Default Value", default)]
        y = yvars.get(n) or {}
        if y.get("default_note"):
            rows[-1] = ("Default Value", f"{rows[-1][1]}: {y['default_note']}")
        if c["values"]:
            rows.append(("Valid Values", ", ".join(f"`{v}`" for v in c["values"])))
        elif c["ctype"] not in ("STR", "BOOL"):
            # The check callback may enforce a narrower range than the
            # declared one the server reports: variables.yml says so.
            fmt = (lambda v: human_bytes(v)) if "bytes" in type_of(c, n) else str
            if y.get("minimum") is not None:
                rows.append(("Minimum Value", str(y["minimum"])))
            elif mn != "":
                rows.append(("Minimum Value", fmt(mn)))
            if y.get("maximum") is not None:
                rows.append(("Maximum Value", str(y["maximum"])))
            elif mx != "":
                rows.append(("Maximum Value", fmt(mx)))
        out += [f"### `{n}` {{#{n}}}", "", "| Property | Value |", "|---|---|"]
        out += [f"| {k} | {v} |" for k, v in rows]
        desc = (yvars.get(n) or {}).get("description") or clean(c["comment"])
        out += ["", desc, ""]
    (MANUAL / "docs" / "reference" / "variables.md").write_text("\n".join(out))

    # ---- status.md
    def stype(n):
        show = cstatus[n]["show"]
        if show == "SHOW_CHAR" or show == "SHOW_CHAR_PTR":
            return "String"
        if show == "SHOW_BOOL":
            return "Boolean"
        v = sstatus.get(n, [""])[0]
        # A SHOW_FUNC that sets SHOW_BOOL itself (duckdb_binlog_disk_stop).
        if v in ("ON", "OFF"):
            return "Boolean"
        return "Integer" if re.fullmatch(r"-?\d+", v or "0") else "String"

    out = ["# Status variables", "",
           "<!-- Generated by tools/gen_reference.py: edit the descriptions in "
           "docs/reference/data/status.yml, not this page. -->", "",
           "The plugin's status variables, in the format of the MySQL "
           "[server status variable reference]"
           "(https://dev.mysql.com/doc/refman/9.7/en/server-status-variable-reference.html). "
           "All are global: `SHOW GLOBAL STATUS LIKE 'duckdb%'`, or "
           "`performance_schema.global_status`. Counters count since the "
           "server started.", "", "## Summary", "",
           "| Name | Variable Type | Variable Scope |", "|---|---|---|"]
    for n in sorted(cstatus):
        out.append(f"| [`{n}`](#{n}) | {stype(n)} | Global |")
    out += ["", "## Variables", ""]
    for n in sorted(cstatus):
        desc = (ystatus.get(n) or {}).get("description", "")
        out += [f"### `{n}` {{#{n}}}", "", f"Type: {stype(n)}. Scope: Global.",
                "", desc, ""]
    (MANUAL / "docs" / "reference" / "status.md").write_text("\n".join(out))
    print(f"wrote {len(cvars)} system variables, {len(cstatus)} status variables")


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    d = sub.add_parser("dump")
    d.add_argument("--mysql", required=True)
    d.add_argument("--out", default=str(DATA))
    b = sub.add_parser("build")
    b.add_argument("--allow-missing", action="store_true")
    a = ap.parse_args()
    {"dump": dump, "build": build}[a.cmd](a)


if __name__ == "__main__":
    main()
