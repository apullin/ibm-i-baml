/*
 * test_local.c - Comprehensive unit & regression test suite for BAML SAP & Prompt Engine
 * Build & run with ASan + UBSan + -funsigned-char (matching IBM i ILE C char signedness):
 *   cc -Wall -Wextra -Werror -funsigned-char -fsanitize=address,undefined -g -O1 \
 *      runtime/baml_sap.c runtime/baml_prompt.c runtime/test_local.c -o /tmp/baml_test_local
 */

#include "baml_sap.h"
#include "baml_prompt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;

#define ASSERT_TRUE(cond, msg) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); } \
} while (0)

#define ASSERT_EQ(got, exp, msg) do { \
    if ((got) == (exp)) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "FAIL [%s:%d]: %s (got=%d exp=%d)\n", \
           __FILE__, __LINE__, msg, (int)(got), (int)(exp)); } \
} while (0)

#define ASSERT_STREQ(got, exp, msg) do { \
    if ((got) && strcmp((got), (exp)) == 0) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "FAIL [%s:%d]: %s\n  got: %s\n  exp: %s\n", \
           __FILE__, __LINE__, msg, (got) ? (got) : "(null)", (exp)); } \
} while (0)

typedef struct RpgEventLog {
    char buf[4096];
    size_t len;
} RpgEventLog;

static void rlog_put(RpgEventLog *l, const char *s)
{
    size_t n = strlen(s);
    if (l->len + n + 1 < sizeof(l->buf)) {
        memcpy(l->buf + l->len, s, n);
        l->len += n;
        l->buf[l->len] = '\0';
    }
}
static void rlog_ss(void *ctx) { rlog_put((RpgEventLog *)ctx, "{"); }
static void rlog_es(void *ctx) { rlog_put((RpgEventLog *)ctx, "}"); }
static void rlog_sa(void *ctx) { rlog_put((RpgEventLog *)ctx, "["); }
static void rlog_ea(void *ctx) { rlog_put((RpgEventLog *)ctx, "]"); }
static void rlog_nm(void *ctx, const char *s, size_t n)
{
    RpgEventLog *l = (RpgEventLog *)ctx;
    rlog_put(l, "N:");
    if (l->len + n + 2 < sizeof(l->buf)) {
        memcpy(l->buf + l->len, s, n);
        l->len += n;
        l->buf[l->len++] = '=';
        l->buf[l->len] = '\0';
    }
}
static void rlog_vl(void *ctx, const char *s, size_t n)
{
    RpgEventLog *l = (RpgEventLog *)ctx;
    rlog_put(l, "V(");
    if (l->len + n + 3 < sizeof(l->buf)) {
        memcpy(l->buf + l->len, s, n);
        l->len += n;
        l->buf[l->len++] = ')';
        l->buf[l->len++] = ';';
        l->buf[l->len] = '\0';
    }
}

