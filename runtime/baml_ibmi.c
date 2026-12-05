/*
 * baml_ibmi.c - Native IBM i 7.5 ILE C Bridge for BAML (BAMLRT *SRVPGM)
 *
 * Compiles via CRTCMOD -> TIMI -> SLIC native POWER machine code:
 *   CRTCMOD MODULE(...) SRCSTMF('.../baml_ibmi.c')
 *           LOCALETYPE(*LOCALEUTF) TGTCCSID(1208) SYSIFCOPT(*IFS64IO)
 *
 * Threading model: single-threaded per activation group (holds activation-group
 * diagnostic state and iconv descriptor cache).
 */

#include "baml_sap.h"
#include "baml_prompt.h"

#include <stdlib.h>
#include <string.h>
#include <qtqiconv.h>

#pragma datamodel(P128)
#include "/QSYS.LIB/QOAR.LIB/H.FILE/QRNDTAINTO.MBR"
#pragma datamodel(pop)

#if ('\n' != 0x0A) || ('{' != 0x7B) || ('0' != 0x30)
#error "baml_ibmi.c requires UTF-8/ASCII literal encoding (CRTCMOD TGTCCSID(1208))"
#endif

/* Matching RPG `varchar(32000) ccsid(*utf8)` and `varchar(256) ccsid(*utf8)` */
#define BAML_BUF_MAX    32000u
#define BAML_SMALL_MAX    256u

typedef _Packed struct RpgVar32k {
    unsigned short len;
    char data[BAML_BUF_MAX];
} RpgVar32k;

typedef _Packed struct RpgVar256 {
    unsigned short len;
    char data[BAML_SMALL_MAX];
} RpgVar256;

/* Activation-group-local last diagnostic (reset at entry of every export) */
static BamlDiag g_last_diag;

static void clear_diag(void)
{
    memset(&g_last_diag, 0, sizeof(g_last_diag));
}

static void save_diag(int code, const BamlDiag *d, const char *fallback_msg)
{
    if (d && d->code != 0) {
        g_last_diag = *d;
    } else {
        memset(&g_last_diag, 0, sizeof(g_last_diag));
        g_last_diag.code = code;
        if (fallback_msg) {
            strncpy(g_last_diag.message, fallback_msg, sizeof(g_last_diag.message) - 1u);
        }
    }
}

/* =========================================================================
 * Cached QtqIconvOpen descriptor pool (avoids reopening iconv per call)
 * ========================================================================= */

typedef struct IconvSlot {
    int in_use;
    int to_ccsid;
    int from_ccsid;
    iconv_t cd;
} IconvSlot;

static IconvSlot g_iconv_cache[8];

static int get_iconv(int to_ccsid, int from_ccsid, iconv_t *out_cd)
{
    int i;
    QtqCode_T t, f;
    iconv_t cd;

    for (i = 0; i < 8; i++) {
        if (g_iconv_cache[i].in_use &&
            g_iconv_cache[i].to_ccsid == to_ccsid &&
            g_iconv_cache[i].from_ccsid == from_ccsid) {
            *out_cd = g_iconv_cache[i].cd;
            return 0;
        }
    }

    memset(&t, 0, sizeof(t));
    memset(&f, 0, sizeof(f));
    t.CCSID = to_ccsid;
    f.CCSID = from_ccsid;
    cd = QtqIconvOpen(&t, &f);
    if (cd.return_value == -1) return -1;

    for (i = 0; i < 8; i++) {
        if (!g_iconv_cache[i].in_use) {
            g_iconv_cache[i].in_use = 1;
            g_iconv_cache[i].to_ccsid = to_ccsid;
            g_iconv_cache[i].from_ccsid = from_ccsid;
            g_iconv_cache[i].cd = cd;
            *out_cd = cd;
            return 0;
        }
    }
    /* Cache full: evict slot 0 */
    iconv_close(g_iconv_cache[0].cd);
    g_iconv_cache[0].to_ccsid = to_ccsid;
    g_iconv_cache[0].from_ccsid = from_ccsid;
    g_iconv_cache[0].cd = cd;
    *out_cd = cd;
    return 0;
}

