# ibm-i-baml

**Native [BAML](https://github.com/BoundaryML/baml) compiler and TIMI / ILE C Schema-Aligned Parser runtime for IBM i 7.5+.**

This project brings two radically different eras of computing together. **BAML** represents AI-native software engineering—treating LLMs as typed functions with strict schemas rather than fragile prompt strings. Bringing it natively to **IBM i** shows that ultra-modern, AI-first development doesn't have to live in a disconnected cloud sidecar: it can run *inside* a classic transactional system with all of its unforgiving correctness guarantees—exact `PACKED` decimals, bounded structs, and EBCDIC safety.

By compiling the runtime through **TIMI** (IBM i's Technology Independent Machine Interface) as a standard ILE `*SRVPGM` (`BAMLRT`) and an official RPG `DATA-INTO` parser (`BAMLINTO`), `ibm-i-baml` integrates at the platform's native layer. You get broad ecosystem compatibility across `**free` ILE RPG, Db2, and Data Queues—with zero PASE runtime required.

## Where This Actually Pays Off

**Clearing the AP & Freight-Claim Exception Queue.** Every afternoon, messy emails, BOL notes, and vendor credit memos arrive in free text and stall Accounts Payable clerks. Instead of brittle regex or a separate Python microservice, an RPG program hands the raw text to a BAML function and gets back a populated `PACKED(13:2)` and `DIM(10)` data structure ready for Db2 posting. If the model outputs ambiguous currency (`"12,50"`), truncated text, or overflowing line counts, the parser fails loud with a clean, explicit error instead of corrupting the ledger.

**AI Inside an Air-Gapped ERP.** Most production AS/400 LPARs are intentionally sealed off from the public internet, and rewriting core RPG order-to-cash jobs isn't on the table. Using IBM i's native Keyed Data Queues (`BAMLREQ` / `BAMLRES`), an existing batch or interactive RPG job makes a normal synchronous BAML call while an off-box gateway talks to Anthropic, OpenAI, or on-prem Ollama. Zero outbound sockets leave the LPAR, zero ERP rewrite—and on networked boxes, swapping one line switches straight to `QSYS2.HTTP_POST`.

## What It Looks Like

Define typed schemas, IBM i storage bounds, and assertions in `.baml`:

```baml
class ClaimLine {
  sku        string       @ibmi.varchar(32) @assert({{ this != "" }})
  qty        int          @assert({{ this >= 1 }})
  unit_price float        @ibmi.packed(11, 2)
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

Then call the generated ILE RPG procedure directly—or invoke `BAMLINTO` standalone via `DATA-INTO`:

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

- **Build-time compiler (`baml_ibmi`):** Validates `.baml` against IBM i constraints and emits EBCDIC-invariant `**free` RPG data structures, schemas, and typed wrapper procedures.
- **Native TIMI runtime (`BAMLRT *SRVPGM` + `BAMLINTO *PGM`):** An ILE C Schema-Aligned Parser that strips prose, repairs relaxed JSON, resolves enum/union aliases, enforces exact `PACKED` / `INT64` / `DIM` bounds, and streams UTF-8 directly into RPG `DATA-INTO` callbacks.
- **Pluggable transports:** Switch between `Baml_Qsys2Http` (`QSYS2.HTTP_POST`) and `Baml_DtaqTransport` (Keyed `*DTAQ` via `bridge/dtaq_bridge.py`) without changing caller RPG; provider envelope unwrapping stays isolated from standalone `DATA-INTO`.

## Quick Start

**1. Validate, generate, and test locally (macOS / Linux):**

```sh
PYTHONPATH=. python3 -m baml_ibmi check examples/baml_src
PYTHONPATH=. python3 -m baml_ibmi generate examples/baml_src -o ibmi_tests/gen --prefix erp_ai
cc -Wall -Wextra -Werror -funsigned-char -fsanitize=address,undefined -g -O1 \
  runtime/baml_sap.c runtime/baml_prompt.c runtime/test_local.c \
  -o /tmp/baml_test_local && /tmp/baml_test_local
PYTHONPATH=. python3 -m unittest discover -s tests -v
```

**2. Build `BAMLRT`, `BAMLINTO`, and run the 48-assertion IBM i 7.5+ E2E suite:**

```sh
python3 ibmi_tests/run_ibmi.py
```

**3. Wire a live transport (`QSYS2.HTTP_POST` or Keyed `*DTAQ`):**

For **air-gapped IBM i**, create keyed Data Queues `MYLIB/BAMLREQ` and `MYLIB/BAMLRES`, compile `runtime/baml_transport_dtaq.sqlrpgle`, call `Baml_DtaqConfig('MYLIB' : 'BAMLREQ' : 'BAMLRES' : 90)` + `ErpAi_SetTransport(%paddr(Baml_DtaqTransport))`, and run the gateway. For **networked IBM i**, compile `runtime/baml_http_qsys2.sqlrpgle` (`CRTSQLRPGI OBJTYPE(*MODULE)`, `BNDDIR('QC2LE')`), set your API key, and register `ErpAi_SetTransport(%paddr(Baml_Qsys2Http))`.

```sh
# Off-box Keyed *DTAQ gateway (air-gapped LPAR):
python3 bridge/dtaq_bridge.py --backend anthropic   # or: openai | ollama

# Networked LPAR (QSYS2.HTTP_POST; HTTPS enforced, no key needed for ollama):
export BAML_ANTHROPIC_API_KEY="sk-ant-..."          # or BAML_OPENAI_API_KEY
```

## Known Limitations

- **Strict BAML subset (`baml_ibmi check`):** No recursive class cycles, `map<K, V>`, media types (`image`/`pdf`/`audio`), nested/optional arrays (`T[][]`, `T?[]`, `T[]?`), top-level array or optional returns, class/union prompt parameters, Jinja control flow or filters (`{% if %}`, `{{ x | upper }}`), `template_string`, non-fatal `@check` (`Checked<T>`), arbitrary `@assert` expressions, or providers outside `anthropic`, `openai`, and `ollama`.
- **Payload size cap:** RPG transport request and response buffers are capped at `32,000` bytes UTF-8 (overflow fails explicitly rather than truncating).
- **Threading:** `BAMLRT` keeps activation-group-local state (last diagnostics and `iconv` descriptor cache) and is single-threaded per activation group unless serialized by the caller.
- **EBCDIC CCSIDs:** Generated RPG is Western Latin EBCDIC-invariant (`37`, `273`, `285`, `500`, `1140`–`1148`), excluding non-invariant codepages such as Turkish (`1026`) and Katakana (`290`).
- **Build-time toolchain:** Python 3.9+ is required to run `baml_ibmi` at compile time (zero Python runtime dependency on IBM i unless running the optional off-box `*DTAQ` bridge).
