"""Recursive-descent parser for a strict IBM i subset of .baml files."""

from __future__ import annotations

import copy
import re
import textwrap
from pathlib import Path
from typing import Dict, List, Optional, Set, Tuple

from .ast_types import (
    BamlProgram,
    ClassDef,
    ClientDef,
    Diagnostic,
    EnumDef,
    EnumVariant,
    FieldConstraints,
    FieldDef,
    FunctionDef,
    ParamDef,
    TypeNode,
    UnionArmDef,
    UnionDef,
)

# Bare parameter names still collide if used at statement start (or `num_` countprefix)
RPG_PARAM_RESERVED = {
    "in", "other", "select", "read", "write", "delete", "update", "out",
    "eval", "for", "dow", "dou", "if", "else", "elseif", "endif", "return",
    "leave", "iter", "clear", "reset", "open", "close", "chain", "callp",
}


def sanitize_subf_ident(name: str) -> str:
    """
    With `dcl-subf <name> ...;` on IBM i 7.5, RPG opcodes like `select` or `in`
    are completely legal qualified subfield names (and work with DATA-INTO!).
    Only sanitize characters invalid in RPG identifiers or colliding with countprefix `num_`.
    """
    clean = re.sub(r"[^A-Za-z0-9_]", "_", name)
    if not clean or clean[0].isdigit():
        clean = "f_" + clean
    if clean.lower().startswith("num_"):
        clean = "f_" + clean
    return clean


def sanitize_param_ident(name: str) -> str:
    """Sanitize procedure parameter names so they never collide with RPG opcodes or __baml_* locals."""
    clean = re.sub(r"[^A-Za-z0-9_]", "_", name)
    if not clean or clean[0].isdigit():
        clean = "p_" + clean
    if clean.lower() in RPG_PARAM_RESERVED or clean.lower().startswith("baml_l_"):
        clean = "p_" + clean
    return clean


def to_snake(name: str) -> str:
    s1 = re.sub(r"(.)([A-Z][a-z]+)", r"\1_\2", name)
    return re.sub(r"([a-z0-9])([A-Z])", r"\1_\2", s1).lower()


class BamlParseError(Exception):
    pass


