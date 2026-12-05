**free
ctl-opt option(*srcstmt);

dcl-f qsysprt printer(132) usage(*output);

/include 'gen/erp_ai_h.rpgleinc'

dcl-ds prtBuf len(132) qualified;
  line char(132);
end-ds;

dcl-ds utf8NlDs;
  nlByte uns(3) inz(10);
  NL char(1) ccsid(*utf8) pos(1);
end-ds;

dcl-s g_pass int(10) inz(0);
dcl-s g_fail int(10) inz(0);
dcl-s g_lastUrl varchar(512) ccsid(*utf8) inz;
dcl-s g_lastProvider varchar(256) ccsid(*utf8) inz;
dcl-s g_lastReq varchar(32000) ccsid(*utf8) inz;
dcl-s g_cannedResp varchar(32000) ccsid(*utf8) inz;

// ---------------------------------------------------------------------------
// Main test runner (main-line precedes subprocedures in RPG)
// ---------------------------------------------------------------------------
RunCase1();
RunCase2();
RunCase3();
RunCase4();
RunCase5();
RunCase6();

EmitLine('SUMMARY: ' + %char(g_pass) + ' passed, ' + %char(g_fail) + ' failed');

*inlr = *on;
return;

// ---------------------------------------------------------------------------
// Print & exact-length assertion helpers
// ---------------------------------------------------------------------------
dcl-proc EmitLine;
  dcl-pi *n;
    dcl-parm msg varchar(130) const;
  end-pi;
  prtBuf.line = msg;
  write qsysprt prtBuf;
end-proc;

dcl-proc CheckCond;
  dcl-pi *n;
    dcl-parm ok ind value;
    dcl-parm label varchar(110) const;
  end-pi;
  if ok;
    g_pass += 1;
    EmitLine('PASS: ' + label);
  else;
    g_fail += 1;
    EmitLine('FAIL: ' + label);
  endif;
end-proc;

// Exact UTF-8 string equality including %len (prevents RPG blank-padding false passes)
dcl-proc CheckStrEq;
  dcl-pi *n;
    dcl-parm got varchar(512) ccsid(*utf8) const;
    dcl-parm expected varchar(512) ccsid(*utf8) const;
    dcl-parm label varchar(110) const;
  end-pi;
  CheckCond((%len(got) = %len(expected)) and (got = expected) : label);
end-proc;

// ---------------------------------------------------------------------------
// Pluggable replay/mock transport
// ---------------------------------------------------------------------------
dcl-proc MockTransport;
  dcl-pi *n int(10);
    dcl-parm url varchar(512) ccsid(*utf8) const;
    dcl-parm provider varchar(256) ccsid(*utf8) const;
    dcl-parm reqBody varchar(32000) ccsid(*utf8) const;
    dcl-parm outResp varchar(32000) ccsid(*utf8);
  end-pi;
  g_lastUrl = url;
  g_lastProvider = provider;
  g_lastReq = reqBody;
  outResp = g_cannedResp;
  return 0;
end-proc;

