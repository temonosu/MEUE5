#!/usr/bin/env python3
"""VFXTool traceability checker (Python 3, standard library only).

Checks that the specification (docs/spec/*.md), the tests (tests/**/*.cpp) and the node registry
(`vfxtool-cli nodes --json`) agree, and writes docs/spec/traceability.md.

Rules (see docs/spec/00-overview.md §5 and docs/spec/13-testing.md §5):

* A requirement is DEFINED where its ID appears in the first column of a Markdown table row, or in a
  heading line.  Every other occurrence is a reference.  docs/spec/traceability.md (generated) is ignored.
* A test VERIFIES the IDs in its TEST_CASE name.  Accepted forms:
      "REQ-GEO-012: ..."               one ID
      "REQ-EVAL-002/003: ..."          several IDs of the same area
      "REQ-GEO-010..031: ..."          every DEFINED ID of the area in the closed range
      "REQ-MCP-009: ... and REQ-MCP-010: ..."   any number of IDs anywhere in the name
* A defined requirement without a test must say how it is verified instead, with the greppable marker
  "検証: selftest" (GUI self-test, `vfxtool --selftest`), "検証: 手動" (manual procedure) or
  "検証: 間接" (covered by tests of other requirements, which the text names).  For a table row the
  marker must be in the row; for a heading it must be in that section (up to the next heading).

Errors (exit status 1):
  - an ID used by a test (or a range end point) that no spec defines
  - an ID defined more than once
  - a defined ID with neither a test nor a verification marker
  - node conformance: a node type named in a node table of 06-10 that the registry does not have,
    a parameter named in the spec that the node does not have, or a registered node type that no node
    table of 06-10 mentions
Warnings (reported, exit status unaffected):
  - parameters that exist in the registry but not in the spec (allowed by 02-architecture.md rule 2)
  - parameter type or default value that differs between spec and registry
  - IDs referenced in prose that are not defined anywhere

Usage:
  python3 tools/trace.py              check, print a summary and write docs/spec/traceability.md
  python3 tools/trace.py --check      check only (nothing is written)
  options: --cli PATH (default build/vfxtool-cli), --no-nodes (skip the registry comparison),
           --root DIR (project root, default: parent of this script's directory), -v (list warnings in full)
"""

from __future__ import annotations

import argparse
import glob
import json
import os
import re
import subprocess
import sys
from collections import OrderedDict, defaultdict

REQ_RE = re.compile(r"REQ-[A-Z]+-\d{3}")
# An ID token in a test name, with optional "/NNN/NNN" or "..NNN" suffix.
TEST_TOKEN_RE = re.compile(r"REQ-([A-Z]+)-(\d+)((?:/\d+)*)(?:\.\.(\d+))?")
TEST_CASE_RE = re.compile(r'\bTEST_CASE\s*\(\s*"((?:[^"\\]|\\.)*)"')
MARKER_RE = re.compile(r"検証\s*[:：]\s*(selftest|手動|間接)")
NODE_RE = re.compile(r"^(?:geo|img|vol|sim|out|flow|fx)\.[a-z0-9_]+$")
IDENT_RE = re.compile(r"^[a-z_][a-z0-9_]*$")
NODE_DOC_RE = re.compile(r"^(0[6-9]|10|1[4-9]|2[0-9])-.*\.md$")
GENERATED = "traceability.md"

TYPE_MAP = {
    "F": "float", "I": "int", "B": "bool", "V2": "vec2", "V3": "vec3", "V4": "vec4", "Col": "color",
    "S": "string", "R": "ramp", "CR": "color_ramp", "Code": "code", "File": "file",
}


# ---------------------------------------------------------------------------- markdown helpers

def split_row(line: str) -> list[str]:
    """Split a Markdown table row on unescaped pipes. Returns the cells without the outer empties."""
    cells, cur, i = [], [], 0
    while i < len(line):
        ch = line[i]
        if ch == "\\" and i + 1 < len(line) and line[i + 1] == "|":
            cur.append("|")
            i += 2
            continue
        if ch == "|":
            cells.append("".join(cur))
            cur = []
        else:
            cur.append(ch)
        i += 1
    cells.append("".join(cur))
    if cells and cells[0].strip() == "":
        cells = cells[1:]
    if cells and cells[-1].strip() == "":
        cells = cells[:-1]
    return [c.strip() for c in cells]


