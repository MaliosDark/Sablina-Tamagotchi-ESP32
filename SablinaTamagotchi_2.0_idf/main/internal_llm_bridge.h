#ifndef INTERNAL_LLM_BRIDGE_H
#define INTERNAL_LLM_BRIDGE_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

bool internal_llm_begin(void);
bool internal_llm_is_ready(void);
bool internal_llm_generate(const char *prompt, int steps, char *out, size_t out_len);

// ── Async generation (runs on a dedicated core-0 worker so the UI loop
//    on core 1 never blocks while she thinks) ──────────────────────────
// Kicks off a generation. Returns false if the engine is not ready or a
// generation is already running. The worker task is created on first use.
bool internal_llm_generate_async_start(const char *prompt, int steps);
// True while a generation is in flight.
bool internal_llm_is_busy(void);
// Non-blocking. Returns true exactly once when a result is ready, copying
// it into out; false otherwise.
bool internal_llm_generate_poll(char *out, size_t out_len);

#ifdef __cplusplus
}
#endif

#endif
