/* Inference for Llama-2 Transformer model in pure C */
/**
 * Original author of this:
 * https://github.com/karpathy/llama2.c 
 * 
 * Slight modifications added to make it ESP32 friendly
 */

#include "llm.h"
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <time.h>
#include <math.h>
#include <string.h>
#include <fcntl.h>
#include "esp_log.h"
#include "esp_system.h"
#include "esp_dsp.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"

#define MAP_FAILED NULL
#define munmap(ptr, length) custom_munmap(ptr)
#define close(fd) custom_close(fd)

#define TASK_0_BIT (1 << 0)
#define TASK_1_BIT (1 << 1)
#define FORWARD_TASK_1 (1 << 2)
#define FORWARD_TASK_2 (1 << 3)
#define READY_BIT (1 << 3)
#define ALL_SYNC_BITS (TASK_0_BIT | TASK_1_BIT)
#define ALL_FORWARD_TASKS (FORWARD_TASK_1 | FORWARD_TASK_2)

typedef struct
{
    v4sf *xout;
    QuantizedTensor *x; // quantized input activation (int8 + fp32 scales)
    QuantizedTensor *w; // quantized weight matrix
    int start;          // first output row this core computes
    int end;            // one past last output row
    int n;              // input dimension
    int task_num;
} MatMulTaskParams;

typedef struct
{
    RunState *s;
    TransformerWeights *w;
    Config *p;
    int pos;
    int start;
    int loff;
    int end;
    int dim;
    int kv_dim;
    int kv_mul;
    int hidden_dim;
    int head_size;
    int task_num;
} ForwardTaskParams;

EventGroupHandle_t xEventGroup;
EventGroupHandle_t ForwardEventGroup;

static const char *TAG = "LLM";

// group size for Q8_0 quantization; overwritten from the v2 checkpoint header
int GS = 64;

// ----------------------------------------------------------------------------
// Quantization helpers (Q8_0): symmetric int8 with one fp32 scale per GS values

void dequantize(QuantizedTensor *qx, float *x, int n)
{
    for (int i = 0; i < n; i++)
    {
        x[i] = qx->q[i] * qx->s[i / GS];
    }
}

void quantize(QuantizedTensor *qx, float *x, int n)
{
    int num_groups = n / GS;
    float Q_MAX = 127.0f;
    for (int group = 0; group < num_groups; group++)
    {
        // find the max absolute value in the current group
        float wmax = 0.0f;
        for (int i = 0; i < GS; i++)
        {
            float val = fabsf(x[group * GS + i]);
            if (val > wmax) wmax = val;
        }
        float scale = wmax / Q_MAX;
        qx->s[group] = scale;
        for (int i = 0; i < GS; i++)
        {
            float quant_value = (scale != 0.0f) ? (x[group * GS + i] / scale) : 0.0f;
            int8_t quantized = (int8_t)roundf(quant_value);
            qx->q[group * GS + i] = quantized;
        }
    }
}

// carve n QuantizedTensors (each of size_each int8 values) out of the mapped file buffer
QuantizedTensor *init_quantized_tensors(void **ptr, int n, int size_each)
{
    void *p = *ptr;
    QuantizedTensor *res = malloc(n * sizeof(QuantizedTensor));
    for (int i = 0; i < n; i++)
    {
        // map the int8 quantized values
        res[i].q = (int8_t *)p;
        p = (int8_t *)p + size_each;
        // map the fp32 scale factors (one per group)
        res[i].s = (float *)p;
        p = (float *)p + size_each / GS;
    }
    *ptr = p;
    return res;
}
TaskHandle_t handle_forward_task = NULL;
TaskHandle_t matmul_task_2 = NULL;

ForwardTaskParams *forward_params = NULL;
MatMulTaskParams *matmul_params = NULL;

SemaphoreHandle_t semaDataReady;
SemaphoreHandle_t semaForwardDataReady;

void matmul_task(void *params);
void forward_task(void *params);

void custom_munmap(void *ptr)
{
    free(ptr);
}

int custom_close(int fd)
{
    // Since there are no actual file descriptors to close, simply return 0 (success)
    return 0;
}

void chat(Transformer *transformer, Tokenizer *tokenizer, Sampler *sampler,
          char *cli_user_prompt, char *cli_system_prompt, int steps);