// ---------------------------------------------------------------------------
// Case 1: Full end-to-end ExtractFreightClaim (Prompt -> Anthropic -> Unwrap -> SAP)
// ---------------------------------------------------------------------------
dcl-proc RunCase1;
  dcl-ds claim likeds(FreightClaim_t) inz;
  dcl-s rc int(10) inz(0);
  dcl-s innerLlm varchar(8000) ccsid(*utf8);

  innerLlm = '<thinking>Maybe {"id": 1}?</thinking>' + NL
           + 'Extracted claim:' + NL
           + '```json' + NL
           + '{' + NL
           + '  // Freight claim header' + NL
           + '  id: "7,701",' + NL
           + '  customer_code: "ACME-DE",' + NL
           + '  total_adjustment: "($1,425.675)",' + NL
           + '  expedite: "yes",' + NL
           + '  priority: "Please drop everything!",' + NL
           + '  adjuster_notes: None,' + NL
           + '  line_items: [' + NL
           + '    { sku: "MON-24B", qty: "2", unit_price: "$712.84", select: "replace", },' + NL
           + '    { sku: "CBL-HDMI", qty: 1, unit_price: "0.00", select: "credit" },' + NL
           + '  ],' + NL
           + '}' + NL
           + '```';

  g_cannedResp = '{"id":"msg_99","role":"assistant","stop_reason":"end_turn",'
               + '"content":[{"type":"text","text":'
               + '"' + %scanrpl('"' : '\"' : %scanrpl(NL : '\n' : innerLlm)) + '"}]}';

  ErpAi_SetTransport(%paddr(MockTransport));
  rc = ErpAi_ExtractFreightClaim(90451 : 'Pallet crushed at dock [Gate 4]' : claim);

  CheckCond(rc = BAML_OK : 'Case1 ExtractFreightClaim rc=0');
  CheckStrEq(g_lastProvider : 'anthropic' : 'Case1 provider=anthropic');
  CheckCond(%scan('Order #90451 ($USD)' : g_lastReq) > 0 : 'Case1 prompt rendered # and $ across 37->273');
  CheckCond(%scan('Answer in JSON using this schema:' : g_lastReq) > 0 : 'Case1 ctx.output_format rendered');
  CheckCond(claim.claim_id = 7701 : 'Case1 claim_id=7701');
  CheckStrEq(claim.customer_code : 'ACME-DE' : 'Case1 exact customer_code=ACME-DE');
  CheckCond(claim.net_adjustment = -1425.68 : 'Case1 PACKED(13:2) half-up -1425.68');
  CheckCond(claim.expedite = *on : 'Case1 expedite=*on');
  CheckStrEq(claim.priority : CLAIMPRIORITY_URGENT : 'Case1 alias->URGENT');
  CheckCond(claim.num_adjuster_notes = 0 : 'Case1 null optional num_adjuster_notes=0');
  CheckCond(claim.num_lines = 2 : 'Case1 num_lines=2');
  CheckStrEq(claim.lines(1).sku : 'MON-24B' : 'Case1 exact line1.sku=MON-24B');
  CheckCond(claim.lines(1).qty = 2 : 'Case1 line1.qty=2');
  CheckCond(claim.lines(1).unit_price = 712.84 : 'Case1 line1.unit_price=712.84');
  // Subfield is named `select` directly via `dcl-subf` (no `f_select` rename!)
  CheckStrEq(claim.lines(1).select : DISPOSITIONACTION_REPLACE : 'Case1 dcl-subf select=REPLACE');
  CheckStrEq(claim.lines(2).select : DISPOSITIONACTION_CREDIT : 'Case1 dcl-subf line2.select=CREDIT');
end-proc;

// ---------------------------------------------------------------------------
// Case 2: Tagged Union Resolution (VendorInvoice | CreditMemo) + Ollama
// ---------------------------------------------------------------------------
dcl-proc RunCase2;
  dcl-ds doc likeds(ApDocument_t) inz;
  dcl-s rc int(10) inz(0);

  g_cannedResp = '{"model":"qwen2.5:14b","done_reason":"stop","response":"Credit memo:\n'
               + '{ memo_no: ''CM-2026-88'', credit_amount: ''$310.25'', '
               + 'reason: ''Customer''s box short shipped [Box 2]'' }"}';

  rc = ErpAi_TriageApDoc('CM-2026-88 credit $310.25' : doc);

  CheckCond(rc = BAML_OK : 'Case2 TriageApDoc union rc=0');
  CheckStrEq(doc.kind : 'CreditMemo' : 'Case2 union kind=CreditMemo');
  CheckCond(doc.num_credit_memo = 1 : 'Case2 num_credit_memo=1');
  CheckCond(doc.num_vendor_invoice = 0 : 'Case2 num_vendor_invoice=0');
  CheckStrEq(doc.credit_memo.memo_no : 'CM-2026-88' : 'Case2 exact memo_no=CM-2026-88');
  CheckCond(doc.credit_memo.num_orig_invoice = 0 : 'Case2 optional orig_invoice omitted');
  CheckCond(doc.credit_memo.credit_amount = 310.25 : 'Case2 credit_amount=310.25');
  CheckStrEq(doc.credit_memo.reason : 'Customer''s box short shipped [Box 2]' : 'Case2 apostrophe in single quotes preserved');
