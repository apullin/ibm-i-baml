/*
 * baml_prompt.c - BAML Prompt Renderer & LLM HTTP Request Envelope Builder
 */

#include "baml_prompt.h"
#include "baml_sap.h"

#include <stdlib.h>
#include <string.h>

#if ('\n' != 0x0A) || ('{' != 0x7B) || ('0' != 0x30)
#error "baml_prompt.c requires UTF-8/ASCII literal encoding (IBM i: TGTCCSID(1208))"
#endif

typedef struct PStrBuf {
    char *data;
    size_t len;
    size_t cap;
    int oom;
} PStrBuf;

static void psb_init(PStrBuf *b)
{
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->oom = 0;
}

static int psb_reserve(PStrBuf *b, size_t extra)
{
    size_t need;
    if (b->oom) return 0;
    if (extra > ((size_t)-1) - b->len - 1u) {
        b->oom = 1;
        return 0;
    }
    need = b->len + extra + 1u;
    if (need > b->cap) {
        size_t ncap = b->cap ? b->cap : 256u;
        char *np;
        while (ncap < need) {
            if (ncap > (((size_t)-1) >> 1)) {
                ncap = need;
                break;
            }
            ncap *= 2u;
        }
        np = (char *)realloc(b->data, ncap);
        if (!np) {
            b->oom = 1;
            return 0;
        }
        b->data = np;
        b->cap = ncap;
    }
    return 1;
}

static void psb_append(PStrBuf *b, const char *s, size_t n)
{
    if (!psb_reserve(b, n)) return;
    if (n > 0) memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void psb_puts(PStrBuf *b, const char *s)
{
    psb_append(b, s, strlen(s));
}

static int p_hex(unsigned char c)
{
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a') + 10;
    if (c >= 'A' && c <= 'F') return (int)(c - 'A') + 10;
    return -1;
}

static void psb_json_str(PStrBuf *b, const char *s, size_t n)
{
    size_t i;
    psb_append(b, "\"", 1u);
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"':  psb_puts(b, "\\\""); break;
            case '\\': psb_puts(b, "\\\\"); break;
            case '\b': psb_puts(b, "\\b"); break;
            case '\f': psb_puts(b, "\\f"); break;
            case '\n': psb_puts(b, "\\n"); break;
            case '\r': psb_puts(b, "\\r"); break;
            case '\t': psb_puts(b, "\\t"); break;
            default:
                if (c < 0x20u) {
                    static const char hd[] = "0123456789abcdef";
                    char hex[7];
                    hex[0] = '\\'; hex[1] = 'u'; hex[2] = '0'; hex[3] = '0';
                    hex[4] = hd[(c >> 4) & 0xFu];
                    hex[5] = hd[c & 0xFu];
                    hex[6] = '\0';
                    psb_puts(b, hex);
                } else {
                    psb_append(b, (const char *)&s[i], 1u);
                }
                break;
        }
    }
    psb_append(b, "\"", 1u);
}

static void lookup_and_append_var(PStrBuf *sb, const BamlVar *vars, size_t nvars,
                                  const char *name, size_t nlen)
{
    size_t v;
    for (v = 0; v < nvars; v++) {
        if (vars[v].name && strlen(vars[v].name) == nlen &&
            memcmp(vars[v].name, name, nlen) == 0) {
            if (vars[v].val_utf8 && vars[v].val_len > 0) {
                psb_append(sb, vars[v].val_utf8, vars[v].val_len);
            }
            return;
        }
    }
}

/*
 * Render prompt template. Supports:
 *   1. Collision-free EBCDIC-invariant RPG tokens (emitted by baml_ibmi):
 *        <<var:NAME>>  -> variable interpolation (works for `xml`, `nl`, `xab`, etc.!)
 *        <<fmt>>       -> {{ ctx.output_format }}
 *        <<nl>>        -> '\n' (0x0A)
 *        <<xHH>>       -> exact UTF-8 byte 0xHH (note literal '<' is encoded <<x3C>>)
 *   2. Direct UTF-8 Jinja placeholders (for direct C callers):
 *        {{ NAME }}
 *        {{ ctx.output_format }}
 */