static int cvt_to_utf8(const char *in, size_t inlen, unsigned int from_ccsid,
                       char **out_buf, size_t *out_len)
{
    iconv_t cd;
    size_t cap, rem_in, rem_out;
    char *buf, *ip, *op;

    if (inlen > 16777216u) return -1; /* guard 32-bit size_t * 4 wrap */

    if (from_ccsid == 1208u) {
        buf = (char *)malloc(inlen + 1u);
        if (!buf) return -1;
        if (inlen > 0) memcpy(buf, in, inlen);
        buf[inlen] = '\0';
        *out_buf = buf;
        *out_len = inlen;
        return 0;
    }

    if (get_iconv(1208, (int)from_ccsid, &cd) != 0) return -1;

    cap = inlen * 4u + 16u;
    buf = (char *)malloc(cap);
    if (!buf) return -1;

    ip = (char *)in;
    op = buf;
    rem_in = inlen;
    rem_out = cap - 1u;
    if (iconv(cd, &ip, &rem_in, &op, &rem_out) == (size_t)-1) {
        free(buf);
        return -1;
    }
    *op = '\0';
    *out_buf = buf;
    *out_len = (size_t)(op - buf);
    return 0;
}

static int cvt_utf8_to_job(const char *utf8, size_t inlen, char *out, size_t outcap)
{
    iconv_t cd;
    char *ip, *op;
    size_t rem_in, rem_out;

    if (outcap == 0) return -1;
    if (get_iconv(0, 1208, &cd) != 0) {
        out[0] = '\0';
        return -1;
    }
    ip = (char *)utf8;
    op = out;
    rem_in = inlen;
    rem_out = outcap - 1u;
    iconv(cd, &ip, &rem_in, &op, &rem_out);
    *op = '\0';
    return 0;
}

/* =========================================================================
 * Safe `%PARSER(... : schema)` userParm extraction (no fixed-CHAR overread!)
 * ========================================================================= */

static int is_ascii_baml1(const unsigned char *b)
{
    return b[0] == 0x42u && b[1] == 0x41u && b[2] == 0x4Du &&
           b[3] == 0x4Cu && b[4] == 0x31u && b[5] == 0x3Au;
}

static int is_ebcdic_baml1(const unsigned char *b)
{
    return b[0] == 0xC2u && b[1] == 0xC1u && b[2] == 0xD4u &&
           b[3] == 0xD3u && b[4] == 0xF1u && b[5] == 0x7Au;
}

static int extract_schema_parm(const QrnDiParm_T *parm, char **out_utf8, size_t *out_len)
{
    const unsigned char *p = (const unsigned char *)parm->userParm;
    if (!p) return -1;

    /* 1. Null-terminated literal/dcl-c constant (RPG sets EBCDIC '1' = 0xF1) */
    if ((unsigned char)parm->userParmIsNullTermString == 0xF1u ||
        parm->userParmIsNullTermString == QrnIndOn) {
        size_t n = 0;
        while (n < 32767u && p[n] != 0x00u) n++;
        if (n < 6u || p[n] != 0x00u) return -1;
        if (is_ascii_baml1(p)) {
            return cvt_to_utf8((const char *)p, n, 1208u, out_utf8, out_len);
        }
        if (is_ebcdic_baml1(p)) {
            return cvt_to_utf8((const char *)p, n, 0u, out_utf8, out_len);
        }
        return -1;
    }

    /* 2. RPG VARCHAR (2-byte big-endian length prefix) */
    {
        unsigned int vlen2 = ((unsigned int)p[0] << 8) | (unsigned int)p[1];
        if (vlen2 >= 6u && vlen2 <= 32767u) {
            if (is_ascii_baml1(p + 2)) {
                return cvt_to_utf8((const char *)(p + 2), (size_t)vlen2, 1208u, out_utf8, out_len);
            }
            if (is_ebcdic_baml1(p + 2)) {
                return cvt_to_utf8((const char *)(p + 2), (size_t)vlen2, 0u, out_utf8, out_len);
            }
        }
    }

    /* 3. RPG VARCHAR:4 (4-byte big-endian length prefix) */
    {
        unsigned int vlen4 = ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) |
                             ((unsigned int)p[2] << 8)  | (unsigned int)p[3];
        if (vlen4 >= 6u && vlen4 <= 65535u) {
            if (is_ascii_baml1(p + 4)) {
                return cvt_to_utf8((const char *)(p + 4), (size_t)vlen4, 1208u, out_utf8, out_len);
            }
            if (is_ebcdic_baml1(p + 4)) {
                return cvt_to_utf8((const char *)(p + 4), (size_t)vlen4, 0u, out_utf8, out_len);
            }
        }
    }

    /* Reject unterminated fixed CHAR(N) or unrecognized parameter types safely */
    return -1;
}

/* =========================================================================
 * QOAR/H(QRNDTAINTO) Callback Adapter -> BamlSink
 * ========================================================================= */