def is_separator(cells: list[str]) -> bool:
    return bool(cells) and all(re.fullmatch(r":?-{2,}:?", c.replace(" ", "")) for c in cells)


def iter_lines(text: str):
    """Yields (lineno, line, in_code_block)."""
    in_code = False
    for n, line in enumerate(text.splitlines(), 1):
        if line.lstrip().startswith("```"):
            in_code = not in_code
            yield n, line, True
            continue
        yield n, line, in_code


def first_cell_id(cells: list[str]) -> str | None:
    if not cells:
        return None
    c = cells[0].strip().strip("`*").strip()
    return c if REQ_RE.fullmatch(c) else None


# ---------------------------------------------------------------------------- spec parsing

class Definition:
    def __init__(self, rid, doc, line, kind, text):
        self.id, self.doc, self.line, self.kind, self.text = rid, doc, line, kind, text
        self.marker = None


def parse_spec_requirements(spec_files):
    defs = defaultdict(list)       # id -> [Definition]
    refs = defaultdict(set)        # id -> {doc}
    for path in spec_files:
        doc = os.path.basename(path)
        text = open(path, encoding="utf-8").read()
        lines = list(iter_lines(text))
        heading_defs = []  # (Definition, start index)
        for idx, (n, line, code) in enumerate(lines):
            if code:
                for rid in REQ_RE.findall(line):
                    refs[rid].add(doc)
                continue
            stripped = line.strip()
            defined_here = set()
            if stripped.startswith("#"):
                for rid in REQ_RE.findall(stripped):
                    d = Definition(rid, doc, n, "heading", stripped)
                    defs[rid].append(d)
                    heading_defs.append((d, idx))
                    defined_here.add(rid)
            elif stripped.startswith("|"):
                cells = split_row(stripped)
                rid = first_cell_id(cells)
                if rid:
                    d = Definition(rid, doc, n, "table", stripped)
                    m = MARKER_RE.search(stripped)
                    d.marker = m.group(1) if m else None
                    defs[rid].append(d)
                    defined_here.add(rid)
            for rid in REQ_RE.findall(line):
                if rid not in defined_here:
                    refs[rid].add(doc)
        # Markers of heading definitions: anywhere in the section.
        for d, start in heading_defs:
            section = [lines[start][1]]
            for n, line, code in lines[start + 1:]:
                if not code and line.lstrip().startswith("#"):
                    break
                section.append(line)
            m = MARKER_RE.search("\n".join(section))
            d.marker = m.group(1) if m else None
    return defs, refs


# ---------------------------------------------------------------------------- tests

def parse_tests(test_files, root):
    """Returns list of (relpath, line, name, [tokens]) where token = (area, [nums], range_end or None)."""
    out = []
    for path in test_files:
        rel = os.path.relpath(path, root)
        text = open(path, encoding="utf-8", errors="replace").read()
        for m in TEST_CASE_RE.finditer(text):
            name = m.group(1)
            line = text.count("\n", 0, m.start()) + 1
            tokens = []
            for t in TEST_TOKEN_RE.finditer(name):
                area, first, slash, rng = t.group(1), t.group(2), t.group(3), t.group(4)
                nums = [int(first)] + [int(x) for x in slash.split("/") if x]
                tokens.append((area, nums, int(rng) if rng else None))
            out.append((rel, line, name, tokens))
    return out


# ---------------------------------------------------------------------------- node tables

class SpecParam:
    def __init__(self, name, type_code, default, doc, line, context=""):
        self.name, self.type_code, self.default, self.doc, self.line = name, type_code, default, doc, line
        self.context = context  # the table cell / paragraph the parameter was read from


