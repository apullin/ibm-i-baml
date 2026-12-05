# Empirical Findings: Compiling & Running BAML Natively on IBM i 7.5 (TIMI)

Every design choice in `baml_ibmi` and `BAMLRT` was tested against real IBM i 7.5 compilers (`CRTCMOD`, `CRTRPGMOD`, `CRTSRVPGM`, `CRTPGM`) and SLIC/TIMI execution on `PUB400.COM` (system/job default CCSID `273`, German EBCDIC).

---

## 1. TIMI 128-bit Capability Pointer Alignment (`MCH0602`)

- **Observed:** On macOS/Linux (64-bit pointers), 8-byte arena alignment passed every test. On IBM i (`*SNGLVL` / `*P128`), the first AST allocation holding a pointer trapped in SLIC with `MCH0602: Boundary alignment of pointer or template not valid.`
- **Why:** Above TIMI, every ILE pointer is a **16-byte (128-bit) hardware-tagged capability pointer** that MUST reside at `offset % 16 == 0` relative to the start of its space.
- **Rule:** Both chunk headers and allocations in any custom C allocator on `*P128` must round up to **16 bytes** (`(sz + 15u) & ~(size_t)15u`).

---

## 2. Mixed-Language ILE Locale & Literal-Encoding Guards

- **Observed:** Compiling `BAMLRT` with `LOCALETYPE(*LOCALEUTF) TGTCCSID(1208)` gives UTF-8 literals (`'0'` = `0x30`, `'\n'` = `0x0A`, `'{'` = `0x7B`). However, when called from an **ILE RPG** entry module (`ENTMOD`), locale-dependent libc functions (`strtol`, `isdigit`, `isalnum`) scanned for EBCDIC digits (`0xF0..0xF9`) instead of ASCII (`0x30..0x39`), causing `strtol("24)", ...)` to return `0`.
- **Rule:**
  1. Never call locale-dependent libc (`ctype.h`, `strtol`, `strtod`, `snprintf`) on UTF-8 buffers inside an ILE C `*SRVPGM` callable from RPG/COBOL/SQL. Use explicit ASCII byte helpers (`0x30..0x39`).
  2. Guard the UTF-8 literal assumption at compile time (`#if ('\n' != 0x0A) || ('{' != 0x7B) #error ...`), so an accidental rebuild without `TGTCCSID(1208)` fails to compile rather than misparsing at runtime.

---

## 3. `QOAR/H(QRNDTAINTO)` Header Path, Pointer Model, and `QrnIndOn` EBCDIC Trap

- **Header path:** `QRNDTAINTO` is not in `/QIBM/include` or `QSYSINC/H`; it lives in `QOAR/H` and must be included from stream-file C builds via:
  ```c
  #pragma datamodel(P128)
  #include "/QSYS.LIB/QOAR.LIB/H.FILE/QRNDTAINTO.MBR"
  #pragma datamodel(pop)
  ```
  Wrapping in `#pragma datamodel(P128)` ensures `QrnDiParm_T` always uses native 16-byte pointers even if someone compiles with `DTAMDL(*LLP64)`.
- **EBCDIC indicator trap under `TGTCCSID(1208)`:** `QRNDTAINTO.MBR` defines `QrnIndOn = '1'` and `QrnIndOff = '0'`. Under `TGTCCSID(1208)`, those enum constants compile to ASCII `0x31` / `0x30` — **but RPG’s `QRNXUTIL` runtime writes EBCDIC `'1'` (`0xF1`) into `parm->userParmIsNullTermString` and expects EBCDIC `'0'` (`0xF0`) in `QrnDiTrace`!** Testing `%PARSER('APULLIN1/BAMLINTO' : dcl_c_const)` on PUB400 caught this immediately; `baml_ibmi.c` explicitly checks `0xF1u` and passes `(QrnInd_T)0xF0`.
- **Safe `userParm` extraction:** `QrnDiParm_T` has no `userParmSize` or `userParmType` field. Only scan for NUL when `userParmIsNullTermString == 0xF1` (RPG literal/`dcl-c`), otherwise require a bounded 2- or 4-byte RPG `VARCHAR` length prefix followed by `"BAML1:"` (rejecting unterminated fixed `CHAR(N)` variables cleanly).

