"""IBM i 7.5 **FREE ILE RPG code generator for BAML."""

from __future__ import annotations

import re
from dataclasses import dataclass
from typing import Dict, List

from .ast_types import (
    BamlProgram,
    ClassDef,
    ClientDef,
    EnumDef,
    FunctionDef,
    ParamDef,
    TypeNode,
    UnionDef,
)
from .schema_ir import SchemaAnalyzer

# Invariant across Western European / North American EBCDIC CCSIDs
# (37, 273, 277, 278, 280, 284, 285, 297, 500, 871, 1140-1149).
# Note: `<` is intentionally EXCLUDED so literal `<<` in prompts can never collide with `<<...>>` tokens!
_PROMPT_PASSTHROUGH = set(
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"
    " ()+-*/=,.;:_?%&>\"'"
)


def encode_invariant_text(text: str) -> str:
    """Encode arbitrary UTF-8 string into `<<nl>>` / `<<xHH>>` tokens (zero variant chars, zero `<`)."""
    out: List[str] = []
    for ch in text:
        if ch == "\r":
            continue
        if ch == "\n":
            out.append("<<nl>>")
        elif ch in _PROMPT_PASSTHROUGH:
            out.append(ch)
        else:
            for b in ch.encode("utf-8"):
                out.append(f"<<x{b:02X}>>")
    return "".join(out)


def encode_prompt_for_rpg(tmpl: str) -> str:
    """
    Convert a .baml prompt template into collision-free EBCDIC-invariant tokens:
      - `{{ ctx.output_format }}` -> `<<fmt>>`
      - `{{ var }}`               -> `<<var:var>>`  (never collides with `xml`, `nl`, `xab`!)
      - `\\n`                      -> `<<nl>>`
      - `<` and any variant/UTF-8 byte -> `<<xHH>>`
    """
    placeholders: List[str] = []

    def _save_ph(m: re.Match[str]) -> str:
        inner = m.group(1).strip()
        idx = len(placeholders)
        if inner == "ctx.output_format":
            placeholders.append("<<fmt>>")
        else:
            placeholders.append(f"<<var:{inner}>>")
        return f"\x00PH{idx}\x00"

    staged = re.sub(r"\{\{\s*([A-Za-z0-9_.]+)\s*\}\}", _save_ph, tmpl)

    out: List[str] = []
    i = 0
    while i < len(staged):
        if staged[i] == "\x00" and staged.startswith("\x00PH", i):
            end = staged.find("\x00", i + 3)
            idx = int(staged[i + 3 : end])
            out.append(placeholders[idx])
            i = end + 1
            continue
        ch = staged[i]
        if ch == "\r":
            i += 1
            continue
        if ch == "\n":
            out.append("<<nl>>")
        elif ch in _PROMPT_PASSTHROUGH:
            out.append(ch)
        else:
            for b in ch.encode("utf-8"):
                out.append(f"<<x{b:02X}>>")
        i += 1
    return "".join(out)


def format_rpg_string_const(name: str, val: str, chunk_size: int = 64, indent: str = "") -> List[str]:
    """
    Emit a free-form RPG `dcl-c` string constant wrapped cleanly <= 76 cols
    using RPG's `+` literal continuation (skips leading blanks on next line).
    Quote-pair aware: NEVER splits inside an escaped `''` quote pair!
    """
    if len(val.replace("'", "''")) <= chunk_size:
        return [f"{indent}dcl-c {name} '{val.replace(chr(39), chr(39)*2)}';"]

    # Build atomic tokens: every `'` becomes an indivisible `''` token
    atoms: List[str] = ["''" if c == "'" else c for c in val]
    chunks: List[str] = []
    cur: List[str] = []
    cur_len = 0
    for idx, atom in enumerate(atoms):
        next_is_space = (atom == " ")
        # Flush BEFORE this atom if adding it exceeds chunk_size AND it's not a space
        # (since `+` continuation strips leading spaces on the next line, a chunk must never start with ' ')
        if cur and (cur_len + len(atom) > chunk_size) and not next_is_space:
            chunks.append("".join(cur))
            cur = []
            cur_len = 0
        cur.append(atom)
        cur_len += len(atom)
    if cur:
        chunks.append("".join(cur))

    if len(chunks) == 1:
        return [f"{indent}dcl-c {name} '{chunks[0]}';"]

    lines = [f"{indent}dcl-c {name}"]
    for idx, ch in enumerate(chunks):
        if idx == 0:
            lines.append(f"{indent}  '{ch}+")
        elif idx < len(chunks) - 1:
            lines.append(f"{indent}  {ch}+")
        else:
            lines.append(f"{indent}  {ch}';")
    return lines


