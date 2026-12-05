/*
 * baml_sap.h - Schema-Aligned Parser (SAP) & Schema IR for BAML on IBM i
 *
 * Portable C89/ILE-C core: compiles natively on macOS/Linux (clang/gcc) and
 * on IBM i 7.5 via CRTCMOD LOCALETYPE(*LOCALEUTF) TGTCCSID(1208) -> TIMI.
 */

#ifndef BAML_SAP_H
#define BAML_SAP_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Error / return codes */
#define BAML_OK                 0
#define BAML_ERR_NOMEM          1
#define BAML_ERR_SCHEMA         2
#define BAML_ERR_NO_CONTENT     3
#define BAML_ERR_PARSE          4
#define BAML_ERR_MISSING_FIELD  5
#define BAML_ERR_TYPE_COERCE    6
#define BAML_ERR_OVERFLOW       7
#define BAML_ERR_ENUM_MATCH     8
#define BAML_ERR_ASSERT         9
#define BAML_ERR_UNION_MATCH   10
#define BAML_ERR_TRANSPORT     11
#define BAML_ERR_TRUNCATED     12
#define BAML_ERR_PROVIDER      13

/* Streaming event sink (maps 1-to-1 onto IBM i QOAR/H(QRNDTAINTO) callbacks) */
typedef struct BamlSink {
    void *ctx;
    void (*start_struct)(void *ctx);
    void (*end_struct)(void *ctx);
    void (*start_array)(void *ctx);
    void (*end_array)(void *ctx);
    void (*report_name)(void *ctx, const char *utf8_name, size_t len);
    void (*report_value)(void *ctx, const char *utf8_val, size_t len);
    /* Optional typed hooks (for JSON serializer; NULL in RPG DATA-INTO mode,
     * where SAP falls back to report_value("1"/"0") and omits nulls). */
    void (*report_bool)(void *ctx, int val);
    void (*report_number)(void *ctx, const char *utf8_num, size_t len);
    void (*report_null)(void *ctx);
} BamlSink;

/* Diagnostics populated when SAP or provider unwrap returns non-zero */
typedef struct BamlDiag {
    int code;
    char message[256];
    char path[128];
} BamlDiag;

/*
 * Parse messy LLM output (prose + markdown fences + broken/relaxed JSON +
 * type/currency/enum coercions) aligned against a BAML1 schema descriptor,
 * emitting normalized UTF-8 events to `sink`.
 *
 * Does NOT unwrap HTTP provider envelopes (call `baml_unwrap_provider_response`
 * on the transport path first so user schemas are never hijacked).
 */
int baml_sap_parse(const char *utf8_input,
                   size_t input_len,
                   const char *schema_spec,
                   size_t schema_len,
                   const BamlSink *sink,
                   BamlDiag *diag);

/*
 * Parse messy LLM output through SAP and serialize strict, canonical UTF-8 JSON.
 * Caller frees *out_json with free().
 */
int baml_sap_to_json(const char *utf8_input,
                     size_t input_len,
                     const char *schema_spec,
                     size_t schema_len,
                     char **out_json,
                     size_t *out_len,
                     BamlDiag *diag);

/*
 * Generate BAML's `ctx.output_format` prompt instructions from a BAML1 schema.
 * Caller frees *out_text with free().
 */
int baml_schema_output_format(const char *schema_spec,
                              size_t schema_len,
                              char **out_text,
                              size_t *out_len);

/*
 * Unwrap an HTTP response JSON envelope from a known LLM provider:
 *   - provider = "anthropic" (/v1/messages)
 *   - provider = "openai"    (/v1/chat/completions)
 *   - provider = "ollama"    (/api/generate or /api/chat)
 *
 * Detects provider error payloads (-> BAML_ERR_PROVIDER) and token-limit
 * truncation (`stop_reason: "max_tokens"` / `finish_reason: "length"` ->
 * BAML_ERR_TRUNCATED) before extracting the assistant text.
 * Caller frees *out_content with free().
 */
int baml_unwrap_provider_response(const char *provider,
                                  const char *http_body,
                                  size_t body_len,
                                  char **out_content,
                                  size_t *out_len,
                                  BamlDiag *diag);

#ifdef __cplusplus
}
#endif

#endif /* BAML_SAP_H */