end-proc;

// ---------------------------------------------------------------------------
// Case 3: Top-level Enum Root from Conversational Prose
// ---------------------------------------------------------------------------
dcl-proc RunCase3;
  dcl-s pri varchar(16) ccsid(*utf8) inz;
  dcl-s rc int(10) inz(0);

  rc = ErpAi_ClassifyPriority_Parse(
    'Based on the note, please handle this ASAP before the carrier departs!' : pri);

  CheckCond(rc = BAML_OK : 'Case3 ClassifyPriority scalar enum rc=0');
  CheckStrEq(pri : CLAIMPRIORITY_URGENT : 'Case3 prose alias ASAP -> URGENT');
end-proc;

// ---------------------------------------------------------------------------
// Case 4: @assert, PACKED Overflow, Baml_LastErr & Reset
// ---------------------------------------------------------------------------
dcl-proc RunCase4;
  dcl-ds claim likeds(FreightClaim_t) inz;
  dcl-s errPath varchar(256) ccsid(*utf8) inz;
  dcl-s errMsg varchar(256) ccsid(*utf8) inz;
  dcl-s rc int(10) inz(0);
  dcl-s lastCode int(10) inz(0);

  rc = ErpAi_ExtractFreightClaim_Parse(
    '{id: 10, customer_code: "C1", total_adjustment: 5.00, expedite: false, '
    + 'priority: "LOW", line_items: [{sku: "X1", qty: 0, unit_price: 5.00, select: "INSPECT"}]}'
    : claim);
  lastCode = Baml_LastErr(errPath : errMsg);

  CheckCond(rc = BAML_ERR_ASSERT : 'Case4 @assert qty>=1 returns BAML_ERR_ASSERT');
  CheckCond(lastCode = BAML_ERR_ASSERT : 'Case4 Baml_LastErr code matches BAML_ERR_ASSERT');
  CheckCond(%scan('lines[1].qty' : errPath) > 0 : 'Case4 errPath pinpoints lines[1].qty');

  rc = ErpAi_ExtractFreightClaim_Parse(
    '{id: 10, customer_code: "C1", total_adjustment: 5.00, expedite: false, '
    + 'priority: "LOW", line_items: [{sku: "X1", qty: 1, unit_price: "$12,345,678,901.00", select: "INSPECT"}]}'
    : claim);
  CheckCond(rc = BAML_ERR_OVERFLOW : 'Case4 PACKED(11:2) overflow caught safely');
end-proc;

// ---------------------------------------------------------------------------
// Case 5: Standalone *PGM %PARSER('APULLIN1/BAMLINTO') + Baml_ToJson
// ---------------------------------------------------------------------------
dcl-proc RunCase5;
  dcl-ds inv likeds(VendorInvoice_t) inz;
  dcl-s utf8Seed varchar(200) ccsid(*utf8);
  dcl-s ebcdicRaw char(200);
  dcl-s cleanJson varchar(32000) ccsid(*utf8) inz;
  dcl-s rc int(10) inz(0);

  utf8Seed = 'Invoice: { invoice_no: ''INV-500'', vendor_id: ''IBM-01'', amount_due: ''$1,999.95'' }';
  ebcdicRaw = utf8Seed;
  data-into inv %data(ebcdicRaw : 'case=any countprefix=num_')
                %parser('APULLIN1/BAMLINTO' : ERP_AI_SCHEMA_VENDORINVOICE);

  CheckStrEq(inv.invoice_no : 'INV-500' : 'Case5 *PGM BAMLINTO exact invoice_no=INV-500');
  CheckCond(inv.amount_due = 1999.95 : 'Case5 *PGM BAMLINTO amount_due=1999.95');
  CheckCond(inv.num_po_ref = 0 : 'Case5 *PGM BAMLINTO num_po_ref=0');

  rc = Baml_ToJson(
    '```json' + NL + '{invoice_no: "INV-501", vendor_id: "V2", amount_due: "$40.5", po_ref: "PO-9"}' + NL + '```'
    : ERP_AI_SCHEMA_VENDORINVOICE : cleanJson);
  CheckCond(rc = BAML_OK : 'Case5 Baml_ToJson rc=0');
  CheckCond(%scan('"amount_due":40.50' : cleanJson) > 0 : 'Case5 Baml_ToJson canonicalizes 40.50');
