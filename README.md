# ibm-i-baml

**Use AI to read messy, free-form messages and parse them cleanly into native ILE RPG data structures—`PACKED` decimals, `DIM` arrays, `DATA-INTO`, without having to work in PASE.**

Most IBM i teams already rely on `XML-INTO`, `DATA-INTO`, and EDI translators for structured payloads—until an email, freight claim, or vendor note arrives as messy human text. `ibm-i-baml` brings **[BAML](https://github.com/BoundaryML/baml)** (a typed prompt and schema language for LLMs) directly onto IBM i 7.5+ as a **Native ILE C & RPGLE** stack (`*SRVPGM` + `DATA-INTO` parser), combining modern AI-first workflows with IBM i’s strict transactional correctness guarantees.

A [toy 5250 example for operator assistance](#example-5250-ap-document-copilot) is provided below.

---

## What Is BAML, and Why Does It Exist?

- **The problem with raw LLM calls:** LLMs output probabilistic text—wrapping JSON in Markdown fences, adding commentary, formatting numbers as `"($1,485.65)"`, or dropping commas. Standard JSON parsers crash on this, and brittle prompt-hacking breaks in production.
- **How BAML solves it:** Instead of hand-gluing prompt strings and regexes, you define **typed schemas and prompt functions** in `.baml` files (like Protobuf or OpenAPI for LLMs).
- **Schema-Aligned Parsing (SAP):** At runtime, BAML renders schema instructions directly into the prompt (`{{ ctx.output_format }}`), then runs a repairing parser against the LLM’s response—coercing aliases, unions, and messy syntax into guaranteed host types before your application ever sees the data.

## What `ibm-i-baml` Brings to IBM i

IBM i systems run mission-critical ERP logic in **ILE RPG** and **Db2**, where memory layouts are rigid (`PACKED(13:2)`, `INT`, `DIM(N)`), character sets are EBCDIC, and production LPARs rarely allow outbound internet access. `ibm-i-baml` delivers BAML as **Native ILE (`*SRVPGM` + `DATA-INTO`, without having to work in PASE)**:

- **Typed LLM functions straight from `**free` RPG:** Call an LLM like any other ILE procedure (`rc = ErpAi_ExtractFreightClaim(orderNo : rawEmail : claim)`).
- **Native `DATA-INTO` integration (`BAMLRT` `*SRVPGM` + `BAMLINTO` `*PGM`):** Compiles the Schema-Aligned Parser into an official IBM i `DATA-INTO %PARSER` (`QOAR/H(QRNDTAINTO)`) that populates `DCL-DS` records, `PACKED` decimals, `IND` flags, `DIM(N)` arrays, optional `num_*` indicators, and tagged unions (`A | B`).
- **Fail-loud financial correctness:** Enforces exact half-away-from-zero `PACKED(p:s)` rounding, exact `INT64` bounds, strict 3-digit comma grouping (rejecting ambiguous `"12,50"` instead of silently posting `1250.00`), and explicit errors on `max_tokens`, `DIM`, or `VARCHAR` overflow.
- **Air-gapped & networked transports:** Works out of the box over **Keyed Data Queues (`*DTAQ`)** for firewalled ERP LPARs with zero outbound sockets—or over native **`QSYS2.HTTP_POST`** on networked boxes, without changing caller RPG.

## Where It Pays Off

- **AP & Freight-Claim Exception Triage:** Unstructured vendor emails, BOL notes, and credit memos go straight into validated RPG `PACKED(13:2)` + `DIM(10)` structures ready for existing Db2 posting programs.
- **Operator-Assisted 5250 Workflows:** Clerks paste messy free text into an existing green screen, review the BAML-extracted fields and tagged union variant (`CreditMemo` vs. `VendorInvoice`), and press `F6` to post to Db2—keeping a human in the loop.
- **Air-Gapped Legacy Enrichment:** Existing RPG batch and interactive jobs gain structured LLM capabilities over Keyed `*DTAQ` (`BAMLREQ` / `BAMLRES`) without rewriting the ERP or running a PASE microservice stack.

## What It Looks Like

Define typed schemas, IBM i storage bounds, and `@assert` rules in `.baml`:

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

Call the generated ILE RPG procedure directly—or invoke `BAMLINTO` standalone via `DATA-INTO`:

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
MYLIB/BAMLRT (*SRVPGM, Native ILE C) + MYLIB/BAMLINTO (*PGM, DATA-INTO)
```

- **`baml_ibmi` (build-time compiler):** Checks `.baml` against IBM i limits (cycles, 16 MB DS cap, integer widths) and emits EBCDIC-invariant `**free` RPG headers, schemas, and typed wrapper procedures.
- **`BAMLRT` (`*SRVPGM`) & `BAMLINTO` (`*PGM`):** Native ILE C runtime that renders prompts (injecting RPG `VARCHAR` / `DIM` limits into `ctx.output_format`), unwraps provider responses, repairs/validates messy JSON, and streams UTF-8 directly into RPG `DATA-INTO`.
- **Pluggable transports:** Swap `Baml_Qsys2Http` (`QSYS2.HTTP_POST`) and `Baml_DtaqTransport` (Keyed `*DTAQ` + `bridge/dtaq_bridge.py`) without touching caller RPG.

## Example: 5250 AP Document Copilot

![Live 5250 AP Document Copilot on IBM i 7.5](examples/5250_copilot/5250_copilot_4up.png)

*Live 24×80 `tn5250` case study ([`examples/5250_copilot/`](examples/5250_copilot/)):*

- **1. Free-Text Intake (`A`, `B`):** Clerk pastes an unstructured vendor email into a standard 5250 screen (`A`) while Db2 `AP_DOCS` starts at 0 rows (`B`). Pressing `Enter` sends the note to Keyed `*DTAQ` (`BAMLREQ`) with zero outbound LPAR sockets.
- **2. Live LLM → `CreditMemo` (`C`–`E`):** `BAMLRT` (`*SRVPGM`) reads the reply on `BAMLRES` and resolves the `CreditMemo` union arm via RPG `DATA-INTO` (`C`), coercing `"$310.25"` into exact `PACKED(13:2)` (`D`) and setting `num_orig_invoice = 1` (`E`).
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