def split_param_span(span: str) -> list[str]:
    # "a, b, c: V3, d: I = 30" -> pieces; defaults such as "1,1,1" have no space after the comma.
    return [p.strip() for p in re.split(r",\s+(?=[a-z_][a-z0-9_/]*\s*(?::|,|$))", span) if p.strip()]


def parse_param_piece(piece: str, require_type: bool):
    """'size: V3 = 1,1,1' -> ([names], type_code, default_text|None). None when not a parameter."""
    piece = piece.replace("\\", "").strip()
    m = re.match(r"^([a-z_][a-z0-9_]*(?:/[a-z_][a-z0-9_]*)*)\s*(?::\s*(.*))?$", piece)
    if not m:
        return None
    names = m.group(1).split("/")
    rest = m.group(2)
    if rest is None:
        if require_type:
            return None
        return names, None, None
    type_code, default = rest, None
    if "=" in rest:
        type_code, default = rest.split("=", 1)
        default = default.strip()
    type_code = type_code.strip()
    if type_code.startswith("M{") or type_code.startswith("M"):
        type_code = "M"
    return names, type_code, default


def spans(text: str) -> list[str]:
    return re.findall(r"`([^`]+)`", text)


PAREN_RE = re.compile(r"\([^()]*\)|（[^（）]*）")


def params_from_text(text: str, doc: str, line: int, require_type=False) -> list[SpecParam]:
    """Typed spans (`name: T = d`) count anywhere; bare names (`wrap`, `width, height`) only outside
    parenthesised remarks, where they usually name attributes or other things."""
    out = []
    bare_text = text
    while True:
        stripped = PAREN_RE.sub(" ", bare_text)
        if stripped == bare_text:
            break
        bare_text = stripped
    passes = [(text, True)] if require_type else [(text, True), (bare_text, False)]
    seen = set()
    for src, typed_only in passes:
        for span in spans(src):
            for piece in split_param_span(span):
                parsed = parse_param_piece(piece, typed_only)
                if not parsed:
                    continue
                names, tcode, default = parsed
                if not typed_only and tcode is not None:
                    continue
                for nm in names:
                    if IDENT_RE.match(nm) and nm not in seen:
                        seen.add(nm)
                        out.append(SpecParam(nm, tcode, default, doc, line, text))
    return out


def parse_node_docs(node_files):
    """Returns OrderedDict node -> {"doc","line","params":{name:SpecParam}, "common": bool}."""
    nodes = OrderedDict()

    def add_node(name, doc, line):
        e = nodes.setdefault(name, {"doc": doc, "line": line, "params": OrderedDict(), "uses_common": False})
        return e

    for path in node_files:
        doc = os.path.basename(path)
        text = open(path, encoding="utf-8").read()
        lines = list(iter_lines(text))
        common = []          # SpecParam list declared by a "共通" line
        doc_uses_marker = False
        doc_nodes = []
        section_node = None  # node named in the current "### ... `node`" heading
        header = None        # header cells of the current table
        i = 0
        while i < len(lines):
            n, line, code = lines[i]
            stripped = line.strip()
            if code:
                header = None
                i += 1
                continue
            if stripped.startswith("#"):
                header = None
                names = [s for s in spans(stripped) if NODE_RE.match(s)]
                section_node = names[0] if names else None
                if section_node:
                    add_node(section_node, doc, n)
                    doc_nodes.append(section_node)
                i += 1
                continue
            if not stripped.startswith("|"):
                header = None
                if re.search(r"共通パラメータ|全ノード共通", stripped):
                    common.extend(params_from_text(stripped, doc, n, require_type=True))
                if section_node and re.match(r"^パラメータ\s*[:：]", stripped):
                    # Paragraph of parameters: this line and the following non-blank lines.
                    block = [stripped]
                    j = i + 1
                    while j < len(lines) and lines[j][1].strip() and not lines[j][1].strip().startswith(("-", "#", "|")):
                        block.append(lines[j][1].strip())
                        j += 1
                    for p in params_from_text(" ".join(block), doc, n):
                        nodes[section_node]["params"].setdefault(p.name, p)
                    i = j
                    continue
                i += 1
                continue
            cells = split_row(stripped)
            if header is None:
                header = cells
                i += 1
                continue
            if is_separator(cells):
                i += 1
                continue
            node_col = next((k for k, h in enumerate(header) if "ノード" in h), None)
            param_cols = [k for k, h in enumerate(header) if "パラメータ" in h]
            row_nodes = []
            if node_col is not None and node_col < len(cells):
                row_nodes = [s for s in spans(cells[node_col]) if NODE_RE.match(s)]
            elif section_node and param_cols:
                row_nodes = [section_node]
            if row_nodes and param_cols:
                uses_common = any("共通" in cells[k] for k in param_cols if k < len(cells))
                doc_uses_marker = doc_uses_marker or uses_common
                for nd in row_nodes:
                    e = add_node(nd, doc, n)
                    if nd not in doc_nodes:
                        doc_nodes.append(nd)
                    e["uses_common"] = e["uses_common"] or uses_common
                    for k in param_cols:
                        if k < len(cells):
                            for p in params_from_text(cells[k], doc, n):
                                e["params"].setdefault(p.name, p)
            i += 1
        # Apply the document's common parameters.
        for nd in doc_nodes:
            e = nodes[nd]
            if common and (e["uses_common"] or not doc_uses_marker):
                for p in common:
                    e["params"].setdefault(p.name, p)
    return nodes


