/*
 * baml_prompt.h - BAML Prompt Renderer & LLM HTTP Request Envelope Builder
 *
 * Portable C89/ILE-C implementation (macOS/Linux + IBM i 7.5 CRTCMOD -> TIMI).
 */

#ifndef BAML_PROMPT_H
#define BAML_PROMPT_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct BamlVar {
    const char *name;
    const char *val_utf8;
    size_t val_len;
} BamlVar;

/*
 * Render a BAML prompt template:
 *   - Interpolates {{ var_name }} from `vars[0..nvars-1]`
 *   - Expands {{ ctx.output_format }} from `schema_spec` (if non-NULL)
 * Caller frees *out_prompt with free().
 */
int baml_render_prompt(const char *tmpl_utf8,
                       size_t tmpl_len,
                       const BamlVar *vars,
                       size_t nvars,
                       const char *schema_spec,
                       size_t schema_len,
                       char **out_prompt,
                       size_t *out_len);

/*
 * Build a JSON HTTP request body for:
 *   - provider = "openai"    -> {"model":"...","messages":[{"role":"user","content":"..."}],"temperature":0}
 *   - provider = "anthropic" -> {"model":"...","max_tokens":1024,"messages":[{"role":"user","content":"..."}]}
 *   - provider = "ollama"    -> {"model":"...","prompt":"...","stream":false}
 * Caller frees *out_json with free().
 */
int baml_build_http_request(const char *provider,
                            const char *model,
                            const char *prompt_utf8,
                            size_t prompt_len,
                            int max_tokens,
                            char **out_json,
                            size_t *out_len);

#ifdef __cplusplus
}
#endif

#endif /* BAML_PROMPT_H */