class _Lexer:
    def __init__(self, src: str, filename: str = "<baml>") -> None:
        self.src = src
        self.n = len(src)
        self.pos = 0
        self.filename = filename

    def _line_col(self, pos: Optional[int] = None) -> Tuple[int, int]:
        p = self.pos if pos is None else pos
        line = self.src.count("\n", 0, p) + 1
        last_nl = self.src.rfind("\n", 0, p)
        col = p + 1 if last_nl < 0 else p - last_nl
        return line, col

    def err(self, msg: str) -> BamlParseError:
        ln, col = self._line_col()
        return BamlParseError(f"{self.filename}:{ln}:{col}: {msg}")

    def skip_ws(self, stop_at_newline: bool = False) -> Optional[str]:
        doc_lines: List[str] = []
        while self.pos < self.n:
            c = self.src[self.pos]
            if c in (" ", "\t", "\r"):
                self.pos += 1
            elif c == "\n":
                if stop_at_newline:
                    break
                self.pos += 1
            elif self.src.startswith("///", self.pos):
                end = self.src.find("\n", self.pos)
                if end < 0:
                    end = self.n
                doc_lines.append(self.src[self.pos + 3 : end].strip())
                self.pos = end
            elif self.src.startswith("//", self.pos):
                end = self.src.find("\n", self.pos)
                self.pos = self.n if end < 0 else end
            elif self.src.startswith("/*", self.pos):
                end = self.src.find("*/", self.pos + 2)
                if end < 0:
                    raise self.err("Unterminated /* comment")
                self.pos = end + 2
            else:
                break
        return "\n".join(doc_lines) if doc_lines else None

    def peek_char(self) -> str:
        return self.src[self.pos] if self.pos < self.n else ""

    def match_char(self, ch: str) -> bool:
        self.skip_ws()
        if self.pos < self.n and self.src[self.pos] == ch:
            self.pos += 1
            return True
        return False

    def expect_char(self, ch: str) -> None:
        self.skip_ws()
        if self.pos >= self.n or self.src[self.pos] != ch:
            raise self.err(f"Expected '{ch}'")
        self.pos += 1

    def read_ident(self) -> str:
        self.skip_ws()
        start = self.pos
        while self.pos < self.n:
            c = self.src[self.pos]
            if ("A" <= c <= "Z") or ("a" <= c <= "z") or ("0" <= c <= "9") or c in ("_", "-"):
                self.pos += 1
            else:
                break
        if self.pos == start:
            raise self.err("Expected ASCII identifier")
        return self.src[start : self.pos]

    def read_string(self) -> str:
        self.skip_ws()
        if self.pos < self.n and self.src[self.pos] == "#":
            hashes = 0
            p = self.pos
            while p < self.n and self.src[p] == "#":
                hashes += 1
                p += 1
            if p < self.n and self.src[p] == '"':
                close_delim = '"' + ("#" * hashes)
                p += 1
                end = self.src.find(close_delim, p)
                if end < 0:
                    raise self.err(f"Unterminated raw string ({'#' * hashes}\"...)")
                raw = self.src[p:end]
                self.pos = end + len(close_delim)
                if "\n" in raw:
                    lines = raw.split("\n")
                    if lines and lines[0].strip() == "":
                        lines = lines[1:]
                    if lines and lines[-1].strip() == "":
                        lines = lines[:-1]
                    raw = textwrap.dedent("\n".join(lines))
                return raw

        if self.pos >= self.n or self.src[self.pos] != '"':
            raise self.err('Expected string literal ("..." or #"..."#)')
        self.pos += 1
        out: List[str] = []
        while self.pos < self.n:
            c = self.src[self.pos]
            self.pos += 1
            if c == '"':
                return "".join(out)
            if c == "\\" and self.pos < self.n:
                esc = self.src[self.pos]
                self.pos += 1
                escapes = {"n": "\n", "r": "\r", "t": "\t", '"': '"', "\\": "\\"}
                out.append(escapes.get(esc, esc))
            else:
                out.append(c)
        raise self.err("Unterminated string literal")

    def read_balanced_parens(self) -> str:
        self.expect_char("(")
        depth = 1
        start = self.pos
        while self.pos < self.n and depth > 0:
            c = self.src[self.pos]
            if c == '"':
                self._skip_quoted_in_place()
                continue
            if c == "(":
                depth += 1
            elif c == ")":
                depth -= 1
                if depth == 0:
                    inner = self.src[start : self.pos]
                    self.pos += 1
                    return inner
            self.pos += 1
        raise self.err("Unterminated '(' in attribute")

    def _skip_quoted_in_place(self) -> None:
        self.pos += 1
        while self.pos < self.n:
            c = self.src[self.pos]
            self.pos += 1
            if c == "\\":
                self.pos += 1
            elif c == '"':
                return