def parse_default(text):
    """Spec default text -> python value or None (not comparable)."""
    if text is None:
        return None
    t = text.strip()
    t = re.split(r"\s*[（(]", t)[0].strip() if not t.startswith('"') else t
    if t.startswith('"'):
        m = re.match(r'^"(.*)"', t)
        return ("str", m.group(1)) if m else None
    if t in ("true", "false"):
        return ("bool", t == "true")
    if re.fullmatch(r"-?\d+(?:\.\d+)?(?:,-?\d+(?:\.\d+)?)*", t):
        vals = [float(x) for x in t.split(",")]
        return ("num", vals)
    if IDENT_RE.match(t):
        return ("word", t)
    if t.startswith("$"):
        return ("expr", t)
    return None


def compare_default(spec_default, reg_param, row_text=""):
    """Returns None when equal or not comparable, else a description of the difference.
    A registry default expression (e.g. $FSTART) matches when the spec text names that expression."""
    if spec_default is None:
        return None
    pv = parse_default(spec_default)
    rd = reg_param.get("default")
    rtype = reg_param.get("type")
    if rtype in ("ramp", "color_ramp"):
        return None
    if isinstance(rd, dict) and "expr" in rd:
        if pv and pv[0] == "expr" and pv[1].replace(" ", "") == rd["expr"].replace(" ", ""):
            return None
        if rd["expr"] in row_text:
            return None
        return f"spec default {spec_default!r}, registry default expression {rd['expr']!r}"
    if pv is None:
        return None
    kind, val = pv
    if kind == "num":
        regs = rd if isinstance(rd, list) else [rd]
        try:
            regs = [float(x) for x in regs]
        except (TypeError, ValueError):
            return f"spec default {spec_default!r}, registry default {json.dumps(rd)}"
        if len(val) == 1 and len(regs) > 1:
            val = val * len(regs)
        if len(val) != len(regs) or any(abs(a - b) > 1e-6 * max(1.0, abs(b)) for a, b in zip(val, regs)):
            return f"spec default {spec_default!r}, registry default {json.dumps(rd)}"
        return None
    if kind == "bool":
        return None if rd == val else f"spec default {spec_default!r}, registry default {json.dumps(rd)}"
    if kind in ("str", "word"):
        if isinstance(rd, str):
            return None if rd == val else f"spec default {spec_default!r}, registry default {json.dumps(rd)}"
        return None
    return None


