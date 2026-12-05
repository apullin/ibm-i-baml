# ibm-i-baml

**Native [BAML](https://github.com/BoundaryML/baml) compiler and TIMI / ILE C Schema-Aligned Parser runtime for IBM i 7.5+.**

Write schema-first LLM functions in `.baml`; `baml_ibmi` compiles them into EBCDIC-invariant `**free` ILE RPG data structures and procedures backed by `BAMLRT` (`*SRVPGM`, signature `BAMLRT_V01`) and `BAMLINTO` (`*PGM`, an official RPG `DATA-INTO %PARSER`). Zero PASE, zero Node/Python/Rust sidecars at runtime—just native ILE RPG calling typed AI functions directly into `PACKED` decimals and bounded `DIM` arrays.

---

## Why BAML on IBM i?

1. **Unstructured ERP exception intake without silent financial corruption.** Freight-damage claims, vendor credit memos, and dock exception notes still arrive as chaotic emails, PDFs, and EDI free-text that stall Accounts Payable and Order Entry clerks for hours. `ibm-i-baml` turns those messages straight into validated RPG `DCL-DS` records (`PACKED(13:2)`, `INT`, `ENUM`, `DIM(N)` line items) ready for existing Db2 posting programs—while failing loud on ambiguous numbers (`"12,50"`), non-ISO amounts (`"1.5M"`), truncated completions, or `DIM`/`VARCHAR` overflow instead of corrupting the ledger.
2. **Air-gapped ERP augmentation via Keyed `*DTAQ` sidecar (`BAMLREQ` / `BAMLRES`).** Production IBM i LPARs rarely have outbound internet egress, and rewriting core RPG order-to-cash jobs around a PASE microservice stack is a non-starter. With `Baml_DtaqTransport`, existing batch and interactive RPG jobs push UTF-8 requests onto a keyed Data Queue and block synchronously on a 16-byte correlation key while an off-box gateway calls Anthropic, OpenAI, or on-prem Ollama/vLLM and returns the payload—zero sockets opened from the LPAR.

---

## From `.baml` to Native ILE RPG

Define typed ERP schemas, bounds, and assertions in `.baml`:

```baml
class ClaimLine {
  sku        string            @ibmi.varchar(32) @assert({{ this != "" }})
  qty        int               @assert({{ this >= 1 }})
  unit_price float             @ibmi.packed(11, 2)
  select     DispositionAction
}

class FreightClaim {
  claim_id       int           @alias("id") @assert({{ this >= 1 }})
  customer_code  string        @ibmi.varchar(16)
  net_adjustment float         @alias("total_adjustment") @ibmi.packed(13, 2)
  expedite       bool
  priority       ClaimPriority
  adjuster_notes string?       @ibmi.varchar(160)
  lines          ClaimLine[]   @alias("line_items") @ibmi.dim(10)
}

function ExtractFreightClaim(order_no: int, raw_email: string) -> FreightClaim {
  client ClaudeSonnet
  prompt #"Extract freight claim for ERP Order #{{ order_no }}: {{ raw_email }} {{ ctx.output_format }}"#
}
```

Call the generated ILE RPG procedure directly—or invoke `BAMLINTO` standalone via `DATA-INTO`:

```rpgle
**free
/include 'gen/erp_ai_h.rpgleinc'

dcl-ds claim likeds(FreightClaim_t) inz;
dcl-s  rc    int(10);

ErpAi_SetTransport(%paddr(Baml_DtaqTransport)); // or Baml_Qsys2Http
rc = ErpAi_ExtractFreightClaim(90451 : rawEmail : claim);

if rc = BAML_OK;
  // claim.net_adjustment -> PACKED(13:2), claim.lines(1..claim.num_lines).unit_price -> PACKED(11:2)
else;
  Baml_LastErr(errPath : errMsg);
endif;

// Standalone DATA-INTO over any messy LLM text (no transport required):
data-into inv %data(messyText : 'case=any countprefix=num_')
              %parser('MYLIB/BAMLINTO' : ERP_AI_SCHEMA_VENDORINVOICE);
```

---

## Architecture

```text
  .baml schemas ──▶ baml_ibmi (Python, build-time only)
                        │ emits bamlrt_h.rpgleinc, <prefix>_h.rpgleinc, <prefix>.rpgle
                        ▼
  ┌──────────────────────────────────────────────────────────┐
  │ Native IBM i (TIMI / ILE)                                │
  │  RPG ERP Job ──▶ <Prefix>_<Fn> ──▶ Transport hook ───────┼──▶ QSYS2.HTTP_POST (LAN / HTTPS)
  │                       │                                  │    OR Keyed *DTAQ (BAMLREQ/BAMLRES)
  │                       ▼                                  │       ──▶ bridge/dtaq_bridge.py
  │  MYLIB/BAMLRT (*SRVPGM, ILE C SAP + prompt + unwrap)     │           (Anthropic | OpenAI | Ollama)
  │  MYLIB/BAMLINTO (*PGM, QOAR/H(QRNDTAINTO) DATA-INTO)     │
  └──────────────────────────────────────────────────────────┘
```

- **Schema-Aligned Parsing (SAP) in ILE C:** Strips prose/markdown fences, repairs relaxed JSON, resolves enum aliases, scores tagged union variants, coerces booleans/currency/accounting parentheses, and streams normalized UTF-8 events directly into RPG `DATA-INTO` callbacks.
- **Fail-loud financial safety:** Enforces 3-digit comma thousands grouping, whitelisted ISO currency prefixes, half-away-from-zero `PACKED(p:s)` rounding, exact `INT64` range checks, and explicit `BAML_ERR_OVERFLOW` / `BAML_ERR_TRUNCATED` codes on buffer, `DIM(N)`, `VARCHAR(N)`, or `max_tokens`/`length` truncation.
- **Transport isolation:** Provider envelope unwrapping (`baml_unwrap_provider_response`) runs only on the `<Prefix>_<Fn>` transport path—never inside standalone `DATA-INTO`—so user schemas containing `choices` or `response` are never hijacked.

---

## Type Mapping

| BAML Type / Attribute | Generated ILE RPG Type | Runtime Behavior |
|---|---|---|
| `string` / `@ibmi.varchar(N)` | `varchar(N) ccsid(*utf8)` | Default `256` in DS (`32000` on params); `BAML_ERR_TRUNCATED` if exceeded |
| `int` / `@ibmi.int(3\|5\|10\|20)` | `int(10)` (or `3`, `5`, `20`) | Exact digit-string bounds check through `INT64_MIN..INT64_MAX` |
| `decimal(P, S)` / `float` + `@ibmi.packed(P, S)` | `packed(P:S)` | Exact decimal parsing, accounting parens, half-up rounding, overflow check |
| `float` | `float(8)` | Preserves scientific notation (`1.2e-10`, `1e30`) |
| `bool` | `ind` | Coerces `true`/`false`/`"yes"`/`"no"`/`1`/`0` to `*on`/`*off` |
| `T?` (optional) | `num_<f> int(10)` + `<f>` | `0` when omitted/`null`, `1` when present (`countprefix=num_`) |
| `T[]` + `@ibmi.dim(N)` | `num_<f> int(10)` + `dim(N)` | Wraps singleton to 1 element; `BAML_ERR_OVERFLOW` if `> N` |
| `A \| B` (union) | `kind varchar(32)` + per-variant `num_<a>` + `<a>` | Scores variants by matched fields or explicit discriminator |

---

## Quick Start

### 1. Validate, Generate & Test Locally (macOS / Linux)

```sh
# Validate .baml against IBM i constraints and emit ILE RPG sources
PYTHONPATH=. python3 -m baml_ibmi check examples/baml_src
PYTHONPATH=. python3 -m baml_ibmi generate examples/baml_src -o ibmi_tests/gen --prefix erp_ai

# Run C SAP/prompt runtime tests under ASan + UBSan and Python compiler tests
cc -Wall -Wextra -Werror -funsigned-char -fsanitize=address,undefined -g -O1 \
  runtime/baml_sap.c runtime/baml_prompt.c runtime/test_local.c \
  -o /tmp/baml_test_local && /tmp/baml_test_local
PYTHONPATH=. python3 -m unittest discover -s tests -v
```

### 2. Build & Run on IBM i (7.5+)

Compile `MYLIB/BAMLRT (*SRVPGM)` (via `CRTCMOD` + `runtime/bamlrt.bnd`), `MYLIB/BAMLINTO (*PGM)`, and the generated `<prefix>.rpgle` module—or run the automated end-to-end build and 48-assertion suite:

```sh
python3 ibmi_tests/run_ibmi.py
```

### 3. Wire a Live Transport

- **Networked IBM i (`QSYS2.HTTP_POST`):** Compile `runtime/baml_http_qsys2.sqlrpgle` (`CRTSQLRPGI OBJTYPE(*MODULE)`, bind with `BNDDIR('QC2LE')`), set `BAML_ANTHROPIC_API_KEY` or `BAML_OPENAI_API_KEY` (HTTPS enforced; no key sent to `ollama`), and register `ErpAi_SetTransport(%paddr(Baml_Qsys2Http))`.
- **Air-gapped IBM i (Keyed `*DTAQ` Sidecar):** Create keyed Data Queues `MYLIB/BAMLREQ` and `MYLIB/BAMLRES`, compile `runtime/baml_transport_dtaq.sqlrpgle`, call `Baml_DtaqConfig('MYLIB' : 'BAMLREQ' : 'BAMLRES' : 90)` + `ErpAi_SetTransport(%paddr(Baml_DtaqTransport))`, and run the off-box gateway:
  ```sh
  python3 bridge/dtaq_bridge.py --backend anthropic   # or: openai | ollama
  ```

---

## Known Limitations

- **Strict BAML subset (rejected by `baml_ibmi check`):** No recursive class cycles, `map<K, V>`, media types (`image`/`pdf`/`audio`), nested/optional arrays (`T[][]`, `T?[]`, `T[]?`), top-level array or optional function returns, class/union prompt parameters, Jinja control flow or filters (`{% if %}`, `{{ x | upper }}`), `template_string`, non-fatal `@check` (`Checked<T>`), arbitrary `@assert` expressions, or providers outside `anthropic`, `openai`, and `ollama`.
- **Payload size cap:** RPG transport request/response buffers are capped at `32,000` bytes UTF-8 (overflow fails explicitly rather than truncating).
- **Threading:** `BAMLRT` keeps activation-group-local state (last diagnostics and `iconv` descriptor cache) and is single-threaded per activation group unless serialized by the caller.
- **EBCDIC CCSIDs:** Generated RPG is Western Latin EBCDIC-invariant (`37`, `273`, `285`, `500`, `1140`–`1148`), excluding non-invariant codepages such as Turkish (`1026`) and Katakana (`290`).
- **Build-time toolchain:** Python 3.9+ is required to run `baml_ibmi` at compile time (zero Python runtime dependency on IBM i unless running the optional off-box `*DTAQ` bridge).