static void test_cot_broken_json_and_coercions(void)
{
    const char *schema =
        "BAML1:root=ref(Claim);"
        "E:Priority=LOW,HIGH,URGENT/asap/drop%20everything;"
        "C:Claim="
          "claim_id:int(10)/id?min=1,"
          "amount:dec(11.2)/total,"
          "urgent:bool,"
          "priority:ref(Priority),"
          "select:str(32)?nonempty,"
          "notes:opt(str(64)),"
          "items:arr(3,str(40))/line_items";

    const char *llm_raw =
        "<thinking>Maybe {\"id\": 99, \"amount\": 0}? No, wait.</thinking>\n"
        "Here is the extracted claim:\n"
        "```json\n"
        "{\n"
        "  // Claim header\n"
        "  claimId: '4,201',\n"
        "  total: \"($1,250.505)\",\n"
        "  urgent: \"yes\",\n"
        "  priority: \"Please drop everything!\",\n"
        "  'select': \"RMA-REPLACE\",\n"
        "  notes: None,\n"
        "  line_items: [\n"
        "    \"24\" monitor bezel\",\n"
        "    \"Power brick\",\n"
        "    \"HDMI cable\",\n"
        "  ],\n"
        "}\n"
        "```\n";

    char *json = NULL;
    BamlDiag diag;
    int rc = baml_sap_to_json(llm_raw, strlen(llm_raw), schema, strlen(schema), &json, NULL, &diag);
    ASSERT_EQ(rc, BAML_OK, diag.message);
    ASSERT_STREQ(
        json,
        "{\"claim_id\":4201,\"amount\":-1250.51,\"urgent\":true,"
        "\"priority\":\"URGENT\",\"select\":\"RMA-REPLACE\",\"notes\":null,"
        "\"items\":[\"24\\\" monitor bezel\",\"Power brick\",\"HDMI cable\"]}",
        "SAP CoT + currency + inner-quote + alias");
    free(json);

    /* RPG sink omits optional null and emits IND '1' */
    {
        RpgEventLog rlog;
        BamlSink sink;
        memset(&rlog, 0, sizeof(rlog));
        memset(&sink, 0, sizeof(sink));
        sink.ctx = &rlog;
        sink.start_struct = rlog_ss;
        sink.end_struct = rlog_es;
        sink.start_array = rlog_sa;
        sink.end_array = rlog_ea;
        sink.report_name = rlog_nm;
        sink.report_value = rlog_vl;
        rc = baml_sap_parse(llm_raw, strlen(llm_raw), schema, strlen(schema), &sink, &diag);
        ASSERT_EQ(rc, BAML_OK, "RPG sink mode OK");
        ASSERT_STREQ(
            rlog.buf,
            "{N:claim_id=V(4201);N:amount=V(-1250.51);N:urgent=V(1);"
            "N:priority=V(URGENT);N:select=V(RMA-REPLACE);"
            "N:items=[V(24\" monitor bezel);V(Power brick);V(HDMI cable);]}",
            "RPG DATA-INTO event stream");
    }
}

/* P0 #1 & #2: German decimal commas & magnitude suffixes MUST NOT silently corrupt! */
static void test_p0_numeric_corruption_guards(void)
{
    const char *schema = "BAML1:root=ref(Row);C:Row=qty:int(10),amt:dec(11.2),rate:flt";
    char *json = NULL;
    BamlDiag diag;
    int rc;

    /* German decimal comma "12,50" must NOT become 1250.00! */
    rc = baml_sap_to_json("{\"qty\": 1, \"amt\": \"12,50\", \"rate\": 0.5}",
                          39, schema, strlen(schema), &json, NULL, &diag);
    ASSERT_EQ(rc, BAML_ERR_TYPE_COERCE, "German decimal comma 12,50 rejected (not 1250.00)");

    /* Qty "1,5" must NOT become 15! */
    rc = baml_sap_to_json("{\"qty\": \"1,5\", \"amt\": \"10.00\", \"rate\": 0.5}",
                          43, schema, strlen(schema), &json, NULL, &diag);
    ASSERT_EQ(rc, BAML_ERR_TYPE_COERCE, "Comma qty 1,5 rejected (not 15)");

    /* Magnitude suffixes "10k", "1.5M", "5 bn" must NOT be silently dropped! */
    rc = baml_sap_to_json("{\"qty\": 1, \"amt\": \"10k\", \"rate\": 0.5}",
                          37, schema, strlen(schema), &json, NULL, &diag);
    ASSERT_EQ(rc, BAML_ERR_TYPE_COERCE, "Magnitude suffix 10k rejected");

    rc = baml_sap_to_json("{\"qty\": 1, \"amt\": \"1.5M\", \"rate\": 0.5}",
                          38, schema, strlen(schema), &json, NULL, &diag);
    ASSERT_EQ(rc, BAML_ERR_TYPE_COERCE, "Magnitude suffix 1.5M rejected");

    /* Accounting parens rejected on integer qty */
    rc = baml_sap_to_json("{\"qty\": \"(2)\", \"amt\": \"10.00\", \"rate\": 0.5}",
                          43, schema, strlen(schema), &json, NULL, &diag);
    ASSERT_EQ(rc, BAML_ERR_TYPE_COERCE, "Accounting parens rejected on INT qty");

    /* Valid ISO currency suffix + strict 3-digit grouping + scientific float */
    {
        const char *good = "{\"qty\": \"1,000\", \"amt\": \"1,250.50 USD\", \"rate\": \"1.2e-10\"}";
        rc = baml_sap_to_json(good, strlen(good), schema, strlen(schema), &json, NULL, &diag);
        ASSERT_EQ(rc, BAML_OK, diag.message);
        ASSERT_STREQ(json, "{\"qty\":1000,\"amt\":1250.50,\"rate\":1.2e-10}",
                     "Valid currency, 3-digit grouping, and scientific float 1.2e-10 preserved");
        free(json);
    }

    /* Exponent overflow ("1e4294967298") must NOT wrap to 1e2! */
    {
        const char *ovf_exp = "{\"qty\": 1, \"amt\": \"1e4294967298\", \"rate\": 1.0}";
        rc = baml_sap_to_json(ovf_exp, strlen(ovf_exp), schema, strlen(schema), &json, NULL, &diag);
        ASSERT_EQ(rc, BAML_ERR_OVERFLOW, "32-bit exponent overflow caught cleanly");
    }
}