typedef struct QrnSinkCtx {
    QrnDiEnv_T *env;
    void *handle;
} QrnSinkCtx;

static void qrn_ss(void *ctx)
{
    QrnSinkCtx *q = (QrnSinkCtx *)ctx;
    q->env->QrnDiStartStruct(q->handle);
}

static void qrn_es(void *ctx)
{
    QrnSinkCtx *q = (QrnSinkCtx *)ctx;
    q->env->QrnDiEndStruct(q->handle);
}

static void qrn_sa(void *ctx)
{
    QrnSinkCtx *q = (QrnSinkCtx *)ctx;
    q->env->QrnDiStartArray(q->handle);
}

static void qrn_ea(void *ctx)
{
    QrnSinkCtx *q = (QrnSinkCtx *)ctx;
    q->env->QrnDiEndArray(q->handle);
}

static void qrn_name(void *ctx, const char *utf8_name, size_t len)
{
    QrnSinkCtx *q = (QrnSinkCtx *)ctx;
    q->env->QrnDiReportNameCcsid(q->handle, (void *)utf8_name, (unsigned int)len, 1208u);
}

static void qrn_val(void *ctx, const char *utf8_val, size_t len)
{
    QrnSinkCtx *q = (QrnSinkCtx *)ctx;
    q->env->QrnDiReportValueCcsid(q->handle, (void *)utf8_val, (unsigned int)len, 1208u);
}

/*
 * Export 1: BAML_DTAINTO - Native RPG DATA-INTO %PARSER callback
 * (Pure SAP: does NOT unwrap HTTP provider envelopes so user schemas with
 *  `choices` or `model`+`response` are never hijacked!)
 */
void BAML_DTAINTO(QrnDiParm_T *parm)
{
    QrnDiEnv_T *env;
    void *h;
    char *utf8_doc = NULL;
    size_t doc_len = 0;
    char *schema_utf8 = NULL;
    size_t schema_len = 0;
    QrnSinkCtx qctx;
    BamlSink sink;
    BamlDiag diag;
    int rc;

    clear_diag();
    if (!parm || !parm->env) return;
    env = parm->env;
    h = parm->handle;
    memset(&diag, 0, sizeof(diag));

    if (!parm->data || parm->dataLen == 0) {
        save_diag(BAML_ERR_NO_CONTENT, NULL, "Empty document passed to DATA-INTO");
        env->QrnDiReportError(h, BAML_ERR_NO_CONTENT, 0u);
        return;
    }

    if (extract_schema_parm(parm, &schema_utf8, &schema_len) != 0) {
        save_diag(BAML_ERR_SCHEMA, NULL,
                  "Missing or invalid BAML1 schema in %PARSER (pass dcl-c literal or varchar)");
        env->QrnDiReportError(h, BAML_ERR_SCHEMA, 0u);
        return;
    }

    if (cvt_to_utf8((const char *)parm->data, (size_t)parm->dataLen,
                    parm->dataCcsid, &utf8_doc, &doc_len) != 0) {
        free(schema_utf8);
        save_diag(BAML_ERR_PARSE, NULL, "CCSID conversion to UTF-8 failed");
        env->QrnDiReportError(h, BAML_ERR_PARSE, 0u);
        return;
    }

    env->QrnDiStart(h);

    qctx.env = env;
    qctx.handle = h;
    memset(&sink, 0, sizeof(sink));
    sink.ctx = &qctx;
    sink.start_struct = qrn_ss;
    sink.end_struct = qrn_es;
    sink.start_array = qrn_sa;
    sink.end_array = qrn_ea;
    sink.report_name = qrn_name;
    sink.report_value = qrn_val;

    rc = baml_sap_parse(utf8_doc, doc_len, schema_utf8, schema_len, &sink, &diag);
    free(utf8_doc);
    free(schema_utf8);

    save_diag(rc, &diag, NULL);
    if (rc != BAML_OK) {
        char trace_utf8[384];
        char trace_job[384];
        strcpy(trace_utf8, "BAML SAP error at [");
        strncat(trace_utf8, diag.path, 100u);
        strcat(trace_utf8, "]: ");
        strncat(trace_utf8, diag.message, 220u);
        if (cvt_utf8_to_job(trace_utf8, strlen(trace_utf8), trace_job, sizeof(trace_job)) == 0) {
            env->QrnDiTrace(h, trace_job, (QrnInd_T)0xF0); /* EBCDIC '0' (*OFF) */
        }
        env->QrnDiReportError(h, rc, 0u);
        return;
    }

    env->QrnDiFinish(h);
}

