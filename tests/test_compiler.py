"""Unit & integration tests for baml_ibmi compiler, static analyzer, and C SAP engine."""

from __future__ import annotations

import ctypes
import subprocess
import tempfile
import unittest
from pathlib import Path

from baml_ibmi.parser import BamlParser
from baml_ibmi.rpg_gen import RpgGenerator, encode_prompt_for_rpg, format_rpg_string_const
from baml_ibmi.schema_ir import SchemaAnalyzer

ROOT = Path(__file__).resolve().parent.parent
VARIANT_EBCDIC_CHARS = set("{}[]|!#$@\\^~`")


class BamlIbmiCompilerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.tmpdir = tempfile.TemporaryDirectory()
        dylib = Path(cls.tmpdir.name) / "libbaml_rt.dylib"
        subprocess.run(
            [
                "cc", "-shared", "-fPIC", "-Wall", "-Wextra", "-Werror", "-funsigned-char", "-O2",
                str(ROOT / "runtime" / "baml_sap.c"),
                str(ROOT / "runtime" / "baml_prompt.c"),
                "-o", str(dylib),
            ],
            check=True,
        )
        cls.lib = ctypes.CDLL(str(dylib))
        cls.lib.baml_sap_to_json.argtypes = [
            ctypes.c_char_p, ctypes.c_size_t,
            ctypes.c_char_p, ctypes.c_size_t,
            ctypes.POINTER(ctypes.c_void_p),
            ctypes.POINTER(ctypes.c_size_t),
            ctypes.c_void_p,
        ]
        cls.lib.baml_sap_to_json.restype = ctypes.c_int

    @classmethod
    def tearDownClass(cls) -> None:
        cls.tmpdir.cleanup()

    def _analyze_src(self, src: str):
        p = BamlParser()
        p.parse_source(src)
        p.finalize()
        analyzer = SchemaAnalyzer(p.program)
        diags = analyzer.analyze()
        return p.program, analyzer, diags

    def test_recursive_cycle_rejected(self) -> None:
        _, _, diags = self._analyze_src("class Node { val int\n next Node? }")
        errors = [d for d in diags if d.level == "ERROR"]
        self.assertEqual(len(errors), 1)
        self.assertIn("Recursive type cycle", errors[0].message)

    def test_mutual_cycle_rejected(self) -> None:
        src = "class Dept { name string\n lead Employee }\nclass Employee { id int\n dept Dept }"
        _, _, diags = self._analyze_src(src)
        self.assertTrue(any("Recursive type cycle" in d.message for d in diags if d.level == "ERROR"))

    def test_recursive_type_alias_rejected_cleanly(self) -> None:
        _, _, diags = self._analyze_src("type A = B\ntype B = A\nclass C { x A }")
        self.assertTrue(any("Recursive type alias" in d.message for d in diags if d.level == "ERROR"))

    def test_16mb_ds_limit_rejected(self) -> None:
        src = (
            "class HugeRow { payload string @ibmi.varchar(10000) }\n"
            "class HugeBatch { rows HugeRow[] @ibmi.dim(2000) }\n"
        )
        _, _, diags = self._analyze_src(src)
        errors = [d for d in diags if d.level == "ERROR"]
        self.assertEqual(len(errors), 1)
        self.assertIn("16,773,104-byte", errors[0].message)

    def test_nested_2d_array_rejected(self) -> None:
        _, _, diags = self._analyze_src("class Matrix { cells int[][] }")
        self.assertTrue(any("multi-dimensional" in d.message for d in diags if d.level == "ERROR"))

    def test_nullable_array_and_optional_array_rejected(self) -> None:
        _, _, d1 = self._analyze_src("class A { xs string?[] }")
        self.assertTrue(any("nullable elements" in d.message for d in d1 if d.level == "ERROR"))
        _, _, d2 = self._analyze_src("class B { xs string[]? }")
        self.assertTrue(any("Optional array" in d.message for d in d2 if d.level == "ERROR"))

    def test_array_return_and_param_rejected(self) -> None:
        src = """
        client<llm> C { provider openai options { model "gpt-4o" } }
        class R { a int }
        function F(xs: string[]) -> R[] { client C prompt #"{{ ctx.output_format }}"# }
        """
        _, _, diags = self._analyze_src(src)
        errs = [d.message for d in diags if d.level == "ERROR"]
        self.assertTrue(any("Array parameter" in m for m in errs))
        self.assertTrue(any("top-level array" in m for m in errs))

    def test_unsupported_jinja_and_assert_rejected(self) -> None:
        src = """
        client<llm> C { provider openai options { model "gpt-4o" } }
        class R { x int @assert({{ this != 0 or this > 5 }}) }
        function F(a: string) -> R {
          client C
          prompt #"
            {% if a %}{{ a | upper }}{% endif %}
            {{ ctx.output_format }}
          "#
        }
        """
        _, _, diags = self._analyze_src(src)
        errs = [d.message for d in diags if d.level == "ERROR"]
        self.assertTrue(any("Unsupported compound" in m for m in errs))
        self.assertTrue(any("Unsupported Jinja block" in m for m in errs))
        self.assertTrue(any("Unsupported Jinja expression" in m for m in errs))

    def test_unsupported_provider_rejected(self) -> None:
        src = 'client<llm> B { provider aws-bedrock options { model "claude" } }'
        _, _, diags = self._analyze_src(src)
        self.assertTrue(any("unsupported provider" in d.message for d in diags if d.level == "ERROR"))

    def test_case_insensitive_duplicate_rejected(self) -> None:
        _, _, diags = self._analyze_src("class Dup { id int\n ID int }")
        self.assertTrue(any("Case-insensitive duplicate field" in d.message for d in diags if d.level == "ERROR"))

    def test_block_level_double_at_not_attached_to_last_field(self) -> None:
        src = """
        class Item {
          code string
          @@description("class doc")
        }
        """
        prog, analyzer, diags = self._analyze_src(src)
        self.assertFalse(any(d.level == "ERROR" for d in diags))
        self.assertEqual(prog.classes[0].fields[0].aliases, [])
        self.assertIsNone(prog.classes[0].fields[0].description)

    def test_multiline_union_parsed(self) -> None:
        src = """
        class A { a int }
        class B { b string }
        type U = A
          | B
        """
        prog, analyzer, diags = self._analyze_src(src)
        self.assertFalse(any(d.level == "ERROR" for d in diags))
        self.assertEqual(len(prog.unions), 1)
        self.assertEqual(len(prog.unions[0].arms), 2)

    def test_float_exclusive_gt_bound_encoded_as_gt(self) -> None:
        src = "class F { weight float @assert({{ this > 0 }}) }"
        prog, analyzer, diags = self._analyze_src(src)
        self.assertFalse(any(d.level == "ERROR" for d in diags))
        sc = analyzer.build_baml1_schema(prog.classes[0].fields[0].type_node)
        full = analyzer.build_baml1_schema(
            type("T", (), {"kind": "ref", "ref_name": "F"})()  # type: ignore
        )
        self.assertIn("weight:flt?gt=0", full)
        self.assertNotIn("min=1", full)
        _ = sc

    def test_quote_pair_never_split_across_continuation(self) -> None:
        val = ("a" * 62) + "''" + ("b" * 10)
        lines = format_rpg_string_const("TEST_C", val, chunk_size=64)
        body_lines = lines[1:]
        for idx, ln in enumerate(body_lines):
            stripped = ln.strip()
            if idx == 0:
                self.assertTrue(stripped.startswith("'"))
                inner = stripped[1:-1] if len(body_lines) > 1 else stripped[1:-2]
            elif idx < len(body_lines) - 1:
                inner = stripped[:-1]
            else:
                self.assertTrue(stripped.endswith("';"))
                inner = stripped[:-2]
            self.assertEqual(inner.count("'") % 2, 0, f"Split inside quote pair: {ln}")

    def test_prompt_encoding_escapes_lt_and_namespaces_vars(self) -> None:
        enc = encode_prompt_for_rpg("a << b {{ xml }} {{ nl }} {{ ctx.output_format }}")
        self.assertIn("<<x3C>><<x3C>>", enc)
        self.assertIn("<<var:xml>>", enc)
        self.assertIn("<<var:nl>>", enc)
        self.assertIn("<<fmt>>", enc)

    def test_generated_rpg_is_100_percent_ebcdic_invariant_even_with_at_in_model(self) -> None:
        src = """
        client<llm> M {
          provider anthropic
          options {
            model "claude-3-5-sonnet@20240620"
            base_url "https://api.example.com/v1/messages#v1"
          }
        }
        class Out {
          select string @ibmi.varchar(16)
        }
        function Ask(xml: string, nl: string) -> Out {
          client M
          prompt #"
            Compare a << b with {{ xml }} and {{ nl }}
            {{ ctx.output_format }}
          "#
        }
        """
        prog, analyzer, diags = self._analyze_src(src)
        self.assertFalse(any(d.level == "ERROR" for d in diags), diags)
        files = RpgGenerator(prog, analyzer, prefix="mod_two").generate()
        for fname, content in [
            (files.runtime_header_filename, files.runtime_header_source),
            (files.header_filename, files.header_source),
            (files.module_filename, files.module_source),
        ]:
            bad = sorted({ch for ch in content if ch in VARIANT_EBCDIC_CHARS or ord(ch) > 126})
            self.assertEqual(bad, [], f"Generated {fname} contains variant chars: {bad}")
        self.assertIn("dcl-subf select varchar(16) ccsid(*utf8);", files.header_source)
        self.assertIn("ModTwo_Ask", files.header_source)
        self.assertNotIn("allowmissing=yes", files.module_source)

    def test_python_codegen_to_c_sap_roundtrip(self) -> None:
        parser = BamlParser()
        prog = parser.parse_path(ROOT / "examples" / "baml_src")
        analyzer = SchemaAnalyzer(prog)
        diags = analyzer.analyze()
        self.assertFalse(any(d.level == "ERROR" for d in diags), diags)

        fn = next(f for f in prog.functions if f.name == "ExtractFreightClaim")
        schema = analyzer.build_baml1_schema(fn.return_type).encode("utf-8")
        messy = (
            b"Sure! Here is the claim:\n```json\n"
            b"{ id: 88, customer_code: 'CUST1', total_adjustment: '($50.125)', "
            b"expedite: true, priority: 'drop everything', "
            b"line_items: { sku: 'PART-9', qty: 3, unit_price: '$16.71', select: 'credit' } }\n```"
        )
        out_ptr = ctypes.c_void_p()
        out_len = ctypes.c_size_t()
        rc = self.lib.baml_sap_to_json(
            messy, len(messy), schema, len(schema),
            ctypes.byref(out_ptr), ctypes.byref(out_len), None,
        )
        self.assertEqual(rc, 0)
        json_str = ctypes.string_at(out_ptr.value, out_len.value).decode("utf-8")
        self.assertIn('"claim_id":88', json_str)
        self.assertIn('"net_adjustment":-50.13', json_str)
        self.assertIn('"priority":"URGENT"', json_str)
        self.assertIn('"select":"CREDIT"', json_str)


if __name__ == "__main__":
    unittest.main()