---

## 4. Cross-CCSID Portability (`CCSID 37` vs. German `CCSID 273`)

- **Observed:** Punctuation `{ } [ ] | ! # $ @ \ ^ ~` shifts codepoints across national EBCDIC pages (e.g., `'{'` is `0xC0` in US `37` vs. `0x43` in German `273`; `'@'` is `0x7C` in `37`, which is `'§'` in `273`).
- **Rule:** Generated RPG files (`bamlrt_h.rpgleinc`, `<prefix>_h.rpgleinc`, `<prefix>.rpgle`) use only characters invariant across Western European / North American EBCDIC CCSIDs (`37`, `273`, `277`, `278`, `280`, `284`, `285`, `297`, `500`, `871`, `1140–1149`; note Turkish `1026` and Katakana `290` differ and are outside this guarantee):
  - `BAML1:...` schema descriptors use `%XX` escapes and zero variant punctuation.
  - Prompt templates and non-invariant client strings (`@` in model IDs, `#` in URLs) use collision-free `<<var:NAME>>`, `<<fmt>>`, `<<nl>>`, and `<<xHH>>` tokens (escaping `<` itself as `<<x3C>>`).
  - Verified on PUB400: `erp_ai.rpgle` compiled with `TGTCCSID(37)` runs inside a `CCSID 273` job (`TESTE2E`) and produces exact UTF-8 `#`, `$`, `{`, `}`, `[`, `]`.

---

## 5. Free-Form ILE RPG (`**free`) Lowering Rules Verified on 7.5

1. **String literal continuation:**
   - `dcl-c NAME const('a' + 'b');` fails (`RNF3308`).
   - `'part1-\n  part2'` continues at column 1 and silently inserts indentation spaces.
   - `'part1+\n  part2'` skips leading whitespace on the next line and joins cleanly. Quote-pair-aware chunking ensures an escaped `''` pair is never split across lines.
2. **Declaration ordering (`RNF0256`):** No `dcl-c`/`dcl-s` between procedures; per-function prompt constants live inside `dcl-proc` right after `end-pi;`.
3. **Reserved opcodes as DS subfields (`dcl-subf`):** Confirmed on IBM i 7.5: declaring subfields with explicit `dcl-subf select varchar(16) ccsid(*utf8);` lets qualified RPG code (`claim.lines(1).select`) and `DATA-INTO` use exact BAML field names without `f_` renaming!
4. **Strict `DATA-INTO` without `allowmissing=yes allowextra=yes`:** Confirmed on IBM i 7.5: `'case=any countprefix=num_'` alone handles omitted optional `T?` subfields (`num_<field> = 0`) and unchosen union arms (`num_<arm> = 0`) while causing any schema/DS drift to fail loudly instead of silently.
5. **Exact DS sizing & bounds:**
   - Verified on PUB400 via `%size()`: Python `SchemaAnalyzer` matches RPG’s unaligned `DCL-DS` layout to the exact byte (`VendorInvoice_t=77`, `CreditMemo_t=185`, `ClaimLine_t=62`, `FreightClaim_t=838`, `ApDocument_t=304`).
   - `BAMLRT` enforces exact digit-string bounds for `PACKED(p:s)` and `INT(3|5|10|20)` (including full 64-bit `INT64_MIN..INT64_MAX`), strict 3-digit `,` thousands grouping (rejecting German `"12,50"` instead of silently multiplying by 100×), whitelisted ISO currency suffixes (rejecting `"10k"`/`"1.5M"`), and explicit errors on `DIM(N)` overflow or `VARCHAR(N)` truncation.