/* =========================================================================
 * Export 2: BAML_RENDER - Render prompt template + <<fmt>>
 * ========================================================================= */

int BAML_RENDER(const RpgVar32k *tmpl,
                const RpgVar32k *schema,
                int nvars,
                const RpgVar256 *var_names,
                const RpgVar32k *var_vals,
                RpgVar32k *out_prompt)
{
    BamlVar vars[32];
    char name_bufs[32][BAML_SMALL_MAX + 1u];
    int count = nvars;
    int i, rc;
    char *rendered = NULL;
    size_t rlen = 0;

    clear_diag();
    if (!tmpl || !out_prompt) {
        save_diag(BAML_ERR_NO_CONTENT, NULL, "Null argument to BAML_RENDER");
        return BAML_ERR_NO_CONTENT;
    }
    if (count < 0 || count > 32) {
        save_diag(BAML_ERR_SCHEMA, NULL, "BAML_RENDER variable count out of range (0..32)");
        out_prompt->len = 0;
        return BAML_ERR_SCHEMA;
    }

    for (i = 0; i < count; i++) {
        size_t nlen = var_names[i].len;
        if (nlen > BAML_SMALL_MAX) nlen = BAML_SMALL_MAX;
        memcpy(name_bufs[i], var_names[i].data, nlen);
        name_bufs[i][nlen] = '\0';
        vars[i].name = name_bufs[i];
        vars[i].val_utf8 = var_vals[i].data;
        vars[i].val_len = (var_vals[i].len <= BAML_BUF_MAX) ? var_vals[i].len : BAML_BUF_MAX;
    }

    rc = baml_render_prompt(
        tmpl->data,
        (tmpl->len <= BAML_BUF_MAX) ? tmpl->len : BAML_BUF_MAX,
        vars,
        (size_t)count,
        schema ? schema->data : NULL,
        (schema && schema->len <= BAML_BUF_MAX) ? schema->len : 0u,
        &rendered,
        &rlen);

    if (rc != BAML_OK) {
        out_prompt->len = 0;
        save_diag(rc, NULL, "Prompt rendering failed");
        return rc;
    }
    if (rlen > BAML_BUF_MAX) {
        free(rendered);
        out_prompt->len = 0;
        save_diag(BAML_ERR_TRUNCATED, NULL, "Rendered prompt exceeds 32,000-byte buffer");
        return BAML_ERR_TRUNCATED;
    }
    out_prompt->len = (unsigned short)rlen;
    if (rlen > 0) memcpy(out_prompt->data, rendered, rlen);
    free(rendered);
    return BAML_OK;
}

/* =========================================================================
 * Export 3: BAML_HTTPREQ - Build OpenAI / Anthropic / Ollama HTTP JSON body
 * ========================================================================= */

int BAML_HTTPREQ(const RpgVar256 *provider,
                 const RpgVar256 *model,
                 const RpgVar32k *prompt,
                 int max_tokens,
                 RpgVar32k *out_req_json)
{
    char prov_s[BAML_SMALL_MAX + 1u];
    char model_s[BAML_SMALL_MAX + 1u];
    size_t plen, mlen;
    char *req = NULL;
    size_t rlen = 0;
    int rc;

    clear_diag();
    if (!provider || !model || !prompt || !out_req_json) {
        save_diag(BAML_ERR_NO_CONTENT, NULL, "Null argument to BAML_HTTPREQ");
        return BAML_ERR_NO_CONTENT;
    }
    plen = provider->len <= BAML_SMALL_MAX ? provider->len : BAML_SMALL_MAX;
    mlen = model->len <= BAML_SMALL_MAX ? model->len : BAML_SMALL_MAX;
    memcpy(prov_s, provider->data, plen);
    prov_s[plen] = '\0';
    memcpy(model_s, model->data, mlen);
    model_s[mlen] = '\0';

    rc = baml_build_http_request(
        prov_s,
        model_s,
        prompt->data,
        prompt->len <= BAML_BUF_MAX ? prompt->len : BAML_BUF_MAX,
        max_tokens,
        &req,
        &rlen);

    if (rc != BAML_OK) {
        out_req_json->len = 0;
        save_diag(rc, NULL, "Failed to build HTTP request JSON");
        return rc;
    }
    if (rlen > BAML_BUF_MAX) {
        free(req);
        out_req_json->len = 0;
        save_diag(BAML_ERR_TRUNCATED, NULL, "HTTP request JSON exceeds 32,000-byte buffer");
        return BAML_ERR_TRUNCATED;
    }
    out_req_json->len = (unsigned short)rlen;
    if (rlen > 0) memcpy(out_req_json->data, req, rlen);
    free(req);
    return BAML_OK;
}

