#!/usr/bin/env python3
"""Regenerates the parts of the documentation that are derived from the built tool (Python 3, stdlib only).

Generated regions are delimited by HTML comments, so they survive Markdown rendering:

    <!-- gen:NAME:begin -->            block region (whole lines between the two markers)
    ...
    <!-- gen:NAME:end -->

    <!-- gen:NAME -->VALUE<!-- /gen:NAME -->      inline region (a number inside a sentence or table cell)

Regions known to this script:

    commands      docs/spec/11-mcp.md   one table per command (vfxtool-cli commands --json + MCP tools/list annotations)
    recipes       README.md             the recipe list (vfxtool-cli call list_recipes)
    node_count    any document          number of registered node types (vfxtool-cli nodes --json)
    command_count any document          number of commands / MCP tools
    recipe_count  any document          number of recipes

Every *.md file under docs/ plus README.md is scanned; a marker with an unknown name is an error.

Usage:
  python3 tools/gen_docs.py [--cli PATH]            rewrite stale regions in place
  python3 tools/gen_docs.py --check [--cli PATH]    exit 1 (with a diff summary) when a region is stale
  options: --root DIR (project root, default: parent of tools/)
"""

from __future__ import annotations

import argparse
import difflib
import glob
import json
import os
import re
import subprocess
import sys

BLOCK_RE = re.compile(r"(<!-- gen:([a-z_]+):begin -->\n)(.*?)(<!-- gen:\2:end -->)", re.S)
INLINE_RE = re.compile(r"(<!-- gen:([a-z_]+) -->)(.*?)(<!-- /gen:\2 -->)")
ANY_MARKER_RE = re.compile(r"<!-- /?gen:([a-z_]+)(?::(?:begin|end))? -->")


def run(cli, *args, stdin=None):
    try:
        return subprocess.run([cli, *args], input=stdin, capture_output=True, text=True, timeout=300, check=True).stdout
    except (OSError, subprocess.SubprocessError) as e:
        sys.exit(f"gen_docs: cannot run '{cli} {' '.join(args)}': {e}")


def collect(cli):
    nodes = json.loads(run(cli, "nodes", "--json"))
    commands = json.loads(run(cli, "commands", "--json"))
    recipes = json.loads(run(cli, "call", "list_recipes"))["recipes"]
    reqs = [{"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": "2025-11-25"}},
            {"jsonrpc": "2.0", "id": 2, "method": "tools/list"}]
    out = run(cli, "mcp", "--stdio", stdin="".join(json.dumps(r) + "\n" for r in reqs))
    annotations = {}
    for line in out.splitlines():
        msg = json.loads(line)
        if msg.get("id") == 2:
            annotations = {t["name"]: t.get("annotations", {}) for t in msg["result"]["tools"]}
    if not annotations:
        sys.exit("gen_docs: the MCP server returned no tools/list result")
    return {"nodes": nodes, "commands": commands, "recipes": recipes, "annotations": annotations}


def cell(text):
    return str(text).replace("|", "\\|").replace("\n", " ")


def schema_type(s):
    if "enum" in s:
        return " \\| ".join(f"`{e}`" for e in s["enum"])
    t = s.get("type")
    if isinstance(t, list):
        t = " / ".join(t)
    if t == "array" and isinstance(s.get("items"), dict):
        return f"array<{schema_type(s['items'])}>"
    if t is None and ("oneOf" in s or "anyOf" in s):
        return " / ".join(schema_type(x) for x in s.get("oneOf", s.get("anyOf")))
    return t or "any"


def gen_commands(data):
    lines = []
    for c in data["commands"]:
        a = data["annotations"].get(c["name"], {})
        flags = ["読み取り専用" if a.get("readOnlyHint", c.get("readOnly")) else "変更あり"]
        if a.get("destructiveHint"):
            flags.append("破壊的")
        if a.get("idempotentHint"):
            flags.append("冪等")
        lines.append(f"#### `{c['name']}` — {c['title']}")
        lines.append("")
        lines.append(f"{'・'.join(flags)}。{c['description']}")
        lines.append("")
        props = c["inputSchema"].get("properties", {})
        required = set(c["inputSchema"].get("required", []))
        if props:
            lines.append("| 引数 | 型 | 必須 | 説明 |")
            lines.append("|---|---|---|---|")
            for k, s in props.items():
                d = cell(s.get("description", ""))
                if "default" in s:
                    d += f"（既定 `{json.dumps(s['default'])}`）"
                lines.append(f"| `{k}` | {schema_type(s)} | {'必須' if k in required else ''} | {d} |")
        else:
            lines.append("引数なし。")
        lines.append("")
    return "\n".join(lines) + "\n"