void malloc_run_state(RunState *s, Config *p)
{
    // we calloc instead of malloc to keep valgrind happy
    int kv_dim = (p->dim * p->n_kv_heads) / p->n_heads;
    ESP_LOGI(TAG, "run_state alloc: dim=%d hidden=%d n_layers=%d seq=%d kv_dim=%d vocab=%d",
             p->dim, p->hidden_dim, p->n_layers, p->seq_len, kv_dim, p->vocab_size);
    ESP_LOGI(TAG, "SPIRAM free before alloc: %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    s->x = heap_caps_calloc(p->dim, sizeof(v4sf), MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "x=%p", s->x);
    s->xb = heap_caps_calloc(p->dim, sizeof(v4sf), MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "xb=%p", s->xb);
    s->xb2 = heap_caps_calloc(p->dim, sizeof(v4sf), MALLOC_CAP_SPIRAM);
    s->hb = heap_caps_calloc(p->hidden_dim, sizeof(v4sf), MALLOC_CAP_SPIRAM);
    s->hb2 = heap_caps_calloc(p->hidden_dim, sizeof(v4sf), MALLOC_CAP_SPIRAM);
    s->q = heap_caps_calloc(p->dim, sizeof(v4sf), MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "key_cache size=%u", (unsigned)(p->n_layers * p->seq_len * kv_dim * sizeof(v4sf)));
    s->key_cache = heap_caps_calloc(p->n_layers * p->seq_len * kv_dim, sizeof(v4sf), MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "key_cache=%p", s->key_cache);
    s->value_cache = heap_caps_calloc(p->n_layers * p->seq_len * kv_dim, sizeof(v4sf), MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "value_cache=%p", s->value_cache);
    s->att = heap_caps_calloc(p->n_heads * p->seq_len, sizeof(v4sf), MALLOC_CAP_SPIRAM);
    s->logits = heap_caps_calloc(p->vocab_size, sizeof(v4sf), MALLOC_CAP_SPIRAM);
    // quantized activation buffers (int8 values + fp32 scale per group of GS)
    s->xq.q = heap_caps_calloc(p->dim, sizeof(int8_t), MALLOC_CAP_SPIRAM);
    s->xq.s = heap_caps_calloc(p->dim / GS, sizeof(float), MALLOC_CAP_SPIRAM);
    s->hq.q = heap_caps_calloc(p->hidden_dim, sizeof(int8_t), MALLOC_CAP_SPIRAM);
    s->hq.s = heap_caps_calloc(p->hidden_dim / GS, sizeof(float), MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "SPIRAM free after alloc: %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    // ensure all mallocs went fine
    if (!s->x || !s->xb || !s->xb2 || !s->hb || !s->hb2 || !s->q || !s->key_cache || !s->value_cache || !s->att || !s->logits
        || !s->xq.q || !s->xq.s || !s->hq.q || !s->hq.s)
    {
        fprintf(stderr, "malloc failed!\n");
        exit(EXIT_FAILURE);
    }
}

void free_run_state(RunState *s)
{
    free(s->x);
    free(s->xb);
    free(s->xb2);
    free(s->hb);
    free(s->hb2);
    free(s->q);
    free(s->att);
    free(s->logits);
    free(s->key_cache);
    free(s->value_cache);
    free(s->xq.q);
    free(s->xq.s);
    free(s->hq.q);
    free(s->hq.s);
}

// Map the Q8_0 (v2) weights out of the file buffer. Order must match export.py version2_export:
// fp32 norms first (att per layer, ffn per layer, final), then quantized tensors
// (q_tokens, wq, wk, wv, wo, w1, w2, w3, [wcls if not shared]).
void memory_map_weights(TransformerWeights *w, Config *p, void *ptr, uint8_t shared_classifier)
{
    int head_size = p->dim / p->n_heads;
    unsigned long long n_layers = p->n_layers;

    // fp32 norm weights
    float *fptr = (float *)ptr;
    w->rms_att_weight = fptr;
    fptr += n_layers * p->dim;
    w->rms_ffn_weight = fptr;
    fptr += n_layers * p->dim;
    w->rms_final_weight = fptr;
    fptr += p->dim;

    // now the quantized tensors
    void *qptr = (void *)fptr;
    w->q_tokens = init_quantized_tensors(&qptr, 1, p->vocab_size * p->dim);
    w->wq = init_quantized_tensors(&qptr, n_layers, p->dim * (p->n_heads * head_size));
    w->wk = init_quantized_tensors(&qptr, n_layers, p->dim * (p->n_kv_heads * head_size));
    w->wv = init_quantized_tensors(&qptr, n_layers, p->dim * (p->n_kv_heads * head_size));
    w->wo = init_quantized_tensors(&qptr, n_layers, (p->n_heads * head_size) * p->dim);
    w->w1 = init_quantized_tensors(&qptr, n_layers, p->dim * p->hidden_dim);
    w->w2 = init_quantized_tensors(&qptr, n_layers, p->hidden_dim * p->dim);
    w->w3 = init_quantized_tensors(&qptr, n_layers, p->dim * p->hidden_dim);
    w->wcls = shared_classifier ? w->q_tokens : init_quantized_tensors(&qptr, 1, p->dim * p->vocab_size);
}

void read_checkpoint(char *checkpoint, Config *config, TransformerWeights *weights,
                     int *fd, v4sf **data, size_t *file_size)
{
    FILE *file = fopen(checkpoint, "rb");
    if (!file)
    {
        ESP_LOGE(TAG, "Couldn't open file %s", checkpoint);
        exit(EXIT_FAILURE);
    }
    // read the v2 (Q8_0) header: magic "ak42" + version 2 + Config + shared byte + group_size,
    // all inside a 256-byte header.
    int weights_offset = 256;
    uint32_t magic_num;
    if (fread(&magic_num, sizeof(uint32_t), 1, file) != 1) { exit(EXIT_FAILURE); }
    if (magic_num != 0x616B3432u) {
        ESP_LOGE(TAG, "Bad magic 0x%08x (need ak42 v2 int8 model)", (unsigned)magic_num);
        exit(EXIT_FAILURE);
    }
    int version;
    if (fread(&version, sizeof(int), 1, file) != 1) { exit(EXIT_FAILURE); }
    if (version != 2) {
        ESP_LOGE(TAG, "Bad version %d (need v2 int8)", version);
        exit(EXIT_FAILURE);
    }
    if (fread(config, sizeof(Config), 1, file) != 1) { exit(EXIT_FAILURE); }
    uint8_t shared_classifier;
    if (fread(&shared_classifier, sizeof(uint8_t), 1, file) != 1) { exit(EXIT_FAILURE); }
    int group_size;
    if (fread(&group_size, sizeof(int), 1, file) != 1) { exit(EXIT_FAILURE); }
    GS = group_size; // set global group size for quantize/matmul
    ESP_LOGI(TAG, "Model format: v2 int8, group_size=%d, shared_classifier=%d", GS, (int)shared_classifier);
    ESP_LOGI(TAG, "Config: dim=%d hidden=%d layers=%d heads=%d kv_heads=%d vocab=%d seq=%d",
             config->dim, config->hidden_dim, config->n_layers, config->n_heads,
             config->n_kv_heads, config->vocab_size, config->seq_len);
    // figure out the file size
    fseek(file, 0, SEEK_END); // move file pointer to end of file
    *file_size = ftell(file); // get the file size, in bytes
    fseek(file, 0, SEEK_SET); // move back to beginning for reading
    ESP_LOGI(TAG, "File size: %zu bytes", *file_size);
    ESP_LOGI(TAG, "Free ram available: %lu", esp_get_free_heap_size());
    *data = heap_caps_malloc(*file_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (*data == NULL) {
        ESP_LOGW(TAG, "PSRAM alloc failed, trying internal RAM");
        *data = malloc(*file_size);
    }
    if (*data == NULL)
    {
        ESP_LOGE(TAG, "Malloc operation failed");
        exit(EXIT_FAILURE);
    }
    // Read the entire file into memory
    size_t bytes_read = fread(*data, 1, *file_size, file);
    if (bytes_read != *file_size)
    {
        ESP_LOGE(TAG, "Failed to read file into memory");
        ESP_LOGE(TAG, "Bytes read %zu bytes", bytes_read);
        exit(EXIT_FAILURE);
    }
    fclose(file);

    ESP_LOGI(TAG, "Successfully read LLM into memory");
    ESP_LOGI(TAG, "Free ram available: %lu", esp_get_free_heap_size());
    void *weights_ptr = (void *)((char *)*data + weights_offset);
    memory_map_weights(weights, config, weights_ptr, shared_classifier);
    ESP_LOGI(TAG, "Successfully read checkpoint");
}

void build_transformer(Transformer *t, char *checkpoint_path)
{
    // read in the Config and the Weights from the checkpoint
    read_checkpoint(checkpoint_path, &t->config, &t->weights, &t->fd, &t->data, &t->file_size);
    // allocate the RunState buffers
    malloc_run_state(&t->state, &t->config);
    ESP_LOGI(TAG, "Transformer successfully built");

    // FreeRTos Tasks
    xEventGroup = xEventGroupCreate();
    ForwardEventGroup = xEventGroupCreate();
    semaDataReady = xSemaphoreCreateBinary();
    semaForwardDataReady = xSemaphoreCreateBinary();
    xSemaphoreGive(semaDataReady);
    xSemaphoreTake(semaDataReady, portMAX_DELAY);
    xSemaphoreGive(semaForwardDataReady);
    xSemaphoreTake(semaForwardDataReady, portMAX_DELAY);

    matmul_params = malloc(sizeof(MatMulTaskParams));
    forward_params = malloc(sizeof(ForwardTaskParams));
    // Core 0, low priority: the UI loop owns Core 1 alone, so inference never
    // stalls the menu/face. Below WiFi (23) and tcpip (18) so the network
    // stack stays responsive; it uses the spare Core 0 cycles.
    xTaskCreatePinnedToCore(matmul_task, "MatMul2", 2048, matmul_params, 5, &matmul_task_2, 0);             // Run on Core 0
    xTaskCreatePinnedToCore(forward_task, "ForwardTask", 2048, forward_params, 5, &handle_forward_task, 0); // Run on Core 0
    ESP_LOGI(TAG, "Created FreeRTOS Tasks");
}

void free_transformer(Transformer *t)
{
    // close the memory mapping
    if (t->data != MAP_FAILED)
    {
        munmap(t->data, t->file_size);
    }
    if (t->fd != -1)
    {
        close(t->fd);
    }
    // free the RunState buffers
    free_run_state(&t->state);
}

// ----------------------------------------------------------------------------
// neural net blocks; the dynamics of the Transformer

void rmsnorm(v4sf *o, v4sf *x, v4sf *weight, int size)
{
    // calculate sum of squares
    v4sf ss = 0.0f;
    for (int j = 0; j < size; j++)
    {
        ss += x[j] * x[j];
    }
    ss /= size;
    ss += 1e-5f;
    ss = 1.0f / sqrtf(ss);
    // normalize and scale
    for (int j = 0; j < size; j++)
    {
        o[j] = weight[j] * (ss * x[j]);
    }
}

void softmax(v4sf *x, int size)
{
    // find max value (for numerical stability)
    v4sf max_val = x[0];
    for (int i = 1; i < size; i++)
    {
        if (x[i] > max_val)
        {
            max_val = x[i];
        }
    }
    // exp and sum
    v4sf sum = 0.0f;
    for (int i = 0; i < size; i++)
    {
        x[i] = expf(x[i] - max_val);
        sum += x[i];
    }
    // normalize
    for (int i = 0; i < size; i++)
    {
        x[i] /= sum;
    }
}

// Q8_0 int8 matmul over a row range [start,end): W (d,n) @ x (n,) -> xout rows.
// Read-only on x and w; each core writes a disjoint slice of xout, so it is
// safe to run two of these on different cores at once.
static void matmul_range(v4sf *xout, QuantizedTensor *x, QuantizedTensor *w, int n, int start, int end)
{
    int gs = GS;
    for (int i = start; i < end; i++)
    {
        float val = 0.0f;
        int in = i * n;
        for (int j = 0; j <= n - gs; j += gs)
        {
            int32_t ival = 0;
            for (int k = 0; k < gs; k++)
            {
                ival += ((int32_t)x->q[j + k]) * ((int32_t)w->q[in + j + k]);
            }
            val += ((float)ival) * w->s[(in + j) / gs] * x->s[j / gs];
        }
        xout[i] = val;
    }
}

// Core-1 worker: computes its row slice of a matmul, then rendezvous with core 0.
void matmul_task(void *params)
{
    MatMulTaskParams *p = (MatMulTaskParams *)params;
    uint32_t _uiYieldCtr = 0;
    for (;;)
    {
        if (xSemaphoreTake(semaDataReady, portMAX_DELAY) == pdTRUE)
        {
            matmul_range(p->xout, p->x, p->w, p->n, p->start, p->end);
            xSemaphoreGive(semaDataReady);
            xEventGroupSync(xEventGroup, p->task_num, ALL_SYNC_BITS, portMAX_DELAY);
            // UI breath (26dic): este task corre en Core 1 a prio 19, la misma
            // CPU que el loop/UI (prio 1). Cada 8 matmuls cede 1 tick para que
            // la cara y el menu refresquen durante la generacion. Mantiene el
            // paralelismo de los dos nucleos; costo ~2-3% de velocidad.
            if ((++_uiYieldCtr & 0x07u) == 0u) vTaskDelay(1);
        }
    }
}

void forward_task(void *params)
{
    const TickType_t xDelay = 1 / portTICK_PERIOD_MS;
    ForwardTaskParams *t_params = (ForwardTaskParams *)params;
    TaskHandle_t current_task = xTaskGetCurrentTaskHandle();
    char *tName = pcTaskGetName(current_task);
    // ESP_LOGI(TAG, "Created Task %s", tName);
    for (;;)
    {
        if (xSemaphoreTake(semaForwardDataReady, portMAX_DELAY) == pdTRUE)
        {
            //   ESP_LOGI(TAG, "Started Task %s", tName);
            int h;
            // #pragma omp parallel for private(h)
            for (h = t_params->start; h < t_params->end; h++)
            {
                // get the query vector for this head
                v4sf *q = t_params->s->q + h * t_params->head_size;
                // attention scores for this head
                v4sf *att = t_params->s->att + h * t_params->p->seq_len;
                // iterate over all timesteps, including the current one
                for (int t = 0; t <= t_params->pos; t++)
                {
                    // get the key vector for this head and at this timestep
                    v4sf *k = t_params->s->key_cache + t_params->loff + t * t_params->kv_dim + (h / t_params->kv_mul) * t_params->head_size;
                    // calculate the attention score as the dot product of q and k
                    v4sf score = 0.0f;
                    for (int i = 0; i < t_params->head_size; i++)
                    {
                        score += q[i] * k[i];
                    }
                    score /= sqrtf(t_params->head_size);
                    // save the score to the attention buffer
                    att[t] = score;
                }

                // softmax the scores to get attention weights, from 0..pos inclusively
                softmax(att, t_params->pos + 1);

                // weighted sum of the values, store back into xb
                v4sf *xb = t_params->s->xb + h * t_params->head_size;
                memset(xb, 0, t_params->head_size * sizeof(v4sf));
                for (int t = 0; t <= t_params->pos; t++)
                {
                    // get the value vector for this head and at this timestep
                    v4sf *v = t_params->s->value_cache + t_params->loff + t * t_params->kv_dim + (h / t_params->kv_mul) * t_params->head_size;
                    // get the attention weight for this timestep
                    v4sf a = att[t];
                    // accumulate the weighted value into xb
                    for (int i = 0; i < t_params->head_size; i++)
                    {
                        xb[i] += a * v[i];
                    }
                }
            }
            //   ESP_LOGI(TAG, "Completed task %s", tName);
            xSemaphoreGive(semaForwardDataReady);
            xEventGroupSync(ForwardEventGroup, t_params->task_num, ALL_FORWARD_TASKS, portMAX_DELAY);
        }
    }
}

// W (d,n) @ x (n,) -> xout (d,)  — both inputs are Q8_0 quantized.
// Dual-core: core 1 computes rows [0,half), core 0 computes rows [half,d),
// then the two rendezvous on xEventGroup. For tiny matmuls the handoff cost
// is not worth it, so run those single-core on the calling core.
volatile bool g_matmul_single_core = false;

void matmul(v4sf *xout, QuantizedTensor *x, QuantizedTensor *w, int n, int d)
{
    int half = d / 2;
    if (g_matmul_single_core || half < 8)
    {
        matmul_range(xout, x, w, n, 0, d);
        return;
    }
    // hand the lower half to core 1
    *matmul_params = (MatMulTaskParams){
        .xout = xout,
        .x = x,
        .w = w,
        .n = n,
        .start = 0,
        .end = half,
        .task_num = TASK_0_BIT,
    };
    xSemaphoreGive(semaDataReady); // wake core-1 worker
    // core 0 computes the upper half in parallel
    matmul_range(xout, x, w, n, half, d);
    // wait for core 1 to finish, then both tasks rendezvous
    xSemaphoreTake(semaDataReady, portMAX_DELAY);
    xEventGroupSync(xEventGroup, TASK_1_BIT, ALL_SYNC_BITS, portMAX_DELAY);
    xEventGroupClearBits(xEventGroup, ALL_SYNC_BITS);
}

v4sf *forward(Transformer *transformer, int token, int pos)
{
    ESP_LOGD(TAG, "ram available: %lu", esp_get_free_heap_size());

    // a few convenience variables
    Config *p = &transformer->config;
    TransformerWeights *w = &transformer->weights;
    RunState *s = &transformer->state;
    v4sf *x = s->x;
    int dim = p->dim;
    int kv_dim = (p->dim * p->n_kv_heads) / p->n_heads;
    int kv_mul = p->n_heads / p->n_kv_heads; // integer multiplier of the kv sharing in multiquery
    int hidden_dim = p->hidden_dim;
    int head_size = dim / p->n_heads;

    // copy the token embedding into x (dequantize the single row from q_tokens)
    {
        QuantizedTensor *qt = w->q_tokens;
        for (int i = 0; i < dim; i++)
        {
            int idx = token * dim + i;
            x[i] = qt->q[idx] * qt->s[idx / GS];
        }
    }

    // forward all the layers
    for (unsigned long long l = 0; l < p->n_layers; l++)
    {
        ESP_LOGD(TAG, "X: %f, Weights %f", *x, *w->rms_att_weight);
        // attention rmsnorm
        rmsnorm(s->xb, x, w->rms_att_weight + l * dim, dim);

        // key and value point to the kv cache
        int loff = l * p->seq_len * kv_dim; // kv cache layer offset for convenience
        s->k = s->key_cache + loff + pos * kv_dim;
        s->v = s->value_cache + loff + pos * kv_dim;

        // qkv matmuls for this position (quantize the input activation first)
        quantize(&s->xq, s->xb, dim);
        matmul(s->q, &s->xq, &w->wq[l], dim, dim);
        matmul(s->k, &s->xq, &w->wk[l], dim, kv_dim);
        matmul(s->v, &s->xq, &w->wv[l], dim, kv_dim);

        // RoPE relative positional encoding: complex-valued rotate q and k in each head
        for (int i = 0; i < dim; i += 2)
        {
            int head_dim = i % head_size;
            v4sf freq = 1.0f / powf(10000.0f, head_dim / (v4sf)head_size);
            v4sf val = pos * freq;
            v4sf fcr = cosf(val);
            v4sf fci = sinf(val);
            int rotn = i < kv_dim ? 2 : 1; // how many vectors? 2 = q & k, 1 = q only
            for (int v = 0; v < rotn; v++)
            {
                v4sf *vec = v == 0 ? s->q : s->k; // the vector to rotate (query or key)
                v4sf v0 = vec[i];
                v4sf v1 = vec[i + 1];
                vec[i] = v0 * fcr - v1 * fci;
                vec[i + 1] = v0 * fci + v1 * fcr;
            }
        }
        // start task
        *forward_params = (ForwardTaskParams){
            .s = s,
            .w = w,
            .p = p,
            .pos = pos,
            .start = p->n_heads / 2,
            .loff = loff,
            .end = p->n_heads,
            .dim = dim,
            .kv_dim = kv_dim,
            .kv_mul = kv_mul,
            .hidden_dim = hidden_dim,
            .head_size = head_size,
            .task_num = FORWARD_TASK_1,
        };
        xSemaphoreGive(semaForwardDataReady);

        // multihead attention. iterate over all heads
        int h;
        // #pragma omp parallel for private(h)
        for (h = 0; h < (p->n_heads / 2); h++)
        {
            // get the query vector for this head
            v4sf *q = s->q + h * head_size;
            // attention scores for this head
            v4sf *att = s->att + h * p->seq_len;
            // iterate over all timesteps, including the current one
            for (int t = 0; t <= pos; t++)
            {
                // get the key vector for this head and at this timestep
                v4sf *k = s->key_cache + loff + t * kv_dim + (h / kv_mul) * head_size;
                // calculate the attention score as the dot product of q and k
                v4sf score = 0.0f;
                for (int i = 0; i < head_size; i++)
                {
                    score += q[i] * k[i];
                }
                score /= sqrtf(head_size);
                // save the score to the attention buffer
                att[t] = score;
            }

            // softmax the scores to get attention weights, from 0..pos inclusively
            softmax(att, pos + 1);

            // weighted sum of the values, store back into xb
            v4sf *xb = s->xb + h * head_size;
            memset(xb, 0, head_size * sizeof(v4sf));
            for (int t = 0; t <= pos; t++)
            {
                // get the value vector for this head and at this timestep
                v4sf *v = s->value_cache + loff + t * kv_dim + (h / kv_mul) * head_size;
                // get the attention weight for this timestep
                v4sf a = att[t];
                // accumulate the weighted value into xb
                for (int i = 0; i < head_size; i++)
                {
                    xb[i] += a * v[i];
                }
            }
        }
        if (xSemaphoreTake(semaForwardDataReady, portMAX_DELAY) == pdTRUE)
        {

            xEventGroupSync(ForwardEventGroup,
                            FORWARD_TASK_2,
                            ALL_FORWARD_TASKS,
                            portMAX_DELAY);

            xEventGroupClearBits(ForwardEventGroup, ALL_FORWARD_TASKS);

            // final matmul to get the output of the attention
            quantize(&s->xq, s->xb, dim);
            matmul(s->xb2, &s->xq, &w->wo[l], dim, dim);

            // residual connection back into x
            for (int i = 0; i < dim; i++)
            {
                x[i] += s->xb2[i];
            }

            // ffn rmsnorm
            rmsnorm(s->xb, x, w->rms_ffn_weight + l * dim, dim);

            // Now for FFN in PyTorch we have: self.w2(F.silu(self.w1(x)) * self.w3(x))
            // first calculate self.w1(x) and self.w3(x)
            quantize(&s->xq, s->xb, dim);
            matmul(s->hb, &s->xq, &w->w1[l], dim, hidden_dim);
            matmul(s->hb2, &s->xq, &w->w3[l], dim, hidden_dim);

            // SwiGLU non-linearity
            for (int i = 0; i < hidden_dim; i++)
            {
                v4sf val = s->hb[i];
                // silu(x)=x*σ(x), where σ(x) is the logistic sigmoid
                val *= (1.0f / (1.0f + expf(-val)));
                // elementwise multiply with w3(x)
                val *= s->hb2[i];
                s->hb[i] = val;
            }

            // final matmul to get the output of the ffn (quantize hidden activation)
            quantize(&s->hq, s->hb, hidden_dim);
            matmul(s->xb, &s->hq, &w->w2[l], hidden_dim, dim);

            // residual connection
            for (int i = 0; i < dim; i++)
            {
                x[i] += s->xb[i];
            }
        }
    }

    // final rmsnorm
    rmsnorm(x, x, w->rms_final_weight, dim);

    // classifier into logits (quantize final activation)
    quantize(&s->xq, x, dim);
    matmul(s->logits, &s->xq, w->wcls, p->dim, p->vocab_size);
    return s->logits;
}

// ----------------------------------------------------------------------------
// The Byte Pair Encoding (BPE) Tokenizer that translates strings <-> tokens

int compare_tokens(const void *a, const void *b)
{
    return strcmp(((TokenIndex *)a)->str, ((TokenIndex *)b)->str);
}

void build_tokenizer(Tokenizer *t, char *tokenizer_path, int vocab_size)
{
    // i should have written the vocab_size into the tokenizer file... sigh
    ESP_LOGI(TAG, "Vocab size is %d\n", vocab_size);
    t->vocab_size = vocab_size;
    // malloc space to hold the scores and the strings
    t->vocab = (char **)malloc(vocab_size * sizeof(char *));
    t->vocab_scores = (v4sf *)malloc(vocab_size * sizeof(v4sf));
    t->sorted_vocab = NULL; // initialized lazily
    for (int i = 0; i < 256; i++)
    {
        t->byte_pieces[i * 2] = (unsigned char)i;
        t->byte_pieces[i * 2 + 1] = '\0';
    }
    // read in the file
    FILE *file = fopen(tokenizer_path, "rb");
    if (!file)
    {
        ESP_LOGE(TAG, "couldn't load %s", tokenizer_path);
        exit(EXIT_FAILURE);
    }
    ESP_LOGI(TAG, "Opened Tokenizer File");
    if (fread(&t->max_token_length, sizeof(int), 1, file) != 1)
    {
        ESP_LOGE(TAG, "failed read");
        exit(EXIT_FAILURE);
    }
    int len;
    for (int i = 0; i < vocab_size; i++)
    {
        if (fread(t->vocab_scores + i, sizeof(v4sf), 1, file) != 1)
        {
            ESP_LOGE(TAG, "failed read vocab scores");
            exit(EXIT_FAILURE);
        }
        if (fread(&len, sizeof(int), 1, file) != 1)
        {
            ESP_LOGE(TAG, "failed read len");
            exit(EXIT_FAILURE);
        }
        t->vocab[i] = (char *)malloc(len + 1);
        if (fread(t->vocab[i], len, 1, file) != 1)
        {
            ESP_LOGE(TAG, "failed read vocab");
            exit(EXIT_FAILURE);
        }
        t->vocab[i][len] = '\0'; // add the string terminating token
    }
    fclose(file);
    ESP_LOGI(TAG, "Tokenizer successfully built");
}

void free_tokenizer(Tokenizer *t)
{
    for (int i = 0; i < t->vocab_size; i++)
    {
        free(t->vocab[i]);
    }
    free(t->vocab);
    free(t->vocab_scores);
    free(t->sorted_vocab);
}

char *decode(Tokenizer *t, int prev_token, int token)
{
    char *piece = t->vocab[token];
    // following BOS (1) token, sentencepiece decoder strips any leading whitespace (see PR #89)
    if (prev_token == 1 && piece[0] == ' ')
    {
        piece++;
    }
    // careful, some tokens designate raw bytes, and look like e.g. '<0x01>'
    // parse this and convert and return the actual byte
    unsigned char byte_val;
    if (sscanf(piece, "<0x%02hhX>", &byte_val) == 1)
    {
        piece = (char *)t->byte_pieces + byte_val * 2;
    }
    return piece;
}

void safe_printf(char *piece)
{
    // piece might be a raw byte token, and we only want to print printable chars or whitespace
    // because some of the other bytes can be various control codes, backspace, etc.
    if (piece == NULL)
    {
        return;
    }
    if (piece[0] == '\0')
    {
        return;
    }
    if (piece[1] == '\0')
    {
        unsigned char byte_val = piece[0];
        if (!(isprint(byte_val) || isspace(byte_val)))
        {
            return; // bad byte, don't print it
        }
    }
    printf("%s", piece);
}

int str_lookup(char *str, TokenIndex *sorted_vocab, int vocab_size)
{
    // efficiently find the perfect match for str in vocab, return its index or -1 if not found
    TokenIndex tok = {.str = str}; // acts as the key to search for
    TokenIndex *res = bsearch(&tok, sorted_vocab, vocab_size, sizeof(TokenIndex), compare_tokens);
    return res != NULL ? res->id : -1;
}

void encode(Tokenizer *t, char *text, int8_t bos, int8_t eos, int *tokens, int *n_tokens)
{
    // encode the string text (input) into an upper-bound preallocated tokens[] array
    // bos != 0 means prepend the BOS token (=1), eos != 0 means append the EOS token (=2)
    if (text == NULL)
    {
        ESP_LOGE(TAG, "cannot encode NULL text");
        exit(EXIT_FAILURE);
    }

    if (t->sorted_vocab == NULL)
    {
        // lazily malloc and sort the vocabulary
        t->sorted_vocab = malloc(t->vocab_size * sizeof(TokenIndex));
        for (int i = 0; i < t->vocab_size; i++)
        {
            t->sorted_vocab[i].str = t->vocab[i];
            t->sorted_vocab[i].id = i;
        }
        qsort(t->sorted_vocab, t->vocab_size, sizeof(TokenIndex), compare_tokens);
    }

    // create a temporary buffer that will store merge candidates of always two consecutive tokens
    // *2 for concat, +1 for null terminator +2 for UTF8 (in case max_token_length is 1)
    char *str_buffer = malloc((t->max_token_length * 2 + 1 + 2) * sizeof(char));
    size_t str_len = 0;

    // start at 0 tokens
    *n_tokens = 0;

    // add optional BOS (=1) token, if desired
    if (bos)
        tokens[(*n_tokens)++] = 1;

    // add_dummy_prefix is true by default
    // so prepend a dummy prefix token to the input string, but only if text != ""
    // TODO: pretty sure this isn't correct in the general case but I don't have the
    // energy to read more of the sentencepiece code to figure out what it's doing
    if (text[0] != '\0')
    {
        int dummy_prefix = str_lookup(" ", t->sorted_vocab, t->vocab_size);
        tokens[(*n_tokens)++] = dummy_prefix;
    }

    // Okay UTF-8 time. This will get messy. Here is the reference from Wikipedia:
    // Code point ↔ UTF-8 conversion
    // First code point	Last code point	Byte 1	Byte 2	Byte 3	Byte 4
    // U+0000	U+007F	    0xxxxxxx
    // U+0080	U+07FF	    110xxxxx	10xxxxxx
    // U+0800	U+FFFF	    1110xxxx	10xxxxxx	10xxxxxx
    // U+10000	U+10FFFF    11110xxx	10xxxxxx	10xxxxxx	10xxxxxx

    // process the raw (UTF-8) byte sequence of the input string
    for (char *c = text; *c != '\0'; c++)
    {

        // reset buffer if the current byte is ASCII or a leading byte
        // 0xC0 is 11000000, so (*c & 0xC0) keeps the first 2 bits and zeros the rest
        // 0x80 is 10000000
        // in UTF-8, all continuation bytes start with "10" in first two bits
        // so in English this is: "if this byte is not a continuation byte"
        if ((*c & 0xC0) != 0x80)
        {
            // this byte must be either a leading byte (11...) or an ASCII char (0x...)
            // => reset our location, as we're starting a new UTF-8 codepoint
            str_len = 0;
        }

        // append the current byte to the buffer
        str_buffer[str_len++] = *c; // ++ is post-increment, incremented after this line
        str_buffer[str_len] = '\0';

        // while the next character is a continuation byte, continue appending
        // but if there are too many of them, just stop to avoid overruning str_buffer size.
        if ((*(c + 1) & 0xC0) == 0x80 && str_len < 4)
        {
            continue;
        }

        // ok c+1 is not a continuation byte, so we've read in a full codepoint
        int id = str_lookup(str_buffer, t->sorted_vocab, t->vocab_size);

        if (id != -1)
        {
            // we found this codepoint in vocab, add it as a token
            tokens[(*n_tokens)++] = id;
        }
        else
        {
            // byte_fallback encoding: just encode each byte as a token
            // +3 is here because the first 3 vocab elements are <unk>, <s>, </s>
            // so the individual bytes only start at index 3
            for (int i = 0; i < str_len; i++)
            {
                tokens[(*n_tokens)++] = (unsigned char)str_buffer[i] + 3;
            }
        }
        str_len = 0; // protect against a sequence of stray UTF8 continuation bytes
    }

    // merge the best consecutive pair each iteration, according the scores in vocab_scores
    while (1)
    {
        v4sf best_score = -1e10;
        int best_id = -1;
        int best_idx = -1;

        for (int i = 0; i < (*n_tokens - 1); i++)
        {
            // check if we can merge the pair (tokens[i], tokens[i+1])
            sprintf(str_buffer, "%s%s", t->vocab[tokens[i]], t->vocab[tokens[i + 1]]);
            int id = str_lookup(str_buffer, t->sorted_vocab, t->vocab_size);
            if (id != -1 && t->vocab_scores[id] > best_score)
            {
                // this merge pair exists in vocab! record its score and position
                best_score = t->vocab_scores[id];
                best_id = id;
                best_idx = i;
            }
        }

        if (best_idx == -1)
        {
            break; // we couldn't find any more pairs to merge, so we're done
        }

        // merge the consecutive pair (best_idx, best_idx+1) into new token best_id
        tokens[best_idx] = best_id;
        // delete token at position best_idx+1, shift the entire sequence back 1
        for (int i = best_idx + 1; i < (*n_tokens - 1); i++)
        {
            tokens[i] = tokens[i + 1];
        }
        (*n_tokens)--; // token length decreased
    }

    // add optional EOS (=2) token, if desired
    if (eos)
        tokens[(*n_tokens)++] = 2;

    free(str_buffer);
}

// ----------------------------------------------------------------------------
// The Sampler, which takes logits and returns a sampled token
// sampling can be done in a few ways: greedy argmax, sampling, top-p sampling

int sample_argmax(v4sf *probabilities, int n)
{
    // return the index that has the highest probability
    int max_i = 0;
    v4sf max_p = probabilities[0];
    for (int i = 1; i < n; i++)
    {
        if (probabilities[i] > max_p)
        {
            max_i = i;
            max_p = probabilities[i];
        }
    }
    return max_i;
}

int sample_mult(v4sf *probabilities, int n, v4sf coin)
{
    // sample index from probabilities (they must sum to 1!)
    // coin is a random number in [0, 1), usually from random_f32()
    v4sf cdf = 0.0f;
    for (int i = 0; i < n; i++)
    {
        cdf += probabilities[i];
        if (coin < cdf)
        {
            return i;
        }
    }
    return n - 1; // in case of rounding errors
}

int compare(const void *a, const void *b)
{
    ProbIndex *a_ = (ProbIndex *)a;
    ProbIndex *b_ = (ProbIndex *)b;
    if (a_->prob > b_->prob)
        return -1;
    if (a_->prob < b_->prob)
        return 1;
    return 0;
}

int sample_topp(v4sf *probabilities, int n, v4sf topp, ProbIndex *probindex, v4sf coin)
{
    // top-p sampling (or "nucleus sampling") samples from the smallest set of
    // tokens that exceed probability topp. This way we never sample tokens that
    // have very low probabilities and are less likely to go "off the rails".
    // coin is a random number in [0, 1), usually from random_f32()

    int n0 = 0;
    // quicksort indices in descending order of probabilities
    // values smaller than (1 - topp) / (n - 1) cannot be part of the result
    // so for efficiency we crop these out as candidates before sorting
    const v4sf cutoff = (1.0f - topp) / (n - 1);
    for (int i = 0; i < n; i++)
    {
        if (probabilities[i] >= cutoff)
        {
            probindex[n0].index = i;
            probindex[n0].prob = probabilities[i];
            n0++;
        }
    }
    qsort(probindex, n0, sizeof(ProbIndex), compare);

    // truncate the list where cumulative probability exceeds topp
    v4sf cumulative_prob = 0.0f;
    int last_idx = n0 - 1; // in case of rounding errors consider all elements
    for (int i = 0; i < n0; i++)
    {
        cumulative_prob += probindex[i].prob;
        if (cumulative_prob > topp)
        {
            last_idx = i;
            break; // we've exceeded topp by including last_idx
        }
    }

    // sample from the truncated list
    v4sf r = coin * cumulative_prob;
    v4sf cdf = 0.0f;
    for (int i = 0; i <= last_idx; i++)
    {
        cdf += probindex[i].prob;
        if (r < cdf)
        {
            return probindex[i].index;
        }
    }
    return probindex[last_idx].index; // in case of rounding errors
}

void build_sampler(Sampler *sampler, int vocab_size, v4sf temperature, v4sf topp, unsigned long long rng_seed)
{
    sampler->vocab_size = vocab_size;
    sampler->temperature = temperature;
    sampler->topp = topp;
    sampler->rng_state = rng_seed;
    // buffer only used with nucleus sampling; may not need but it's ~small
    sampler->probindex = malloc(sampler->vocab_size * sizeof(ProbIndex));
    ESP_LOGI(TAG, "Sampler Successfully built");
}

void free_sampler(Sampler *sampler)
{
    free(sampler->probindex);
}

unsigned int random_u32(unsigned long long *state)
{
    // xorshift rng: https://en.wikipedia.org/wiki/Xorshift#xorshift.2A
    *state ^= *state >> 12;
    *state ^= *state << 25;
    *state ^= *state >> 27;
    return (*state * 0x2545F4914F6CDD1Dull) >> 32;
}
v4sf random_f32(unsigned long long *state)
{ // random v4sf32 in [0,1)
    return (random_u32(state) >> 8) / 16777216.0f;
}

int sample(Sampler *sampler, v4sf *logits)
{
    // sample the token given the logits and some hyperparameters
    int next;
    if (sampler->temperature == 0.0f)
    {
        // greedy argmax sampling: take the token with the highest probability
        next = sample_argmax(logits, sampler->vocab_size);
    }
    else
    {
        // apply the temperature to the logits
        for (int q = 0; q < sampler->vocab_size; q++)
        {
            logits[q] /= sampler->temperature;
        }
        // apply softmax to the logits to get the probabilities for next token
        softmax(logits, sampler->vocab_size);
        // flip a (v4sf) coin (this is our source of entropy for sampling)
        v4sf coin = random_f32(&sampler->rng_state);
        // we sample from this distribution to get the next token
        if (sampler->topp <= 0 || sampler->topp >= 1)
        {
            // simply sample from the predicted probability distribution
            next = sample_mult(logits, sampler->vocab_size, coin);
        }
        else
        {
            // top-p (nucleus) sampling, clamping the least likely tokens to zero
            next = sample_topp(logits, sampler->vocab_size, sampler->topp, sampler->probindex, coin);
        }
    }
    return next;
}

// ----------------------------------------------------------------------------
// utilities: time

long time_in_ms()
{
    // return time in milliseconds, for benchmarking the model speed
    struct timespec time;
    clock_gettime(CLOCK_REALTIME, &time);
    return time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

// ----------------------------------------------------------------------------
// generation loop

void generate_with_callbacks(Transformer *transformer,
                             Tokenizer *tokenizer,
                             Sampler *sampler,
                             char *prompt,
                             int steps,
                             generated_complete_cb cb_done,
                             generated_token_cb cb_token)
{
    char *empty_prompt = "";
    if (prompt == NULL)
    {
        prompt = empty_prompt;
    }

    // encode the (string) prompt into tokens sequence
    int num_prompt_tokens = 0;
    int *prompt_tokens = (int *)malloc((strlen(prompt) + 3) * sizeof(int)); // +3 for '\0', ?BOS, ?EOS
    encode(tokenizer, prompt, 1, 0, prompt_tokens, &num_prompt_tokens);
    if (num_prompt_tokens < 1)
    {
        ESP_LOGE(TAG, "something is wrong, expected at least 1 prompt token");
        exit(EXIT_FAILURE);
    }

    // start the main loop
    long start = 0;               // used to time our code, only initialized after first iteration
    int next;                     // will store the next token in the sequence
    int token = prompt_tokens[0]; // kick off with the first token in the prompt
    int pos = 0;                  // position in the sequence
    while (pos < steps)
    {
        // forward the transformer to get logits for the next token
        v4sf *logits = forward(transformer, token, pos);

        // advance the state machine
        if (pos < num_prompt_tokens - 1)
        {
            // if we are still processing the input prompt, force the next prompt token
            next = prompt_tokens[pos + 1];
        }
        else
        {
            // otherwise sample the next token from the logits
            next = sample(sampler, logits);
        }
        pos++;

        // data-dependent terminating condition: the BOS (=1) token delimits sequences
        if (next == 1)
        {
            break;
        }

        // print the token as string, decode it with the Tokenizer object
        char *piece = decode(tokenizer, token, next);
        safe_printf(piece); // same as printf("%s", piece), but skips "unsafe" bytes
        if (cb_token != NULL)
        {
            cb_token(piece);
        }
        fflush(stdout);
        token = next;

        // init the timer here because the first iteration can be slower
        if (start == 0)
        {
            start = time_in_ms();
        }
    }
    printf("\n");

    // report achieved tok/s (pos-1 because the timer starts after first iteration)
    if (pos > 1)
    {
        long end = time_in_ms();
        float tks = (pos - 1) / (double)(end - start) * 1000;
        fprintf(stderr, "achieved tok/s: %f\n", tks);
        if (cb_done != NULL)
        {
            cb_done(tks);
        }
    }

    free(prompt_tokens);
    ESP_LOGI(TAG, "Generate complete");
}

void generate(Transformer *transformer, Tokenizer *tokenizer, Sampler *sampler, char *prompt, int steps, generated_complete_cb cb_done)
{
    generate_with_callbacks(transformer, tokenizer, sampler, prompt, steps, cb_done, NULL);
}

void read_stdin(const char *guide, char *buffer, size_t bufsize)
{
    // read a line from stdin, up to but not including \n
    printf("%s", guide);
    if (fgets(buffer, bufsize, stdin) != NULL)
    {
        size_t len = strlen(buffer);
        if (len > 0 && buffer[len - 1] == '\n')
        {
            buffer[len - 1] = '\0'; // strip newline
        }
    }
}