def _pascal(s: str) -> str:
    parts = [p for p in re.split(r"[^A-Za-z0-9]+", s) if p]
    return "".join(p[:1].upper() + p[1:] for p in parts) or "Baml"


def _has_variant_or_quote(s: str) -> bool:
    return any((c not in _PROMPT_PASSTHROUGH or c == "'") for c in s)


@dataclass
class GeneratedRpgFiles:
    runtime_header_filename: str
    runtime_header_source: str
    header_filename: str
    header_source: str
    module_filename: str
    module_source: str


class RpgGenerator:
    def __init__(self, prog: BamlProgram, analyzer: SchemaAnalyzer, prefix: str = "baml") -> None:
        self.prog = prog
        self.analyzer = analyzer
        self.prefix = prefix
        self.pfx_pascal = _pascal(prefix)
        self.pfx_upper = re.sub(r"[^A-Za-z0-9_]", "_", prefix).upper()
        self.clients: Dict[str, ClientDef] = {c.name: c for c in prog.clients}
        self.enums: Dict[str, EnumDef] = {e.name: e for e in prog.enums}
        self.classes: Dict[str, ClassDef] = {c.name: c for c in prog.classes}
        self.unions: Dict[str, UnionDef] = {u.name: u for u in prog.unions}

    def generate(self) -> GeneratedRpgFiles:
        rt_hdr_name = "bamlrt_h.rpgleinc"
        hdr_name = f"{self.prefix}_h.rpgleinc"
        mod_name = f"{self.prefix}.rpgle"
        return GeneratedRpgFiles(
            runtime_header_filename=rt_hdr_name,
            runtime_header_source=self._gen_runtime_header(),
            header_filename=hdr_name,
            header_source=self._gen_header(rt_hdr_name, hdr_name),
            module_filename=mod_name,
            module_source=self._gen_module(hdr_name),
        )

    def _rpg_scalar_decl(self, tn: TypeNode) -> str:
        if tn.kind == "str":
            return f"varchar({tn.varchar_len}) ccsid(*utf8)"
        if tn.kind == "int":
            return f"int({tn.int_digits})"
        if tn.kind == "float":
            return "float(8)"
        if tn.kind == "decimal":
            return f"packed({tn.packed_prec}:{tn.packed_scale})"
        if tn.kind == "bool":
            return "ind"
        if tn.kind == "ref" and tn.ref_name:
            if tn.ref_name in self.enums:
                edef = self.enums[tn.ref_name]
                max_v = max((len(v.name) for v in edef.variants), default=16)
                vlen = max(max_v, 16)
                return f"varchar({vlen}) ccsid(*utf8)"
            return f"likeds({tn.ref_name}_t)"
        raise ValueError(f"Unexpected scalar/ref TypeNode: {tn}")

    def _emit_field_lines(self, fname: str, tn: TypeNode) -> List[str]:
        """Emit `dcl-subf` lines so BAML names like `select`/`in` compile verbatim without renaming."""
        lines: List[str] = []
        if tn.kind == "opt" and tn.inner is not None:
            lines.append(f"  dcl-subf num_{fname} int(10);")
            lines.extend(self._emit_field_lines(fname, tn.inner))
            return lines
        if tn.kind == "arr" and tn.inner is not None:
            lines.append(f"  dcl-subf num_{fname} int(10);")
            decl = self._rpg_scalar_decl(tn.inner)
            if decl.startswith("likeds("):
                lines.append(f"  dcl-subf {fname} {decl} dim({tn.dim});")
            elif " ccsid(*utf8)" in decl:
                base = decl.replace(" ccsid(*utf8)", "")
                lines.append(f"  dcl-subf {fname} {base} dim({tn.dim}) ccsid(*utf8);")
            else:
                lines.append(f"  dcl-subf {fname} {decl} dim({tn.dim});")
            return lines
        lines.append(f"  dcl-subf {fname} {self._rpg_scalar_decl(tn)};")
        return lines

    def _param_decl(self, tn: TypeNode, is_const: bool = True, is_input_param: bool = False) -> str:
        base_tn = tn.inner if (tn.kind == "opt" and tn.inner) else tn
        if is_input_param and base_tn.kind == "str" and not base_tn.explicit_varchar:
            decl = "varchar(32000) ccsid(*utf8)"
        else:
            decl = self._rpg_scalar_decl(base_tn)
        return f"{decl} const" if is_const else decl

    def _is_ds_or_arr(self, tn: TypeNode) -> bool:
        base = tn.inner if (tn.kind == "opt" and tn.inner) else tn
        if base.kind == "arr":
            return True
        if base.kind == "ref" and base.ref_name:
            return base.ref_name in self.classes or base.ref_name in self.unions
        return False

    def _gen_runtime_header(self) -> str:
        """Shared runtime prototypes in its own include guard so multiple generated modules coexist."""
        L = [
            "**free",
            "/if defined(BAMLRT_H_RPGLEINC)",
            "/eof",
            "/endif",
            "/define BAMLRT_H_RPGLEINC",
            "",
            "// -------------------------------------------------------------------------",
            "// Shared BAMLRT (*SRVPGM) runtime constants and ILE C prototypes",
            "// -------------------------------------------------------------------------",
            "",
            "dcl-c BAML_OK 0;",
            "dcl-c BAML_ERR_NOMEM 1;",
            "dcl-c BAML_ERR_SCHEMA 2;",
            "dcl-c BAML_ERR_NO_CONTENT 3;",
            "dcl-c BAML_ERR_PARSE 4;",
            "dcl-c BAML_ERR_MISSING_FIELD 5;",
            "dcl-c BAML_ERR_TYPE_COERCE 6;",
            "dcl-c BAML_ERR_OVERFLOW 7;",
            "dcl-c BAML_ERR_ENUM_MATCH 8;",
            "dcl-c BAML_ERR_ASSERT 9;",
            "dcl-c BAML_ERR_UNION_MATCH 10;",
            "dcl-c BAML_ERR_TRANSPORT 11;",
            "dcl-c BAML_ERR_TRUNCATED 12;",
            "dcl-c BAML_ERR_PROVIDER 13;",
            "",
            "dcl-pr Baml_Dtainto extproc('BAML_DTAINTO');",
            "  dcl-parm parm pointer value;",
            "end-pr;",
            "",
            "dcl-pr Baml_Render int(10) extproc('BAML_RENDER');",
            "  dcl-parm tmpl varchar(32000) ccsid(*utf8) const;",
            "  dcl-parm schema varchar(32000) ccsid(*utf8) const;",
            "  dcl-parm nvars int(10) value;",
            "  dcl-parm varNames pointer value;",
            "  dcl-parm varVals pointer value;",
            "  dcl-parm outPrompt varchar(32000) ccsid(*utf8);",
            "end-pr;",
            "",
            "dcl-pr Baml_HttpReq int(10) extproc('BAML_HTTPREQ');",
            "  dcl-parm provider varchar(256) ccsid(*utf8) const;",
            "  dcl-parm model varchar(256) ccsid(*utf8) const;",
            "  dcl-parm prompt varchar(32000) ccsid(*utf8) const;",
            "  dcl-parm maxTokens int(10) value;",
            "  dcl-parm outJson varchar(32000) ccsid(*utf8);",
            "end-pr;",
            "",
            "dcl-pr Baml_Unwrap int(10) extproc('BAML_UNWRAP');",
            "  dcl-parm provider varchar(256) ccsid(*utf8) const;",
            "  dcl-parm httpBody varchar(32000) ccsid(*utf8) const;",
            "  dcl-parm outContent varchar(32000) ccsid(*utf8);",
            "end-pr;",
            "",
            "dcl-pr Baml_ToJson int(10) extproc('BAML_TOJSON');",
            "  dcl-parm rawInput varchar(32000) ccsid(*utf8) const;",
            "  dcl-parm schema varchar(32000) ccsid(*utf8) const;",
            "  dcl-parm outJson varchar(32000) ccsid(*utf8);",
            "end-pr;",
            "",
            "dcl-pr Baml_LastErr int(10) extproc('BAML_LASTERR');",
            "  dcl-parm outPath varchar(256) ccsid(*utf8);",
            "  dcl-parm outMsg varchar(256) ccsid(*utf8);",
            "end-pr;",
            "",
        ]
        return "\n".join(L) + "\n"

    def _gen_header(self, rt_hdr_name: str, hdr_name: str) -> str:
        guard = re.sub(r"[^A-Za-z0-9_]", "_", hdr_name).upper()
        L: List[str] = [
            "**free",
            f"/if defined({guard})",
            "/eof",
            "/endif",
            f"/define {guard}",
            "",
            "// -------------------------------------------------------------------------",
            f"// Generated by baml_ibmi (prefix: {self.prefix}) - Native ILE RPG bindings",
            "// Uses only EBCDIC-invariant ASCII across Western Latin CCSIDs (37/273/500+).",
            "// -------------------------------------------------------------------------",
            "",
            f"/include '{rt_hdr_name}'",
            "",
            "// Pluggable HTTP / replay transport registration",
            f"dcl-pr {self.pfx_pascal}_SetTransport;",
            "  dcl-parm fnPtr pointer(*proc) value;",
            "end-pr;",
            "",
        ]

        if self.prog.enums:
            L.append("// --- BAML Enum Constants ---")
            for edef in self.prog.enums:
                epfx = edef.name.upper()
                for v in edef.variants:
                    cname = f"{epfx}_{re.sub(r'[^A-Za-z0-9_]', '_', v.name).upper()}"
                    L.append(f"dcl-c {cname} '{v.name}';")
                L.append("")

        if self.analyzer.ordered_composites:
            L.append("// --- BAML Data Structure Templates ---")
            for comp in self.analyzer.ordered_composites:
                sz = self.analyzer.ds_sizes.get(comp.name, 0)
                L.append(f"// {comp.name}_t: {sz} bytes")
                L.append(f"dcl-ds {comp.name}_t qualified template;")
                if isinstance(comp, ClassDef):
                    for f in comp.fields:
                        L.extend(self._emit_field_lines(f.rpg_name, f.type_node))
                else:
                    max_tag = max((len(a.tag_name) for a in comp.arms), default=16)
                    tag_len = max(max_tag, 32)
                    L.append(f"  dcl-subf {comp.disc_field} varchar({tag_len}) ccsid(*utf8);")
                    for arm in comp.arms:
                        L.append(f"  dcl-subf num_{arm.rpg_field} int(10);")
                        L.append(f"  dcl-subf {arm.rpg_field} {self._rpg_scalar_decl(arm.type_node)};")
                L.append("end-ds;")
                L.append("")

        L.append("// --- BAML1 Schema Descriptors ---")
        for comp in self.analyzer.ordered_composites:
            s_str = self.analyzer.build_baml1_schema(TypeNode(kind="ref", ref_name=comp.name))
            cname = f"{self.pfx_upper}_SCHEMA_{comp.name.upper()}"
            L.extend(format_rpg_string_const(cname, s_str))
            L.append("")

        for fn in self.prog.functions:
            s_str = self.analyzer.build_baml1_schema(fn.return_type)
            cname = f"{self.pfx_upper}_FN_SCHEMA_{fn.name.upper()}"
            L.extend(format_rpg_string_const(cname, s_str))
            L.append("")

        if self.prog.functions:
            L.append("// --- Generated BAML Function Prototypes ---")
            for fn in self.prog.functions:
                ret_decl = self._param_decl(fn.return_type, is_const=False)
                fn_sym = f"{self.pfx_pascal}_{fn.name}"

                L.append(f"dcl-pr {fn_sym}_Prompt int(10);")
                for p in fn.params:
                    L.append(f"  dcl-parm {p.rpg_name} {self._param_decl(p.type_node, True, True)};")
                L.append("  dcl-parm baml_outPrompt varchar(32000) ccsid(*utf8);")
                L.append("end-pr;")
                L.append("")

                L.append(f"dcl-pr {fn_sym}_HttpReq int(10);")
                for p in fn.params:
                    L.append(f"  dcl-parm {p.rpg_name} {self._param_decl(p.type_node, True, True)};")
                L.append("  dcl-parm baml_outReqJson varchar(32000) ccsid(*utf8);")
                L.append("end-pr;")
                L.append("")

                L.append(f"dcl-pr {fn_sym}_Parse int(10);")
                L.append("  dcl-parm baml_rawText varchar(32000) ccsid(*utf8) const;")
                L.append(f"  dcl-parm baml_outResult {ret_decl};")
                L.append("end-pr;")
                L.append("")

                L.append(f"dcl-pr {fn_sym} int(10);")
                for p in fn.params:
                    L.append(f"  dcl-parm {p.rpg_name} {self._param_decl(p.type_node, True, True)};")
                L.append(f"  dcl-parm baml_outResult {ret_decl};")
                L.append("end-pr;")
                L.append("")

        return "\n".join(L) + "\n"

    def _param_to_utf8_expr(self, p: ParamDef) -> str:
        tn = p.type_node.inner if (p.type_node.kind == "opt" and p.type_node.inner) else p.type_node
        if tn.kind == "str" or (tn.kind == "ref" and tn.ref_name in self.enums):
            return p.rpg_name
        if tn.kind in ("int", "decimal", "float"):
            return f"%char({p.rpg_name})"
        if tn.kind == "bool":
            return f"Baml_BoolToStr({p.rpg_name})"
        return "''"

    def _emit_decoded_literal(self, lines: List[str], var_name: str, raw_val: str, max_len: int) -> None:
        """
        Emit an EBCDIC-invariant assignment for `client.model` or `client.base_url`.
        If the string has any variant char (`@`, `[`, `#`, `'`), decode it through
        `Baml_Render` so the generated RPG source stays 100% EBCDIC-invariant!
        """
        if not _has_variant_or_quote(raw_val):
            lines.append(f"  {var_name} = '{raw_val}';")
        else:
            enc = encode_invariant_text(raw_val)
            lines.append(f"  baml_l_tmp = '{enc.replace(chr(39), chr(39)*2)}';")
            lines.append(f"  baml_l_rc = Baml_Render(baml_l_tmp : '' : 0 : *null : *null : baml_l_dec);")
            lines.append(f"  {var_name} = baml_l_dec;")

    def _gen_module(self, hdr_name: str) -> str:
        L: List[str] = [
            "**free",
            "ctl-opt nomain option(*srcstmt);",
            "",
            f"/include '{hdr_name}'",
            "",
            "dcl-s g_bamlTransport pointer(*proc) inz(*null);",
            "",
            "dcl-pr Baml_InvokeTransport int(10) extproc(g_bamlTransport);",
            "  dcl-parm url varchar(512) ccsid(*utf8) const;",
            "  dcl-parm provider varchar(256) ccsid(*utf8) const;",
            "  dcl-parm reqBody varchar(32000) ccsid(*utf8) const;",
            "  dcl-parm outResp varchar(32000) ccsid(*utf8);",
            "end-pr;",
            "",
            "dcl-proc Baml_BoolToStr;",
            "  dcl-pi *n varchar(8) ccsid(*utf8);",
            "    dcl-parm flag ind const;",
            "  end-pi;",
            "  if flag;",
            "    return 'true';",
            "  endif;",
            "  return 'false';",
            "end-proc;",
            "",
            f"dcl-proc {self.pfx_pascal}_SetTransport export;",
            "  dcl-pi *n;",
            "    dcl-parm fnPtr pointer(*proc) value;",
            "  end-pi;",
            "  g_bamlTransport = fnPtr;",
            "end-proc;",
            "",
        ]

        for fn in self.prog.functions:
            client = self.clients.get(
                fn.client_name,
                ClientDef(
                    name=fn.client_name,
                    provider="openai",
                    model=fn.client_name,
                    base_url="https://api.openai.com/v1/chat/completions",
                    max_tokens=1024,
                ),
            )
            schema_const = f"{self.pfx_upper}_FN_SCHEMA_{fn.name.upper()}"
            tmpl_const = f"TMPL_{fn.name.upper()}"
            fn_sym = f"{self.pfx_pascal}_{fn.name}"
            encoded_tmpl = encode_prompt_for_rpg(fn.prompt_template)
            ret_decl = self._param_decl(fn.return_type, is_const=False)
            nparams = len(fn.params)
            arr_dim = max(nparams, 1)

            # 1. <Prefix>_<Fn>_Prompt (returns status rc, populates baml_outPrompt; no 1 MB stack!)
            L.append(f"dcl-proc {fn_sym}_Prompt export;")
            L.append("  dcl-pi *n int(10);")
            for p in fn.params:
                L.append(f"    dcl-parm {p.rpg_name} {self._param_decl(p.type_node, True, True)};")
            L.append("    dcl-parm baml_outPrompt varchar(32000) ccsid(*utf8);")
            L.append("  end-pi;")
            L.extend(format_rpg_string_const(tmpl_const, encoded_tmpl, indent="  "))
            if nparams > 0:
                L.append(f"  dcl-s baml_l_names varchar(256) dim({arr_dim}) ccsid(*utf8) inz;")
                L.append(f"  dcl-s baml_l_vals varchar(32000) dim({arr_dim}) ccsid(*utf8) inz;")
            for idx, p in enumerate(fn.params, start=1):
                L.append(f"  baml_l_names({idx}) = '{p.name}';")
                L.append(f"  baml_l_vals({idx}) = {self._param_to_utf8_expr(p)};")
            if nparams > 0:
                L.append(
                    f"  return Baml_Render({tmpl_const} : {schema_const} : {nparams}"
                    f" : %addr(baml_l_names) : %addr(baml_l_vals) : baml_outPrompt);"
                )
            else:
                L.append(
                    f"  return Baml_Render({tmpl_const} : {schema_const} : 0"
                    f" : *null : *null : baml_outPrompt);"
                )
            L.append("end-proc;")
            L.append("")

            # 2. <Prefix>_<Fn>_HttpReq
            L.append(f"dcl-proc {fn_sym}_HttpReq export;")
            L.append("  dcl-pi *n int(10);")
            for p in fn.params:
                L.append(f"    dcl-parm {p.rpg_name} {self._param_decl(p.type_node, True, True)};")
            L.append("    dcl-parm baml_outReqJson varchar(32000) ccsid(*utf8);")
            L.append("  end-pi;")
            L.append("  dcl-s baml_l_prompt varchar(32000) ccsid(*utf8) inz;")
            L.append("  dcl-s baml_l_model varchar(256) ccsid(*utf8) inz;")
            if _has_variant_or_quote(client.model):
                L.append("  dcl-s baml_l_tmp varchar(32000) ccsid(*utf8) inz;")
                L.append("  dcl-s baml_l_dec varchar(32000) ccsid(*utf8) inz;")
            L.append("  dcl-s baml_l_rc int(10) inz(0);")
            call_args = " : ".join(p.rpg_name for p in fn.params)
            prompt_call = f"{call_args} : baml_l_prompt" if call_args else "baml_l_prompt"
            L.append(f"  baml_l_rc = {fn_sym}_Prompt({prompt_call});")
            L.append("  if baml_l_rc <> BAML_OK;")
            L.append("    clear baml_outReqJson;")
            L.append("    return baml_l_rc;")
            L.append("  endif;")
            self._emit_decoded_literal(L, "baml_l_model", client.model, 256)
            L.append(
                f"  return Baml_HttpReq('{client.provider}' : baml_l_model"
                f" : baml_l_prompt : {client.max_tokens} : baml_outReqJson);"
            )
            L.append("end-proc;")
            L.append("")

            # 3. <Prefix>_<Fn>_Parse (strict DATA-INTO: NO allowmissing=yes allowextra=yes!)
            di_opts = "case=any countprefix=num_" if self._is_ds_or_arr(fn.return_type) else "case=any"
            L.append(f"dcl-proc {fn_sym}_Parse export;")
            L.append("  dcl-pi *n int(10);")
            L.append("    dcl-parm baml_rawText varchar(32000) ccsid(*utf8) const;")
            L.append(f"    dcl-parm baml_outResult {ret_decl};")
            L.append("  end-pi;")
            L.append("  dcl-s baml_l_schema varchar(32000) ccsid(*utf8);")
            L.append("  dcl-s baml_l_path varchar(256) ccsid(*utf8) inz;")
            L.append("  dcl-s baml_l_msg varchar(256) ccsid(*utf8) inz;")
            L.append("  dcl-s baml_l_rc int(10) inz(0);")
            L.append("  clear baml_outResult;")
            L.append(f"  baml_l_schema = {schema_const};")
            L.append("  monitor;")
            L.append(
                f"    data-into baml_outResult"
                f" %data(baml_rawText : '{di_opts}')"
                f" %parser(%paddr(Baml_Dtainto) : baml_l_schema);"
            )
            L.append("  on-error;")
            L.append("    baml_l_rc = Baml_LastErr(baml_l_path : baml_l_msg);")
            L.append("    if baml_l_rc <> 0;")
            L.append("      return baml_l_rc;")
            L.append("    endif;")
            L.append("    return BAML_ERR_PARSE;")
            L.append("  endmon;")
            L.append("  return BAML_OK;")
            L.append("end-proc;")
            L.append("")

            # 4. <Prefix>_<Fn> (BuildReq -> Transport -> Provider Unwrap -> SAP Parse)
            L.append(f"dcl-proc {fn_sym} export;")
            L.append("  dcl-pi *n int(10);")
            for p in fn.params:
                L.append(f"    dcl-parm {p.rpg_name} {self._param_decl(p.type_node, True, True)};")
            L.append(f"    dcl-parm baml_outResult {ret_decl};")
            L.append("  end-pi;")
            L.append("  dcl-s baml_l_req varchar(32000) ccsid(*utf8) inz;")
            L.append("  dcl-s baml_l_http varchar(32000) ccsid(*utf8) inz;")
            L.append("  dcl-s baml_l_text varchar(32000) ccsid(*utf8) inz;")
            L.append("  dcl-s baml_l_url varchar(512) ccsid(*utf8) inz;")
            if _has_variant_or_quote(client.base_url):
                L.append("  dcl-s baml_l_tmp varchar(32000) ccsid(*utf8) inz;")
                L.append("  dcl-s baml_l_dec varchar(32000) ccsid(*utf8) inz;")
            L.append("  dcl-s baml_l_rc int(10) inz(0);")
            L.append("  if g_bamlTransport = *null;")
            L.append("    return BAML_ERR_TRANSPORT;")
            L.append("  endif;")
            req_call = f"{call_args} : baml_l_req" if call_args else "baml_l_req"
            L.append(f"  baml_l_rc = {fn_sym}_HttpReq({req_call});")
            L.append("  if baml_l_rc <> BAML_OK;")
            L.append("    return baml_l_rc;")
            L.append("  endif;")
            self._emit_decoded_literal(L, "baml_l_url", client.base_url, 512)
            L.append(
                f"  baml_l_rc = Baml_InvokeTransport(baml_l_url : '{client.provider}'"
                f" : baml_l_req : baml_l_http);"
            )
            L.append("  if baml_l_rc <> 0;")
            L.append("    return BAML_ERR_TRANSPORT;")
            L.append("  endif;")
            L.append(f"  baml_l_rc = Baml_Unwrap('{client.provider}' : baml_l_http : baml_l_text);")
            L.append("  if baml_l_rc <> BAML_OK;")
            L.append("    return baml_l_rc;")
            L.append("  endif;")
            L.append(f"  return {fn_sym}_Parse(baml_l_text : baml_outResult);")
            L.append("end-proc;")
            L.append("")

        return "\n".join(L) + "\n"