def gen_recipes(data):
    rs = data["recipes"]
    lines = [f"`vfxtool-cli call list_recipes` の出力から `tools/gen_docs.py` が生成した一覧（{len(rs)} 件）。"
             "適用は GUI の Recipes メニュー、`apply_recipe`、または `vfxtool --recipe <name>`。説明はレシピに書かれた英語の原文の 1 文目。",
             "", "| name | タイトル | カテゴリ | 内容 |", "|---|---|---|---|"]
    for r in rs:
        first = re.split(r"(?<=\.)\s", r.get("description", ""), maxsplit=1)[0]
        lines.append(f"| `{r['name']}` | {cell(r.get('title', ''))} | {cell(r.get('category', ''))} | {cell(first)} |")
    return "\n".join(lines) + "\n"


BLOCKS = {"commands": gen_commands, "recipes": gen_recipes}
INLINES = {
    "node_count": lambda d: str(d["nodes"]["count"]),
    "command_count": lambda d: str(len(d["commands"])),
    "recipe_count": lambda d: str(len(d["recipes"])),
}


def process(text, data, path, problems):
    for m in ANY_MARKER_RE.finditer(text):
        if m.group(1) not in BLOCKS and m.group(1) not in INLINES:
            problems.append(f"{path}: unknown generated region '{m.group(1)}'")
    stale = []

    def block(m):
        name = m.group(2)
        if name not in BLOCKS:
            return m.group(0)
        new = BLOCKS[name](data)
        if new != m.group(3):
            stale.append((name, m.group(3), new))
        return m.group(1) + new + m.group(4)

    def inline(m):
        name = m.group(2)
        if name not in INLINES:
            return m.group(0)
        new = INLINES[name](data)
        if new != m.group(3):
            stale.append((name, m.group(3), new))
        return m.group(1) + new + m.group(4)

    out = INLINE_RE.sub(inline, BLOCK_RE.sub(block, text))
    return out, stale


def main(argv=None):
    ap = argparse.ArgumentParser(description="Regenerate CLI-derived regions of the VFXTool documentation.")
    ap.add_argument("--check", action="store_true", help="only report stale regions (exit 1 if any)")
    ap.add_argument("--cli", help="path of vfxtool-cli (default: <root>/build/vfxtool-cli)")
    ap.add_argument("--root", help="project root (default: the parent of tools/)")
    args = ap.parse_args(argv)
    root = os.path.abspath(args.root or os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
    cli = args.cli or os.path.join(root, "build", "vfxtool-cli")
    data = collect(cli)

    files = sorted(glob.glob(os.path.join(root, "docs", "**", "*.md"), recursive=True)) + [os.path.join(root, "README.md")]
    problems, total_regions, total_stale = [], 0, 0
    for path in files:
        if not os.path.isfile(path):
            continue
        rel = os.path.relpath(path, root)
        text = open(path, encoding="utf-8").read()
        regions = len(BLOCK_RE.findall(text)) + len(INLINE_RE.findall(text))
        if not regions:
            continue
        total_regions += regions
        new, stale = process(text, data, rel, problems)
        for name, old, fresh in stale:
            total_stale += 1
            diff = list(difflib.unified_diff(old.splitlines(), fresh.splitlines(), lineterm="", n=0))
            added = sum(1 for l in diff if l.startswith("+") and not l.startswith("+++"))
            removed = sum(1 for l in diff if l.startswith("-") and not l.startswith("---"))
            print(f"gen_docs: {rel}: region '{name}' is stale (+{added} -{removed} lines)")
            for l in [l for l in diff if not l.startswith(("---", "+++", "@@"))][:6]:
                print("    " + (l if len(l) <= 160 else l[:157] + "..."))
        if stale and not args.check:
            with open(path, "w", encoding="utf-8") as f:
                f.write(new)
            print(f"gen_docs: rewrote {rel}")
    for p in problems:
        print("gen_docs: error " + p)
    print(f"gen_docs: {total_regions} generated regions, {total_stale} stale "
          f"({data['nodes']['count']} node types, {len(data['commands'])} commands, {len(data['recipes'])} recipes)")
    if problems:
        return 1
    if args.check and total_stale:
        print("gen_docs: run 'python3 tools/gen_docs.py --cli <vfxtool-cli>' to update")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