/* P0 #3: Unclosed markdown fence must NOT drop last 2 bytes! */
static void test_p0_unclosed_fence_no_drop(void)
{
    const char *schema = "BAML1:root=ref(P);C:P=price:dec(9.2),qty:int(10)";
    const char *unclosed = "```json\n{\"price\":1.00,\"qty\":125";
    char *json = NULL;
    BamlDiag diag;
    int rc = baml_sap_to_json(unclosed, strlen(unclosed), schema, strlen(schema), &json, NULL, &diag);
    ASSERT_EQ(rc, BAML_OK, diag.message);
    ASSERT_STREQ(json, "{\"price\":1.00,\"qty\":125}",
                 "Unclosed fence preserves final digits (qty=125, not 1)");
    free(json);
}

/* P0 #4: Provider unwrap is separate and NEVER hijacks user schemas! */
static void test_p0_provider_unwrap_and_no_hijack(void)
{
    /* User schema with `choices[].text` MUST parse normally via SAP */
    const char *user_schema =
        "BAML1:root=ref(Quiz);"
        "C:Choice=text:str(32);"
        "C:Quiz=question:str(64),choices:arr(5,ref(Choice))";
    const char *user_doc = "{\"question\":\"Q1\",\"choices\":[{\"text\":\"A\"},{\"text\":\"B\"}]}";
    char *json = NULL;
    BamlDiag diag;
    int rc = baml_sap_to_json(user_doc, strlen(user_doc), user_schema, strlen(user_schema), &json, NULL, &diag);
    ASSERT_EQ(rc, BAML_OK, diag.message);
    ASSERT_STREQ(json, "{\"question\":\"Q1\",\"choices\":[{\"text\":\"A\"},{\"text\":\"B\"}]}",
                 "User schema with choices[].text is NOT hijacked");
    free(json);

    /* Anthropic stop_reason=max_tokens -> BAML_ERR_TRUNCATED */
    {
        const char *trunc =
            "{\"id\":\"m1\",\"role\":\"assistant\",\"stop_reason\":\"max_tokens\","
            "\"content\":[{\"type\":\"text\",\"text\":\"{\\\"a\\\": 1\"}]}";
        char *out = NULL;
        rc = baml_unwrap_provider_response("anthropic", trunc, strlen(trunc), &out, NULL, &diag);
        ASSERT_EQ(rc, BAML_ERR_TRUNCATED, "Anthropic max_tokens returns BAML_ERR_TRUNCATED");
    }

    /* OpenAI finish_reason=length -> BAML_ERR_TRUNCATED */
    {
        const char *trunc =
            "{\"choices\":[{\"finish_reason\":\"length\",\"message\":{\"content\":\"hi\"}}]}";
        char *out = NULL;
        rc = baml_unwrap_provider_response("openai", trunc, strlen(trunc), &out, NULL, &diag);
        ASSERT_EQ(rc, BAML_ERR_TRUNCATED, "OpenAI finish_reason=length returns BAML_ERR_TRUNCATED");
    }

    /* Provider error envelope -> BAML_ERR_PROVIDER */
    {
        const char *err = "{\"type\":\"error\",\"error\":{\"message\":\"rate_limit_exceeded\"}}";
        char *out = NULL;
        rc = baml_unwrap_provider_response("anthropic", err, strlen(err), &out, NULL, &diag);
        ASSERT_EQ(rc, BAML_ERR_PROVIDER, "Anthropic error envelope returns BAML_ERR_PROVIDER");
    }
}