int baml_render_prompt(const char *tmpl_utf8,
                       size_t tmpl_len,
                       const BamlVar *vars,
                       size_t nvars,
                       const char *schema_spec,
                       size_t schema_len,
                       char **out_prompt,
                       size_t *out_len)
{
    PStrBuf sb;
    char *cached_fmt = NULL;
    size_t cached_fmt_len = 0;
    size_t i = 0;

    if (!tmpl_utf8 || !out_prompt) return BAML_ERR_NO_CONTENT;
    psb_init(&sb);
    psb_reserve(&sb, tmpl_len + 128u);

    while (i < tmpl_len) {
        if (i + 3u < tmpl_len && tmpl_utf8[i] == '<' && tmpl_utf8[i + 1u] == '<') {
            size_t close = i + 2u;
            while (close + 1u < tmpl_len &&
                   !(tmpl_utf8[close] == '>' && tmpl_utf8[close + 1u] == '>')) {
                close++;
            }
            if (close + 1u < tmpl_len) {
                size_t ts = i + 2u;
                size_t te = close;
                size_t tlen;
                while (ts < te && (tmpl_utf8[ts] == ' ' || tmpl_utf8[ts] == '\t')) ts++;
                while (te > ts && (tmpl_utf8[te - 1u] == ' ' || tmpl_utf8[te - 1u] == '\t')) te--;
                tlen = te - ts;

                if (tlen == 2u && memcmp(tmpl_utf8 + ts, "nl", 2u) == 0) {
                    psb_append(&sb, "\n", 1u);
                } else if (tlen == 3u && memcmp(tmpl_utf8 + ts, "fmt", 3u) == 0) {
                    if (!cached_fmt && schema_spec && schema_len > 0) {
                        int rc = baml_schema_output_format(schema_spec, schema_len,
                                                           &cached_fmt, &cached_fmt_len);
                        if (rc != BAML_OK) {
                            free(sb.data);
                            return rc;
                        }
                    }
                    if (cached_fmt) psb_append(&sb, cached_fmt, cached_fmt_len);
                } else if (tlen == 3u && tmpl_utf8[ts] == 'x') {
                    int v1 = p_hex((unsigned char)tmpl_utf8[ts + 1u]);
                    int v2 = p_hex((unsigned char)tmpl_utf8[ts + 2u]);
                    if (v1 >= 0 && v2 >= 0) {
                        char byte_c = (char)((v1 << 4) | v2);
                        psb_append(&sb, &byte_c, 1u);
                    }
                } else if (tlen > 4u && memcmp(tmpl_utf8 + ts, "var:", 4u) == 0) {
                    lookup_and_append_var(&sb, vars, nvars, tmpl_utf8 + ts + 4u, tlen - 4u);
                }
                i = close + 2u;
                continue;
            }
        } else if (i + 3u < tmpl_len && tmpl_utf8[i] == '{' && tmpl_utf8[i + 1u] == '{') {
            size_t close = i + 2u;
            while (close + 1u < tmpl_len &&
                   !(tmpl_utf8[close] == '}' && tmpl_utf8[close + 1u] == '}')) {
                close++;
            }
            if (close + 1u < tmpl_len) {
                size_t ts = i + 2u;
                size_t te = close;
                size_t tlen;
                while (ts < te && (tmpl_utf8[ts] == ' ' || tmpl_utf8[ts] == '\t')) ts++;
                while (te > ts && (tmpl_utf8[te - 1u] == ' ' || tmpl_utf8[te - 1u] == '\t')) te--;
                tlen = te - ts;

                if (tlen == 17u && memcmp(tmpl_utf8 + ts, "ctx.output_format", 17u) == 0) {
                    if (!cached_fmt && schema_spec && schema_len > 0) {
                        int rc = baml_schema_output_format(schema_spec, schema_len,
                                                           &cached_fmt, &cached_fmt_len);
                        if (rc != BAML_OK) {
                            free(sb.data);
                            return rc;
                        }
                    }
                    if (cached_fmt) psb_append(&sb, cached_fmt, cached_fmt_len);
                } else {
                    lookup_and_append_var(&sb, vars, nvars, tmpl_utf8 + ts, tlen);
                }
                i = close + 2u;
                continue;
            }
        }
        psb_append(&sb, tmpl_utf8 + i, 1u);
        i++;
    }

    free(cached_fmt);
    if (sb.oom) {
        free(sb.data);
        return BAML_ERR_NOMEM;
    }
    if (!sb.data) psb_append(&sb, "", 0u);
    *out_prompt = sb.data;
    if (out_len) *out_len = sb.len;
    return BAML_OK;
}

int baml_build_http_request(const char *provider,
                            const char *model,
                            const char *prompt_utf8,
                            size_t prompt_len,
                            int max_tokens,
                            char **out_json,
                            size_t *out_len)
{
    PStrBuf sb;
    const char *mdl = model ? model : "";
    int mtok = max_tokens > 0 ? max_tokens : 1024;
    char numbuf[32];

    if (!provider || !prompt_utf8 || !out_json) return BAML_ERR_NO_CONTENT;
    psb_init(&sb);

    if (strcmp(provider, "anthropic") == 0) {
        char tmp[16];
        int ti = 0, to = 0;
        unsigned int u = (unsigned int)mtok;
        psb_puts(&sb, "{\"model\":");
        psb_json_str(&sb, mdl, strlen(mdl));
        psb_puts(&sb, ",\"max_tokens\":");
        if (u == 0u) {
            numbuf[to++] = '0';
        } else {
            while (u > 0u) { tmp[ti++] = (char)('0' + (u % 10u)); u /= 10u; }
            while (ti > 0) numbuf[to++] = tmp[--ti];
        }
        numbuf[to] = '\0';
        psb_puts(&sb, numbuf);
        psb_puts(&sb, ",\"messages\":[{\"role\":\"user\",\"content\":");
        psb_json_str(&sb, prompt_utf8, prompt_len);
        psb_puts(&sb, "}]}");
    } else if (strcmp(provider, "ollama") == 0) {
        psb_puts(&sb, "{\"model\":");
        psb_json_str(&sb, mdl, strlen(mdl));
        psb_puts(&sb, ",\"prompt\":");
        psb_json_str(&sb, prompt_utf8, prompt_len);
        psb_puts(&sb, ",\"stream\":false}");
    } else if (strcmp(provider, "openai") == 0) {
        psb_puts(&sb, "{\"model\":");
        psb_json_str(&sb, mdl, strlen(mdl));
        psb_puts(&sb, ",\"messages\":[{\"role\":\"user\",\"content\":");
        psb_json_str(&sb, prompt_utf8, prompt_len);
        psb_puts(&sb, "}]}");
    } else {
        return BAML_ERR_PROVIDER;
    }

    if (sb.oom) {
        free(sb.data);
        return BAML_ERR_NOMEM;
    }
    *out_json = sb.data;
    if (out_len) *out_len = sb.len;
    return BAML_OK;
}
