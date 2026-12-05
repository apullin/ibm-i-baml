**free
// ---------------------------------------------------------------------------
// baml_transport_dtaq.sqlrpgle - Native IBM i Keyed Data Queue Sidecar Transport
//
// Authentic air-gapped IBM i architecture: the IBM i job makes ZERO outbound
// network calls. Instead, `Baml_DtaqTransport` pushes the UTF-8 BAML request
// onto keyed Data Queue `APULLIN1/BAMLREQ` (`QSYS2.SEND_DATA_QUEUE_UTF8`) and
// blocks on `APULLIN1/BAMLRES` (`QSYS2.RECEIVE_DATA_QUEUE`) matching the same
// 16-byte correlation key, while an off-box gateway (`bridge/dtaq_bridge.py`)
// calls the LLM and posts the HTTP response JSON back into `BAMLRES`.
// ---------------------------------------------------------------------------
ctl-opt nomain option(*srcstmt);

dcl-s g_dtaqLib char(10) inz('APULLIN1');
dcl-s g_reqQ    char(10) inz('BAMLREQ');
dcl-s g_resQ    char(10) inz('BAMLRES');
dcl-s g_waitSec int(10)    inz(90);
dcl-s g_seq     packed(6:0) inz(0);

dcl-pr Baml_DtaqConfig;
  dcl-parm lib char(10) const;
  dcl-parm reqQueue char(10) const;
  dcl-parm resQueue char(10) const;
  dcl-parm waitSeconds int(10) value;
end-pr;

dcl-proc Baml_DtaqConfig export;
  dcl-pi *n;
    dcl-parm lib char(10) const;
    dcl-parm reqQueue char(10) const;
    dcl-parm resQueue char(10) const;
    dcl-parm waitSeconds int(10) value;
  end-pi;
  g_dtaqLib = lib;
  g_reqQ = reqQueue;
  g_resQ = resQueue;
  if waitSeconds > 0;
    g_waitSec = waitSeconds;
  endif;
end-proc;

dcl-proc Baml_DtaqTransport export;
  dcl-pi *n int(10);
    dcl-parm url varchar(512) ccsid(*utf8) const;
    dcl-parm provider varchar(256) ccsid(*utf8) const;
    dcl-parm reqBody varchar(32000) ccsid(*utf8) const;
    dcl-parm outResp varchar(32000) ccsid(*utf8);
  end-pi;

  dcl-ds utf8NlDs;
    nlByte uns(3) inz(10);
    NL char(1) ccsid(*utf8) pos(1);
  end-ds;

  dcl-s corrKey char(16);
  dcl-s tsStr char(26);
  dcl-s payload varchar(32700) ccsid(*utf8);
  dcl-s libName varchar(10);
  dcl-s reqName varchar(10);
  dcl-s resName varchar(10);
  dcl-s waitTime packed(5:0);

  exec sql set option commit = *none, datfmt = *iso;

  clear outResp;
  g_seq += 1;
  tsStr = %char(%timestamp() : *iso0); // YYYYMMDDHHMMSSmmmmmm
  // 16-char correlation key: HHMMSSmmmm + 6-digit sequence
  corrKey = %subst(tsStr : 9 : 10) + %editc(g_seq : 'X');

  payload = provider + NL + url + NL + reqBody;
  libName = %trim(g_dtaqLib);
  reqName = %trim(g_reqQ);
  resName = %trim(g_resQ);
  waitTime = g_waitSec;

  exec sql
    call qsys2.send_data_queue_utf8(
      message_data => :payload,
      data_queue => :reqName,
      data_queue_library => :libName,
      key_data => :corrKey);

  if sqlcode < 0;
    return 11; // BAML_ERR_TRANSPORT
  endif;

  exec sql
    select coalesce(varchar(message_data_utf8, 32000), '')
      into :outResp
      from table(qsys2.receive_data_queue(
        data_queue => :resName,
        data_queue_library => :libName,
        remove => 'YES',
        wait_time => :waitTime,
        key_data => :corrKey,
        key_order => 'EQ'))
      fetch first 1 row only;

  // Reject SQL errors, timeouts (SQLCODE 100), and truncation warnings (SQLSTATE 01004)
  if sqlcode <> 0 or %len(outResp) = 0;
    clear outResp;
    return 11; // BAML_ERR_TRANSPORT
  endif;

  return 0;
end-proc;
