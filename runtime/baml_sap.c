/*
 * baml_sap.c - Schema-Aligned Parser (SAP) & Schema Engine for BAML on IBM i
 *
 * Portable C89/ILE-C implementation. Compiles cleanly on:
 *   - macOS / Linux: cc -Wall -Wextra -Werror -funsigned-char -fsanitize=address,undefined
 *   - IBM i 7.5 ILE C: CRTCMOD LOCALETYPE(*LOCALEUTF) TGTCCSID(1208) -> TIMI
 */

#include "baml_sap.h"

#include <stdlib.h>
#include <string.h>

#if ('\n' != 0x0A) || ('{' != 0x7B) || ('0' != 0x30)
#error "baml_sap.c requires UTF-8/ASCII literal encoding (IBM i: TGTCCSID(1208))"
#endif

/* =========================================================================
 * Arena allocator with mark/reset (16-byte aligned for IBM i *P128 pointers)
 * ========================================================================= */

typedef struct ArenaChunk {
    struct ArenaChunk *next;
    size_t cap;
    size_t used;
} ArenaChunk;

typedef struct Arena {
    ArenaChunk *head;
    int oom;
} Arena;

typedef struct ArenaMark {
    ArenaChunk *chunk;
    size_t used;
} ArenaMark;

static void arena_init(Arena *a)
{
    a->head = NULL;
    a->oom = 0;
}

static void arena_free(Arena *a)
{
    ArenaChunk *c = a->head;
    while (c) {
        ArenaChunk *n = c->next;
        free(c);
        c = n;
    }
    a->head = NULL;
}

static ArenaMark arena_mark(const Arena *a)
{
    ArenaMark m;
    m.chunk = a->head;
    m.used = a->head ? a->head->used : 0u;
    return m;
}

static void arena_reset(Arena *a, ArenaMark m)
{
    while (a->head && a->head != m.chunk) {
        ArenaChunk *n = a->head->next;
        free(a->head);
        a->head = n;
    }
    if (a->head) {
        a->head->used = m.used;
    }
}

/*
 * On IBM i (*P128), every pointer is a 16-byte hardware-tagged capability
 * pointer that MUST reside on a 16-byte boundary relative to space start
 * (otherwise SLIC raises MCH0602). Rounding both hdr_size and every allocation
 * up to 16 bytes guarantees 16-byte alignment on IBM i and 64-bit Unix alike.
 */
static void *arena_alloc(Arena *a, size_t sz)
{
    size_t hdr_size = (sizeof(ArenaChunk) + 15u) & ~(size_t)15u;
    size_t aligned;
    ArenaChunk *c;
    if (sz > ((size_t)-1) - 32u) {
        a->oom = 1;
        return NULL;
    }
    aligned = (sz + 15u) & ~(size_t)15u;
    if (aligned == 0u) aligned = 16u;
    c = a->head;
    if (!c || c->cap - c->used < aligned) {
        size_t chunk_cap = aligned > 4096u ? aligned : 4096u;
        if (chunk_cap > ((size_t)-1) - hdr_size) {
            a->oom = 1;
            return NULL;
        }
        c = (ArenaChunk *)malloc(hdr_size + chunk_cap);
        if (!c) {
            a->oom = 1;
            return NULL;
        }
        c->cap = chunk_cap;
        c->used = 0;
        c->next = a->head;
        a->head = c;
    }
    {
        void *p = (char *)c + hdr_size + c->used;
        c->used += aligned;
        memset(p, 0, sz);
        return p;
    }
}

