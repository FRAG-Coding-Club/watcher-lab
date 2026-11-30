// Espressif's esp_new_jpeg under renamed symbols (jpeg_new.c). Experiment, 2026-11-20: compared with Seeed's decoder
// in toy.mirror (decoder=1 whole frame, decoder=2 block mode). Returns 0 on success; out must be 16-byte aligned.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

int lab_jpeg_new_decode(const uint8_t *in, int len, uint8_t *out, size_t max_px, int *w, int *h, bool block);
