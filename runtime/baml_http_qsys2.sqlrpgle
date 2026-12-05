**free
// ---------------------------------------------------------------------------
// baml_http_qsys2.sqlrpgle - Production Db2 HTTP Transport for Networked IBM i
//
// Plugs into `<Prefix>_SetTransport(%paddr(Baml_Qsys2Http))` on IBM i
// 7.3 TR11 / 7.4 TR5 / 7.5+ with LAN/HTTPS reachability to:
//   - On-prem Ollama / vLLM (no API key sent)
//   - Anthropic (`BAML_ANTHROPIC_API_KEY`, HTTPS only)
//   - OpenAI (`BAML_OPENAI_API_KEY`, HTTPS only)
//
// Build note: `getenv` requires `BNDDIR('QC2LE')` when binding into a *PGM/*SRVPGM.
// Security note: in production, prefer an IBM i Validation List (*VLDL via
// QsyFindValidationLstEntry) or authority-restricted *DTAARA over job/system
// environment variables, and restrict STRDBMON on sensitive jobs.
// ---------------------------------------------------------------------------
ctl-opt nomain option(*srcstmt);

dcl-pr GetEnvPtr pointer extproc('getenv');
  dcl-parm name pointer value options(*string);
end-pr;

dcl-proc Baml_Qsys2Http export;
  dcl-pi *n int(10);
    dcl-parm url varchar(512) ccsid(*utf8) const;
    dcl-parm provider varchar(256) ccsid(*utf8) const;
    dcl-parm reqBody varchar(32000) ccsid(*utf8) const;
    dcl-parm outResp varchar(32000) ccsid(*utf8);
  end-pi;

  dcl-s apiKeyPtr pointer inz(*null);
  dcl-s apiKey varchar(256) ccsid(*utf8) inz('');
  dcl-s httpOpts varchar(1024) ccsid(*utf8) inz;
  dcl-s isHttps ind inz(*off);
  dcl-s lb char(1) ccsid(*utf8) inz(u'007b'); // '{'
  dcl-s rb char(1) ccsid(*utf8) inz(u'007d'); // '}'

  exec sql set option commit = *none, datfmt = *iso;

  if %len(url) >= 8 and %subst(url : 1 : 8) = 'https://';
    isHttps = *on;
  endif;

  if provider = 'anthropic';
    if not isHttps;
      return 11; // Refuse sending Anthropic API key over cleartext HTTP
    endif;
    apiKeyPtr = GetEnvPtr('BAML_ANTHROPIC_API_KEY');
    if apiKeyPtr <> *null;
      apiKey = %str(apiKeyPtr);
    endif;
    httpOpts = lb + '"connectTimeout":10000,"timeout":60000,'
             + '"header":"content-type,application/json",'
             + '"header":"anthropic-version,2023-06-01",'
             + '"header":"x-api-key,' + apiKey + '"' + rb;
  elseif provider = 'openai';
    if not isHttps;
      return 11; // Refuse sending OpenAI API key over cleartext HTTP
    endif;
    apiKeyPtr = GetEnvPtr('BAML_OPENAI_API_KEY');
    if apiKeyPtr <> *null;
      apiKey = %str(apiKeyPtr);
    endif;
    httpOpts = lb + '"connectTimeout":10000,"timeout":60000,'
             + '"header":"content-type,application/json",'
             + '"header":"Authorization,Bearer ' + apiKey + '"' + rb;
  elseif provider = 'ollama';
    // Never attach cloud API keys to local/LAN Ollama requests
    httpOpts = lb + '"connectTimeout":10000,"timeout":120000,'
             + '"header":"content-type,application/json"' + rb;
  else;
    return 13; // BAML_ERR_PROVIDER
  endif;

  clear outResp;
  exec sql
    select coalesce(varchar(qsys2.http_post(:url, :reqBody, :httpOpts), 32000), '')
      into :outResp
      from sysibm.sysdummy1;

  // Reject both SQL errors (sqlcode < 0) and truncation warnings (SQLSTATE 01004 / sqlcode > 0)
  if sqlcode <> 0 or %len(outResp) = 0;
    return 11; // BAML_ERR_TRANSPORT
  endif;
  return 0;
end-proc;
