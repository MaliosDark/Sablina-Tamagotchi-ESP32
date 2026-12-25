#ifndef LLM_H
#define LLM_H

/**
 * Original author of this:
 * https://github.com/karpathy/llama2.c 
 * 
 * Slight modifications added to make it ESP32 friendly
 */

#include <stdio.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

typedef float v4sf __attribute__((aligned(16)));

#include <stdint.h>
#include <stdbool.h>
// group size used for Q8_0 quantization (read from the v2 checkpoint; 64 by default)
extern int GS;

// When true, matmul() runs entirely on the calling core instead of handing half
// the rows to the core-1 helper. The UI brain sets this so a background thought
// never steals core 1 (where the Arduino loop/animation runs); generation is a
// bit slower but the UI stays smooth. Default false (dual-core).
extern volatile bool g_matmul_single_core;

// a quantized tensor: int8 values + one fp32 scale per group of GS values
typedef struct {
    int8_t* q;   // quantized values
    float*  s;   // scaling factors (one per group)
} QuantizedTensor;

typedef struct {
    float prob;
    int index;
} ProbIndex; // struct used when sorting probabilities during top-p sampling

typedef struct {
    int vocab_size;
    ProbIndex* probindex; // buffer used in top-p sampling
    float temperature;
    float topp;
    unsigned long long rng_state;
} Sampler;

typedef struct {
    char *str;
    int id;
} TokenIndex;

typedef struct {
    char** vocab;
    v4sf* vocab_scores;
    TokenIndex *sorted_vocab;
    int vocab_size;
    unsigned int max_token_length;
    unsigned char byte_pieces[512]; // stores all single-byte strings
} Tokenizer;

typedef struct {
    int dim; // transformer dimension
    int hidden_dim; // for ffn layers
    int n_layers; // number of layers
    int n_heads; // number of query heads
    int n_kv_heads; // number of key/value heads (can be < query heads because of multiquery)
    int vocab_size; // vocabulary size, usually 256 (byte-level)
    int seq_len; // max sequence length
} Config;

typedef struct {
    // token embedding table, quantized (vocab_size, dim)
    QuantizedTensor* q_tokens;
    // weights for rmsnorms (kept in fp32)
    v4sf* rms_att_weight; // (layer, dim) rmsnorm weights
    v4sf* rms_ffn_weight; // (layer, dim)
    // weights for matmuls, quantized. note dim == n_heads * head_size
    QuantizedTensor* wq; // (layer, dim, n_heads * head_size)
    QuantizedTensor* wk; // (layer, dim, n_kv_heads * head_size)
    QuantizedTensor* wv; // (layer, dim, n_kv_heads * head_size)
    QuantizedTensor* wo; // (layer, n_heads * head_size, dim)
    // weights for ffn, quantized
    QuantizedTensor* w1; // (layer, hidden_dim, dim)
    QuantizedTensor* w2; // (layer, dim, hidden_dim)
    QuantizedTensor* w3; // (layer, hidden_dim, dim)
    // final rmsnorm (fp32)
    v4sf* rms_final_weight; // (dim,)
    // (optional) classifier weights for the logits, on the last layer
    QuantizedTensor* wcls;
} TransformerWeights;

typedef struct {
    // current wave of activations
    v4sf *x; // activation at current time stamp (dim,)
    v4sf *xb; // same, but inside a residual branch (dim,)
    v4sf *xb2; // an additional buffer just for convenience (dim,)
    v4sf *hb; // buffer for hidden dimension in the ffn (hidden_dim,)
    v4sf *hb2; // buffer for hidden dimension in the ffn (hidden_dim,)
    QuantizedTensor xq; // quantized x (dim,)
    QuantizedTensor hq; // quantized hb (hidden_dim,)
    v4sf *q; // query (dim,)
    v4sf *k; // key (dim,)
    v4sf *v; // value (dim,)
    v4sf *att; // buffer for scores/attention values (n_heads, seq_len)
    v4sf *logits; // output logits
    // kv cache
    v4sf* key_cache;   // (layer, seq_len, dim)
    v4sf* value_cache; // (layer, seq_len, dim)
} RunState;


typedef struct {
    Config config; // the hyperparameters of the architecture (the blueprint)
    TransformerWeights weights; // the weights of the model
    RunState state; // buffers for the "wave" of activations in the forward pass
    // some more state needed to properly clean up the memory mapping (sigh)
    int fd; // file descriptor for memory mapping
    v4sf* data; // memory mapped data pointer
    size_t file_size; // size of the checkpoint file in bytes
} Transformer;



typedef void (*generated_complete_cb)(float tokens_ps);
typedef void (*generated_token_cb)(const char *piece);

void build_transformer(Transformer *t, char* checkpoint_path);
void build_tokenizer(Tokenizer* t, char* tokenizer_path, int vocab_size);
void build_sampler(Sampler* sampler, int vocab_size, float temperature, float topp, unsigned long long rng_seed);
void generate(Transformer *transformer, Tokenizer *tokenizer, Sampler *sampler, char *prompt, int steps, generated_complete_cb cb_done);
void generate_with_callbacks(Transformer *transformer,
                             Tokenizer *tokenizer,
                             Sampler *sampler,
                             char *prompt,
                             int steps,
                             generated_complete_cb cb_done,
                             generated_token_cb cb_token);
void free_sampler(Sampler* sampler);
void free_transformer(Transformer* t);
void free_tokenizer(Tokenizer* t);


#endif