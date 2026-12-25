#include "internal_llm_bridge.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "esp_log.h"
#include "esp_system.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "llm.h"

static const char *TAG = "INT_LLM_BRIDGE";

static Transformer g_transformer;
static Tokenizer g_tokenizer;
static Sampler g_sampler;

static bool g_initialized = false;
static bool g_ready = false;

static char g_token_buf[384];
static size_t g_token_len = 0;

static const char *k_checkpoint_candidates[] = {
    "/spiffs/data/sablina3M.bin",
    "/spiffs/sablina3M.bin",
    "/data/sablina3M.bin",
    "/sablina3M.bin",
};

static const char *k_tokenizer_candidates[] = {
    "/spiffs/data/tok2048.bin",
    "/spiffs/tok2048.bin",
    "/data/tok2048.bin",
    "/tok2048.bin",
};

static bool file_exists(const char *path)
{
    struct stat st;
    return path && stat(path, &st) == 0;
}

static const char *first_existing(const char *const *candidates, size_t count)
{
    size_t i;
    for (i = 0; i < count; ++i) {
        if (file_exists(candidates[i])) {
            return candidates[i];
        }
    }
    return NULL;
}

static void token_cb(const char *piece)
{
    size_t i;
    if (!piece || !piece[0]) {
        return;
    }

    for (i = 0; piece[i] != '\0'; ++i) {
        unsigned char c = (unsigned char)piece[i];
        if ((isprint(c) || isspace(c)) && g_token_len < sizeof(g_token_buf) - 1) {
            g_token_buf[g_token_len++] = (char)c;
        }
    }
    g_token_buf[g_token_len] = '\0';

    // Yield briefly between tokens so the core's idle task gets to run and the
    // task watchdog is fed while a long generation holds this core (the async
    // worker is pinned to core 0, whose idle task would otherwise starve).
    vTaskDelay(1);
}

static void done_cb(float tokens_ps)
{
    ESP_LOGI(TAG, "generate done %.2f tok/s", tokens_ps);
}

bool internal_llm_begin(void)
{
    const char *checkpoint;
    const char *tokenizer;

    if (g_initialized) {
        return g_ready;
    }
    g_initialized = true;

    checkpoint = first_existing(k_checkpoint_candidates,
                                sizeof(k_checkpoint_candidates) / sizeof(k_checkpoint_candidates[0]));
    tokenizer = first_existing(k_tokenizer_candidates,
                               sizeof(k_tokenizer_candidates) / sizeof(k_tokenizer_candidates[0]));

    if (!checkpoint || !tokenizer) {
        ESP_LOGW(TAG, "internal assets not found (checkpoint/tokenizer)");
        return false;
    }

    ESP_LOGI(TAG, "loading checkpoint=%s tokenizer=%s", checkpoint, tokenizer);
    build_transformer(&g_transformer, (char *)checkpoint);
    build_tokenizer(&g_tokenizer, (char *)tokenizer, g_transformer.config.vocab_size);
    build_sampler(&g_sampler, g_transformer.config.vocab_size, 1.0f, 0.9f,
                  (unsigned long long)time(NULL));

    g_ready = true;
    ESP_LOGI(TAG, "internal llm ready vocab=%d seq=%d",
             g_transformer.config.vocab_size, g_transformer.config.seq_len);
    return true;
}

bool internal_llm_is_ready(void)
{
    return g_ready;
}

bool internal_llm_generate(const char *prompt, int steps, char *out, size_t out_len)
{
    size_t end;

    if (!g_ready || !prompt || !out || out_len == 0) {
        return false;
    }

    if (steps <= 0) {
        steps = 24;
    }

    g_token_len = 0;
    g_token_buf[0] = '\0';

    generate_with_callbacks(&g_transformer,
                            &g_tokenizer,
                            &g_sampler,
                            (char *)prompt,
                            steps,
                            done_cb,
                            token_cb);

    end = g_token_len;
    while (end > 0 && isspace((unsigned char)g_token_buf[end - 1])) {
        end--;
    }
    g_token_buf[end] = '\0';

    if (g_token_buf[0] == '\0') {
        return false;
    }

    strlcpy(out, g_token_buf, out_len);
    return true;
}

// ───────────────────────────────────────────────────────────────────────
//  Async generation — a single worker task pinned to core 0.
//  The matmul helper (llm.c) is pinned to core 1, so one generation uses
//  core 0 (orchestrator) + core 1 (row helper) = true dual-core, while the
//  Arduino loop (core 1, low priority) only yields during matmul bursts
//  instead of freezing for the whole sentence.
// ───────────────────────────────────────────────────────────────────────
#define GEN_WORKER_STACK 16384

static TaskHandle_t     g_gen_task       = NULL;
static SemaphoreHandle_t g_gen_start_sem = NULL;
static volatile bool    g_gen_busy       = false;
static volatile bool    g_gen_has_result = false;
static char             g_gen_prompt[220];
static int              g_gen_steps      = 24;
static char             g_gen_result[256];

static void gen_worker(void *arg)
{
    (void)arg;
    // Dual-core generation (orchestrator here on core 0 + row helper on core 1)
    // for the shortest possible think time. The UI can't stay fully smooth
    // during a thought anyway (shared PSRAM bus), so we keep it fast and show a
    // "thinking" bubble on the UI side instead.
    g_matmul_single_core = false;

    for (;;) {
        xSemaphoreTake(g_gen_start_sem, portMAX_DELAY);

        g_token_len   = 0;
        g_token_buf[0] = '\0';

        generate_with_callbacks(&g_transformer,
                                &g_tokenizer,
                                &g_sampler,
                                g_gen_prompt,
                                g_gen_steps,
                                done_cb,
                                token_cb);

        size_t end = g_token_len;
        while (end > 0 && isspace((unsigned char)g_token_buf[end - 1])) {
            end--;
        }
        g_token_buf[end] = '\0';

        strlcpy(g_gen_result, g_token_buf, sizeof(g_gen_result));
        g_gen_has_result = true;
        g_gen_busy       = false;
    }
}

bool internal_llm_is_busy(void)
{
    return g_gen_busy;
}

bool internal_llm_generate_async_start(const char *prompt, int steps)
{
    if (!g_ready || !prompt || g_gen_busy) {
        return false;
    }
    if (steps <= 0) {
        steps = 24;
    }

    if (!g_gen_task) {
        g_gen_start_sem = xSemaphoreCreateBinary();
        if (!g_gen_start_sem) {
            return false;
        }
        // Core 0: keeps the orchestrator off the Arduino loop's core (1).
        if (xTaskCreatePinnedToCore(gen_worker, "llm_gen", GEN_WORKER_STACK,
                                    NULL, 4, &g_gen_task, 0) != pdPASS) {
            g_gen_task = NULL;
            return false;
        }
    }

    strlcpy(g_gen_prompt, prompt, sizeof(g_gen_prompt));
    g_gen_steps      = steps;
    g_gen_has_result = false;
    g_gen_busy       = true;
    xSemaphoreGive(g_gen_start_sem);
    return true;
}

bool internal_llm_generate_poll(char *out, size_t out_len)
{
    if (!g_gen_has_result || !out || out_len == 0) {
        return false;
    }
    g_gen_has_result = false;
    strlcpy(out, g_gen_result, out_len);
    return (out[0] != '\0');
}