end-proc;

// ---------------------------------------------------------------------------
// Case 6: P0 Hardening & %size() Parity Regressions on Live IBM i 7.5
// ---------------------------------------------------------------------------
dcl-proc RunCase6;
  dcl-ds claim likeds(FreightClaim_t) inz;
  dcl-ds doc likeds(ApDocument_t) inz;
  dcl-s errPath varchar(256) ccsid(*utf8) inz;
  dcl-s errMsg varchar(256) ccsid(*utf8) inz;
  dcl-s rc int(10) inz(0);

  // 1. Exact %size() parity between Python SchemaAnalyzer and IBM i RPG compiler
  CheckCond(%size(VendorInvoice_t) = 77 : 'Case6 %size(VendorInvoice_t)=77');
  CheckCond(%size(CreditMemo_t) = 185 : 'Case6 %size(CreditMemo_t)=185');
  CheckCond(%size(ClaimLine_t) = 62 : 'Case6 %size(ClaimLine_t)=62');
  CheckCond(%size(FreightClaim_t) = 838 : 'Case6 %size(FreightClaim_t)=838');
  CheckCond(%size(ApDocument_t) = 304 : 'Case6 %size(ApDocument_t)=304');

  // 2. German decimal comma "12,50" MUST fail instead of becoming 1250.00!
  rc = ErpAi_TriageApDoc_Parse(
    '{"invoice_no":"I1","vendor_id":"V1","amount_due":"12,50"}' : doc);
  CheckCond(rc = BAML_ERR_UNION_MATCH : 'Case6 German decimal comma 12,50 rejected');

  // 3. Magnitude suffix "10k" MUST fail instead of becoming 10.00!
  rc = ErpAi_TriageApDoc_Parse(
    '{"invoice_no":"I1","vendor_id":"V1","amount_due":"10k"}' : doc);
  CheckCond(rc = BAML_ERR_UNION_MATCH : 'Case6 magnitude suffix 10k rejected');

  // 4. VARCHAR(16) overflow returns BAML_ERR_TRUNCATED (no silent truncation)
  rc = ErpAi_ExtractFreightClaim_Parse(
    '{id: 1, customer_code: "CUSTOMER-CODE-LONGER-THAN-16", total_adjustment: 1.00, '
    + 'expedite: false, priority: "LOW", line_items: []}' : claim);
  CheckCond(rc = BAML_ERR_TRUNCATED : 'Case6 VARCHAR(16) overflow returns BAML_ERR_TRUNCATED');

  // 5. Provider max_tokens truncation returns BAML_ERR_TRUNCATED
  g_cannedResp = '{"id":"m2","role":"assistant","stop_reason":"max_tokens",'
               + '"content":[{"type":"text","text":"{\"id\":1"}]}';
  rc = ErpAi_ExtractFreightClaim(1 : 'test' : claim);
  CheckCond(rc = BAML_ERR_TRUNCATED : 'Case6 Anthropic max_tokens returns BAML_ERR_TRUNCATED');

  // 6. Provider error envelope returns BAML_ERR_PROVIDER
  g_cannedResp = '{"type":"error","error":{"message":"overloaded"}}';
  rc = ErpAi_ExtractFreightClaim(1 : 'test' : claim);
  CheckCond(rc = BAML_ERR_PROVIDER : 'Case6 Anthropic error envelope returns BAML_ERR_PROVIDER');

  // 7. Clean parse resets Baml_LastErr to 0 (no stale diagnostics!)
  rc = ErpAi_TriageApDoc_Parse(
    '{"invoice_no":"INV-9","vendor_id":"V9","amount_due":"99.95","po_ref":"PO-7"}' : doc);
  CheckCond(rc = BAML_OK : 'Case6 valid invoice after errors rc=0');
  CheckCond(doc.vendor_invoice.num_po_ref = 1 : 'Case6 present optional sets num_po_ref=1');
  CheckCond(Baml_LastErr(errPath : errMsg) = 0 : 'Case6 Baml_LastErr reset to 0 on success');
end-proc;