static char *arena_strndup(Arena *a, const char *s, size_t n)
{
    char *p = (char *)arena_alloc(a, n + 1u);
    if (!p) return NULL;
    if (n > 0) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

/* =========================================================================
 * Growable string buffer (heap-owned for output strings, overflow-safe)
 * ========================================================================= */

typedef struct StrBuf {
    char *data;
    size_t len;
    size_t cap;
    int oom;
} StrBuf;

static void sb_init(StrBuf *b)
{
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->oom = 0;
}

static void sb_free(StrBuf *b)
{
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static int sb_reserve(StrBuf *b, size_t extra)
{
    size_t need;
    if (b->oom) return 0;
    if (extra > ((size_t)-1) - b->len - 1u) {
        b->oom = 1;
        return 0;
    }
    need = b->len + extra + 1u;
    if (need > b->cap) {
        size_t ncap = b->cap ? b->cap : 128u;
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

static void sb_putc(StrBuf *b, char c)
{
    if (!sb_reserve(b, 1u)) return;
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
}

static void sb_append(StrBuf *b, const char *s, size_t n)
{
    if (n == 0) {
        if (!b->data) sb_reserve(b, 0u);
        if (b->data) b->data[b->len] = '\0';
        return;
    }
    if (!sb_reserve(b, n)) return;
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void sb_puts(StrBuf *b, const char *s)
{
    sb_append(b, s, strlen(s));
}

/* =========================================================================
 * Diagnostics helper
 * ========================================================================= */

static int set_diag(BamlDiag *d, int code, const char *path, const char *msg)
{
    if (d) {
        d->code = code;
        if (path) {
            strncpy(d->path, path, sizeof(d->path) - 1u);
            d->path[sizeof(d->path) - 1u] = '\0';
        } else {
            d->path[0] = '\0';
        }
        if (msg) {
            strncpy(d->message, msg, sizeof(d->message) - 1u);
            d->message[sizeof(d->message) - 1u] = '\0';
        } else {
            d->message[0] = '\0';
        }
    }
    return code;
}

/* =========================================================================
 * Locale-independent ASCII / UTF-8 helpers (safe when RPG owns ENTMOD!)
 * ========================================================================= */

static int ascii_isdigit(unsigned char c)
{
    return c >= 0x30u && c <= 0x39u;
}

static int ascii_isalpha(unsigned char c)
{
    return (c >= 0x41u && c <= 0x5Au) || (c >= 0x61u && c <= 0x7Au);
}

static int ascii_isalnum(unsigned char c)
{
    return ascii_isdigit(c) || ascii_isalpha(c);
}

static unsigned char ascii_tolower(unsigned char c)
{
    return (c >= 0x41u && c <= 0x5Au) ? (unsigned char)(c + 0x20u) : c;
}

/* Overflow-safe bounded integer parser (sets *overflow = 1 if |val| > limit) */
static long ascii_strtol_bounded(const char *s, const char **endptr, long limit, int *overflow)
{
    const char *p = s;
    int neg = 0;
    unsigned long val = 0u;
    unsigned long ulim = (limit > 0) ? (unsigned long)limit : 2147483647UL;
    int any = 0;
    int ovf = 0;

    while (*p == ' ' || *p == '\t') p++;
    if (*p == '-') { neg = 1; p++; }
    else if (*p == '+') { p++; }

    while (ascii_isdigit((unsigned char)*p)) {
        unsigned long d = (unsigned long)((unsigned char)*p - 0x30u);
        any = 1;
        if (val > (ulim - d) / 10u) {
            ovf = 1;
        } else {
            val = val * 10u + d;
        }
        p++;
    }
    if (endptr) *endptr = any ? p : s;
    if (overflow) *overflow = ovf;
    if (ovf) return neg ? -limit : limit;
    return neg ? -(long)val : (long)val;
}

static double ascii_strtod_simple(const char *s, const char **endptr)
{
    const char *p = s;
    int neg = 0;
    double val = 0.0;
    double frac = 0.1;
    int any = 0;

    while (*p == ' ' || *p == '\t') p++;
    if (*p == '-') { neg = 1; p++; }
    else if (*p == '+') { p++; }
    while (ascii_isdigit((unsigned char)*p)) {
        any = 1;
        val = val * 10.0 + (double)((unsigned char)*p - 0x30u);
        p++;
    }
    if (*p == '.') {
        p++;
        while (ascii_isdigit((unsigned char)*p)) {
            any = 1;
            val += (double)((unsigned char)*p - 0x30u) * frac;
            frac *= 0.1;
            p++;
        }
    }
    if (any && (*p == 'e' || *p == 'E')) {
        const char *ep = NULL;
        int ovf = 0;
        long expv = ascii_strtol_bounded(p + 1, &ep, 308L, &ovf);
        if (ep != p + 1 && !ovf) {
            p = ep;
            while (expv > 0) { val *= 10.0; expv--; }
            while (expv < 0) { val *= 0.1; expv++; }
        }
    }
    if (endptr) *endptr = any ? p : s;
    return neg ? -val : val;
}

static void ascii_int_to_str(int n, char *buf)
{
    char tmp[16];
    int i = 0, o = 0;
    unsigned int u;
    if (n < 0) {
        buf[o++] = '-';
        u = (unsigned int)(-(n + 1)) + 1u;
    } else {
        u = (unsigned int)n;
    }
    if (u == 0u) {
        buf[o++] = '0';
        buf[o] = '\0';
        return;
    }
    while (u > 0u) {
        tmp[i++] = (char)('0' + (u % 10u));
        u /= 10u;
    }
    while (i > 0) buf[o++] = tmp[--i];
    buf[o] = '\0';
}

static int hex_val(unsigned char c)
{
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a') + 10;
    if (c >= 'A' && c <= 'F') return (int)(c - 'A') + 10;
    return -1;
}

static char *pct_decode(Arena *a, const char *s, size_t n)
{
    char *out = (char *)arena_alloc(a, n + 1u);
    size_t i = 0, o = 0;
    if (!out) return NULL;
    while (i < n) {
        if (s[i] == '%' && i + 2u < n) {
            int hi = hex_val((unsigned char)s[i + 1u]);
            int lo = hex_val((unsigned char)s[i + 2u]);
            if (hi >= 0 && lo >= 0) {
                out[o++] = (char)((hi << 4) | lo);
                i += 3u;
                continue;
            }
        }
        out[o++] = s[i++];
    }
    out[o] = '\0';
    return out;
}

/* Case-insensitive exact ASCII match */
static int ascii_ieq(const char *a, const char *b)
{
    while (*a && *b) {
        if (ascii_tolower((unsigned char)*a++) != ascii_tolower((unsigned char)*b++))
            return 0;
    }
    return *a == '\0' && *b == '\0';
}

static int ascii_ieq_n(const char *a, size_t alen, const char *b)
{
    size_t i = 0;
    while (i < alen && b[i] != '\0') {
        if (ascii_tolower((unsigned char)a[i]) != ascii_tolower((unsigned char)b[i]))
            return 0;
        i++;
    }
    return i == alen && b[i] == '\0';
}

/* Normalized identifier match: strips '_', '-', spaces, '.' and compares case-insensitively */
static int norm_eq(const char *a, const char *b)
{
    const unsigned char *pa = (const unsigned char *)a;
    const unsigned char *pb = (const unsigned char *)b;
    for (;;) {
        while (*pa && (*pa == '_' || *pa == '-' || *pa == ' ' || *pa == '.')) pa++;
        while (*pb && (*pb == '_' || *pb == '-' || *pb == ' ' || *pb == '.')) pb++;
        if (!*pa || !*pb) return *pa == '\0' && *pb == '\0';
        if (ascii_tolower(*pa++) != ascii_tolower(*pb++)) return 0;
    }
}

/* Case-insensitive word-boundary search for needle inside haystack */
static int contains_ci_token(const char *hay, const char *needle)
{
    size_t nlen = strlen(needle);
    size_t hlen = strlen(hay);
    size_t i;
    if (nlen == 0 || nlen > hlen) return 0;
    for (i = 0; i + nlen <= hlen; i++) {
        size_t j;
        int match = 1;
        for (j = 0; j < nlen; j++) {
            if (ascii_tolower((unsigned char)hay[i + j]) != ascii_tolower((unsigned char)needle[j])) {
                match = 0;
                break;
            }
        }
        if (match) {
            int left_ok = (i == 0) || !ascii_isalnum((unsigned char)hay[i - 1u]);
            int right_ok = (i + nlen == hlen) || !ascii_isalnum((unsigned char)hay[i + nlen]);
            if (left_ok && right_ok) return 1;
        }
    }
    return 0;
}

/* Bounded memmem (never reads past hay_len even when hay is not NUL-terminated) */
static const char *find_bytes(const char *hay, size_t hay_len, const char *needle, size_t nlen)
{
    size_t i;
    if (nlen == 0 || nlen > hay_len) return NULL;
    for (i = 0; i + nlen <= hay_len; i++) {
        if (hay[i] == needle[0] && memcmp(hay + i, needle, nlen) == 0)
            return hay + i;
    }
    return NULL;
}

/* =========================================================================
 * BAML1 Schema AST & Parser
 * ========================================================================= */

typedef enum TypeKind {
    TY_STR = 1,
    TY_INT,
    TY_FLT,
    TY_DEC,
    TY_BOOL,
    TY_OPT,
    TY_ARR,
    TY_REF
} TypeKind;

typedef struct BamlType {
    TypeKind kind;
    int param1;             /* str: maxBytes; int: digits(3/5/10/20); dec: prec; arr: maxDim */
    int param2;             /* dec: scale */
    char *ref_name;         /* TY_REF */
    struct BamlType *inner; /* TY_OPT, TY_ARR */
} BamlType;

typedef struct StrList {
    char *str;
    struct StrList *next;
} StrList;

typedef struct EnumItem {
    char *canonical;
    StrList *aliases;
    struct EnumItem *next;
} EnumItem;

typedef struct ClassField {
    char *rpg_name;
    BamlType *type;
    StrList *aliases;
    int has_min;
    int min_exclusive;
    double min_val;
    int has_max;
    int max_exclusive;
    double max_val;
    int nonempty;
    struct ClassField *next;
} ClassField;

typedef struct UnionArm {
    char *rpg_field;
    char *tag_name;
    BamlType *type;
    struct UnionArm *next;
} UnionArm;

typedef enum DefKind {
    DEF_ENUM = 1,
    DEF_CLASS,
    DEF_UNION
} DefKind;

typedef struct BamlDef {
    DefKind kind;
    char *name;
    EnumItem *enum_items;
    ClassField *fields;
    char *disc_field;
    UnionArm *arms;
    struct BamlDef *next;
} BamlDef;

typedef struct BamlSchema {
    BamlType *root;
    BamlDef *defs;
} BamlSchema;

static BamlDef *find_def(const BamlSchema *sc, const char *name)
{
    BamlDef *d = sc->defs;
    while (d) {
        if (strcmp(d->name, name) == 0) return d;
        d = d->next;
    }
    return NULL;
}

static BamlType *parse_type_expr(Arena *a, const char **p, const char *end)
{
    const char *s = *p;
    const char *id_start;
    size_t id_len;
    BamlType *t;
    int ovf = 0;

    while (s < end && *s == ' ') s++;
    id_start = s;
    while (s < end && (ascii_isalnum((unsigned char)*s) || *s == '_')) s++;
    id_len = (size_t)(s - id_start);
    if (id_len == 0) return NULL;

    t = (BamlType *)arena_alloc(a, sizeof(BamlType));
    if (!t) return NULL;

    if (id_len == 3 && strncmp(id_start, "str", 3) == 0) {
        t->kind = TY_STR;
        t->param1 = 0;
        if (s < end && *s == '(') {
            s++;
            t->param1 = (int)ascii_strtol_bounded(s, &s, 1000000L, &ovf);
            if (ovf || s >= end || *s != ')') return NULL;
            s++;
        }
    } else if (id_len == 3 && strncmp(id_start, "int", 3) == 0) {
        t->kind = TY_INT;
        t->param1 = 10;
        if (s < end && *s == '(') {
            s++;
            t->param1 = (int)ascii_strtol_bounded(s, &s, 64L, &ovf);
            if (ovf || s >= end || *s != ')') return NULL;
            s++;
        }
    } else if (id_len == 3 && strncmp(id_start, "flt", 3) == 0) {
        t->kind = TY_FLT;
    } else if (id_len == 4 && strncmp(id_start, "bool", 4) == 0) {
        t->kind = TY_BOOL;
    } else if (id_len == 3 && strncmp(id_start, "dec", 3) == 0) {
        if (s >= end || *s != '(') return NULL;
        s++;
        t->kind = TY_DEC;
        t->param1 = (int)ascii_strtol_bounded(s, &s, 63L, &ovf);
        if (ovf) return NULL;
        if (s < end && *s == '.') {
            s++;
            t->param2 = (int)ascii_strtol_bounded(s, &s, 63L, &ovf);
            if (ovf) return NULL;
        } else {
            t->param2 = 0;
        }
        if (s >= end || *s != ')') return NULL;
        s++;
        if (t->param1 < 1 || t->param1 > 63 || t->param2 < 0 || t->param2 > t->param1)
            return NULL;
    } else if (id_len == 3 && strncmp(id_start, "opt", 3) == 0) {
        if (s >= end || *s != '(') return NULL;
        s++;
        t->kind = TY_OPT;
        t->inner = parse_type_expr(a, &s, end);
        if (!t->inner || s >= end || *s != ')') return NULL;
        s++;
    } else if (id_len == 3 && strncmp(id_start, "arr", 3) == 0) {
        if (s >= end || *s != '(') return NULL;
        s++;
        t->kind = TY_ARR;
        t->param1 = (int)ascii_strtol_bounded(s, &s, 32767L, &ovf);
        if (ovf || s >= end || *s != ',') return NULL;
        s++;
        t->inner = parse_type_expr(a, &s, end);
        if (!t->inner || s >= end || *s != ')') return NULL;
        s++;
    } else if (id_len == 3 && strncmp(id_start, "ref", 3) == 0) {
        const char *rstart;
        if (s >= end || *s != '(') return NULL;
        s++;
        rstart = s;
        while (s < end && *s != ')') s++;
        if (s >= end || s == rstart) return NULL;
        t->kind = TY_REF;
        t->ref_name = pct_decode(a, rstart, (size_t)(s - rstart));
        s++;
    } else {
        return NULL;
    }

    *p = s;
    return t;
}

static const char *find_top_delim(const char *s, const char *end, char d1, char d2)
{
    int depth = 0;
    while (s < end) {
        if (*s == '(') depth++;
        else if (*s == ')' && depth > 0) depth--;
        else if (depth == 0 && (*s == d1 || (d2 && *s == d2))) return s;
        s++;
    }
    return end;
}

static int parse_schema(Arena *a, const char *spec, size_t len, BamlSchema *out)
{
    const char *p = spec;
    const char *end = spec + len;
    BamlDef **def_tail = &out->defs;

    memset(out, 0, sizeof(*out));
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    while (end > p && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n' || end[-1] == '\0'))
        end--;

    if ((size_t)(end - p) < 11u || strncmp(p, "BAML1:root=", 11) != 0)
        return BAML_ERR_SCHEMA;
    p += 11;

    {
        const char *semi = find_top_delim(p, end, ';', 0);
        const char *tp = p;
        out->root = parse_type_expr(a, &tp, semi);
        if (!out->root || tp != semi) return BAML_ERR_SCHEMA;
        p = (semi < end) ? semi + 1 : end;
    }

    while (p < end) {
        const char *seg_end = find_top_delim(p, end, ';', 0);
        if (seg_end > p) {
            const char *eq;
            BamlDef *def;
            if (seg_end - p < 4 || p[1] != ':') return BAML_ERR_SCHEMA;
            eq = find_top_delim(p + 2, seg_end, '=', 0);
            if (eq >= seg_end) return BAML_ERR_SCHEMA;

            def = (BamlDef *)arena_alloc(a, sizeof(BamlDef));
            if (!def) return BAML_ERR_NOMEM;
            def->name = pct_decode(a, p + 2, (size_t)(eq - (p + 2)));

            if (p[0] == 'E') {
                const char *ip = eq + 1;
                EnumItem **itail = &def->enum_items;
                def->kind = DEF_ENUM;
                while (ip < seg_end) {
                    const char *ic = find_top_delim(ip, seg_end, ',', 0);
                    const char *sl = find_top_delim(ip, ic, '/', 0);
                    EnumItem *ei = (EnumItem *)arena_alloc(a, sizeof(EnumItem));
                    if (!ei) return BAML_ERR_NOMEM;
                    ei->canonical = pct_decode(a, ip, (size_t)(sl - ip));
                    if (sl < ic) {
                        const char *ap = sl + 1;
                        StrList **atail = &ei->aliases;
                        while (ap <= ic) {
                            const char *ns = find_top_delim(ap, ic, '/', 0);
                            StrList *al = (StrList *)arena_alloc(a, sizeof(StrList));
                            if (!al) return BAML_ERR_NOMEM;
                            al->str = pct_decode(a, ap, (size_t)(ns - ap));
                            *atail = al;
                            atail = &al->next;
                            if (ns >= ic) break;
                            ap = ns + 1;
                        }
                    }
                    *itail = ei;
                    itail = &ei->next;
                    ip = (ic < seg_end) ? ic + 1 : seg_end;
                }
            } else if (p[0] == 'C') {
                const char *fp = eq + 1;
                ClassField **ftail = &def->fields;
                def->kind = DEF_CLASS;
                while (fp < seg_end) {
                    const char *fc = find_top_delim(fp, seg_end, ',', 0);
                    const char *colon = find_top_delim(fp, fc, ':', 0);
                    const char *tp;
                    ClassField *cf;
                    if (colon >= fc) return BAML_ERR_SCHEMA;
                    cf = (ClassField *)arena_alloc(a, sizeof(ClassField));
                    if (!cf) return BAML_ERR_NOMEM;
                    cf->rpg_name = pct_decode(a, fp, (size_t)(colon - fp));
                    tp = colon + 1;
                    cf->type = parse_type_expr(a, &tp, fc);
                    if (!cf->type) return BAML_ERR_SCHEMA;
                    while (tp < fc) {
                        if (*tp == '/') {
                            StrList **atail = &cf->aliases;
                            while (*atail) atail = &(*atail)->next;
                            tp++;
                            {
                                const char *ne = find_top_delim(tp, fc, '/', '?');
                                StrList *al = (StrList *)arena_alloc(a, sizeof(StrList));
                                if (!al) return BAML_ERR_NOMEM;
                                al->str = pct_decode(a, tp, (size_t)(ne - tp));
                                *atail = al;
                                tp = ne;
                            }
                        } else if (*tp == '?') {
                            const char *ne;
                            tp++;
                            ne = find_top_delim(tp, fc, '?', '/');
                            if (ne - tp >= 4 && strncmp(tp, "min=", 4) == 0) {
                                cf->has_min = 1;
                                cf->min_exclusive = 0;
                                cf->min_val = ascii_strtod_simple(tp + 4, NULL);
                            } else if (ne - tp >= 3 && strncmp(tp, "gt=", 3) == 0) {
                                cf->has_min = 1;
                                cf->min_exclusive = 1;
                                cf->min_val = ascii_strtod_simple(tp + 3, NULL);
                            } else if (ne - tp >= 4 && strncmp(tp, "max=", 4) == 0) {
                                cf->has_max = 1;
                                cf->max_exclusive = 0;
                                cf->max_val = ascii_strtod_simple(tp + 4, NULL);
                            } else if (ne - tp >= 3 && strncmp(tp, "lt=", 3) == 0) {
                                cf->has_max = 1;
                                cf->max_exclusive = 1;
                                cf->max_val = ascii_strtod_simple(tp + 3, NULL);
                            } else if (ne - tp == 8 && strncmp(tp, "nonempty", 8) == 0) {
                                cf->nonempty = 1;
                            } else {
                                return BAML_ERR_SCHEMA;
                            }
                            tp = ne;
                        } else {
                            return BAML_ERR_SCHEMA;
                        }
                    }
                    *ftail = cf;
                    ftail = &cf->next;
                    fp = (fc < seg_end) ? fc + 1 : seg_end;
                }
            } else if (p[0] == 'U') {
                const char *up = eq + 1;
                const char *dc = find_top_delim(up, seg_end, ',', 0);
                UnionArm **utail = &def->arms;
                def->kind = DEF_UNION;
                if (dc >= seg_end) return BAML_ERR_SCHEMA;
                def->disc_field = pct_decode(a, up, (size_t)(dc - up));
                up = dc + 1;
                while (up < seg_end) {
                    const char *ac = find_top_delim(up, seg_end, ',', 0);
                    const char *c1 = find_top_delim(up, ac, ':', 0);
                    const char *c2 = (c1 < ac) ? find_top_delim(c1 + 1, ac, ':', 0) : ac;
                    const char *tp;
                    UnionArm *arm;
                    if (c1 >= ac || c2 >= ac) return BAML_ERR_SCHEMA;
                    arm = (UnionArm *)arena_alloc(a, sizeof(UnionArm));
                    if (!arm) return BAML_ERR_NOMEM;
                    arm->rpg_field = pct_decode(a, up, (size_t)(c1 - up));
                    arm->tag_name = pct_decode(a, c1 + 1, (size_t)(c2 - (c1 + 1)));
                    tp = c2 + 1;
                    arm->type = parse_type_expr(a, &tp, ac);
                    if (!arm->type || tp != ac) return BAML_ERR_SCHEMA;
                    *utail = arm;
                    utail = &arm->next;
                    up = (ac < seg_end) ? ac + 1 : seg_end;
                }
            } else {
                return BAML_ERR_SCHEMA;
            }

            *def_tail = def;
            def_tail = &def->next;
        }
        p = (seg_end < end) ? seg_end + 1 : end;
    }

    return a->oom ? BAML_ERR_NOMEM : BAML_OK;
}

/* =========================================================================
 * Tolerant / Repairing JSON-ish Value AST (handles broken LLM syntax)
 * ========================================================================= */

typedef enum JKind {
    J_NULL = 1,
    J_BOOL,
    J_STR,
    J_ARR,
    J_OBJ
} JKind;

typedef struct JVal JVal;

typedef struct JMember {
    char *key;
    JVal *val;
    struct JMember *next;
} JMember;

typedef struct JElem {
    JVal *val;
    struct JElem *next;
} JElem;

struct JVal {
    JKind kind;
    int bool_val;
    char *str;
    size_t str_len;
    int was_quoted;
    JElem *elems;
    JMember *members;
};

typedef struct Lex {
    Arena *a;
    const char *s;
    size_t pos;
    size_t len;
} Lex;

static void skip_ws_and_comments(Lex *lx)
{
    while (lx->pos < lx->len) {
        unsigned char c = (unsigned char)lx->s[lx->pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            lx->pos++;
        } else if (c == '/' && lx->pos + 1u < lx->len && lx->s[lx->pos + 1u] == '/') {
            lx->pos += 2u;
            while (lx->pos < lx->len && lx->s[lx->pos] != '\n') lx->pos++;
        } else if (c == '/' && lx->pos + 1u < lx->len && lx->s[lx->pos + 1u] == '*') {
            lx->pos += 2u;
            while (lx->pos + 1u < lx->len &&
                   !(lx->s[lx->pos] == '*' && lx->s[lx->pos + 1u] == '/')) {
                lx->pos++;
            }
            if (lx->pos + 1u < lx->len) lx->pos += 2u;
            else lx->pos = lx->len;
        } else {
            break;
        }
    }
}

/* Encode Unicode codepoint to valid UTF-8; replace NUL and lone surrogates with U+FFFD */
static void append_utf8_cp(StrBuf *sb, unsigned int cp)
{
    if (cp == 0u || (cp >= 0xD800u && cp <= 0xDFFFu) || cp > 0x10FFFFu) {
        cp = 0xFFFDu;
    }
    if (cp <= 0x7Fu) {
        sb_putc(sb, (char)cp);
    } else if (cp <= 0x7FFu) {
        sb_putc(sb, (char)(0xC0u | (cp >> 6)));
        sb_putc(sb, (char)(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        sb_putc(sb, (char)(0xE0u | (cp >> 12)));
        sb_putc(sb, (char)(0x80u | ((cp >> 6) & 0x3Fu)));
        sb_putc(sb, (char)(0x80u | (cp & 0x3Fu)));
    } else {
        sb_putc(sb, (char)(0xF0u | (cp >> 18)));
        sb_putc(sb, (char)(0x80u | ((cp >> 12) & 0x3Fu)));
        sb_putc(sb, (char)(0x80u | ((cp >> 6) & 0x3Fu)));
        sb_putc(sb, (char)(0x80u | (cp & 0x3Fu)));
    }
}

/*
 * Check if a quote at `qpos` actually closes a JSON string (works for both " and '!),
 * vs. an unescaped inner quote (`"24" monitor"`) or apostrophe (`'Customer's box'`).
 */
static int is_closing_quote(const Lex *lx, size_t qpos, int is_key)
{
    size_t p = qpos + 1u;
    while (p < lx->len && (lx->s[p] == ' ' || lx->s[p] == '\t' || lx->s[p] == '\r'))
        p++;
    if (p >= lx->len) return 1;
    if (is_key) return lx->s[p] == ':';
    if (lx->s[p] == ',' || lx->s[p] == '}' || lx->s[p] == ']') return 1;
    if (lx->s[p] == '/' && p + 1u < lx->len && (lx->s[p + 1u] == '/' || lx->s[p + 1u] == '*'))
        return 1;
    if (lx->s[p] == '\n') {
        while (p < lx->len && (lx->s[p] == ' ' || lx->s[p] == '\t' || lx->s[p] == '\r' || lx->s[p] == '\n'))
            p++;
        if (p >= lx->len) return 1;
        if (lx->s[p] == '}' || lx->s[p] == ']' || lx->s[p] == '"' || lx->s[p] == '\'')
            return 1;
        /* Also recognize unquoted key `identifier:` after a missing-comma newline */
        if (ascii_isalpha((unsigned char)lx->s[p]) || lx->s[p] == '_') {
            size_t k = p;
            while (k < lx->len && (ascii_isalnum((unsigned char)lx->s[k]) || lx->s[k] == '_' || lx->s[k] == '-'))
                k++;
            while (k < lx->len && (lx->s[k] == ' ' || lx->s[k] == '\t')) k++;
            if (k < lx->len && lx->s[k] == ':') return 1;
        }
    }
    return 0;
}

static char *parse_quoted_str(Lex *lx, char quote, int is_key, size_t *out_len)
{
    StrBuf sb;
    char *res;
    sb_init(&sb);
    lx->pos++; /* skip opening quote */
    while (lx->pos < lx->len) {
        char c = lx->s[lx->pos];
        if (c == '\\' && lx->pos + 1u < lx->len) {
            char esc = lx->s[lx->pos + 1u];
            lx->pos += 2u;
            switch (esc) {
                case '"':  sb_putc(&sb, '"'); break;
                case '\'': sb_putc(&sb, '\''); break;
                case '\\': sb_putc(&sb, '\\'); break;
                case '/':  sb_putc(&sb, '/'); break;
                case 'b':  sb_putc(&sb, '\b'); break;
                case 'f':  sb_putc(&sb, '\f'); break;
                case 'n':  sb_putc(&sb, '\n'); break;
                case 'r':  sb_putc(&sb, '\r'); break;
                case 't':  sb_putc(&sb, '\t'); break;
                case 'u':
                    if (lx->pos + 4u <= lx->len) {
                        int h0 = hex_val((unsigned char)lx->s[lx->pos]);
                        int h1 = hex_val((unsigned char)lx->s[lx->pos + 1u]);
                        int h2 = hex_val((unsigned char)lx->s[lx->pos + 2u]);
                        int h3 = hex_val((unsigned char)lx->s[lx->pos + 3u]);
                        if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
                            unsigned int cp = (unsigned int)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                            lx->pos += 4u;
                            if (cp >= 0xD800u && cp <= 0xDBFFu &&
                                lx->pos + 6u <= lx->len &&
                                lx->s[lx->pos] == '\\' && lx->s[lx->pos + 1u] == 'u') {
                                int l0 = hex_val((unsigned char)lx->s[lx->pos + 2u]);
                                int l1 = hex_val((unsigned char)lx->s[lx->pos + 3u]);
                                int l2 = hex_val((unsigned char)lx->s[lx->pos + 4u]);
                                int l3 = hex_val((unsigned char)lx->s[lx->pos + 5u]);
                                if (l0 >= 0 && l1 >= 0 && l2 >= 0 && l3 >= 0) {
                                    unsigned int low = (unsigned int)((l0 << 12) | (l1 << 8) | (l2 << 4) | l3);
                                    if (low >= 0xDC00u && low <= 0xDFFFu) {
                                        cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                                        lx->pos += 6u;
                                    }
                                }
                            }
                            append_utf8_cp(&sb, cp);
                            break;
                        }
                    }
                    sb_putc(&sb, 'u');
                    break;
                default:
                    sb_putc(&sb, esc);
                    break;
            }
        } else if (c == quote) {
            if (is_closing_quote(lx, lx->pos, is_key)) {
                lx->pos++;
                break;
            }
            sb_putc(&sb, c);
            lx->pos++;
        } else {
            sb_putc(&sb, c);
            lx->pos++;
        }
    }
    if (out_len) *out_len = sb.len;
    res = arena_strndup(lx->a, sb.data ? sb.data : "", sb.len);
    sb_free(&sb);
    return res;
}

static JVal *parse_jval(Lex *lx, int depth);

static JVal *parse_jobj(Lex *lx, int depth)
{
    JVal *v = (JVal *)arena_alloc(lx->a, sizeof(JVal));
    JMember **mtail;
    if (!v) return NULL;
    v->kind = J_OBJ;
    mtail = &v->members;
    lx->pos++; /* skip '{' */

    while (lx->pos < lx->len) {
        char *key = NULL;
        size_t klen = 0;
        JVal *mval;
        JMember *m;

        skip_ws_and_comments(lx);
        if (lx->pos >= lx->len) break;
        if (lx->s[lx->pos] == '}') {
            lx->pos++;
            break;
        }
        if (lx->s[lx->pos] == ',') {
            lx->pos++;
            continue;
        }
        if (lx->s[lx->pos] == ']') break;

        if (lx->s[lx->pos] == '"' || lx->s[lx->pos] == '\'') {
            key = parse_quoted_str(lx, lx->s[lx->pos], 1, &klen);
        } else {
            size_t start = lx->pos;
            while (lx->pos < lx->len && lx->s[lx->pos] != ':' &&
                   lx->s[lx->pos] != '}' && lx->s[lx->pos] != '\n' &&
                   lx->s[lx->pos] != ',') {
                lx->pos++;
            }
            {
                size_t endk = lx->pos;
                while (endk > start && (lx->s[endk - 1u] == ' ' || lx->s[endk - 1u] == '\t' || lx->s[endk - 1u] == '\r'))
                    endk--;
                if (endk == start) break;
                key = arena_strndup(lx->a, lx->s + start, endk - start);
            }
        }

        skip_ws_and_comments(lx);
        if (lx->pos < lx->len && lx->s[lx->pos] == ':') {
            lx->pos++;
        } else {
            break;
        }

        skip_ws_and_comments(lx);
        if (lx->pos >= lx->len) break;

        mval = parse_jval(lx, depth + 1);
        if (!mval) break;

        m = (JMember *)arena_alloc(lx->a, sizeof(JMember));
        if (!m) return NULL;
        m->key = key;
        m->val = mval;
        *mtail = m;
        mtail = &m->next;

        skip_ws_and_comments(lx);
        if (lx->pos < lx->len && lx->s[lx->pos] == ',') {
            lx->pos++;
        }
    }
    return v;
}

static JVal *parse_jarr(Lex *lx, int depth)
{
    JVal *v = (JVal *)arena_alloc(lx->a, sizeof(JVal));
    JElem **etail;
    if (!v) return NULL;
    v->kind = J_ARR;
    etail = &v->elems;
    lx->pos++; /* skip '[' */

    while (lx->pos < lx->len) {
        JVal *ev;
        JElem *el;
        skip_ws_and_comments(lx);
        if (lx->pos >= lx->len) break;
        if (lx->s[lx->pos] == ']') {
            lx->pos++;
            break;
        }
        if (lx->s[lx->pos] == ',') {
            lx->pos++;
            continue;
        }
        if (lx->s[lx->pos] == '}') break;

        ev = parse_jval(lx, depth + 1);
        if (!ev) break;
        el = (JElem *)arena_alloc(lx->a, sizeof(JElem));
        if (!el) return NULL;
        el->val = ev;
        *etail = el;
        etail = &el->next;

        skip_ws_and_comments(lx);
        if (lx->pos < lx->len && lx->s[lx->pos] == ',') {
            lx->pos++;
        }
    }
    return v;
}

static JVal *parse_jval(Lex *lx, int depth)
{
    JVal *v;
    if (depth > 64) return NULL;
    skip_ws_and_comments(lx);
    if (lx->pos >= lx->len) return NULL;

    if (lx->s[lx->pos] == '{') return parse_jobj(lx, depth);
    if (lx->s[lx->pos] == '[') return parse_jarr(lx, depth);

    if (lx->s[lx->pos] == '"' || lx->s[lx->pos] == '\'') {
        size_t slen = 0;
        char *s = parse_quoted_str(lx, lx->s[lx->pos], 0, &slen);
        v = (JVal *)arena_alloc(lx->a, sizeof(JVal));
        if (!v) return NULL;
        v->kind = J_STR;
        v->str = s;
        v->str_len = slen;
        v->was_quoted = 1;
        return v;
    }

    /* Unquoted atom (number, true/false/null, bare currency, bare enum) */
    {
        size_t start = lx->pos;
        while (lx->pos < lx->len) {
            char c = lx->s[lx->pos];
            if (c == ',' || c == '}' || c == ']' || c == '\n' || c == '\r')
                break;
            /* Stop before whitespace-preceded line or block comments (preserves http://) */
            if (c == '/' && lx->pos > start &&
                (lx->s[lx->pos - 1u] == ' ' || lx->s[lx->pos - 1u] == '\t') &&
                lx->pos + 1u < lx->len &&
                (lx->s[lx->pos + 1u] == '/' || lx->s[lx->pos + 1u] == '*')) {
                break;
            }
            lx->pos++;
            /* Allow thousands comma ONLY inside unquoted $-prefixed currency ($1,250.50) */
            if (lx->pos < lx->len && lx->s[lx->pos] == ',' &&
                (lx->s[start] == '$' || (lx->s[start] == '(' && start + 1u < lx->len && lx->s[start + 1u] == '$')) &&
                lx->pos > start && ascii_isdigit((unsigned char)lx->s[lx->pos - 1u]) &&
                lx->pos + 3u < lx->len &&
                ascii_isdigit((unsigned char)lx->s[lx->pos + 1u]) &&
                ascii_isdigit((unsigned char)lx->s[lx->pos + 2u]) &&
                ascii_isdigit((unsigned char)lx->s[lx->pos + 3u]) &&
                (lx->pos + 4u >= lx->len || !ascii_isdigit((unsigned char)lx->s[lx->pos + 4u]))) {
                lx->pos++;
            }
        }
        {
            size_t endp = lx->pos;
            char *tok;
            while (endp > start && (lx->s[endp - 1u] == ' ' || lx->s[endp - 1u] == '\t'))
                endp--;
            if (endp == start) return NULL;
            tok = arena_strndup(lx->a, lx->s + start, endp - start);
            if (!tok) return NULL;
            v = (JVal *)arena_alloc(lx->a, sizeof(JVal));
            if (!v) return NULL;
            if (ascii_ieq(tok, "null") || ascii_ieq(tok, "none") || ascii_ieq(tok, "nil") ||
                ascii_ieq(tok, "nan") || ascii_ieq(tok, "undefined")) {
                v->kind = J_NULL;
            } else if (ascii_ieq(tok, "true")) {
                v->kind = J_BOOL;
                v->bool_val = 1;
            } else if (ascii_ieq(tok, "false")) {
                v->kind = J_BOOL;
                v->bool_val = 0;
            } else {
                v->kind = J_STR;
                v->str = tok;
                v->str_len = endp - start;
                v->was_quoted = 0;
            }
            return v;
        }
    }
}

/* =========================================================================
 * Exact Decimal, Integer & Float Coercion (RPG PACKED / INT / FLOAT safe)
 * ========================================================================= */

static int is_iso_currency(const char *s, size_t n)
{
    static const char *const codes[] = {
        "USD", "EUR", "GBP", "CHF", "CAD", "AUD", "JPY", "CNY", "RMB",
        "MXN", "INR", "SEK", "NOK", "DKK", "PLN", "BRL", "ZAR", "NZD",
        "HKD", "SGD", "KRW", "TWD", "CZK", "HUF", "ILS", "AED", "SAR",
        NULL
    };
    int i;
    if (n != 3u) return 0;
    for (i = 0; codes[i]; i++) {
        if (ascii_ieq_n(s, n, codes[i])) return 1;
    }
    return 0;
}

/*
 * Parse formatted numeric/currency text into an exact rounded decimal string:
 *   - Strict 3-digit grouping for `,` thousands separators (so German "12,50"
 *     or "1,5" is REJECTED instead of silently multiplying by 100x!)
 *   - Whitelisted ISO currency codes only (rejects "10k", "1.5M", "5 bn"!)
 *   - Accounting parens "($1,250.50)" allowed ONLY when `allow_currency` is set
 *   - Half-away-from-zero rounding (matching RPG EVAL(H))
 *   - Clamped exponent (no 32-bit `long` overflow UB)
 */
static int coerce_decimal(Arena *a, const char *raw, int prec, int scale,
                          int allow_currency, char **out_str, double *out_num)
{
    const char *p = raw;
    const char *end;
    int neg = 0;
    unsigned char digits[128];
    int ndigits = 0;
    int frac_digits = 0;
    int seen_dot = 0;
    int seen_digit = 0;
    int seen_comma = 0;
    int group_len = 0;
    long exp_shift = 0;
    int int_digits;

    if (!raw) return BAML_ERR_TYPE_COERCE;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    end = p + strlen(p);
    while (end > p && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n'))
        end--;
    if (p >= end) return BAML_ERR_TYPE_COERCE;

    /* Accounting parentheses: ($1,250.50) -> negative (decimal/currency only!) */
    if (allow_currency && *p == '(' && end[-1] == ')') {
        neg = 1;
        p++;
        end--;
        while (p < end && *p == ' ') p++;
        while (end > p && end[-1] == ' ') end--;
        if (p >= end) return BAML_ERR_TYPE_COERCE;
    }

    /* Leading currency prefix (symbol or whitelisted 3-letter ISO code) */
    if (allow_currency) {
        while (p < end) {
            unsigned char c = (unsigned char)*p;
            if (c == '+') { p++; break; }
            if (c == '-') {
                if (neg) return BAML_ERR_TYPE_COERCE; /* reject "(-5)" double negation */
                neg = 1; p++; break;
            }
            if (ascii_isdigit(c) || c == '.') break;
            if (c == '$' || c == ' ') { p++; continue; }
            if (c == 0xC2u && p + 1 < end && ((unsigned char)p[1] == 0xA3u || (unsigned char)p[1] == 0xA5u)) {
                p += 2; continue;
            }
            if (c == 0xE2u && p + 2 < end && (unsigned char)p[1] == 0x82u && (unsigned char)p[2] == 0xACu) {
                p += 3; continue;
            }
            if (p + 3 <= end && is_iso_currency(p, 3u) &&
                (p + 3 == end || p[3] == ' ' || p[3] == '-' || p[3] == '+' || ascii_isdigit((unsigned char)p[3]))) {
                p += 3;
                while (p < end && *p == ' ') p++;
                continue;
            }
            break;
        }
    }

    if (p < end && (*p == '-' || *p == '+')) {
        if (*p == '-') {
            if (neg) return BAML_ERR_TYPE_COERCE;
            neg = 1;
        }
        p++;
    }
    while (p < end && *p == ' ') p++;
    if (allow_currency) {
        if (p < end && *p == '$') p++;
        else if (p + 1 < end && (unsigned char)p[0] == 0xC2u &&
                 ((unsigned char)p[1] == 0xA3u || (unsigned char)p[1] == 0xA5u)) p += 2;
        else if (p + 2 < end && (unsigned char)p[0] == 0xE2u &&
                 (unsigned char)p[1] == 0x82u && (unsigned char)p[2] == 0xACu) p += 3;
    }

    while (p < end) {
        unsigned char c = (unsigned char)*p;
        if (ascii_isdigit(c)) {
            seen_digit = 1;
            if (!seen_dot) group_len++;
            if (ndigits < 120) {
                digits[ndigits++] = (unsigned char)(c - '0');
                if (seen_dot) frac_digits++;
            } else if (!seen_dot) {
                return BAML_ERR_OVERFLOW;
            }
            p++;
        } else if (c == ',') {
            /* Strict US/UK thousands separator validation:
             * - Never allowed after decimal point
             * - First group before first comma must be 1..3 digits
             * - Every subsequent group between commas must be EXACTLY 3 digits */
            if (seen_dot || !seen_digit) return BAML_ERR_TYPE_COERCE;
            if (!seen_comma) {
                if (group_len < 1 || group_len > 3) return BAML_ERR_TYPE_COERCE;
            } else {
                if (group_len != 3) return BAML_ERR_TYPE_COERCE;
            }
            seen_comma = 1;
            group_len = 0;
            p++;
        } else if (c == '.' && !seen_dot) {
            if (seen_comma && group_len != 3) return BAML_ERR_TYPE_COERCE;
            seen_dot = 1;
            p++;
        } else if ((c == 'e' || c == 'E') && seen_digit) {
            const char *ep = NULL;
            int ovf = 0;
            if (seen_comma && !seen_dot && group_len != 3) return BAML_ERR_TYPE_COERCE;
            p++;
            exp_shift = ascii_strtol_bounded(p, &ep, 100L, &ovf);
            if (ep == p) return BAML_ERR_TYPE_COERCE;
            if (ovf) return (exp_shift > 0) ? BAML_ERR_OVERFLOW : BAML_ERR_TYPE_COERCE;
            p = ep;
            break;
        } else {
            break;
        }
    }

    /* Final thousands-group check (rejects "12,50" -> group_len == 2 != 3!) */
    if (seen_comma && !seen_dot && group_len != 3) {
        return BAML_ERR_TYPE_COERCE;
    }

    /* Optional trailing whitespace + whitelisted ISO currency code (never "10k" / "1.5M"!) */
    while (p < end && *p == ' ') p++;
    if (allow_currency && p < end) {
        if (*p == '%') {
            p++;
            while (p < end && *p == ' ') p++;
        } else if (end - p == 3 && is_iso_currency(p, 3u)) {
            p = end;
        }
    }
    if (!seen_digit || p != end) return BAML_ERR_TYPE_COERCE;

    /* Adjust virtual decimal point by scientific exponent */
    frac_digits -= (int)exp_shift;
    if (frac_digits < -110 || frac_digits > 110) {
        return (exp_shift > 0) ? BAML_ERR_OVERFLOW : BAML_ERR_TYPE_COERCE;
    }
    while (frac_digits < 0) {
        if (ndigits >= 120) return BAML_ERR_OVERFLOW;
        digits[ndigits++] = 0;
        frac_digits++;
    }

    while (ndigits <= frac_digits) {
        if (ndigits >= 120) return BAML_ERR_OVERFLOW;
        memmove(digits + 1, digits, (size_t)ndigits);
        digits[0] = 0;
        ndigits++;
    }

    while (frac_digits < scale) {
        if (ndigits >= 120) return BAML_ERR_OVERFLOW;
        digits[ndigits++] = 0;
        frac_digits++;
    }

    /* Round half-away-from-zero if frac_digits > scale */
    if (frac_digits > scale) {
        int cut_idx = ndigits - (frac_digits - scale);
        int round_up = (digits[cut_idx] >= 5);
        ndigits = cut_idx;
        frac_digits = scale;
        if (round_up) {
            int k = ndigits - 1;
            int carry = 1;
            while (k >= 0 && carry) {
                int s = (int)digits[k] + carry;
                digits[k] = (unsigned char)(s % 10);
                carry = s / 10;
                k--;
            }
            if (carry) {
                if (ndigits >= 120) return BAML_ERR_OVERFLOW;
                memmove(digits + 1, digits, (size_t)ndigits);
                digits[0] = 1;
                ndigits++;
            }
        }
    }

    int_digits = ndigits - scale;
    while (int_digits > 1 && digits[0] == 0) {
        memmove(digits, digits + 1, (size_t)(ndigits - 1));
        ndigits--;
        int_digits--;
    }

    {
        int all_zero = 1;
        int i;
        for (i = 0; i < ndigits; i++) {
            if (digits[i] != 0) { all_zero = 0; break; }
        }
        if (all_zero) neg = 0;
    }

    if (digits[0] != 0 && int_digits > (prec - scale)) {
        return BAML_ERR_OVERFLOW;
    }
    if (prec - scale == 0 && digits[0] != 0) {
        return BAML_ERR_OVERFLOW;
    }

    {
        char *buf = (char *)arena_alloc(a, (size_t)(ndigits + 4));
        int o = 0, i;
        if (!buf) return BAML_ERR_NOMEM;
        if (neg) buf[o++] = '-';
        for (i = 0; i < int_digits; i++) buf[o++] = (char)('0' + digits[i]);
        if (scale > 0) {
            buf[o++] = '.';
            for (i = 0; i < scale; i++) buf[o++] = (char)('0' + digits[int_digits + i]);
        }
        buf[o] = '\0';
        *out_str = buf;
        if (out_num) *out_num = ascii_strtod_simple(buf, NULL);
    }
    return BAML_OK;
}

/* Exact unsigned decimal digit-string comparison against a positive limit string */
static int abs_digits_gt(const char *digits_only, const char *limit_str)
{
    size_t dl = strlen(digits_only);
    size_t ll = strlen(limit_str);
    if (dl != ll) return dl > ll;
    return strcmp(digits_only, limit_str) > 0;
}

static int coerce_int(Arena *a, const char *raw, int rpg_digits,
                      char **out_str, double *out_num)
{
    char *dec_str = NULL;
    double dval = 0.0;
    int max_prec = (rpg_digits == 3) ? 3 : (rpg_digits == 5) ? 5 : (rpg_digits == 20) ? 19 : 10;
    int rc = coerce_decimal(a, raw, max_prec, 0, 0, &dec_str, &dval);
    const char *mag;
    int is_neg;

    if (rc != BAML_OK) return rc;
    is_neg = (dec_str[0] == '-');
    mag = is_neg ? dec_str + 1 : dec_str;

    /* Exact signed integer boundary checks (no float precision loss for int(20)!) */
    if (rpg_digits == 3) {
        if (abs_digits_gt(mag, is_neg ? "128" : "127")) return BAML_ERR_OVERFLOW;
    } else if (rpg_digits == 5) {
        if (abs_digits_gt(mag, is_neg ? "32768" : "32767")) return BAML_ERR_OVERFLOW;
    } else if (rpg_digits == 10) {
        if (abs_digits_gt(mag, is_neg ? "2147483648" : "2147483647")) return BAML_ERR_OVERFLOW;
    } else if (rpg_digits == 20) {
        if (abs_digits_gt(mag, is_neg ? "9223372036854775808" : "9223372036854775807"))
            return BAML_ERR_OVERFLOW;
    }

    *out_str = dec_str;
    if (out_num) *out_num = dval;
    return BAML_OK;
}

/*
 * Parse IEEE float(8) preserving scientific notation (e.g. 1.2e-10, 1e30)
 * while still validating strict thousands grouping and rejecting "10k".
 */
static int coerce_float_str(Arena *a, const char *raw, char **out_str, double *out_num)
{
    const char *p = raw;
    const char *end;
    char clean[128];
    size_t o = 0;
    int seen_digit = 0;
    int seen_dot = 0;
    int seen_comma = 0;
    int group_len = 0;

    if (!raw) return BAML_ERR_TYPE_COERCE;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    end = p + strlen(p);
    while (end > p && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n'))
        end--;
    if (p >= end) return BAML_ERR_TYPE_COERCE;

    if (*p == '-' || *p == '+') {
        if (*p == '-') clean[o++] = '-';
        p++;
    }
    while (p < end && o < sizeof(clean) - 16u) {
        unsigned char c = (unsigned char)*p;
        if (ascii_isdigit(c)) {
            seen_digit = 1;
            if (!seen_dot) group_len++;
            clean[o++] = (char)c;
            p++;
        } else if (c == ',') {
            if (seen_dot || !seen_digit) return BAML_ERR_TYPE_COERCE;
            if (!seen_comma) {
                if (group_len < 1 || group_len > 3) return BAML_ERR_TYPE_COERCE;
            } else {
                if (group_len != 3) return BAML_ERR_TYPE_COERCE;
            }
            seen_comma = 1;
            group_len = 0;
            p++;
        } else if (c == '.' && !seen_dot) {
            if (seen_comma && group_len != 3) return BAML_ERR_TYPE_COERCE;
            seen_dot = 1;
            if (!seen_digit) clean[o++] = '0';
            clean[o++] = '.';
            p++;
        } else if ((c == 'e' || c == 'E') && seen_digit) {
            const char *ep = NULL;
            int ovf = 0;
            long expv;
            char expbuf[16];
            if (seen_comma && !seen_dot && group_len != 3) return BAML_ERR_TYPE_COERCE;
            p++;
            expv = ascii_strtol_bounded(p, &ep, 308L, &ovf);
            if (ep == p || ovf) return ovf ? BAML_ERR_OVERFLOW : BAML_ERR_TYPE_COERCE;
            clean[o++] = 'e';
            ascii_int_to_str((int)expv, expbuf);
            {
                size_t el = strlen(expbuf);
                if (o + el >= sizeof(clean) - 1u) return BAML_ERR_OVERFLOW;
                memcpy(clean + o, expbuf, el);
                o += el;
            }
            p = ep;
            break;
        } else {
            break;
        }
    }
    if (seen_comma && !seen_dot && group_len != 3) return BAML_ERR_TYPE_COERCE;
    if (!seen_digit || p != end) return BAML_ERR_TYPE_COERCE;
    if (o > 0 && clean[o - 1u] == '.') clean[o++] = '0';
    clean[o] = '\0';

    *out_str = arena_strndup(a, clean, o);
    if (!*out_str) return BAML_ERR_NOMEM;
    if (out_num) *out_num = ascii_strtod_simple(clean, NULL);
    return BAML_OK;
}

static int coerce_bool_val(const JVal *jv, int *out_b)
{
    if (jv->kind == J_BOOL) {
        *out_b = jv->bool_val;
        return BAML_OK;
    }
    if (jv->kind == J_STR && jv->str) {
        const char *s = jv->str;
        while (*s == ' ' || *s == '\t') s++;
        if (ascii_ieq(s, "true") || ascii_ieq(s, "1") || ascii_ieq(s, "yes") ||
            ascii_ieq(s, "y") || ascii_ieq(s, "on")) {
            *out_b = 1;
            return BAML_OK;
        }
        if (ascii_ieq(s, "false") || ascii_ieq(s, "0") || ascii_ieq(s, "no") ||
            ascii_ieq(s, "n") || ascii_ieq(s, "off")) {
            *out_b = 0;
            return BAML_OK;
        }
    }
    return BAML_ERR_TYPE_COERCE;
}

static const char *match_enum_def(const BamlDef *edef, const char *raw)
{
    const EnumItem *ei;
    const EnumItem *sub_match = NULL;
    int sub_count = 0;

    if (!raw) return NULL;
    for (ei = edef->enum_items; ei; ei = ei->next) {
        const StrList *al;
        if (strcmp(ei->canonical, raw) == 0) return ei->canonical;
        for (al = ei->aliases; al; al = al->next) {
            if (strcmp(al->str, raw) == 0) return ei->canonical;
        }
    }
    for (ei = edef->enum_items; ei; ei = ei->next) {
        const StrList *al;
        if (ascii_ieq(ei->canonical, raw) || norm_eq(ei->canonical, raw))
            return ei->canonical;
        for (al = ei->aliases; al; al = al->next) {
            if (ascii_ieq(al->str, raw) || norm_eq(al->str, raw))
                return ei->canonical;
        }
    }
    for (ei = edef->enum_items; ei; ei = ei->next) {
        const StrList *al;
        int hit = contains_ci_token(raw, ei->canonical);
        if (!hit) {
            for (al = ei->aliases; al; al = al->next) {
                if (contains_ci_token(raw, al->str)) { hit = 1; break; }
            }
        }
        if (hit) {
            sub_match = ei;
            sub_count++;
        }
    }
    if (sub_count == 1 && sub_match) return sub_match->canonical;
    return NULL;
}

/*
 * Find matching member in J_OBJ for a ClassField:
 * - Last duplicate key wins (matches JSON spec & LLM self-corrections)
 * - Tracks used member indices so one key cannot satisfy two fields
 */
static JVal *find_obj_field(const JVal *obj, const ClassField *cf,
                            unsigned char *used, size_t max_used)
{
    const JMember *m;
    const StrList *al;
    JVal *found = NULL;
    size_t found_idx = 0;
    int has_found = 0;
    size_t idx;

    /* Pass 1: exact match on aliases then rpg_name (last wins) */
    for (al = cf->aliases; al; al = al->next) {
        idx = 0;
        for (m = obj->members; m; m = m->next, idx++) {
            if (idx < max_used && used[idx]) continue;
            if (m->key && strcmp(m->key, al->str) == 0) {
                found = m->val;
                found_idx = idx;
                has_found = 1;
            }
        }
        if (has_found) {
            if (found_idx < max_used) used[found_idx] = 1;
            return found;
        }
    }
    idx = 0;
    for (m = obj->members; m; m = m->next, idx++) {
        if (idx < max_used && used[idx]) continue;
        if (m->key && strcmp(m->key, cf->rpg_name) == 0) {
            found = m->val;
            found_idx = idx;
            has_found = 1;
        }
    }
    if (has_found) {
        if (found_idx < max_used) used[found_idx] = 1;
        return found;
    }

    /* Pass 2: normalized match (camelCase == snake_case == kebab-case) */
    for (al = cf->aliases; al; al = al->next) {
        idx = 0;
        for (m = obj->members; m; m = m->next, idx++) {
            if (idx < max_used && used[idx]) continue;
            if (m->key && norm_eq(m->key, al->str)) {
                found = m->val;
                found_idx = idx;
                has_found = 1;
            }
        }
        if (has_found) {
            if (found_idx < max_used) used[found_idx] = 1;
            return found;
        }
    }
    idx = 0;
    for (m = obj->members; m; m = m->next, idx++) {
        if (idx < max_used && used[idx]) continue;
        if (m->key && norm_eq(m->key, cf->rpg_name)) {
            found = m->val;
            found_idx = idx;
            has_found = 1;
        }
    }
    if (has_found) {
        if (found_idx < max_used) used[found_idx] = 1;
        return found;
    }

    return NULL;
}

/* =========================================================================
 * Schema-Aligned Validation + Emission (dry-run when sink == NULL)
 * ========================================================================= */

static int emit_aligned(Arena *a,
                        const BamlSchema *sc,
                        const BamlType *ty,
                        const JVal *jv,
                        const ClassField *field_meta,
                        const char *path,
                        const BamlSink *sink,
                        int *score,
                        BamlDiag *diag);

static int emit_class(Arena *a,
                      const BamlSchema *sc,
                      const BamlDef *cdef,
                      const JVal *jv,
                      const char *path,
                      const BamlSink *sink,
                      int *score,
                      BamlDiag *diag)
{
    const ClassField *cf;
    unsigned char used_members[128];

    if (!jv || jv->kind != J_OBJ) {
        return set_diag(diag, BAML_ERR_TYPE_COERCE, path, "Expected JSON object for class");
    }
    memset(used_members, 0, sizeof(used_members));

    if (sink && sink->start_struct) sink->start_struct(sink->ctx);

    for (cf = cdef->fields; cf; cf = cf->next) {
        JVal *fv = find_obj_field(jv, cf, used_members, sizeof(used_members));
        char subpath[128];
        subpath[0] = '\0';
        if (path && path[0]) {
            strncat(subpath, path, 60u);
            strcat(subpath, ".");
        }
        strncat(subpath, cf->rpg_name, 60u);

        if (!fv || fv->kind == J_NULL) {
            if (cf->type->kind == TY_OPT) {
                if (sink && sink->report_null) {
                    sink->report_name(sink->ctx, cf->rpg_name, strlen(cf->rpg_name));
                    sink->report_null(sink->ctx);
                }
                continue;
            }
            return set_diag(diag, BAML_ERR_MISSING_FIELD, subpath, "Missing required field");
        }

        if (score) (*score) += 10;

        if (sink && sink->report_name) {
            sink->report_name(sink->ctx, cf->rpg_name, strlen(cf->rpg_name));
        }
        {
            const BamlType *target_ty = (cf->type->kind == TY_OPT) ? cf->type->inner : cf->type;
            int rc = emit_aligned(a, sc, target_ty, fv, cf, subpath, sink, score, diag);
            if (rc != BAML_OK) return rc;
        }
    }

    if (sink && sink->end_struct) sink->end_struct(sink->ctx);
    return BAML_OK;
}

static int emit_union(Arena *a,
                      const BamlSchema *sc,
                      const BamlDef *udef,
                      const JVal *jv,
                      const char *path,
                      const BamlSink *sink,
                      int *score,
                      BamlDiag *diag)
{
    const UnionArm *arm;
    const UnionArm *best_arm = NULL;
    int best_score = -1;
    const char *explicit_tag = NULL;

    if (jv && jv->kind == J_OBJ) {
        const JMember *m;
        for (m = jv->members; m; m = m->next) {
            if (m->key && m->val && m->val->kind == J_STR &&
                (ascii_ieq(m->key, "type") || ascii_ieq(m->key, "kind") ||
                 ascii_ieq(m->key, "__typename") || ascii_ieq(m->key, udef->disc_field))) {
                explicit_tag = m->val->str;
                break;
            }
        }
    }

    for (arm = udef->arms; arm; arm = arm->next) {
        int arm_score = 0;
        BamlDiag tmp_diag;
        int rc = emit_aligned(a, sc, arm->type, jv, NULL, path, NULL, &arm_score, &tmp_diag);
        if (rc == BAML_OK) {
            if (explicit_tag && norm_eq(explicit_tag, arm->tag_name)) {
                arm_score += 1000;
            }
            if (arm_score > best_score) {
                best_score = arm_score;
                best_arm = arm;
            }
        }
    }

    if (!best_arm) {
        return set_diag(diag, BAML_ERR_UNION_MATCH, path, "Value did not match any union variant");
    }

    if (score) (*score) += best_score + 5;

    if (sink) {
        if (sink->start_struct) sink->start_struct(sink->ctx);
        sink->report_name(sink->ctx, udef->disc_field, strlen(udef->disc_field));
        sink->report_value(sink->ctx, best_arm->tag_name, strlen(best_arm->tag_name));
        sink->report_name(sink->ctx, best_arm->rpg_field, strlen(best_arm->rpg_field));
        {
            int rc = emit_aligned(a, sc, best_arm->type, jv, NULL, path, sink, NULL, diag);
            if (rc != BAML_OK) return rc;
        }
        if (sink->end_struct) sink->end_struct(sink->ctx);
    }
    return BAML_OK;
}

static int check_num_constraints(const ClassField *cf, double val, const char *path, BamlDiag *diag)
{
    if (!cf) return BAML_OK;
    if (cf->has_min) {
        if (cf->min_exclusive ? (val <= cf->min_val) : (val < cf->min_val))
            return set_diag(diag, BAML_ERR_ASSERT, path, "Value violates @assert lower bound");
    }
    if (cf->has_max) {
        if (cf->max_exclusive ? (val >= cf->max_val) : (val > cf->max_val))
            return set_diag(diag, BAML_ERR_ASSERT, path, "Value violates @assert upper bound");
    }
    return BAML_OK;
}

static int emit_aligned(Arena *a,
                        const BamlSchema *sc,
                        const BamlType *ty,
                        const JVal *jv,
                        const ClassField *field_meta,
                        const char *path,
                        const BamlSink *sink,
                        int *score,
                        BamlDiag *diag)
{
    if (!ty || !jv) return set_diag(diag, BAML_ERR_PARSE, path, "Null value");

    switch (ty->kind) {
        case TY_OPT:
            if (jv->kind == J_NULL) {
                if (sink && sink->report_null) sink->report_null(sink->ctx);
                return BAML_OK;
            }
            return emit_aligned(a, sc, ty->inner, jv, field_meta, path, sink, score, diag);

        case TY_STR: {
            const char *s = NULL;
            size_t slen = 0;
            if (jv->kind == J_STR) {
                s = jv->str ? jv->str : "";
                slen = jv->str_len;
            } else if (jv->kind == J_BOOL) {
                s = jv->bool_val ? "true" : "false";
                slen = strlen(s);
            } else {
                return set_diag(diag, BAML_ERR_TYPE_COERCE, path, "Expected string value");
            }
            if (field_meta && field_meta->nonempty && slen == 0) {
                return set_diag(diag, BAML_ERR_ASSERT, path, "String violates @assert nonempty");
            }
            /* Fail loudly instead of silently truncating ERP text fields! */
            if (ty->param1 > 0 && slen > (size_t)ty->param1) {
                return set_diag(diag, BAML_ERR_TRUNCATED, path,
                                "String exceeds RPG VARCHAR(N) byte capacity");
            }
            if (score) (*score) += 2;
            if (sink && sink->report_value) sink->report_value(sink->ctx, s, slen);
            return BAML_OK;
        }

        case TY_INT: {
            char *num_s = NULL;
            double dval = 0.0;
            int rc;
            if (jv->kind == J_BOOL) {
                num_s = jv->bool_val ? "1" : "0";
                dval = jv->bool_val ? 1.0 : 0.0;
            } else if (jv->kind == J_STR) {
                rc = coerce_int(a, jv->str, ty->param1, &num_s, &dval);
                if (rc != BAML_OK)
                    return set_diag(diag, rc, path,
                                    rc == BAML_ERR_OVERFLOW ? "Integer overflow for RPG INT size"
                                                            : "Invalid integer");
            } else {
                return set_diag(diag, BAML_ERR_TYPE_COERCE, path, "Expected integer");
            }
            rc = check_num_constraints(field_meta, dval, path, diag);
            if (rc != BAML_OK) return rc;
            if (score) (*score) += 4;
            if (sink) {
                if (sink->report_number) sink->report_number(sink->ctx, num_s, strlen(num_s));
                else if (sink->report_value) sink->report_value(sink->ctx, num_s, strlen(num_s));
            }
            return BAML_OK;
        }

        case TY_DEC: {
            char *dec_s = NULL;
            double dval = 0.0;
            int rc;
            if (jv->kind != J_STR) {
                return set_diag(diag, BAML_ERR_TYPE_COERCE, path, "Expected decimal/numeric value");
            }
            rc = coerce_decimal(a, jv->str, ty->param1, ty->param2, 1, &dec_s, &dval);
            if (rc != BAML_OK) {
                return set_diag(diag, rc, path,
                                rc == BAML_ERR_OVERFLOW ? "Decimal exceeds RPG PACKED precision"
                                                        : "Cannot coerce value to RPG PACKED decimal");
            }
            rc = check_num_constraints(field_meta, dval, path, diag);
            if (rc != BAML_OK) return rc;
            if (score) (*score) += 5;
            if (sink) {
                if (sink->report_number) sink->report_number(sink->ctx, dec_s, strlen(dec_s));
                else if (sink->report_value) sink->report_value(sink->ctx, dec_s, strlen(dec_s));
            }
            return BAML_OK;
        }

        case TY_FLT: {
            char *flt_s = NULL;
            double dval = 0.0;
            int rc;
            if (jv->kind != J_STR || !jv->str) {
                return set_diag(diag, BAML_ERR_TYPE_COERCE, path, "Expected float");
            }
            rc = coerce_float_str(a, jv->str, &flt_s, &dval);
            if (rc != BAML_OK) {
                return set_diag(diag, rc, path,
                                rc == BAML_ERR_OVERFLOW ? "Float exponent overflow" : "Invalid float");
            }
            rc = check_num_constraints(field_meta, dval, path, diag);
            if (rc != BAML_OK) return rc;
            if (score) (*score) += 3;
            if (sink) {
                if (sink->report_number) sink->report_number(sink->ctx, flt_s, strlen(flt_s));
                else if (sink->report_value) sink->report_value(sink->ctx, flt_s, strlen(flt_s));
            }
            return BAML_OK;
        }

        case TY_BOOL: {
            int b = 0;
            int rc = coerce_bool_val(jv, &b);
            if (rc != BAML_OK) return set_diag(diag, rc, path, "Cannot coerce value to boolean/IND");
            if (score) (*score) += 3;
            if (sink) {
                if (sink->report_bool) sink->report_bool(sink->ctx, b);
                else if (sink->report_value) sink->report_value(sink->ctx, b ? "1" : "0", 1u);
            }
            return BAML_OK;
        }

        case TY_ARR: {
            int count = 0;
            int max_dim = ty->param1 > 0 ? ty->param1 : 32767;
            if (jv->kind == J_ARR) {
                const JElem *el;
                /* Pre-check count so excess items fail BEFORE emitting partial events! */
                for (el = jv->elems; el; el = el->next) {
                    count++;
                    if (count > max_dim) {
                        return set_diag(diag, BAML_ERR_OVERFLOW, path,
                                        "Array length exceeds RPG DIM(N) bound");
                    }
                    if (el->val && el->val->kind == J_NULL && ty->inner && ty->inner->kind == TY_OPT &&
                        sink && !sink->report_null) {
                        return set_diag(diag, BAML_ERR_TYPE_COERCE, path,
                                        "Null array elements are not representable in RPG DIM arrays");
                    }
                }
                if (field_meta && field_meta->nonempty && count == 0) {
                    return set_diag(diag, BAML_ERR_ASSERT, path, "Array violates @assert nonempty");
                }
                if (sink && sink->start_array) sink->start_array(sink->ctx);
                count = 0;
                for (el = jv->elems; el; el = el->next) {
                    char idxpath[128];
                    char idxbuf[16];
                    int rc;
                    idxpath[0] = '\0';
                    if (path && path[0]) strncat(idxpath, path, 96u);
                    strcat(idxpath, "[");
                    ascii_int_to_str(count + 1, idxbuf);
                    strcat(idxpath, idxbuf);
                    strcat(idxpath, "]");
                    rc = emit_aligned(a, sc, ty->inner, el->val, NULL, idxpath, sink, score, diag);
                    if (rc != BAML_OK) return rc;
                    count++;
                }
                if (sink && sink->end_array) sink->end_array(sink->ctx);
                if (score) (*score) += 3;
                return BAML_OK;
            }
            if (jv->kind != J_NULL) {
                int rc;
                if (sink && sink->start_array) sink->start_array(sink->ctx);
                rc = emit_aligned(a, sc, ty->inner, jv, NULL, path, sink, score, diag);
                if (rc != BAML_OK) return rc;
                if (sink && sink->end_array) sink->end_array(sink->ctx);
                if (score) (*score) += 1;
                return BAML_OK;
            }
            return set_diag(diag, BAML_ERR_TYPE_COERCE, path, "Expected array");
        }

        case TY_REF: {
            const BamlDef *d = find_def(sc, ty->ref_name);
            if (!d) return set_diag(diag, BAML_ERR_SCHEMA, path, "Unknown type reference in schema");
            if (d->kind == DEF_ENUM) {
                const char *canon;
                if (jv->kind != J_STR || !jv->str)
                    return set_diag(diag, BAML_ERR_ENUM_MATCH, path, "Expected string for enum");
                canon = match_enum_def(d, jv->str);
                if (!canon)
                    return set_diag(diag, BAML_ERR_ENUM_MATCH, path, "Value did not match any enum variant or alias");
                if (score) (*score) += 6;
                if (sink && sink->report_value) sink->report_value(sink->ctx, canon, strlen(canon));
                return BAML_OK;
            }
            if (d->kind == DEF_CLASS) {
                return emit_class(a, sc, d, jv, path, sink, score, diag);
            }
            if (d->kind == DEF_UNION) {
                return emit_union(a, sc, d, jv, path, sink, score, diag);
            }
            return set_diag(diag, BAML_ERR_SCHEMA, path, "Unsupported definition kind");
        }
    }
    return BAML_ERR_SCHEMA;
}

/* =========================================================================
 * Bounded Candidate Extraction from Markdown / Chain-of-Thought Prose
 * ========================================================================= */

#define BAML_MAX_CANDIDATES 64

/* Bounds-safe <think>/<thinking> stripper (never reads past `len`) */
static char *strip_think_tags(Arena *a, const char *s, size_t len, size_t *out_len)
{
    char *buf = (char *)arena_alloc(a, len + 1u);
    size_t i = 0, o = 0;
    if (!buf) return NULL;
    while (i < len) {
        if (s[i] == '<') {
            const char *close_tag = NULL;
            size_t open_len = 0;
            size_t close_len = 0;
            if (i + 10u <= len && memcmp(s + i, "<thinking>", 10u) == 0) {
                open_len = 10u;
                close_tag = "</thinking>";
                close_len = 11u;
            } else if (i + 7u <= len && memcmp(s + i, "<think>", 7u) == 0) {
                open_len = 7u;
                close_tag = "</think>";
                close_len = 8u;
            }
            if (close_tag) {
                const char *found = find_bytes(s + i + open_len, len - (i + open_len),
                                               close_tag, close_len);
                if (found) {
                    i = (size_t)(found - s) + close_len;
                    continue;
                }
            }
        }
        buf[o++] = s[i++];
    }
    buf[o] = '\0';
    *out_len = o;
    return buf;
}

/*
 * Locate the best schema-aligned candidate slice (start, len) in `text`
 * without retaining losing ASTs in the arena (fixes quadratic memory DoS!).
 */
static int find_best_candidate_slice(Arena *a,
                                     const BamlSchema *sc,
                                     const char *text,
                                     size_t len,
                                     size_t *best_start,
                                     size_t *best_len,
                                     int *is_raw_scalar,
                                     BamlDiag *last_err)
{
    int found_any = 0;
    int best_score = -1;
    int best_err_score = -1;
    int attempts = 0;
    size_t i = 0;

    *is_raw_scalar = 0;

    /* 1. Fenced code blocks ```json ... ``` (handles unclosed fences cleanly!) */
    while (i + 3u <= len && attempts < BAML_MAX_CANDIDATES) {
        if (text[i] == '`' && text[i + 1u] == '`' && text[i + 2u] == '`') {
            size_t bstart = i + 3u;
            const char *close_ptr;
            size_t bend;
            int closed;

            while (bstart < len && text[bstart] != '\n' && text[bstart] != '{' && text[bstart] != '[')
                bstart++;
            if (bstart < len && text[bstart] == '\n') bstart++;

            close_ptr = find_bytes(text + bstart, len - bstart, "```", 3u);
            if (close_ptr) {
                bend = (size_t)(close_ptr - text);
                closed = 1;
            } else {
                bend = len; /* NO off-by-2 drop on unclosed fence! */
                closed = 0;
            }

            if (bend > bstart) {
                ArenaMark mk = arena_mark(a);
                Lex lx;
                JVal *cand;
                attempts++;
                lx.a = a;
                lx.s = text + bstart;
                lx.pos = 0;
                lx.len = bend - bstart;
                cand = parse_jval(&lx, 0);
                if (cand) {
                    int sc_val = 0;
                    BamlDiag d;
                    memset(&d, 0, sizeof(d));
                    if (emit_aligned(a, sc, sc->root, cand, NULL, "", NULL, &sc_val, &d) == BAML_OK) {
                        if (closed) sc_val += 50; /* bonus ONLY for properly closed fences */
                        if (!found_any || sc_val >= best_score) {
                            found_any = 1;
                            best_score = sc_val;
                            *best_start = bstart;
                            *best_len = bend - bstart;
                        }
                    } else if (last_err && sc_val > best_err_score) {
                        best_err_score = sc_val;
                        *last_err = d;
                    }
                }
                arena_reset(a, mk);
            }
            i = closed ? (bend + 3u) : len;
            continue;
        }
        i++;
    }

    /* 2. Outermost `{` / `[` spans in prose (skip past parsed span -> O(N) scan!) */
    i = 0;
    while (i < len && attempts < BAML_MAX_CANDIDATES) {
        if (text[i] == '{' || text[i] == '[') {
            ArenaMark mk = arena_mark(a);
            Lex lx;
            JVal *cand;
            size_t consumed = 1u;
            attempts++;
            lx.a = a;
            lx.s = text + i;
            lx.pos = 0;
            lx.len = len - i;
            cand = parse_jval(&lx, 0);
            if (lx.pos > 0) consumed = lx.pos;
            if (cand) {
                int sc_val = 0;
                BamlDiag d;
                memset(&d, 0, sizeof(d));
                if (emit_aligned(a, sc, sc->root, cand, NULL, "", NULL, &sc_val, &d) == BAML_OK) {
                    if (!found_any || sc_val >= best_score) {
                        found_any = 1;
                        best_score = sc_val;
                        *best_start = i;
                        *best_len = consumed;
                    }
                    arena_reset(a, mk);
                    i += consumed; /* advance past matched outermost object */
                    continue;
                } else if (last_err && sc_val > best_err_score) {
                    best_err_score = sc_val;
                    *last_err = d;
                }
            }
            arena_reset(a, mk);
            /* If outermost `{` failed (e.g., prose `{note}` or wrapper `{"data": {...}}`),
             * advance past `{` so nested valid JSON can still be found within candidate cap */
            i++;
        } else {
            i++;
        }
    }

    if (found_any) return 1;

    /* 3. Scalar / enum roots directly from raw prose */
    {
        size_t s = 0, e = len;
        while (s < e && (text[s] == ' ' || text[s] == '\t' || text[s] == '\r' || text[s] == '\n')) s++;
        while (e > s && (text[e - 1u] == ' ' || text[e - 1u] == '\t' || text[e - 1u] == '\r' || text[e - 1u] == '\n')) e--;
        if (e > s) {
            ArenaMark mk = arena_mark(a);
            JVal *raw_str = (JVal *)arena_alloc(a, sizeof(JVal));
            if (raw_str) {
                int sc_val = 0;
                BamlDiag d;
                memset(&d, 0, sizeof(d));
                raw_str->kind = J_STR;
                raw_str->str = arena_strndup(a, text + s, e - s);
                raw_str->str_len = e - s;
                if (emit_aligned(a, sc, sc->root, raw_str, NULL, "", NULL, &sc_val, &d) == BAML_OK) {
                    arena_reset(a, mk);
                    *best_start = s;
                    *best_len = e - s;
                    *is_raw_scalar = 1;
                    return 1;
                }
                if (last_err && last_err->code == 0) *last_err = d;
            }
            arena_reset(a, mk);
        }
    }

    return 0;
}

/* =========================================================================
 * Public API: baml_sap_parse
 * ========================================================================= */

int baml_sap_parse(const char *utf8_input,
                   size_t input_len,
                   const char *schema_spec,
                   size_t schema_len,
                   const BamlSink *sink,
                   BamlDiag *diag)
{
    Arena a;
    BamlSchema sc;
    int rc;
    size_t stripped_len = 0;
    char *stripped;
    const char *src_text = NULL;
    size_t bstart = 0, blen = 0;
    int is_raw_scalar = 0;
    int found = 0;
    BamlDiag last_err;
    JVal *winner = NULL;

    memset(&last_err, 0, sizeof(last_err));
    if (diag) memset(diag, 0, sizeof(*diag));

    if (!schema_spec || schema_len == 0)
        return set_diag(diag, BAML_ERR_SCHEMA, "", "Empty schema specification");
    if (!utf8_input || input_len == 0)
        return set_diag(diag, BAML_ERR_NO_CONTENT, "", "Empty LLM response");

    arena_init(&a);
    rc = parse_schema(&a, schema_spec, schema_len, &sc);
    if (rc != BAML_OK) {
        arena_free(&a);
        return set_diag(diag, rc, "", "Invalid BAML1 schema specification");
    }

    stripped = strip_think_tags(&a, utf8_input, input_len, &stripped_len);
    if (stripped && stripped_len > 0) {
        found = find_best_candidate_slice(&a, &sc, stripped, stripped_len,
                                          &bstart, &blen, &is_raw_scalar, &last_err);
        if (found) src_text = stripped;
    }
    if (!found) {
        found = find_best_candidate_slice(&a, &sc, utf8_input, input_len,
                                          &bstart, &blen, &is_raw_scalar, &last_err);
        if (found) src_text = utf8_input;
    }

    if (!found) {
        arena_free(&a);
        if (last_err.code != 0) {
            if (diag) *diag = last_err;
            return last_err.code;
        }
        return set_diag(diag, BAML_ERR_PARSE, "", "Could not extract schema-matching value from LLM output");
    }

    if (is_raw_scalar) {
        winner = (JVal *)arena_alloc(&a, sizeof(JVal));
        if (winner) {
            winner->kind = J_STR;
            winner->str = arena_strndup(&a, src_text + bstart, blen);
            winner->str_len = blen;
        }
    } else {
        Lex lx;
        lx.a = &a;
        lx.s = src_text + bstart;
        lx.pos = 0;
        lx.len = blen;
        winner = parse_jval(&lx, 0);
    }

    if (!winner) {
        arena_free(&a);
        return set_diag(diag, BAML_ERR_NOMEM, "", "Out of memory");
    }

    rc = emit_aligned(&a, &sc, sc.root, winner, NULL, "", sink, NULL, diag);
    if (a.oom) rc = set_diag(diag, BAML_ERR_NOMEM, "", "Out of memory");
    arena_free(&a);
    return rc;
}

/* =========================================================================
 * Public API: baml_sap_to_json (Sink -> Canonical Strict UTF-8 JSON)
 * ========================================================================= */

typedef struct JsonBuildCtx {
    StrBuf sb;
    int container_kind[64];
    int elem_count[64];
    int awaiting_val[64];
    int depth;
} JsonBuildCtx;

static void jctx_before_value(JsonBuildCtx *jc)
{
    if (jc->depth > 0) {
        int d = jc->depth - 1;
        if (jc->container_kind[d] == 2) {
            if (jc->elem_count[d] > 0) sb_putc(&jc->sb, ',');
            jc->elem_count[d]++;
        } else if (jc->container_kind[d] == 1 && jc->awaiting_val[d]) {
            jc->awaiting_val[d] = 0;
        }
    }
}

static void jctx_append_escaped(StrBuf *sb, const char *s, size_t len)
{
    size_t i;
    sb_putc(sb, '"');
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"':  sb_puts(sb, "\\\""); break;
            case '\\': sb_puts(sb, "\\\\"); break;
            case '\b': sb_puts(sb, "\\b"); break;
            case '\f': sb_puts(sb, "\\f"); break;
            case '\n': sb_puts(sb, "\\n"); break;
            case '\r': sb_puts(sb, "\\r"); break;
            case '\t': sb_puts(sb, "\\t"); break;
            default:
                if (c < 0x20u) {
                    static const char hd[] = "0123456789abcdef";
                    char hex[7];
                    hex[0] = '\\'; hex[1] = 'u'; hex[2] = '0'; hex[3] = '0';
                    hex[4] = hd[(c >> 4) & 0xFu];
                    hex[5] = hd[c & 0xFu];
                    hex[6] = '\0';
                    sb_puts(sb, hex);
                } else {
                    sb_putc(sb, (char)c);
                }
                break;
        }
    }
    sb_putc(sb, '"');
}

static void jsink_start_struct(void *ctx)
{
    JsonBuildCtx *jc = (JsonBuildCtx *)ctx;
    jctx_before_value(jc);
    sb_putc(&jc->sb, '{');
    if (jc->depth < 63) {
        jc->container_kind[jc->depth] = 1;
        jc->elem_count[jc->depth] = 0;
        jc->awaiting_val[jc->depth] = 0;
        jc->depth++;
    }
}

static void jsink_end_struct(void *ctx)
{
    JsonBuildCtx *jc = (JsonBuildCtx *)ctx;
    if (jc->depth > 0) jc->depth--;
    sb_putc(&jc->sb, '}');
}

static void jsink_start_array(void *ctx)
{
    JsonBuildCtx *jc = (JsonBuildCtx *)ctx;
    jctx_before_value(jc);
    sb_putc(&jc->sb, '[');
    if (jc->depth < 63) {
        jc->container_kind[jc->depth] = 2;
        jc->elem_count[jc->depth] = 0;
        jc->awaiting_val[jc->depth] = 0;
        jc->depth++;
    }
}

static void jsink_end_array(void *ctx)
{
    JsonBuildCtx *jc = (JsonBuildCtx *)ctx;
    if (jc->depth > 0) jc->depth--;
    sb_putc(&jc->sb, ']');
}

static void jsink_name(void *ctx, const char *name, size_t len)
{
    JsonBuildCtx *jc = (JsonBuildCtx *)ctx;
    if (jc->depth > 0) {
        int d = jc->depth - 1;
        if (jc->elem_count[d] > 0) sb_putc(&jc->sb, ',');
        jc->elem_count[d]++;
        jc->awaiting_val[d] = 1;
    }
    jctx_append_escaped(&jc->sb, name, len);
    sb_putc(&jc->sb, ':');
}

static void jsink_val(void *ctx, const char *val, size_t len)
{
    JsonBuildCtx *jc = (JsonBuildCtx *)ctx;
    jctx_before_value(jc);
    jctx_append_escaped(&jc->sb, val, len);
}

static void jsink_bool(void *ctx, int val)
{
    JsonBuildCtx *jc = (JsonBuildCtx *)ctx;
    jctx_before_value(jc);
    sb_puts(&jc->sb, val ? "true" : "false");
}

static void jsink_num(void *ctx, const char *val, size_t len)
{
    JsonBuildCtx *jc = (JsonBuildCtx *)ctx;
    jctx_before_value(jc);
    sb_append(&jc->sb, val, len);
}

static void jsink_null(void *ctx)
{
    JsonBuildCtx *jc = (JsonBuildCtx *)ctx;
    jctx_before_value(jc);
    sb_puts(&jc->sb, "null");
}

int baml_sap_to_json(const char *utf8_input,
                     size_t input_len,
                     const char *schema_spec,
                     size_t schema_len,
                     char **out_json,
                     size_t *out_len,
                     BamlDiag *diag)
{
    JsonBuildCtx jc;
    BamlSink sink;
    int rc;

    if (out_json) *out_json = NULL;
    if (out_len) *out_len = 0;
    memset(&jc, 0, sizeof(jc));
    sb_init(&jc.sb);

    memset(&sink, 0, sizeof(sink));
    sink.ctx = &jc;
    sink.start_struct = jsink_start_struct;
    sink.end_struct = jsink_end_struct;
    sink.start_array = jsink_start_array;
    sink.end_array = jsink_end_array;
    sink.report_name = jsink_name;
    sink.report_value = jsink_val;
    sink.report_bool = jsink_bool;
    sink.report_number = jsink_num;
    sink.report_null = jsink_null;

    rc = baml_sap_parse(utf8_input, input_len, schema_spec, schema_len, &sink, diag);
    if (rc != BAML_OK || jc.sb.oom) {
        sb_free(&jc.sb);
        if (rc == BAML_OK) rc = BAML_ERR_NOMEM;
        return rc;
    }
    *out_json = jc.sb.data;
    if (out_len) *out_len = jc.sb.len;
    return BAML_OK;
}

/* =========================================================================
 * Public API: baml_schema_output_format (`{{ ctx.output_format }}`)
 * ========================================================================= */

static void render_type_fmt(const BamlSchema *sc, const BamlType *ty, StrBuf *sb, int indent);

static void render_indent(StrBuf *sb, int n)
{
    int i;
    for (i = 0; i < n; i++) sb_puts(sb, "  ");
}

static void render_def_inline(const BamlSchema *sc, const BamlDef *d, StrBuf *sb, int indent)
{
    if (d->kind == DEF_ENUM) {
        const EnumItem *ei;
        int first = 1;
        for (ei = d->enum_items; ei; ei = ei->next) {
            if (!first) sb_puts(sb, " | ");
            first = 0;
            sb_putc(sb, '"');
            sb_puts(sb, ei->canonical);
            sb_putc(sb, '"');
        }
    } else if (d->kind == DEF_CLASS) {
        const ClassField *cf;
        sb_puts(sb, "{\n");
        for (cf = d->fields; cf; cf = cf->next) {
            const char *wire_name = cf->aliases ? cf->aliases->str : cf->rpg_name;
            render_indent(sb, indent + 1);
            sb_puts(sb, wire_name);
            sb_puts(sb, ": ");
            render_type_fmt(sc, cf->type, sb, indent + 1);
            sb_puts(sb, ",\n");
        }
        render_indent(sb, indent);
        sb_putc(sb, '}');
    } else if (d->kind == DEF_UNION) {
        const UnionArm *arm;
        int first = 1;
        for (arm = d->arms; arm; arm = arm->next) {
            if (!first) sb_puts(sb, " or ");
            first = 0;
            render_type_fmt(sc, arm->type, sb, indent);
        }
    }
}

static int needs_arr_parens(const BamlSchema *sc, const BamlType *inner)
{
    if (!inner) return 0;
    if (inner->kind == TY_OPT) return 1;
    if (inner->kind == TY_REF) {
        const BamlDef *d = find_def(sc, inner->ref_name);
        if (d && (d->kind == DEF_ENUM || d->kind == DEF_UNION)) return 1;
    }
    return 0;
}

static void render_type_fmt(const BamlSchema *sc, const BamlType *ty, StrBuf *sb, int indent)
{
    if (!ty) return;
    switch (ty->kind) {
        case TY_STR:
            if (ty->param1 > 0) {
                char nbuf[16];
                sb_puts(sb, "string (max ");
                ascii_int_to_str(ty->param1, nbuf);
                sb_puts(sb, nbuf);
                sb_puts(sb, " chars)");
            } else {
                sb_puts(sb, "string");
            }
            break;
        case TY_INT:  sb_puts(sb, "int"); break;
        case TY_FLT:
        case TY_DEC:  sb_puts(sb, "float"); break;
        case TY_BOOL: sb_puts(sb, "bool"); break;
        case TY_OPT:
            render_type_fmt(sc, ty->inner, sb, indent);
            sb_puts(sb, " | null");
            break;
        case TY_ARR: {
            int parens = needs_arr_parens(sc, ty->inner);
            if (parens) sb_putc(sb, '(');
            render_type_fmt(sc, ty->inner, sb, indent);
            if (parens) sb_putc(sb, ')');
            sb_puts(sb, "[]");
            if (ty->param1 > 0) {
                char nbuf[16];
                sb_puts(sb, " (max ");
                ascii_int_to_str(ty->param1, nbuf);
                sb_puts(sb, nbuf);
                sb_puts(sb, " items)");
            }
            break;
        }
        case TY_REF: {
            const BamlDef *d = find_def(sc, ty->ref_name);
            if (d) render_def_inline(sc, d, sb, indent);
            else sb_puts(sb, ty->ref_name);
            break;
        }
    }
}

int baml_schema_output_format(const char *schema_spec,
                              size_t schema_len,
                              char **out_text,
                              size_t *out_len)
{
    Arena a;
    BamlSchema sc;
    StrBuf sb;
    int rc;

    arena_init(&a);
    rc = parse_schema(&a, schema_spec, schema_len, &sc);
    if (rc != BAML_OK) {
        arena_free(&a);
        return rc;
    }

    sb_init(&sb);
    if (sc.root->kind == TY_REF) {
        const BamlDef *d = find_def(&sc, sc.root->ref_name);
        if (d && d->kind == DEF_ENUM) {
            const EnumItem *ei;
            sb_puts(&sb, "Answer with one of the following values:\n");
            for (ei = d->enum_items; ei; ei = ei->next) {
                sb_puts(&sb, "- ");
                sb_puts(&sb, ei->canonical);
                sb_putc(&sb, '\n');
            }
            arena_free(&a);
            *out_text = sb.data;
            if (out_len) *out_len = sb.len;
            return BAML_OK;
        }
    }

    sb_puts(&sb, "Answer in JSON using this schema:\n");
    render_type_fmt(&sc, sc.root, &sb, 0);
    arena_free(&a);
    if (sb.oom) {
        sb_free(&sb);
        return BAML_ERR_NOMEM;
    }
    *out_text = sb.data;
    if (out_len) *out_len = sb.len;
    return BAML_OK;
}

/* =========================================================================
 * Public API: baml_unwrap_provider_response (Provider-Keyed Transport Layer)
 * ========================================================================= */

static const JVal *jobj_get(const JVal *obj, const char *key)
{
    const JMember *m;
    if (!obj || obj->kind != J_OBJ) return NULL;
    for (m = obj->members; m; m = m->next) {
        if (m->key && strcmp(m->key, key) == 0) return m->val;
    }
    return NULL;
}

int baml_unwrap_provider_response(const char *provider,
                                  const char *http_body,
                                  size_t body_len,
                                  char **out_content,
                                  size_t *out_len,
                                  BamlDiag *diag)
{
    Arena a;
    Lex lx;
    JVal *root;
    const char *extracted = NULL;
    size_t ext_len = 0;

    if (diag) memset(diag, 0, sizeof(*diag));
    if (out_content) *out_content = NULL;
    if (out_len) *out_len = 0;
    if (!provider || !http_body || body_len == 0 || !out_content) {
        return set_diag(diag, BAML_ERR_NO_CONTENT, "", "Empty HTTP response body");
    }

    arena_init(&a);
    lx.a = &a;
    lx.s = http_body;
    lx.pos = 0;
    lx.len = body_len;

    root = parse_jval(&lx, 0);
    if (!root || root->kind != J_OBJ) {
        arena_free(&a);
        return set_diag(diag, BAML_ERR_PROVIDER, "", "Provider HTTP body is not a JSON object");
    }

    /* Check provider error payloads first (Anthropic: type=="error", OpenAI/Ollama: "error": ...) */
    {
        const JVal *err = jobj_get(root, "error");
        const JVal *ty = jobj_get(root, "type");
        if (err && err->kind != J_NULL) {
            const JVal *msg = (err->kind == J_OBJ) ? jobj_get(err, "message") : err;
            const char *mstr = (msg && msg->kind == J_STR && msg->str) ? msg->str : "Provider returned error";
            set_diag(diag, BAML_ERR_PROVIDER, provider, mstr);
            arena_free(&a);
            return BAML_ERR_PROVIDER;
        }
        if (ty && ty->kind == J_STR && strcmp(ty->str, "error") == 0) {
            set_diag(diag, BAML_ERR_PROVIDER, provider, "Provider returned error envelope");
            arena_free(&a);
            return BAML_ERR_PROVIDER;
        }
    }

    if (strcmp(provider, "anthropic") == 0) {
        const JVal *stop = jobj_get(root, "stop_reason");
        const JVal *content = jobj_get(root, "content");
        if (stop && stop->kind == J_STR && strcmp(stop->str, "max_tokens") == 0) {
            arena_free(&a);
            return set_diag(diag, BAML_ERR_TRUNCATED, "anthropic",
                            "Anthropic response truncated (stop_reason=max_tokens)");
        }
        if (content && content->kind == J_ARR) {
            const JElem *el;
            for (el = content->elems; el; el = el->next) {
                const JVal *ty = jobj_get(el->val, "type");
                const JVal *tx = jobj_get(el->val, "text");
                if (tx && tx->kind == J_STR &&
                    (!ty || (ty->kind == J_STR && strcmp(ty->str, "text") == 0))) {
                    extracted = tx->str;
                    ext_len = tx->str_len;
                    break;
                }
            }
        }
    } else if (strcmp(provider, "ollama") == 0) {
        const JVal *done_reason = jobj_get(root, "done_reason");
        const JVal *msg = jobj_get(root, "message");
        const JVal *cnt = msg ? jobj_get(msg, "content") : NULL;
        const JVal *resp = jobj_get(root, "response");
        if (done_reason && done_reason->kind == J_STR && strcmp(done_reason->str, "length") == 0) {
            arena_free(&a);
            return set_diag(diag, BAML_ERR_TRUNCATED, "ollama",
                            "Ollama response truncated (done_reason=length)");
        }
        if (cnt && cnt->kind == J_STR) {
            extracted = cnt->str;
            ext_len = cnt->str_len;
        } else if (resp && resp->kind == J_STR) {
            extracted = resp->str;
            ext_len = resp->str_len;
        }
    } else if (strcmp(provider, "openai") == 0) {
        const JVal *choices = jobj_get(root, "choices");
        if (choices && choices->kind == J_ARR && choices->elems && choices->elems->val) {
            const JVal *c0 = choices->elems->val;
            const JVal *finish = jobj_get(c0, "finish_reason");
            const JVal *msg = jobj_get(c0, "message");
            const JVal *cnt = msg ? jobj_get(msg, "content") : jobj_get(c0, "text");
            if (finish && finish->kind == J_STR && strcmp(finish->str, "length") == 0) {
                arena_free(&a);
                return set_diag(diag, BAML_ERR_TRUNCATED, "openai",
                                "OpenAI response truncated (finish_reason=length)");
            }
            if (cnt && cnt->kind == J_STR && cnt->str) {
                extracted = cnt->str;
                ext_len = cnt->str_len;
            }
        }
    } else {
        arena_free(&a);
        return set_diag(diag, BAML_ERR_PROVIDER, provider, "Unsupported provider");
    }

    if (!extracted) {
        arena_free(&a);
        return set_diag(diag, BAML_ERR_PROVIDER, provider,
                        "Response JSON missing expected assistant text field");
    }

    {
        char *copy = (char *)malloc(ext_len + 1u);
        if (!copy) {
            arena_free(&a);
            return set_diag(diag, BAML_ERR_NOMEM, "", "Out of memory");
        }
        if (ext_len > 0) memcpy(copy, extracted, ext_len);
        copy[ext_len] = '\0';
        *out_content = copy;
        if (out_len) *out_len = ext_len;
    }
    arena_free(&a);
    return BAML_OK;
}
