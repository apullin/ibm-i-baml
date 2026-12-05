**free
// ---------------------------------------------------------------------------
// apcopilot.sqlrpgle - 5250 Interactive AP Document Copilot (BAML on IBM i)
//
// Lets an operator paste messy AP emails / vendor notes into a classic 24x80
// 5250 green screen, extracts a typed tagged union (VendorInvoice | CreditMemo)
// via live LLM over Keyed *DTAQ -> BAMLRT (*SRVPGM/TIMI) -> RPG DATA-INTO,
// displays exact PACKED(13:2) fields for review, and posts to Db2 AP_DOCS on F6.
// ---------------------------------------------------------------------------
ctl-opt option(*srcstmt);

dcl-f APCOPDSP workstn extfile('APULLIN1/APCOPDSP');

/include '/home/APULLIN/src/baml/ibmi_tests/gen/erp_ai_h.rpgleinc'

dcl-pr Baml_DtaqTransport int(10);
  dcl-parm url varchar(512) ccsid(*utf8) const;
  dcl-parm provider varchar(256) ccsid(*utf8) const;
  dcl-parm reqBody varchar(32000) ccsid(*utf8) const;
  dcl-parm outResp varchar(32000) ccsid(*utf8);
end-pr;

dcl-ds doc likeds(ApDocument_t) inz;
dcl-s rawNote varchar(32000) ccsid(*utf8) inz;
dcl-s errPath varchar(256) ccsid(*utf8) inz;
dcl-s errMsgUtf8 varchar(256) ccsid(*utf8) inz;
dcl-s rc int(10) inz(0);
dcl-s dol ucs2(1) inz(u'0024'); // '$' safe across CCSID 37/273
dcl-s lb  ucs2(1) inz(u'007b'); // '{'
dcl-s rb  ucs2(1) inz(u'007d'); // '}'
dcl-s lbUtf8 char(1) ccsid(*utf8);

dcl-s pKind varchar(20) ccsid(*utf8) inz;
dcl-s pDocNo varchar(24) ccsid(*utf8) inz;
dcl-s pParty varchar(24) ccsid(*utf8) inz;
dcl-s pAmt packed(13:2) inz(0);
dcl-s pSum varchar(120) ccsid(*utf8) inz;

exec sql set option commit = *none, datfmt = *iso;

ErpAi_SetTransport(%paddr(Baml_DtaqTransport));
lbUtf8 = lb;
RefreshHistory();

dow not *in03;
  exfmt INPUTREC;

  *in40 = *off;
  *in41 = *off;
  ERRMSG = *blanks;
  OKMSG = *blanks;

  if *in03;
    leave;
  elseif *in05;
    // Sample 1: messy Credit Memo email
    INL1 = 'CREDIT MEMO CM-2026-419 against original invoice INV-88102.';
    INL2 = 'Issuing credit of ' + %char(dol) + '310.25 for 5 short-shipped server rails';
    INL3 = 'reported on dock receipt 77 (warehouse Berlin).';
    INL4 = *blanks;
    *in41 = *on;
    OKMSG = 'Loaded Credit Memo sample. Press Enter to parse via live BAML.';
    iter;
  elseif *in07;
    // Sample 2: messy Vendor Invoice email
    INL1 = 'Vendor ACME-DE submitting Invoice INV-99042 for pallet shipment.';
    INL2 = 'Amount due: ' + %char(dol) + '1,250.00 referencing Purchase Order PO-7741.';
    INL3 = 'Net 30 terms; please post to AP ledger.';
    INL4 = *blanks;
    *in41 = *on;
    OKMSG = 'Loaded Vendor Invoice sample. Press Enter to parse via live BAML.';
    iter;
  elseif *in08;
    // Sample 3: ambiguous German decimal comma "12,50" -> rejected by SAP guard
    INL1 = %char(lb) + '"invoice_no":"INV-DE99","vendor_id":"BERLIN-01",'
         + '"amount_due":"12,50"' + %char(rb);
    INL2 = *blanks;
    INL3 = *blanks;
    INL4 = *blanks;
    *in41 = *on;
    OKMSG = 'Loaded ambiguous "12,50" payload. Press Enter to test SAP guard.';
    iter;
  endif;

  rawNote = %trim(INL1);
  if %trim(INL2) <> '';
    rawNote += ' ' + %trim(INL2);
  endif;
  if %trim(INL3) <> '';
    rawNote += ' ' + %trim(INL3);
  endif;
  if %trim(INL4) <> '';
    rawNote += ' ' + %trim(INL4);
  endif;

  if %len(%trim(rawNote)) = 0;
    *in40 = *on;
    ERRMSG = 'Enter text or press F5 (Credit) / F7 (Invoice) / F8 (Bad Data).';
    iter;
  endif;

  // Raw JSON starting with '{' exercises local BAMLRT SAP directly;
  // unstructured prose goes over Keyed *DTAQ -> live LLM -> BAMLRT SAP!
  if %subst(rawNote : 1 : 1) = lbUtf8;
    rc = ErpAi_TriageApDoc_Parse(rawNote : doc);
  else;
    rc = ErpAi_TriageApDoc(rawNote : doc);
  endif;

  if rc <> BAML_OK;
    Baml_LastErr(errPath : errMsgUtf8);
    *in40 = *on;
    ERRMSG = 'BAML REJECTED (rc=' + %char(rc) + '): ' + %char(errMsgUtf8);
    iter;
  endif;

  // Populate Screen 2 (CONFREC) from the winning union arm
  clear pKind;
  clear pDocNo;
  clear pParty;
  clear pAmt;
  clear pSum;
  CSUM1 = *blanks;
  CSUM2 = *blanks;

  if doc.num_credit_memo = 1;
    pKind = 'CreditMemo';
    pDocNo = doc.credit_memo.memo_no;
    if doc.credit_memo.num_orig_invoice = 1;
      pParty = doc.credit_memo.orig_invoice;
      COPTFLG = 'num_orig_invoice = 1 (present)';
    else;
      pParty = '(none)';
      COPTFLG = 'num_orig_invoice = 0 (omitted)';
    endif;
    pAmt = doc.credit_memo.credit_amount;
    pSum = doc.credit_memo.reason;
  else;
    pKind = 'VendorInvoice';
    pDocNo = doc.vendor_invoice.invoice_no;
    pParty = doc.vendor_invoice.vendor_id;
    pAmt = doc.vendor_invoice.amount_due;
    if doc.vendor_invoice.num_po_ref = 1;
      pSum = 'PO Ref: ' + doc.vendor_invoice.po_ref;
      COPTFLG = 'num_po_ref = 1 (' + %char(doc.vendor_invoice.po_ref) + ')';
    else;
      pSum = 'No PO reference';
      COPTFLG = 'num_po_ref = 0 (omitted)';
    endif;
  endif;

  CKIND = %char(pKind);
  CDOCNO = %char(pDocNo);
  CPARTY = %char(pParty);
  CAMT = pAmt;

  if %len(pSum) <= 60;
    CSUM1 = %char(pSum);
  else;
    CSUM1 = %char(%subst(pSum : 1 : 60));
    CSUM2 = %char(%subst(pSum : 61));
  endif;

  if %len(rawNote) <= 74;
    CSRC1 = %char(rawNote);
    CSRC2 = *blanks;
  else;
    CSRC1 = %char(%subst(rawNote : 1 : 74));
    CSRC2 = %char(%subst(rawNote : 75 : %min(74 : %len(rawNote) - 74)));
  endif;

  exfmt CONFREC;
  if *in03;
    leave;
  elseif *in06;
    exec sql
      insert into APULLIN1.AP_DOCS (DOC_KIND, DOC_NO, PARTY_REF, AMOUNT, SUMMARY)
      values (:pKind, :pDocNo, :pParty, :pAmt, :pSum);
    if sqlcode = 0;
      *in41 = *on;
      OKMSG = 'POSTED ' + %trim(CKIND) + ' ' + %trim(CDOCNO)
            + ' (' + %trim(%editc(CAMT : 'J')) + ') to Db2 AP_DOCS.';
      INL1 = *blanks;
      INL2 = *blanks;
      INL3 = *blanks;
      INL4 = *blanks;
      RefreshHistory();
    else;
      *in40 = *on;
      ERRMSG = 'Db2 INSERT failed: SQLCODE=' + %char(sqlcode);
    endif;
  elseif *in12;
    *in41 = *on;
    OKMSG = 'Post cancelled. Edit text or load another sample.';
  endif;