def check_nodes(spec_nodes, registry, errors, warnings, summary):
    reg = {t["type"]: t for t in registry["types"]}
    summary["registry_nodes"] = len(reg)
    summary["spec_nodes"] = len(spec_nodes)
    per_doc = defaultdict(lambda: {"nodes": 0, "params": 0, "missing_params": 0, "extra_params": 0, "default_diffs": 0, "type_diffs": 0})
    for name, e in spec_nodes.items():
        d = per_doc[e["doc"]]
        d["nodes"] += 1
        if name not in reg:
            errors.append(f"node: {name} is specified in {e['doc']}:{e['line']} but is not registered")
            continue
        rparams = {p["name"]: p for p in reg[name]["params"]}
        for pname, sp in e["params"].items():
            d["params"] += 1
            if pname not in rparams:
                d["missing_params"] += 1
                errors.append(f"param: {name}.{pname} is specified in {sp.doc}:{sp.line} but the node has no such parameter "
                              f"(registry: {', '.join(rparams) or '-'})")
                continue
            rp = rparams[pname]
            if sp.type_code:
                want = "menu" if sp.type_code == "M" else TYPE_MAP.get(sp.type_code)
                if want and want != rp["type"]:
                    d["type_diffs"] += 1
                    warnings.append(("type", f"{name}.{pname}: spec type {sp.type_code} ({sp.doc}:{sp.line}), registry type {rp['type']}"))
            diff = compare_default(sp.default, rp, sp.context)
            if diff:
                d["default_diffs"] += 1
                warnings.append(("default", f"{name}.{pname}: {diff} ({sp.doc}:{sp.line})"))
        extra = [p for p in rparams if p not in e["params"]]
        if extra:
            d["extra_params"] += len(extra)
            warnings.append(("extra", f"{name}: parameters not in the spec ({e['doc']}): {', '.join(extra)}"))
    for name in sorted(reg):
        if name not in spec_nodes:
            errors.append(f"node: {name} is registered but no node table in docs/spec/06-10 specifies it")
    summary["per_doc"] = dict(per_doc)


# ---------------------------------------------------------------------------- main