/* P0 #6, #7, #8: DIM overflow, VARCHAR truncation, int(20) exact bounds, float > 0 */
static void test_p0_bounds_and_overflows(void)
{
    char *json = NULL;
    BamlDiag diag;
    int rc;

    /* DIM(2) overflow returns BAML_ERR_OVERFLOW (never silently drops 3rd item) */
    {
        const char *sc = "BAML1:root=ref(B);C:B=tags:arr(2,str(16))";
        const char *doc = "{\"tags\":[\"a\",\"b\",\"c\"]}";
        rc = baml_sap_to_json(doc, strlen(doc), sc, strlen(sc), &json, NULL, &diag);
        ASSERT_EQ(rc, BAML_ERR_OVERFLOW, "DIM(2) overflow returns BAML_ERR_OVERFLOW");
    }

    /* VARCHAR(5) overflow returns BAML_ERR_TRUNCATED (never silently cuts string) */
    {
        const char *sc = "BAML1:root=ref(S);C:S=code:str(5)";
        const char *doc = "{\"code\":\"ABCDEF\"}";
        rc = baml_sap_to_json(doc, strlen(doc), sc, strlen(sc), &json, NULL, &diag);
        ASSERT_EQ(rc, BAML_ERR_TRUNCATED, "VARCHAR(5) overflow returns BAML_ERR_TRUNCATED");
    }

    /* int(20) exact INT64 limits */
    {
        const char *sc = "BAML1:root=ref(I);C:I=v:int(20)";
        const char *ok_max = "{\"v\": \"9223372036854775807\"}";
        const char *bad_max = "{\"v\": \"9223372036854775808\"}";
        const char *ok_min = "{\"v\": \"-9223372036854775808\"}";
        const char *bad_min = "{\"v\": \"-9223372036854775809\"}";

        rc = baml_sap_to_json(ok_max, strlen(ok_max), sc, strlen(sc), &json, NULL, &diag);
        ASSERT_EQ(rc, BAML_OK, "INT64_MAX accepted");
        free(json);

        rc = baml_sap_to_json(bad_max, strlen(bad_max), sc, strlen(sc), &json, NULL, &diag);
        ASSERT_EQ(rc, BAML_ERR_OVERFLOW, "INT64_MAX+1 rejected");

        rc = baml_sap_to_json(ok_min, strlen(ok_min), sc, strlen(sc), &json, NULL, &diag);
        ASSERT_EQ(rc, BAML_OK, "INT64_MIN accepted");
        free(json);

        rc = baml_sap_to_json(bad_min, strlen(bad_min), sc, strlen(sc), &json, NULL, &diag);
        ASSERT_EQ(rc, BAML_ERR_OVERFLOW, "INT64_MIN-1 rejected");
    }

    /* Exclusive > 0 bound on float: 0.5 passes, 0.0 fails */
    {
        const char *sc = "BAML1:root=ref(F);C:F=wt:flt?gt=0";
        rc = baml_sap_to_json("{\"wt\": 0.5}", 11, sc, strlen(sc), &json, NULL, &diag);
        ASSERT_EQ(rc, BAML_OK, "float 0.5 passes ?gt=0");
        free(json);

        rc = baml_sap_to_json("{\"wt\": 0.0}", 11, sc, strlen(sc), &json, NULL, &diag);
        ASSERT_EQ(rc, BAML_ERR_ASSERT, "float 0.0 fails ?gt=0");
    }
}

