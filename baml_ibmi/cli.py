"""Command-line interface for baml_ibmi."""

from __future__ import annotations

import argparse
import sys
from pathlib import Path
from typing import List, Optional

from .ast_types import TypeNode
from .parser import BamlParseError, BamlParser
from .rpg_gen import RpgGenerator
from .schema_ir import SchemaAnalyzer


def _load_and_analyze(src_path: Path):
    parser = BamlParser()
    prog = parser.parse_path(src_path)
    analyzer = SchemaAnalyzer(prog)
    diags = analyzer.analyze()
    return prog, analyzer, diags


def cmd_check(args: argparse.Namespace) -> int:
    try:
        prog, analyzer, diags = _load_and_analyze(Path(args.input))
    except BamlParseError as e:
        print(f"ERROR: {e}", file=sys.stderr)
        return 1

    for d in diags:
        loc = f" [{d.context}]" if d.context else ""
        print(f"{d.level}{loc}: {d.message}", file=sys.stderr if d.level == "ERROR" else sys.stdout)

    if any(d.level == "ERROR" for d in diags):
        return 1

    print(f"OK: {len(prog.enums)} enum(s), {len(prog.classes)} class(es), "
          f"{len(prog.unions)} union(s), {len(prog.functions)} function(s)")
    for comp in analyzer.ordered_composites:
        print(f"  DCL-DS {comp.name}_t: {analyzer.ds_sizes[comp.name]:,} bytes")
    return 0


def cmd_generate(args: argparse.Namespace) -> int:
    try:
        prog, analyzer, diags = _load_and_analyze(Path(args.input))
    except BamlParseError as e:
        print(f"ERROR: {e}", file=sys.stderr)
        return 1

    for d in diags:
        loc = f" [{d.context}]" if d.context else ""
        print(f"{d.level}{loc}: {d.message}", file=sys.stderr if d.level == "ERROR" else sys.stdout)

    if any(d.level == "ERROR" for d in diags):
        return 1

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    gen = RpgGenerator(prog, analyzer, prefix=args.prefix)
    files = gen.generate()

    rt_hdr_path = out_dir / files.runtime_header_filename
    hdr_path = out_dir / files.header_filename
    mod_path = out_dir / files.module_filename
    rt_hdr_path.write_text(files.runtime_header_source, encoding="utf-8")
    hdr_path.write_text(files.header_source, encoding="utf-8")
    mod_path.write_text(files.module_source, encoding="utf-8")

    print(f"Generated {rt_hdr_path}")
    print(f"Generated {hdr_path}")
    print(f"Generated {mod_path}")
    return 0


def cmd_schemas(args: argparse.Namespace) -> int:
    try:
        prog, analyzer, diags = _load_and_analyze(Path(args.input))
    except BamlParseError as e:
        print(f"ERROR: {e}", file=sys.stderr)
        return 1

    if any(d.level == "ERROR" for d in diags):
        for d in diags:
            if d.level == "ERROR":
                print(f"ERROR [{d.context}]: {d.message}", file=sys.stderr)
        return 1

    for comp in analyzer.ordered_composites:
        s = analyzer.build_baml1_schema(TypeNode(kind="ref", ref_name=comp.name))
        print(f"{comp.name}: {s}")
    for fn in prog.functions:
        s = analyzer.build_baml1_schema(fn.return_type)
        print(f"fn {fn.name}: {s}")
    return 0


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(
        prog="baml_ibmi",
        description="Compile .baml schemas & functions to native IBM i ILE RPG + BAMLRT bindings.",
    )
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_chk = sub.add_parser("check", help="Validate .baml files against IBM i RPG/ILE constraints")
    p_chk.add_argument("input", help=".baml file or baml_src directory")
    p_chk.set_defaults(func=cmd_check)

    p_gen = sub.add_parser("generate", help="Generate *_h.rpgleinc and *.rpgle ILE module")
    p_gen.add_argument("input", help=".baml file or baml_src directory")
    p_gen.add_argument("-o", "--out-dir", default="baml_gen", help="Output directory")
    p_gen.add_argument("--prefix", default="baml", help="Filename/symbol prefix (default: baml)")
    p_gen.set_defaults(func=cmd_generate)

    p_sc = sub.add_parser("schemas", help="Print encoded BAML1 schema descriptors")
    p_sc.add_argument("input", help=".baml file or baml_src directory")
    p_sc.set_defaults(func=cmd_schemas)

    ns = ap.parse_args(argv)
    return ns.func(ns)
