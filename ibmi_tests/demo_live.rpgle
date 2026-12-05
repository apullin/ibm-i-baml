**free
// ---------------------------------------------------------------------------
// demo_live.rpgle - Live End-to-End LLM Demo on IBM i 7.5 via *DTAQ Sidecar
//
// Calls 3 real BAML functions synchronously from RPG over APULLIN1/BAMLREQ &
// APULLIN1/BAMLRES -> Mac gateway -> live Claude -> BAMLRT SAP -> RPG DCL-DS!
// ---------------------------------------------------------------------------
ctl-opt option(*srcstmt);

dcl-f qsysprt printer(132) usage(*output);

/include 'gen/erp_ai_h.rpgleinc'

dcl-pr Baml_DtaqTransport int(10);
  dcl-parm url varchar(512) ccsid(*utf8) const;
  dcl-parm provider varchar(256) ccsid(*utf8) const;
  dcl-parm reqBody varchar(32000) ccsid(*utf8) const;
  dcl-parm outResp varchar(32000) ccsid(*utf8);
end-pr;

dcl-ds prtBuf len(132) qualified;
  line char(132);
end-ds;

dcl-ds claim likeds(FreightClaim_t) inz;
dcl-ds doc likeds(ApDocument_t) inz;
dcl-s pri varchar(16) ccsid(*utf8) inz;
dcl-s errPath varchar(256) ccsid(*utf8) inz;
dcl-s errMsg varchar(256) ccsid(*utf8) inz;
dcl-s rc int(10) inz(0);
dcl-s i int(10) inz(0);

// Register the keyed Data Queue sidecar transport
ErpAi_SetTransport(%paddr(Baml_DtaqTransport));

// --- Live Call 1: Messy unstructured customer freight-damage email ---
rc = ErpAi_ExtractFreightClaim(
  90451 :
  'Hi Claims Team - we just unloaded pallet #90451 for customer ACME-DE (claim id 8842). '
  + 'Forklift punctured two boxes! We need an URGENT expedited resolution ASAP. '
  + 'Damaged items: (1) 2 units of SKU MON-24B at $712.84 each - please REPLACE those; '
  + '(2) 3 units of SKU CBL-HDMI at $19.99 each - just CREDIT those. '
  + 'Total net adjustment should be -$1,485.65. Carrier driver signed the BOL.'
  : claim);

if rc = BAML_OK;
  EmitLine('LIVE1 OK: claim_id=' + %char(claim.claim_id)
         + ' cust=' + %char(claim.customer_code)
         + ' net=' + %char(claim.net_adjustment)
         + ' exp=' + claim.expedite
         + ' pri=' + %char(claim.priority)
         + ' lines=' + %char(claim.num_lines));
  for i = 1 to claim.num_lines;
    EmitLine('  LINE ' + %char(i) + ': sku=' + %char(claim.lines(i).sku)
           + ' qty=' + %char(claim.lines(i).qty)
           + ' price=' + %char(claim.lines(i).unit_price)
           + ' select=' + %char(claim.lines(i).select));
  endfor;
else;
  Baml_LastErr(errPath : errMsg);
  EmitLine('LIVE1 ERR rc=' + %char(rc) + ' path=' + %char(errPath) + ' msg=' + %char(errMsg));
endif;

// --- Live Call 2: Tagged Union Triage (VendorInvoice | CreditMemo) ---
rc = ErpAi_TriageApDoc(
  'CREDIT MEMO CM-2026-419 against original invoice INV-88102. '
  + 'Issuing credit of $310.25 for 5 short-shipped server rails on dock receipt 77.'
  : doc);

if rc = BAML_OK;
  EmitLine('LIVE2 OK: kind=' + %char(doc.kind)
         + ' n_cm=' + %char(doc.num_credit_memo)
         + ' n_inv=' + %char(doc.num_vendor_invoice));
  if doc.num_credit_memo = 1;
    EmitLine('  CM: memo=' + %char(doc.credit_memo.memo_no)
           + ' orig=' + %char(doc.credit_memo.orig_invoice)
           + ' amt=' + %char(doc.credit_memo.credit_amount)
           + ' reason=' + %char(doc.credit_memo.reason));
  endif;
else;
  Baml_LastErr(errPath : errMsg);
  EmitLine('LIVE2 ERR rc=' + %char(rc) + ' path=' + %char(errPath) + ' msg=' + %char(errMsg));
endif;

// --- Live Call 3: Top-level Enum classification ---
rc = ErpAi_ClassifyPriority(
  'Reefer trailer compressor died at Dock 3 with perishable pharma pallets inside - drop everything!'
  : pri);

if rc = BAML_OK;
  EmitLine('LIVE3 OK: priority=' + %char(pri));
else;
  Baml_LastErr(errPath : errMsg);
  EmitLine('LIVE3 ERR rc=' + %char(rc) + ' path=' + %char(errPath) + ' msg=' + %char(errMsg));
endif;

*inlr = *on;
return;

dcl-proc EmitLine;
  dcl-pi *n;
    dcl-parm msg varchar(130) const;
  end-pi;
  prtBuf.line = msg;
  write qsysprt prtBuf;
end-proc;