class BamlParser:
    def __init__(self) -> None:
        self.program = BamlProgram()
        self._type_aliases: Dict[str, TypeNode] = {}
        self._anon_union_seq = 0

    def parse_path(self, path: Path) -> BamlProgram:
        if path.is_dir():
            files = sorted(path.rglob("*.baml"))
            if not files:
                raise BamlParseError(f"No .baml files found in {path}")
            for f in files:
                self.parse_source(f.read_text(encoding="utf-8"), str(f))
        else:
            self.parse_source(path.read_text(encoding="utf-8"), str(path))
        self.finalize()
        return self.program

    def parse_source(self, src: str, filename: str = "<baml>") -> BamlProgram:
        lx = _Lexer(src, filename)
        while True:
            doc = lx.skip_ws()
            if lx.pos >= lx.n:
                break
            kw = lx.read_ident()
            if kw == "enum":
                self.program.enums.append(self._parse_enum(lx, doc))
            elif kw == "class":
                self.program.classes.append(self._parse_class(lx, doc))
            elif kw == "type":
                name = lx.read_ident()
                lx.expect_char("=")
                tn = self._parse_type_expr(lx)
                if tn.kind == "union":
                    self.program.unions.append(self._make_union_def(name, tn.union_arms))
                else:
                    self._type_aliases[name] = tn
            elif kw == "client":
                self.program.clients.append(self._parse_client(lx))
            elif kw == "function":
                self.program.functions.append(self._parse_function(lx))
            elif kw == "template_string":
                tname = lx.read_ident()
                self.program.diagnostics.append(
                    Diagnostic(
                        "ERROR",
                        f"`template_string {tname}` is not supported in the IBM i BAML subset",
                        tname,
                    )
                )
                # Skip params and raw string body cleanly
                lx.skip_ws()
                if lx.peek_char() == "(":
                    lx.read_balanced_parens()
                lx.skip_ws()
                if lx.peek_char() in ("#", '"'):
                    lx.read_string()
            elif kw in ("generator", "test", "retry_policy"):
                self._skip_top_block(lx)
            else:
                raise lx.err(f"Unexpected top-level keyword '{kw}'")
        return self.program

    def finalize(self) -> None:
        self._finalize_unions()

    def _skip_top_block(self, lx: _Lexer) -> None:
        """Skip generator / test / retry_policy blocks cleanly (comment & raw-string aware)."""
        while lx.pos < lx.n:
            lx.skip_ws()
            if lx.pos >= lx.n:
                return
            if lx.src[lx.pos] == "{":
                break
            if lx.src[lx.pos] in ("#", '"'):
                lx.read_string()
            else:
                lx.pos += 1
        if lx.pos >= lx.n:
            return
        lx.expect_char("{")
        depth = 1
        while lx.pos < lx.n and depth > 0:
            lx.skip_ws()
            if lx.pos >= lx.n:
                break
            c = lx.src[lx.pos]
            if c == '"' or (c == "#" and lx.pos + 1 < lx.n and lx.src[lx.pos + 1] in ("#", '"')):
                lx.read_string()
                continue
            if c == "{":
                depth += 1
            elif c == "}":
                depth -= 1
            lx.pos += 1

    def _parse_field_attrs(self, lx: _Lexer) -> List[Tuple[str, str]]:
        """Parse single-`@` field/variant attributes; NEVER consume block-level `@@` attributes!"""
        attrs: List[Tuple[str, str]] = []
        while True:
            lx.skip_ws(stop_at_newline=True)
            if lx.pos < lx.n and lx.src[lx.pos] == "@" and not lx.src.startswith("@@", lx.pos):
                pass
            else:
                saved = lx.pos
                lx.skip_ws(stop_at_newline=False)
                if not (lx.pos < lx.n and lx.src[lx.pos] == "@" and not lx.src.startswith("@@", lx.pos)):
                    lx.pos = saved
                    break
            lx.pos += 1  # consume single '@'
            aname_parts = [lx.read_ident()]
            while lx.pos < lx.n and lx.src[lx.pos] == ".":
                lx.pos += 1
                aname_parts.append(lx.read_ident())
            aname = ".".join(aname_parts)
            lx.skip_ws(stop_at_newline=True)
            arg = ""
            if lx.pos < lx.n and lx.src[lx.pos] == "(":
                arg = lx.read_balanced_parens().strip()
            attrs.append((aname, arg))
        return attrs

    def _parse_block_attr(self, lx: _Lexer) -> Tuple[str, str]:
        """Consume a single `@@attr(...)` class/enum-level attribute."""
        lx.expect_char("@")
        lx.expect_char("@")
        aname_parts = [lx.read_ident()]
        while lx.pos < lx.n and lx.src[lx.pos] == ".":
            lx.pos += 1
            aname_parts.append(lx.read_ident())
        aname = ".".join(aname_parts)
        lx.skip_ws(stop_at_newline=True)
        arg = ""
        if lx.pos < lx.n and lx.src[lx.pos] == "(":
            arg = lx.read_balanced_parens().strip()
        return aname, arg

    @staticmethod
    def _unquote_arg(arg: str) -> str:
        s = arg.strip()
        if len(s) >= 2 and s[0] == '"' and s[-1] == '"':
            return s[1:-1]
        return s

    def _parse_enum(self, lx: _Lexer, doc: Optional[str]) -> EnumDef:
        name = lx.read_ident()
        lx.expect_char("{")
        variants: List[EnumVariant] = []
        while True:
            vdoc = lx.skip_ws()
            if lx.match_char("}"):
                break
            if lx.src.startswith("@@", lx.pos):
                aname, _ = self._parse_block_attr(lx)
                if aname in ("dynamic", "alias"):
                    self.program.diagnostics.append(
                        Diagnostic("WARN", f"Enum-level `@@{aname}` on '{name}' is ignored on IBM i", name)
                    )
                continue
            vname = lx.read_ident()
            attrs = self._parse_field_attrs(lx)
            aliases: List[str] = []
            desc = vdoc
            for aname, aarg in attrs:
                if aname == "alias":
                    aliases.append(self._unquote_arg(aarg))
                elif aname == "description":
                    desc = self._unquote_arg(aarg)
                elif aname == "skip":
                    self.program.diagnostics.append(
                        Diagnostic("ERROR", f"`@skip` on enum variant '{name}.{vname}' is not supported", f"{name}.{vname}")
                    )
            variants.append(EnumVariant(name=vname, aliases=aliases, description=desc))
            lx.match_char(",")
        return EnumDef(name=name, variants=variants, description=doc)

    def _parse_type_atom(self, lx: _Lexer) -> TypeNode:
        lx.skip_ws(stop_at_newline=True)
        if lx.match_char("("):
            inner = self._parse_type_expr(lx)
            lx.expect_char(")")
            node = inner
        else:
            tname = lx.read_ident()
            if tname == "map":
                raise lx.err("`map<K, V>` is not supported in the IBM i RPG BAML subset")
            if tname in ("image", "audio", "pdf", "video"):
                raise lx.err(f"Media type `{tname}` is not supported in the IBM i RPG BAML subset")
            if tname == "string":
                node = TypeNode(kind="str")
            elif tname == "int":
                node = TypeNode(kind="int")
            elif tname == "float":
                node = TypeNode(kind="float")
            elif tname in ("bool", "boolean"):
                node = TypeNode(kind="bool")
            elif tname == "decimal":
                prec, scale = 15, 2
                if lx.pos < lx.n and lx.src[lx.pos] == "(":
                    raw = lx.read_balanced_parens()
                    parts = [p.strip() for p in re.split(r"[,:]", raw) if p.strip()]
                    if len(parts) == 2:
                        prec, scale = int(parts[0]), int(parts[1])
                node = TypeNode(kind="decimal", packed_prec=prec, packed_scale=scale)
            else:
                node = TypeNode(kind="ref", ref_name=tname)

        while True:
            lx.skip_ws(stop_at_newline=True)
            if lx.src.startswith("[]", lx.pos):
                lx.pos += 2
                node = TypeNode(kind="arr", inner=node)
            elif lx.pos < lx.n and lx.src[lx.pos] == "?":
                lx.pos += 1
                if node.kind != "opt":
                    node = TypeNode(kind="opt", inner=node)
            else:
                break
        return node

    def _parse_type_expr(self, lx: _Lexer) -> TypeNode:
        arms = [self._parse_type_atom(lx)]
        while True:
            # Support both inline `A | B` and multi-line `A\n  | B` unions!
            saved = lx.pos
            lx.skip_ws(stop_at_newline=False)
            if lx.pos < lx.n and lx.src[lx.pos] == "|":
                lx.pos += 1
                lx.skip_ws(stop_at_newline=False)
                arms.append(self._parse_type_atom(lx))
            else:
                lx.pos = saved
                break
        if len(arms) == 1:
            return arms[0]
        non_null = [a for a in arms if not (a.kind == "ref" and a.ref_name == "null")]
        has_null = len(non_null) < len(arms)
        if len(non_null) == 1 and has_null:
            inner = non_null[0]
            return inner if inner.kind == "opt" else TypeNode(kind="opt", inner=inner)
        u = TypeNode(kind="union", union_arms=non_null)
        return TypeNode(kind="opt", inner=u) if has_null else u

    def _apply_field_attrs(
        self, tn: TypeNode, attrs: List[Tuple[str, str]], ctx: str
    ) -> Tuple[List[str], Optional[str], FieldConstraints]:
        aliases: List[str] = []
        desc: Optional[str] = None
        constraints = FieldConstraints()

        leaf = tn
        arr_node: Optional[TypeNode] = None
        while leaf.kind in ("opt", "arr"):
            if leaf.kind == "arr" and arr_node is None:
                arr_node = leaf
            assert leaf.inner is not None
            leaf = leaf.inner

        for aname, aarg in attrs:
            if aname == "alias":
                aliases.append(self._unquote_arg(aarg))
            elif aname == "description":
                desc = self._unquote_arg(aarg)
            elif aname == "ibmi.packed":
                parts = [int(x.strip()) for x in re.split(r"[,:]", aarg) if x.strip()]
                if len(parts) == 2:
                    leaf.kind = "decimal"
                    leaf.packed_prec, leaf.packed_scale = parts[0], parts[1]
            elif aname == "ibmi.varchar":
                leaf.varchar_len = int(aarg.strip())
                leaf.explicit_varchar = True
            elif aname == "ibmi.int":
                leaf.int_digits = int(aarg.strip())
            elif aname == "ibmi.dim":
                if arr_node is not None:
                    arr_node.dim = int(aarg.strip())
            elif aname == "ibmi.min":
                constraints.min_val = float(aarg.strip())
                constraints.min_exclusive = False
            elif aname == "ibmi.max":
                constraints.max_val = float(aarg.strip())
                constraints.max_exclusive = False
            elif aname == "ibmi.nonempty":
                constraints.nonempty = True
            elif aname == "assert":
                self._extract_jinja_constraint(aarg, constraints, ctx)
            elif aname == "check":
                self.program.diagnostics.append(
                    Diagnostic(
                        "ERROR",
                        f"`@check` (non-fatal Checked<T>) is not supported on IBM i; use `@assert` for hard validation",
                        ctx,
                    )
                )
            elif aname == "skip":
                self.program.diagnostics.append(
                    Diagnostic("ERROR", f"`@skip` is not supported on IBM i", ctx)
                )

        return aliases, desc, constraints

    def _extract_jinja_constraint(self, raw_arg: str, out: FieldConstraints, ctx: str) -> None:
        """
        Strictly parse supported @assert({{ ... }}) expressions.
        Rejects unsupported expressions (e.g. `or`, `this != 0`, arbitrary Jinja)
        with an ERROR diagnostic so users never get false confidence!
        """
        m = re.search(r"\{\{(.*?)\}\}", raw_arg, re.S)
        if not m:
            self.program.diagnostics.append(
                Diagnostic("ERROR", f"Unsupported @assert syntax (expected {{{{ ... }}}}): {raw_arg}", ctx)
            )
            return
        body = m.group(1).strip()
        if re.search(r"\bor\b|\bnot\b|\bif\b", body):
            self.program.diagnostics.append(
                Diagnostic("ERROR", f"Unsupported compound/boolean @assert expression: `{body}`", ctx)
            )
            return

        clauses = [c.strip() for c in re.split(r"\band\b", body) if c.strip()]
        if not clauses:
            self.program.diagnostics.append(Diagnostic("ERROR", f"Empty @assert expression", ctx))
            return

        for cl in clauses:
            m_ge = re.fullmatch(r"this\s*>=\s*(-?\d+(?:\.\d+)?)", cl)
            m_gt = re.fullmatch(r"this\s*>\s*(-?\d+(?:\.\d+)?)", cl)
            m_le = re.fullmatch(r"this\s*<=\s*(-?\d+(?:\.\d+)?)", cl)
            m_lt = re.fullmatch(r"this\s*<\s*(-?\d+(?:\.\d+)?)", cl)
            m_ne = (
                re.fullmatch(r"this\s*\|\s*length\s*>\s*0", cl)
                or re.fullmatch(r"len\(\s*this\s*\)\s*>\s*0", cl)
                or re.fullmatch(r'this\s*!=\s*""', cl)
                or re.fullmatch(r"this\s*!=\s*''", cl)
            )
            if m_ge:
                out.min_val = float(m_ge.group(1))
                out.min_exclusive = False
            elif m_gt:
                out.min_val = float(m_gt.group(1))
                out.min_exclusive = True
            elif m_le:
                out.max_val = float(m_le.group(1))
                out.max_exclusive = False
            elif m_lt:
                out.max_val = float(m_lt.group(1))
                out.max_exclusive = True
            elif m_ne:
                out.nonempty = True
            else:
                self.program.diagnostics.append(
                    Diagnostic(
                        "ERROR",
                        f"Unsupported @assert clause `{cl}` (IBM i supports numeric >=, >, <=, < and nonempty checks)",
                        ctx,
                    )
                )

    def _parse_class(self, lx: _Lexer, doc: Optional[str]) -> ClassDef:
        name = lx.read_ident()
        lx.expect_char("{")
        fields: List[FieldDef] = []
        while True:
            fdoc = lx.skip_ws()
            if lx.match_char("}"):
                break
            if lx.src.startswith("@@", lx.pos):
                aname, _ = self._parse_block_attr(lx)
                if aname in ("assert", "check"):
                    self.program.diagnostics.append(
                        Diagnostic("ERROR", f"Class-level `@@{aname}` on '{name}' is not supported on IBM i", name)
                    )
                continue
            fname = lx.read_ident()
            ftype = self._parse_type_expr(lx)
            attrs = self._parse_field_attrs(lx)
            ctx = f"{name}.{fname}"
            aliases, adesc, constraints = self._apply_field_attrs(ftype, attrs, ctx)
            rpg_name = sanitize_subf_ident(fname)
            if rpg_name != fname and fname not in aliases:
                aliases.insert(0, fname)
            fields.append(
                FieldDef(
                    name=fname,
                    rpg_name=rpg_name,
                    type_node=ftype,
                    aliases=aliases,
                    description=adesc or fdoc,
                    constraints=constraints,
                )
            )
            lx.match_char(",")
        return ClassDef(name=name, fields=fields, description=doc)

    def _parse_client(self, lx: _Lexer) -> ClientDef:
        if lx.match_char("<"):
            _ = lx.read_ident()
            lx.expect_char(">")
        name = lx.read_ident()
        lx.expect_char("{")
        provider = "openai"
        model = "gpt-4o-mini"
        base_url = ""
        max_tokens = 1024

        while not lx.match_char("}"):
            key = lx.read_ident()
            if key == "provider":
                lx.skip_ws(stop_at_newline=True)
                raw_p = lx.read_string() if lx.peek_char() == '"' else lx.read_ident()
                lp = raw_p.lower()
                if lp in ("anthropic",):
                    provider = "anthropic"
                elif lp in ("ollama",):
                    provider = "ollama"
                elif lp in ("openai", "openai-generic"):
                    provider = "openai"
                else:
                    provider = raw_p  # preserve raw so SchemaAnalyzer rejects cleanly
            elif key == "options":
                lx.expect_char("{")
                while not lx.match_char("}"):
                    okey = lx.read_ident()
                    lx.skip_ws(stop_at_newline=True)
                    if okey == "model":
                        model = lx.read_string() if lx.peek_char() == '"' else lx.read_ident()
                    elif okey == "base_url":
                        base_url = lx.read_string() if lx.peek_char() == '"' else lx.read_ident()
                    elif okey == "max_tokens":
                        tok = lx.read_ident()
                        if tok.isdigit():
                            max_tokens = int(tok)
                    else:
                        if lx.peek_char() in ('"', "#"):
                            lx.read_string()
                        elif lx.peek_char() == "{":
                            self._skip_top_block(lx)
                        else:
                            end = lx.src.find("\n", lx.pos)
                            lx.pos = lx.n if end < 0 else end
            else:
                if lx.peek_char() in ('"', "#"):
                    lx.read_string()
                elif lx.peek_char() == "{":
                    self._skip_top_block(lx)
                else:
                    lx.read_ident()

        if not base_url:
            if provider == "anthropic":
                base_url = "https://api.anthropic.com/v1/messages"
            elif provider == "ollama":
                base_url = "http://localhost:11434/api/generate"
            elif provider == "openai":
                base_url = "https://api.openai.com/v1/chat/completions"

        return ClientDef(
            name=name,
            provider=provider,
            model=model,
            base_url=base_url,
            max_tokens=max_tokens,
        )

    def _parse_function(self, lx: _Lexer) -> FunctionDef:
        name = lx.read_ident()
        lx.expect_char("(")
        params: List[ParamDef] = []
        while not lx.match_char(")"):
            pname = lx.read_ident()
            lx.expect_char(":")
            ptype = self._parse_type_expr(lx)
            attrs = self._parse_field_attrs(lx)
            self._apply_field_attrs(ptype, attrs, f"{name}({pname})")
            params.append(
                ParamDef(name=pname, rpg_name=sanitize_param_ident(pname), type_node=ptype)
            )
            lx.match_char(",")

        lx.expect_char("-")
        lx.expect_char(">")
        ret_type = self._parse_type_expr(lx)
        ret_attrs = self._parse_field_attrs(lx)
        self._apply_field_attrs(ret_type, ret_attrs, f"{name}->return")

        lx.expect_char("{")
        client_name = "DefaultClient"
        prompt_tmpl = ""
        while not lx.match_char("}"):
            fkw = lx.read_ident()
            if fkw == "client":
                lx.skip_ws(stop_at_newline=True)
                client_name = lx.read_string() if lx.peek_char() == '"' else lx.read_ident()
            elif fkw == "prompt":
                prompt_tmpl = lx.read_string()
            else:
                if lx.peek_char() in ('"', "#"):
                    lx.read_string()
                else:
                    lx.read_ident()

        return FunctionDef(
            name=name,
            params=params,
            return_type=ret_type,
            client_name=client_name,
            prompt_template=prompt_tmpl,
        )

    def _make_union_def(self, uname: str, arms: List[TypeNode]) -> UnionDef:
        uarms: List[UnionArmDef] = []
        for idx, arm in enumerate(arms):
            if arm.kind == "ref" and arm.ref_name:
                tag = arm.ref_name
                rfield = sanitize_subf_ident(to_snake(tag))
            else:
                tag = f"{arm.kind}_{idx + 1}"
                rfield = sanitize_subf_ident(f"arm_{tag}")
            uarms.append(UnionArmDef(rpg_field=rfield, tag_name=tag, type_node=arm))
        return UnionDef(name=uname, disc_field="kind", arms=uarms)

    def _merge_sizing_overrides(self, target: TypeNode, src_override: TypeNode) -> TypeNode:
        """Preserve @ibmi.* attributes placed on a field referencing a type alias."""
        out = copy.deepcopy(target)
        if src_override.explicit_varchar:
            out.varchar_len = src_override.varchar_len
            out.explicit_varchar = True
        if src_override.kind == "decimal":
            out.kind = "decimal"
            out.packed_prec = src_override.packed_prec
            out.packed_scale = src_override.packed_scale
        return out

    def _lift_type(self, tn: TypeNode, hint: str, seen_aliases: Optional[Set[str]] = None) -> TypeNode:
        if seen_aliases is None:
            seen_aliases = set()
        if tn.kind == "ref" and tn.ref_name in self._type_aliases:
            aname = tn.ref_name
            if aname in seen_aliases:
                self.program.diagnostics.append(
                    Diagnostic("ERROR", f"Recursive type alias cycle involving '{aname}'", aname)
                )
                return tn
            merged = self._merge_sizing_overrides(self._type_aliases[aname], tn)
            return self._lift_type(merged, hint, seen_aliases | {aname})
        if tn.kind == "opt" and tn.inner is not None:
            tn.inner = self._lift_type(tn.inner, hint, seen_aliases)
            return tn
        if tn.kind == "arr" and tn.inner is not None:
            tn.inner = self._lift_type(tn.inner, hint, seen_aliases)
            return tn
        if tn.kind == "union":
            lifted_arms = [
                self._lift_type(a, f"{hint}_Arm{i+1}", seen_aliases)
                for i, a in enumerate(tn.union_arms)
            ]
            self._anon_union_seq += 1
            uname = f"{hint}_U{self._anon_union_seq}"
            self.program.unions.append(self._make_union_def(uname, lifted_arms))
            return TypeNode(kind="ref", ref_name=uname)
        return tn

    def _finalize_unions(self) -> None:
        for u in self.program.unions:
            for arm in u.arms:
                arm.type_node = self._lift_type(arm.type_node, f"{u.name}_{arm.rpg_field}")
        for c in self.program.classes:
            for f in c.fields:
                f.type_node = self._lift_type(f.type_node, f"{c.name}_{f.name}")
        for fn in self.program.functions:
            for p in fn.params:
                p.type_node = self._lift_type(p.type_node, f"{fn.name}_{p.name}")
            fn.return_type = self._lift_type(fn.return_type, f"{fn.name}_Res")