/* P1: Repair heuristics (apostrophe in single quotes, missing comma + unquoted key, comments, surrogates, non-NUL buf) */
static void test_p1_repair_and_safety(void)
{
    char *json = NULL;
    BamlDiag diag;
    int rc;

    /* Single-quoted apostrophe + trailing comment after unquoted number + missing comma before unquoted key */
    {
        const char *sc = "BAML1:root=ref(R);C:R=reason:str(64),qty:int(10),name:str(32),age:int(10)";
        const char *doc =
            "{\n"
            "  'reason': 'Customer's box was crushed',\n"
            "  qty: 4 // four units\n"
            "  name: \"Bob\"\n"
            "  age: 42\n"
            "}";
        rc = baml_sap_to_json(doc, strlen(doc), sc, strlen(sc), &json, NULL, &diag);
        ASSERT_EQ(rc, BAML_OK, diag.message);
        ASSERT_STREQ(json, "{\"reason\":\"Customer's box was crushed\",\"qty\":4,\"name\":\"Bob\",\"age\":42}",
                     "Apostrophe in single quotes + trailing comment + missing comma unquoted key");
        free(json);
    }

    /* Non-NUL-terminated buffer with <think> (ASan catches any OOB read!) */
    {
        const char *sc = "BAML1:root=ref(X);C:X=a:int(10)";
        const char *lit = "<think>draft</think>{\"a\":7}";
        size_t n = strlen(lit);
        char *exact = (char *)malloc(n); /* NO trailing NUL! */
        memcpy(exact, lit, n);
        rc = baml_sap_to_json(exact, n, sc, strlen(sc), &json, NULL, &diag);
        ASSERT_EQ(rc, BAML_OK, "Non-NUL-terminated buffer with <think> safe under ASan");
        ASSERT_STREQ(json, "{\"a\":7}", "Extracted from non-NUL buffer");
        free(json);
        free(exact);
    }

    /* Lone surrogate \uD800 -> U+FFFD (EF BF BD) instead of invalid UTF-8 */
    {
        const char *sc = "BAML1:root=ref(S);C:S=t:str(16)";
        const char *doc = "{\"t\":\"a\\uD800b\"}";
        rc = baml_sap_to_json(doc, strlen(doc), sc, strlen(sc), &json, NULL, &diag);
        ASSERT_EQ(rc, BAML_OK, diag.message);
        ASSERT_TRUE(strstr(json, "\xEF\xBF\xBD") != NULL, "Lone surrogate replaced with U+FFFD");
        free(json);
    }

    /* Brace-storm DoS guard (M1): 4000 braces finishes cleanly & quickly */
    {
        const char *sc = "BAML1:root=ref(X);C:X=a:int(10)";
        char *storm = (char *)malloc(4200);
        memset(storm, '{', 4000);
        strcpy(storm + 4000, "{\"a\":9}");
        rc = baml_sap_to_json(storm, 4007, sc, strlen(sc), &json, NULL, &diag);
        /* Exceeding candidate cap returns clean error without DoS/OOM */
        ASSERT_TRUE(rc == BAML_OK || rc == BAML_ERR_PARSE || rc == BAML_ERR_MISSING_FIELD,
                    "Brace storm bounded cleanly");
        free(json);
        free(storm);
    }
}

/* P0 #9: Prompt renderer variable collisions (`xml`, `nl`, `xab`, literal `<<`) */
static void test_p0_prompt_renderer_no_collisions(void)
{
    const char *schema = "BAML1:root=ref(X);C:X=a:int(10)";
    /* Encoded form of: "a << b | {{ xml }} | {{ nl }} | {{ xab }}\n{{ ctx.output_format }}" */
    const char *tmpl = "a <<x3C>><<x3C>> b <<x7C>> <<var:xml>> <<x7C>> <<var:nl>> <<x7C>> <<var:xab>><<nl>><<fmt>>";
    BamlVar vars[3];
    char *out = NULL;
    int rc;

    vars[0].name = "xml"; vars[0].val_utf8 = "<tag/>"; vars[0].val_len = 6;
    vars[1].name = "nl";  vars[1].val_utf8 = "NL-VAL"; vars[1].val_len = 6;
    vars[2].name = "xab"; vars[2].val_utf8 = "XAB-VAL"; vars[2].val_len = 7;

    rc = baml_render_prompt(tmpl, strlen(tmpl), vars, 3, schema, strlen(schema), &out, NULL);
    ASSERT_EQ(rc, BAML_OK, "Collision-free prompt render OK");
    ASSERT_TRUE(strstr(out, "a << b | <tag/> | NL-VAL | XAB-VAL\nAnswer in JSON") != NULL,
                "Variables xml, nl, xab and literal << rendered without collision");
    free(out);
}

int main(void)
{
    test_cot_broken_json_and_coercions();
    test_p0_numeric_corruption_guards();
    test_p0_unclosed_fence_no_drop();
    test_p0_provider_unwrap_and_no_hijack();
    test_p0_bounds_and_overflows();
    test_p1_repair_and_safety();
    test_p0_prompt_renderer_no_collisions();

    printf("Local C runtime tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
