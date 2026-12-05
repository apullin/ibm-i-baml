"""IBM i static analyzer, topological sorter, DS size calculator, and BAML1 encoder."""

from __future__ import annotations

import re
from typing import Dict, List, Set, Tuple, Union

from .ast_types import (
    BamlProgram,
    ClassDef,
    Diagnostic,
    EnumDef,
    FunctionDef,
    TypeNode,
    UnionDef,
)

RPG_MAX_DS_BYTES = 16_773_104
RPG_WARN_DS_BYTES = 524_288
SUPPORTED_PROVIDERS = {"openai", "anthropic", "ollama"}

CompositeDef = Union[ClassDef, UnionDef]


def pct_encode_token(s: str) -> str:
    """Percent-encode anything outside [A-Za-z0-9_-] so BAML1 strings stay EBCDIC-invariant."""
    out: List[str] = []
    for b in s.encode("utf-8"):
        ch = chr(b)
        if ("A" <= ch <= "Z") or ("a" <= ch <= "z") or ("0" <= ch <= "9") or ch in ("_", "-"):
            out.append(ch)
        else:
            out.append(f"%{b:02X}")
    return "".join(out)


class SchemaAnalyzer:
    def __init__(self, prog: BamlProgram) -> None:
        self.prog = prog
        self.enums: Dict[str, EnumDef] = {e.name: e for e in prog.enums}
        self.classes: Dict[str, ClassDef] = {c.name: c for c in prog.classes}
        self.unions: Dict[str, UnionDef] = {u.name: u for u in prog.unions}
        self.clients = {c.name: c for c in prog.clients}
        self.ordered_composites: List[CompositeDef] = []
        self.ds_sizes: Dict[str, int] = {}

    def analyze(self) -> List[Diagnostic]:
        diags = self.prog.diagnostics

        # 0. Check case-insensitive name collisions across types, enums, functions, clients
        self._check_name_collisions(diags)

        # 1. Validate clients (reject unsupported providers instead of silent OpenAI fallback!)
        for cl in self.prog.clients:
            if cl.provider not in SUPPORTED_PROVIDERS:
                diags.append(
                    Diagnostic(
                        "ERROR",
                        f"Client '{cl.name}' uses unsupported provider '{cl.provider}' "
                        f"(supported: {', '.join(sorted(SUPPORTED_PROVIDERS))})",
                        cl.name,
                    )
                )

        # 2. Check all type references, RPG lowering constraints, and numeric parameters
        for e in self.prog.enums:
            if not e.variants:
                diags.append(Diagnostic("ERROR", f"Enum '{e.name}' has no variants", e.name))

        for c in self.prog.classes:
            if not c.fields:
                diags.append(Diagnostic("ERROR", f"Class '{c.name}' has no fields", c.name))
            for f in c.fields:
                self._check_type(f.type_node, f"{c.name}.{f.name}", diags)

        for u in self.prog.unions:
            seen_arm_ci: Set[str] = {u.disc_field.lower()}
            for arm in u.arms:
                if arm.rpg_field.lower() in seen_arm_ci:
                    diags.append(
                        Diagnostic(
                            "ERROR",
                            f"Union '{u.name}' arm '{arm.rpg_field}' collides case-insensitively with discriminator or another arm",
                            u.name,
                        )
                    )
                seen_arm_ci.add(arm.rpg_field.lower())
                if arm.type_node.kind in ("arr", "opt"):
                    diags.append(
                        Diagnostic(
                            "ERROR",
                            f"Union '{u.name}' arm '{arm.tag_name}' cannot be an array or optional in flat RPG DCL-DS; wrap in a class",
                            f"{u.name}.{arm.rpg_field}",
                        )
                    )
                self._check_type(arm.type_node, f"{u.name}.{arm.rpg_field}", diags)

        for fn in self.prog.functions:
            self._check_function(fn, diags)

        if any(d.level == "ERROR" for d in diags):
            return diags

        # 3. Cycle detection & topological sort of classes + unions
        visiting: List[str] = []
        visited: Set[str] = set()

        def visit(name: str) -> None:
            if name in visited:
                return
            if name in visiting:
                cycle = " -> ".join(visiting[visiting.index(name) :] + [name])
                diags.append(
                    Diagnostic(
                        "ERROR",
                        f"Recursive type cycle ({cycle}) cannot be lowered to a flat IBM i RPG DCL-DS",
                        name,
                    )
                )
                return
            visiting.append(name)
            if name in self.classes:
                cdef = self.classes[name]
                for f in cdef.fields:
                    for dep in self._collect_composite_refs(f.type_node):
                        visit(dep)
                self.ordered_composites.append(cdef)
            elif name in self.unions:
                udef = self.unions[name]
                for arm in udef.arms:
                    for dep in self._collect_composite_refs(arm.type_node):
                        visit(dep)
                self.ordered_composites.append(udef)
            visiting.pop()
            visited.add(name)

        for c in self.prog.classes:
            visit(c.name)
        for u in self.prog.unions:
            visit(u.name)

        if any(d.level == "ERROR" for d in diags):
            return diags

        # 4. Compute exact IBM i RPG DCL-DS byte footprint
        for comp in self.ordered_composites:
            sz = self._compute_composite_bytes(comp)
            self.ds_sizes[comp.name] = sz
            if sz > RPG_MAX_DS_BYTES:
                diags.append(
                    Diagnostic(
                        "ERROR",
                        f"DCL-DS '{comp.name}_t' requires {sz:,} bytes, exceeding IBM i's "
                        f"16,773,104-byte single-level storage limit (reduce @ibmi.dim or @ibmi.varchar)",
                        comp.name,
                    )
                )
            elif sz > RPG_WARN_DS_BYTES:
                diags.append(
                    Diagnostic(
                        "WARN",
                        f"DCL-DS '{comp.name}_t' is {sz:,} bytes (>512 KB); consider smaller "
                        f"@ibmi.dim / @ibmi.varchar bounds for stack safety",
                        comp.name,
                    )
                )

        return diags

    def _check_name_collisions(self, diags: List[Diagnostic]) -> None:
        top_types: Set[str] = set()
        for name in [e.name for e in self.prog.enums] + [c.name for c in self.prog.classes] + [u.name for u in self.prog.unions]:
            low = name.lower()
            if low in top_types:
                diags.append(
                    Diagnostic("ERROR", f"Case-insensitive duplicate type name '{name}' (RPG identifiers are case-insensitive)", name)
                )
            top_types.add(low)

        for e in self.prog.enums:
            seen_v: Set[str] = set()
            for v in e.variants:
                low = v.name.lower()
                if low in seen_v:
                    diags.append(Diagnostic("ERROR", f"Case-insensitive duplicate variant '{v.name}' in enum '{e.name}'", e.name))
                seen_v.add(low)

        for c in self.prog.classes:
            seen_f: Set[str] = set()
            for f in c.fields:
                low = f.rpg_name.lower()
                if low in seen_f:
                    diags.append(Diagnostic("ERROR", f"Case-insensitive duplicate field '{f.rpg_name}' in class '{c.name}'", c.name))
                seen_f.add(low)

        seen_fn: Set[str] = set()
        for fn in self.prog.functions:
            low = fn.name.lower()
            if low in seen_fn:
                diags.append(Diagnostic("ERROR", f"Case-insensitive duplicate function name '{fn.name}'", fn.name))
            seen_fn.add(low)

    def _check_function(self, fn: FunctionDef, diags: List[Diagnostic]) -> None:
        if len(fn.params) > 32:
            diags.append(
                Diagnostic("ERROR", f"Function '{fn.name}' has {len(fn.params)} parameters (IBM i BAML max is 32)", fn.name)
            )
        if fn.client_name in self.clients:
            pass
        elif "/" in fn.client_name:
            diags.append(
                Diagnostic(
                    "ERROR",
                    f"Function '{fn.name}' uses shorthand client '{fn.client_name}'; declare an explicit `client<llm>` block instead",
                    fn.name,
                )
            )

        seen_p: Set[str] = set()
        param_names: Set[str] = set()
        for p in fn.params:
            param_names.add(p.name)
            if p.rpg_name.lower() in seen_p:
                diags.append(Diagnostic("ERROR", f"Duplicate parameter name '{p.rpg_name}' in '{fn.name}'", fn.name))
            seen_p.add(p.rpg_name.lower())
            self._check_type(p.type_node, f"{fn.name}({p.name})", diags)
            base_p = p.type_node.inner if (p.type_node.kind == "opt" and p.type_node.inner) else p.type_node
            if base_p.kind == "arr":
                diags.append(
                    Diagnostic("ERROR", f"Array parameter '{p.name}' in '{fn.name}' is not supported; pass formatted text", f"{fn.name}({p.name})")
                )
            elif base_p.kind == "ref" and base_p.ref_name not in self.enums:
                diags.append(
                    Diagnostic("ERROR", f"Class/union parameter '{p.name}' in '{fn.name}' is not yet supported in prompt interpolation", f"{fn.name}({p.name})")
                )

        # Return type constraints
        self._check_type(fn.return_type, f"{fn.name}->return", diags)
        if fn.return_type.kind == "arr":
            diags.append(
                Diagnostic(
                    "ERROR",
                    f"Function '{fn.name}' returns a top-level array; wrap it in a class (e.g. `class Result {{ items T[] }}`) for RPG DATA-INTO",
                    fn.name,
                )
            )
        elif fn.return_type.kind == "opt":
            diags.append(
                Diagnostic(
                    "ERROR",
                    f"Function '{fn.name}' returns an optional root type; wrap optional fields inside a class for RPG DATA-INTO",
                    fn.name,
                )
            )

        # Prompt Jinja subset validation (reject unsupported Jinja instead of sending literally!)
        self._check_prompt_template(fn, param_names, diags)

    def _check_prompt_template(self, fn: FunctionDef, param_names: Set[str], diags: List[Diagnostic]) -> None:
        tmpl = fn.prompt_template
        if "{%" in tmpl:
            diags.append(
                Diagnostic("ERROR", f"Unsupported Jinja block tag `{{% ... %}}` in prompt of '{fn.name}'", fn.name)
            )
        if "{#" in tmpl:
            diags.append(
                Diagnostic("ERROR", f"Unsupported Jinja comment `{{# ... #}}` in prompt of '{fn.name}'", fn.name)
            )
        for m in re.finditer(r"\{\{(.*?)\}\}", tmpl, re.S):
            expr = m.group(1).strip()
            if expr == "ctx.output_format":
                continue
            if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", expr):
                diags.append(
                    Diagnostic(
                        "ERROR",
                        f"Unsupported Jinja expression `{{{{ {expr} }}}}` in prompt of '{fn.name}' "
                        f"(only `{{{{ param }}}}` and `{{{{ ctx.output_format }}}}` are supported)",
                        fn.name,
                    )
                )
            elif expr not in param_names:
                diags.append(
                    Diagnostic(
                        "ERROR",
                        f"Prompt of '{fn.name}' references unknown variable `{{{{ {expr} }}}}`",
                        fn.name,
                    )
                )

    def _collect_composite_refs(self, tn: TypeNode) -> List[str]:
        if tn.kind == "ref" and tn.ref_name:
            if tn.ref_name in self.classes or tn.ref_name in self.unions:
                return [tn.ref_name]
            return []
        if tn.kind in ("opt", "arr") and tn.inner is not None:
            return self._collect_composite_refs(tn.inner)
        return []

    def _check_type(self, tn: TypeNode, ctx: str, diags: List[Diagnostic]) -> None:
        if tn.kind == "int" and tn.int_digits not in (3, 5, 10, 20):
            diags.append(
                Diagnostic("ERROR", f"RPG integer digits must be 3, 5, 10, or 20 (got {tn.int_digits})", ctx)
            )
        elif tn.kind == "decimal":
            if not (1 <= tn.packed_prec <= 63 and 0 <= tn.packed_scale <= tn.packed_prec):
                diags.append(
                    Diagnostic(
                        "ERROR",
                        f"Invalid RPG packed({tn.packed_prec}:{tn.packed_scale}); need 1<=p<=63 and 0<=s<=p",
                        ctx,
                    )
                )
        elif tn.kind == "str":
            if not (1 <= tn.varchar_len <= 32000):
                diags.append(
                    Diagnostic("ERROR", f"IBM i BAML varchar length must be 1..32000 (got {tn.varchar_len})", ctx)
                )
        elif tn.kind == "arr":
            if tn.dim < 1 or tn.dim > 32767:
                diags.append(Diagnostic("ERROR", f"Invalid @ibmi.dim({tn.dim}); need 1..32767", ctx))
            if tn.inner is not None:
                if tn.inner.kind == "arr":
                    diags.append(
                        Diagnostic(
                            "ERROR",
                            "Nested multi-dimensional arrays (T[][]) are not supported in RPG DCL-DS; wrap inner array in a class",
                            ctx,
                        )
                    )
                elif tn.inner.kind == "opt":
                    diags.append(
                        Diagnostic(
                            "ERROR",
                            "Arrays of nullable elements (T?[]) are not supported in RPG DIM arrays (null elements shift indices); wrap in a class with an optional subfield",
                            ctx,
                        )
                    )
                self._check_type(tn.inner, ctx, diags)
        elif tn.kind == "opt" and tn.inner is not None:
            if tn.inner.kind == "arr":
                diags.append(
                    Diagnostic(
                        "ERROR",
                        "Optional array (`T[]?`) is not supported in RPG DCL-DS (use `T[]` with `num_<field> = 0` for empty)",
                        ctx,
                    )
                )
            self._check_type(tn.inner, ctx, diags)
        elif tn.kind == "ref":
            r = tn.ref_name or ""
            if r not in self.enums and r not in self.classes and r not in self.unions:
                diags.append(Diagnostic("ERROR", f"Unknown type reference '{r}'", ctx))

    def _type_bytes(self, tn: TypeNode) -> int:
        if tn.kind == "str":
            return tn.varchar_len + (2 if tn.varchar_len <= 65535 else 4)
        if tn.kind == "int":
            return {3: 1, 5: 2, 10: 4, 20: 8}[tn.int_digits]
        if tn.kind == "float":
            return 8
        if tn.kind == "decimal":
            return (tn.packed_prec // 2) + 1
        if tn.kind == "bool":
            return 1
        if tn.kind == "opt" and tn.inner is not None:
            return 4 + self._type_bytes(tn.inner)
        if tn.kind == "arr" and tn.inner is not None:
            return 4 + tn.dim * self._type_bytes(tn.inner)
        if tn.kind == "ref" and tn.ref_name:
            if tn.ref_name in self.enums:
                edef = self.enums[tn.ref_name]
                max_v = max((len(v.name) for v in edef.variants), default=16)
                return max(max_v, 16) + 2
            return self.ds_sizes.get(tn.ref_name, 0)
        return 0

    def _compute_composite_bytes(self, comp: CompositeDef) -> int:
        if isinstance(comp, ClassDef):
            return sum(self._type_bytes(f.type_node) for f in comp.fields)
        max_tag = max((len(a.tag_name) for a in comp.arms), default=16)
        tag_len = max(max_tag, 32)
        total = tag_len + 2
        for arm in comp.arms:
            total += 4 + self._type_bytes(arm.type_node)
        return total

    # ------------------------------------------------------------------ BAML1 encoder

    def encode_type_expr(self, tn: TypeNode) -> str:
        if tn.kind == "str":
            return f"str({tn.varchar_len})" if tn.varchar_len > 0 else "str"
        if tn.kind == "int":
            return f"int({tn.int_digits})"
        if tn.kind == "float":
            return "flt"
        if tn.kind == "decimal":
            return f"dec({tn.packed_prec}.{tn.packed_scale})"
        if tn.kind == "bool":
            return "bool"
        if tn.kind == "opt" and tn.inner is not None:
            return f"opt({self.encode_type_expr(tn.inner)})"
        if tn.kind == "arr" and tn.inner is not None:
            return f"arr({tn.dim},{self.encode_type_expr(tn.inner)})"
        if tn.kind == "ref" and tn.ref_name:
            return f"ref({pct_encode_token(tn.ref_name)})"
        raise ValueError(f"Unsupported TypeNode kind: {tn.kind}")

    def _collect_reachable_defs(self, root: TypeNode) -> Tuple[List[EnumDef], List[CompositeDef]]:
        seen: Set[str] = set()
        enums_out: List[EnumDef] = []
        comps_out: List[CompositeDef] = []

        def walk(tn: TypeNode) -> None:
            if tn.kind in ("opt", "arr") and tn.inner is not None:
                walk(tn.inner)
            elif tn.kind == "ref" and tn.ref_name and tn.ref_name not in seen:
                name = tn.ref_name
                seen.add(name)
                if name in self.enums:
                    enums_out.append(self.enums[name])
                elif name in self.classes:
                    cdef = self.classes[name]
                    for f in cdef.fields:
                        walk(f.type_node)
                    comps_out.append(cdef)
                elif name in self.unions:
                    udef = self.unions[name]
                    for arm in udef.arms:
                        walk(arm.type_node)
                    comps_out.append(udef)

        walk(root)
        return enums_out, comps_out

    def build_baml1_schema(self, root: TypeNode) -> str:
        enums_used, comps_used = self._collect_reachable_defs(root)
        parts: List[str] = [f"BAML1:root={self.encode_type_expr(root)}"]

        for edef in enums_used:
            vparts: List[str] = []
            for v in edef.variants:
                tok = pct_encode_token(v.name)
                for al in v.aliases:
                    tok += "/" + pct_encode_token(al)
                vparts.append(tok)
            parts.append(f"E:{pct_encode_token(edef.name)}={','.join(vparts)}")

        for comp in comps_used:
            if isinstance(comp, ClassDef):
                fparts: List[str] = []
                for f in comp.fields:
                    ftok = f"{pct_encode_token(f.rpg_name)}:{self.encode_type_expr(f.type_node)}"
                    wire_aliases: List[str] = list(f.aliases)
                    if f.name != f.rpg_name and f.name not in wire_aliases:
                        wire_aliases.insert(0, f.name)
                    for al in wire_aliases:
                        ftok += "/" + pct_encode_token(al)
                    if f.constraints.min_val is not None:
                        v = int(f.constraints.min_val) if f.constraints.min_val.is_integer() else f.constraints.min_val
                        tag = "gt" if f.constraints.min_exclusive else "min"
                        ftok += f"?{tag}={v}"
                    if f.constraints.max_val is not None:
                        v = int(f.constraints.max_val) if f.constraints.max_val.is_integer() else f.constraints.max_val
                        tag = "lt" if f.constraints.max_exclusive else "max"
                        ftok += f"?{tag}={v}"
                    if f.constraints.nonempty:
                        ftok += "?nonempty"
                    fparts.append(ftok)
                parts.append(f"C:{pct_encode_token(comp.name)}={','.join(fparts)}")
            else:
                aparts: List[str] = [pct_encode_token(comp.disc_field)]
                for arm in comp.arms:
                    aparts.append(
                        f"{pct_encode_token(arm.rpg_field)}:"
                        f"{pct_encode_token(arm.tag_name)}:"
                        f"{self.encode_type_expr(arm.type_node)}"
                    )
                parts.append(f"U:{pct_encode_token(comp.name)}={','.join(aparts)}")

        return ";".join(parts)