enddo;

*inlr = *on;
return;

// ---------------------------------------------------------------------------
// Load latest 5 rows from Db2 APULLIN1.AP_DOCS into HIST1..HIST5
// ---------------------------------------------------------------------------
dcl-proc RefreshHistory;
  dcl-s hId int(10);
  dcl-s hKind varchar(20) ccsid(*utf8);
  dcl-s hDoc varchar(24) ccsid(*utf8);
  dcl-s hRef varchar(24) ccsid(*utf8);
  dcl-s hAmt packed(13:2);
  dcl-s hSum varchar(120) ccsid(*utf8);
  dcl-s rowIdx int(10) inz(0);
  dcl-s lineTxt char(76);
  dcl-s amtFmt char(12);
  dcl-s totalCnt int(10) inz(0);

  HIST1 = *blanks;
  HIST2 = *blanks;
  HIST3 = *blanks;
  HIST4 = *blanks;
  HIST5 = *blanks;

  exec sql select count(*) into :totalCnt from APULLIN1.AP_DOCS;
  if sqlcode = 0;
    POSTCNT = totalCnt;
  else;
    POSTCNT = 0;
  endif;

  exec sql declare hcur cursor for
    select DOC_ID, DOC_KIND, DOC_NO, PARTY_REF, AMOUNT, SUMMARY
      from APULLIN1.AP_DOCS
      order by DOC_ID desc
      fetch first 5 rows only;
  exec sql open hcur;

  dow sqlcode = 0 and rowIdx < 5;
    exec sql fetch hcur into :hId, :hKind, :hDoc, :hRef, :hAmt, :hSum;
    if sqlcode <> 0;
      leave;
    endif;
    rowIdx += 1;
    lineTxt = *blanks;
    evalr amtFmt = %trim(%editc(hAmt : 'J'));
    %subst(lineTxt : 1 : 4)   = %char(hId);
    %subst(lineTxt : 6 : 13)  = %char(hKind);
    %subst(lineTxt : 20 : 14) = %char(hDoc);
    %subst(lineTxt : 35 : 12) = %char(hRef);
    %subst(lineTxt : 48 : 12) = amtFmt;
    %subst(lineTxt : 61 : 16) = %char(hSum);
    select;
      when rowIdx = 1;
        HIST1 = lineTxt;
      when rowIdx = 2;
        HIST2 = lineTxt;
      when rowIdx = 3;
        HIST3 = lineTxt;
      when rowIdx = 4;
        HIST4 = lineTxt;
      when rowIdx = 5;
        HIST5 = lineTxt;
    endsl;
  enddo;

  exec sql close hcur;
end-proc;