/* =========================================================================
 * Export 4: BAML_UNWRAP - Provider-keyed HTTP envelope unwrap + error/cutoff check
 * ========================================================================= */

int BAML_UNWRAP(const RpgVar256 *provider,
                const RpgVar32k *http_body,
                RpgVar32k *out_content)
{
    char prov_s[BAML_SMALL_MAX + 1u];
    size_t plen;
    char *content = NULL;
    size_t clen = 0;
    BamlDiag diag;
    int rc;

    clear_diag();
    if (!provider || !http_body || !out_content) {
        save_diag(BAML_ERR_NO_CONTENT, NULL, "Null argument to BAML_UNWRAP");
        return BAML_ERR_NO_CONTENT;
    }
    plen = provider->len <= BAML_SMALL_MAX ? provider->len : BAML_SMALL_MAX;
    memcpy(prov_s, provider->data, plen);
    prov_s[plen] = '\0';

    memset(&diag, 0, sizeof(diag));
    rc = baml_unwrap_provider_response(
        prov_s,
        http_body->data,
        http_body->len <= BAML_BUF_MAX ? http_body->len : BAML_BUF_MAX,
        &content,
        &clen,
        &diag);
    save_diag(rc, &diag, NULL);
    if (rc != BAML_OK) {
        out_content->len = 0;
        return rc;
    }
    if (clen > BAML_BUF_MAX) {
        free(content);
        out_content->len = 0;
        save_diag(BAML_ERR_TRUNCATED, NULL, "Unwrapped assistant text exceeds 32,000-byte buffer");
        return BAML_ERR_TRUNCATED;
    }
    out_content->len = (unsigned short)clen;
    if (clen > 0) memcpy(out_content->data, content, clen);
    free(content);
    return BAML_OK;
}

/* =========================================================================
 * Export 5: BAML_TOJSON - Pure SAP -> Canonical Strict UTF-8 JSON
 * ========================================================================= */

int BAML_TOJSON(const RpgVar32k *raw_input,
                const RpgVar32k *schema,
                RpgVar32k *out_json)
{
    char *clean = NULL;
    size_t clen = 0;
    BamlDiag diag;
    int rc;

    clear_diag();
    if (!raw_input || !schema || !out_json) {
        save_diag(BAML_ERR_NO_CONTENT, NULL, "Null argument to BAML_TOJSON");
        return BAML_ERR_NO_CONTENT;
    }
    memset(&diag, 0, sizeof(diag));

    rc = baml_sap_to_json(
        raw_input->data,
        raw_input->len <= BAML_BUF_MAX ? raw_input->len : BAML_BUF_MAX,
        schema->data,
        schema->len <= BAML_BUF_MAX ? schema->len : BAML_BUF_MAX,
        &clean,
        &clen,
        &diag);
    save_diag(rc, &diag, NULL);

    if (rc != BAML_OK) {
        out_json->len = 0;
        return rc;
    }
    if (clen > BAML_BUF_MAX) {
        free(clean);
        out_json->len = 0;
        save_diag(BAML_ERR_TRUNCATED, NULL, "Canonical JSON exceeds 32,000-byte buffer");
        return BAML_ERR_TRUNCATED;
    }
    out_json->len = (unsigned short)clen;
    if (clen > 0) memcpy(out_json->data, clean, clen);
    free(clean);
    return BAML_OK;
}

/* =========================================================================
 * Export 6: BAML_LASTERR - Retrieve last diagnostic code, path, message
 * ========================================================================= */

int BAML_LASTERR(RpgVar256 *out_path, RpgVar256 *out_msg)
{
    if (out_path) {
        size_t plen = strlen(g_last_diag.path);
        if (plen > BAML_SMALL_MAX) plen = BAML_SMALL_MAX;
        out_path->len = (unsigned short)plen;
        if (plen > 0) memcpy(out_path->data, g_last_diag.path, plen);
    }
    if (out_msg) {
        size_t mlen = strlen(g_last_diag.message);
        if (mlen > BAML_SMALL_MAX) mlen = BAML_SMALL_MAX;
        out_msg->len = (unsigned short)mlen;
        if (mlen > 0) memcpy(out_msg->data, g_last_diag.message, mlen);
    }
    return g_last_diag.code;
}
