# ibm-i-baml

**Native [BAML](https://github.com/BoundaryML/baml) compiler and TIMI / ILE C Schema-Aligned Parser runtime for IBM i 7.5+.**

This project brings two radically different eras of computing together: **BAML** for AI-native, schema-first LLM functions, compiled natively onto **IBM i** with all of its unforgiving transactional correctness guarantees (`PACKED` decimals, bounded structs, EBCDIC safety). By targeting **TIMI** as a standard ILE `*SRVPGM` (`BAMLRT`) and RPG `DATA-INTO` parser (`BAMLINTO`), it integrates at the platform's native layer—giving broad compatibility across `**free` ILE RPG, Db2, and Data Queues with zero PASE runtime required.

A [toy example for operator assistance](#example-5250-ap-document-copilot) is provided below.

## Why BAML on IBM i?

- **New meets old:** Treats LLMs as typed functions with strict schemas rather than fragile prompt strings, running natively inside a classic ERP system.
- **Native TIMI layer:** Compiles through IBM i’s Technology Independent Machine Interface into `BAMLRT` (`*SRVPGM`) and `BAMLINTO` (`*PGM`)—callable directly from `**free` ILE RPG with zero PASE sidecars.
- **Fail-loud financial safety:** Repairs messy LLM text and coerces formatted amounts into exact `PACKED(p:s)` and `INT64`, while rejecting ambiguous numbers (`"12,50"`), truncated responses, and `DIM` / `VARCHAR` overflows instead of silently corrupting the ledger.

## Where It Pays Off

- **AP & Freight-Claim Exception Triage**
  - Messy vendor emails, BOL notes, and credit memos stall clerks every afternoon.
  - RPG passes the raw text to a BAML function and gets back a validated `PACKED(13:2)` + `DIM(10)` data structure ready for existing Db2 posting programs.
- **AI Inside an Air-Gapped ERP**
  - Production IBM i LPARs rarely allow outbound internet egress, and rewriting core order-to-cash RPG isn't an option.
  - Existing RPG batch/interactive jobs call BAML synchronously over Keyed Data Queues (`BAMLREQ` / `BAMLRES`) while an off-box gateway talks to Anthropic, OpenAI, or on-prem Ollama—zero outbound sockets from the LPAR (or swap one line to `QSYS2.HTTP_POST` on networked boxes).

## What It Looks Like

Define typed schemas, IBM i storage bounds, and assertions in `.baml`:

```baml
class ClaimLine {
  sku        string  @ibmi.varchar(32) @assert({{ this != "" }})
  qty        int     @assert({{ this >= 1 }})
  unit_price float   @ibmi.packed(11, 2)
}

class FreightClaim {
  claim_id       int          @alias("id") @assert({{ this >= 1 }})
  net_adjustment float        @alias("total_adjustment") @ibmi.packed(13, 2)
  lines          ClaimLine[]  @alias("line_items") @ibmi.dim(10)
}

function ExtractFreightClaim(order_no: int, raw_email: string) -> FreightClaim {
  client ClaudeSonnet
  prompt #"Extract freight claim for ERP Order #{{ order_no }}: {{ raw_email }} {{ ctx.output_format }}"#
}
```

Call the generated ILE RPG procedure directly—or use `BAMLINTO` standalone via `DATA-INTO`:

```rpgle
**free
/include 'gen/erp_ai_h.rpgleinc'
dcl-ds claim likeds(FreightClaim_t) inz;

ErpAi_SetTransport(%paddr(Baml_DtaqTransport)); // or Baml_Qsys2Http
if ErpAi_ExtractFreightClaim(90451 : rawEmail : claim) <> BAML_OK;
  Baml_LastErr(errPath : errMsg);
endif;

// Standalone DATA-INTO over any messy LLM text (no transport required):
data-into inv %data(messyText : 'case=any countprefix=num_')
              %parser('MYLIB/BAMLINTO' : ERP_AI_SCHEMA_VENDORINVOICE);
```

## How It Fits Together

```text
.baml ──▶ baml_ibmi (build-time) ──▶ <prefix>.rpgle + *_h.rpgleinc
                                          │
RPG Job ──▶ <Prefix>_<Fn> ──▶ Transport ──┼──▶ QSYS2.HTTP_POST (HTTPS / LAN)
                 ▼                        └──▶ *DTAQ ──▶ bridge/dtaq_bridge.py
MYLIB/BAMLRT (*SRVPGM, TIMI ILE C) + MYLIB/BAMLINTO (*PGM, DATA-INTO)
```

- **`baml_ibmi` (build-time compiler):** Validates `.baml` against IBM i limits and generates EBCDIC-invariant `**free` RPG headers, schemas, and typed wrapper procedures.
- **`BAMLRT` (`*SRVPGM`) & `BAMLINTO` (`*PGM`):** Native TIMI ILE C Schema-Aligned Parser that strips prose, repairs broken JSON, resolves enum/union aliases, enforces exact `PACKED` / `INT64` / `DIM` bounds, and feeds RPG `DATA-INTO` callbacks in UTF-8.
- **Pluggable transports:** Swap `Baml_Qsys2Http` (`QSYS2.HTTP_POST`) and `Baml_DtaqTransport` (Keyed `*DTAQ` + `bridge/dtaq_bridge.py`) without touching caller RPG.

## Example: 5250 AP Document Copilot

![Live 5250 AP Document Copilot on IBM i 7.5](examples/5250_copilot/5250_copilot_4up.png)

*Live 24×80 `tn5250` case study ([`examples/5250_copilot/`](examples/5250_copilot/)):*

- **1. Free-Text Intake (`A`, `B`):** Clerk pastes an unstructured vendor email into a standard 5250 screen (`A`) while Db2 `AP_DOCS` starts at 0 rows (`B`). Pressing `Enter` sends the note to Keyed `*DTAQ` (`BAMLREQ`) with zero outbound LPAR sockets.
- **2. Live LLM → `CreditMemo` (`C`–`E`):** `BAMLRT` (`*SRVPGM`/TIMI) reads the reply on `BAMLRES` and resolves the `CreditMemo` union arm via RPG `DATA-INTO` (`C`), coercing `"$310.25"` into exact `PACKED(13:2)` (`D`) and setting `num_orig_invoice = 1` (`E`).
- **3. Live LLM → `VendorInvoice` (`F`–`H`):** After `F6` posts the credit memo to Db2, a second messy email automatically resolves the `VendorInvoice` arm (`F`), landing `"$1,250.00"` in `PACKED(13:2)` (`G`) and capturing optional `PO-7741` (`H`) for review before posting.
- **4. In-Situ Db2 Resolution + Fail-Loud Guard (`I`–`K`):** Both verified records now live in Db2 `AP_DOCS` (`J`, `Total Posted: 2`). Submitting an ambiguous European decimal `"12,50"` (`I`) is rejected loudly on-screen (`K`, `rc=10`)—never silently posted as `1250.00`.

## Quick Start

- **Validate, generate, and test locally (macOS / Linux):**
  ```sh
  PYTHONPATH=. python3 -m baml_ibmi check examples/baml_src
  PYTHONPATH=. python3 -m baml_ibmi generate examples/baml_src -o ibmi_tests/gen --prefix erp_ai
  cc -Wall -Wextra -Werror -funsigned-char -fsanitize=address,undefined -g -O1 \
    runtime/baml_sap.c runtime/baml_prompt.c runtime/test_local.c \
    -o /tmp/baml_test_local && /tmp/baml_test_local
  PYTHONPATH=. python3 -m unittest discover -s tests -v
  ```
- **Build `BAMLRT`, `BAMLINTO`, and run the 48-assertion IBM i 7.5+ E2E suite:**
  ```sh
  python3 ibmi_tests/run_ibmi.py
  ```
- **Wire a live transport:**
  - *Air-gapped LPAR (Keyed `*DTAQ`):* Create `MYLIB/BAMLREQ` & `MYLIB/BAMLRES`, compile `runtime/baml_transport_dtaq.sqlrpgle`, register `Baml_DtaqTransport`, and run:
    ```sh
    python3 bridge/dtaq_bridge.py --backend anthropic   # or: openai | ollama
    ```
  - *Networked LPAR (`QSYS2.HTTP_POST`):* Compile `runtime/baml_http_qsys2.sqlrpgle` (`BNDDIR('QC2LE')`), register `Baml_Qsys2Http`, and export `BAML_ANTHROPIC_API_KEY` or `BAML_OPENAI_API_KEY` (HTTPS enforced; no key needed for `ollama`).

## Known Limitations

- **Strict BAML subset (`baml_ibmi check`):** No recursive class cycles, `map<K, V>`, media types (`image`/`pdf`/`audio`), nested/optional arrays (`T[][]`, `T?[]`, `T[]?`), top-level array or optional returns, class/union prompt parameters, Jinja control flow or filters (`{% if %}`, `{{ x | upper }}`), `template_string`, non-fatal `@check`, arbitrary `@assert` expressions, or providers outside `anthropic`, `openai`, and `ollama`.
- **Payload size cap:** RPG transport request/response buffers are capped at `32,000` bytes UTF-8 (overflow returns an explicit error rather than truncating).
- **Threading:** `BAMLRT` keeps activation-group-local state (diagnostics and `iconv` cache) and is single-threaded per activation group unless serialized by the caller.
- **EBCDIC CCSIDs:** Generated RPG is Western Latin EBCDIC-invariant (`37`, `273`, `285`, `500`, `1140`–`1148`), excluding non-invariant codepages such as Turkish (`1026`) and Katakana (`290`).
- **Build-time toolchain:** Python 3.9+ is required to run `baml_ibmi` at compile time (zero Python runtime dependency on IBM i unless running the optional off-box `*DTAQ` bridge).