def main(argv=None):
    ap = argparse.ArgumentParser(description="Spec / test / registry traceability check for VFXTool.")
    ap.add_argument("--check", action="store_true", help="verify only; do not write docs/spec/traceability.md")
    ap.add_argument("--cli", help="path of vfxtool-cli (default: <root>/build/vfxtool-cli)")
    ap.add_argument("--no-nodes", action="store_true", help="skip the node registry comparison")
    ap.add_argument("--root", help="project root (default: the parent of tools/)")
    ap.add_argument("-v", "--verbose", action="store_true", help="print every warning")
    args = ap.parse_args(argv)

    root = os.path.abspath(args.root or os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
    spec_dir = os.path.join(root, "docs", "spec")
    spec_files = sorted(p for p in glob.glob(os.path.join(spec_dir, "*.md")) if os.path.basename(p) != GENERATED)
    test_files = sorted(glob.glob(os.path.join(root, "tests", "**", "*.cpp"), recursive=True))

    errors, warnings = [], []
    defs, refs = parse_spec_requirements(spec_files)
    tests = parse_tests(test_files, root)

    # --- coverage
    by_area = defaultdict(set)
    for rid in defs:
        _, area, num = rid.split("-")
        by_area[area].add(int(num))
    coverage = defaultdict(list)  # id -> [(file, line, name, how)]
    undefined_in_tests = defaultdict(list)
    for rel, line, name, tokens in tests:
        for area, nums, rng in tokens:
            if rng is not None:
                lo, hi = nums[0], rng
                for end in (lo, hi):
                    rid = f"REQ-{area}-{end:03d}"
                    if rid not in defs:
                        undefined_in_tests[rid].append(f"{rel}:{line}")
                for num in sorted(by_area.get(area, ())):
                    if lo <= num <= hi:
                        coverage[f"REQ-{area}-{num:03d}"].append((rel, line, name, "range"))
            else:
                for num in nums:
                    rid = f"REQ-{area}-{num:03d}"
                    if rid in defs:
                        coverage[rid].append((rel, line, name, "direct"))
                    else:
                        undefined_in_tests[rid].append(f"{rel}:{line}")
    for rid, where in sorted(undefined_in_tests.items()):
        errors.append(f"undefined: {rid} is used by tests ({', '.join(sorted(set(where))[:4])}) but no spec defines it")
    for rid, ds in sorted(defs.items()):
        if len(ds) > 1:
            errors.append(f"duplicate: {rid} is defined {len(ds)} times: " + ", ".join(f"{d.doc}:{d.line}" for d in ds))
    untested_ok = {}
    for rid, ds in sorted(defs.items()):
        direct = [c for c in coverage.get(rid, []) if c[3] == "direct"]
        if direct or coverage.get(rid):
            continue
        marker = next((d.marker for d in ds if d.marker), None)
        if marker:
            untested_ok[rid] = marker
        else:
            errors.append(f"untested: {rid} ({ds[0].doc}:{ds[0].line}) has no test and no verification marker (検証: selftest|手動|間接)")
    for rid, docs in sorted(refs.items()):
        if rid not in defs and rid not in undefined_in_tests:
            warnings.append(("reference", f"{rid} is mentioned in {', '.join(sorted(docs))} but defined nowhere"))

    # --- node conformance
    summary = {}
    node_files = [p for p in spec_files if NODE_DOC_RE.match(os.path.basename(p))]
    spec_nodes = parse_node_docs(node_files)
    registry = None
    if not args.no_nodes:
        cli = args.cli or os.path.join(root, "build", "vfxtool-cli")
        try:
            out = subprocess.run([cli, "nodes", "--json"], capture_output=True, text=True, timeout=120, check=True).stdout
            registry = json.loads(out)
        except (OSError, subprocess.SubprocessError, ValueError) as e:
            errors.append(f"registry: cannot run '{cli} nodes --json' ({e}); pass --cli PATH or --no-nodes")
        if registry:
            check_nodes(spec_nodes, registry, errors, warnings, summary)

    # --- report
    n_defined = len(defs)
    n_direct = sum(1 for rid in defs if any(c[3] == "direct" for c in coverage.get(rid, [])))
    n_range_only = sum(1 for rid in defs if coverage.get(rid) and not any(c[3] == "direct" for c in coverage[rid]))
    by_kind = defaultdict(int)
    for kind, _ in warnings:
        by_kind[kind] += 1

    print(f"trace: {len(spec_files)} spec documents, {n_defined} requirements defined, {len(tests)} test cases in {len(test_files)} files")
    print(f"trace: {n_direct} requirements with a named test, {n_range_only} covered only by a range test, "
          f"{len(untested_ok)} verified otherwise ({', '.join(f'{k}: {v}' for k, v in sorted(_count(untested_ok).items())) or '-'})")
    if registry:
        print(f"trace: nodes: {summary['spec_nodes']} specified, {summary['registry_nodes']} registered")
    elif args.no_nodes:
        print("trace: nodes: registry comparison skipped (--no-nodes)")
    if warnings:
        print(f"trace: {len(warnings)} warnings ({', '.join(f'{k}: {v}' for k, v in sorted(by_kind.items()))})")
        if args.verbose:
            for kind, w in warnings:
                print(f"  warning [{kind}] {w}")
        else:
            for kind, w in warnings:
                if kind != "extra":
                    print(f"  warning [{kind}] {w}")
            if by_kind.get("extra"):
                print(f"  ({by_kind['extra']} nodes have parameters that the spec does not list; -v lists them)")
    if errors:
        print(f"trace: {len(errors)} ERRORS")
        for e in errors:
            print(f"  error {e}")
    else:
        print("trace: OK (no errors)")

    if not args.check:
        write_matrix(os.path.join(spec_dir, GENERATED), defs, coverage, untested_ok, errors, warnings, summary, registry, tests, n_direct, n_range_only)
        print(f"trace: wrote {os.path.relpath(os.path.join(spec_dir, GENERATED), root)}")
    return 1 if errors else 0


def _count(d):
    c = defaultdict(int)
    for v in d.values():
        c[v] += 1
    return c


def _area_order(rid):
    _, area, num = rid.split("-")
    order = ["DATA", "NOISE", "IO", "PARAM", "GRAPH", "EVAL", "EXPR", "GEO", "IMG", "UTIL", "SIM", "VOL", "RENDER", "EXPORT",
             "SESSION", "MCP", "GUI", "NFR", "MESHIO", "SUBNET", "ASSET", "LOOP", "RBD", "GPU", "FX", "LIQUID",
             "VDB", "RIB", "DECAL", "TOON", "FLOW", "FXVOL", "TL", "IMP"]
    return (order.index(area) if area in order else len(order), area, int(num))


def write_matrix(path, defs, coverage, untested_ok, errors, warnings, summary, registry, tests, n_direct, n_range_only):
    L = []
    L.append("# トレーサビリティ・マトリクス（自動生成）")
    L.append("")
    L.append("> このファイルは `python3 tools/trace.py` が生成する。手で編集しないこと。規則は [13-testing.md](13-testing.md) §5。")
    L.append("")
    L.append("## 集計")
    L.append("")
    L.append("| 項目 | 値 |")
    L.append("|---|---|")
    L.append(f"| 定義された要求 | {len(defs)} |")
    L.append(f"| 名前付きテストあり | {n_direct} |")
    L.append(f"| 範囲テスト（`REQ-X-NNN..MMM`）のみ | {n_range_only} |")
    for k, v in sorted(_count(untested_ok).items()):
        L.append(f"| 検証: {k} | {v} |")
    L.append(f"| テストケース数 | {len(tests)} |")
    L.append(f"| エラー | {len(errors)} |")
    L.append(f"| 警告 | {len(warnings)} |")
    L.append("")
    L.append("## 要求 → 仕様 → テスト")
    L.append("")
    L.append("| 要求 | 定義 | 検証 | テスト |")
    L.append("|---|---|---|---|")
    for rid in sorted(defs, key=_area_order):
        d = defs[rid][0]
        cov = coverage.get(rid, [])
        direct = [c for c in cov if c[3] == "direct"]
        ranged = [c for c in cov if c[3] == "range"]
        if direct:
            how = "テスト"
        elif ranged:
            how = "範囲テスト"
        elif rid in untested_ok:
            how = f"検証: {untested_ok[rid]}"
        else:
            how = "**未検証**"
        files = OrderedDict()
        for rel, line, name, kind in direct + ranged:
            files.setdefault(rel, []).append(line)
        cells = "<br>".join(f"`{rel}`:{','.join(str(x) for x in sorted(set(lines)))}" for rel, lines in files.items()) or "–"
        L.append(f"| {rid} | [{d.doc}]({d.doc}) | {how} | {cells} |")
    L.append("")
    L.append("## ノード仕様とレジストリの一致")
    L.append("")
    if registry:
        L.append(f"仕様のノード表に記載: {summary['spec_nodes']} 種、レジストリ（`vfxtool-cli nodes --json`）: {summary['registry_nodes']} 種。")
        L.append("")
        L.append("| 文書 | ノード | 記載パラメータ | 実装に無い | 仕様に無い（追加） | 型の差 | 既定値の差 |")
        L.append("|---|---|---|---|---|---|---|")
        for doc, d in sorted(summary["per_doc"].items()):
            L.append(f"| {doc} | {d['nodes']} | {d['params']} | {d['missing_params']} | {d['extra_params']} | {d['type_diffs']} | {d['default_diffs']} |")
    else:
        L.append("（レジストリ比較は実行されていない）")
    L.append("")
    L.append("## エラー")
    L.append("")
    if errors:
        for e in errors:
            L.append(f"- {e}")
    else:
        L.append("なし。")
    L.append("")
    L.append("## 警告")
    L.append("")
    if warnings:
        for kind, w in warnings:
            L.append(f"- [{kind}] {w}")
    else:
        L.append("なし。")
    L.append("")
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(L))


if __name__ == "__main__":
    sys.exit(main())
