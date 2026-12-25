# Sablina's on-device model, version 1 (superseded)

> **Superseded by Sablina 3M.** The device and the repo now ship **Sablina 3M**, her own larger model
> ([MaliosDark/sablina-3M](https://huggingface.co/MaliosDark/sablina-3M)). This file is kept only as the
> historical record of the first model. See the main README's *Model: Sablina 3M* section for the current one.

This was the first language model Sablina ran: the exact files read back from a
working Sablina (ESP32-S3) on 24 Dec 2026.

| file | what it is | bytes | sha256 |
|---|---|---|---|
| `stories260K.bin` | llama2.c checkpoint (float32) | 1,040,421 | `bb32d93bdc272e7fc76936f91756d2dec84d0bb2b48fcfc79fd12a34503a10c7` |
| `tok512.bin` | llama2.c tokenizer, 512 tokens | 6,227 | `037cb335abb25d1fa9e8ecae30ed2a3a8ace9302862ebcdc05d51a6bbb10c312` |

## Model config (from the checkpoint header)

dim 64 · hidden 172 · 5 layers · 8 heads · 4 KV heads · vocab 512 · seq_len 256 · ~260K parameters.

Measured on the device: ~43 tokens/s, fully offline (`I (…) INT_LLM_BRIDGE: generate done 43.23 tok/s`).

## Where it comes from

- Same architecture and the same tokenizer as Andrej Karpathy's TinyStories 260K (`karpathy/tinyllamas`, `stories260K`, MIT
  license, llama2.c). `tok512.bin` is byte-identical to the original.
- The weights are Sablina's own: compared tensor by tensor with the public `stories260K.bin`, the correlation is about zero
  (between -0.16 and +0.07; a copy or a light fine-tune would stay close to 1). So this checkpoint was trained from scratch
  with Karpathy's recipe, not copied from it.
- Saved in the newer llama2.c export format (magic `ak42`, version 1, shared classifier) with seq_len 256; the public file uses
  the legacy format with seq_len 512.

## How it is used

The firmware loads both files from SPIFFS (`/spiffs/stories260K.bin`, `/spiffs/tok512.bin`; see `main/llm.c`)
and generates a short personality thought (~32 tokens) each cycle, shown in her speech bubble.

Note: `*.bin` is ignored by this repo's `.gitignore`; these two files are added on purpose (see the `!` rules).
