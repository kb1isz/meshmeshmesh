#pragma once
// ============================================================================
// compression.h — Smaz short-string compression API
//
// Smaz is a compression library for very short strings (English chat text).
// Uses a hardcoded codebook of 254 common English words/digraphs/trigraphs.
// Public domain (original by Salvatore Sanfilippo / antirez).
// ============================================================================

#include <stddef.h>
#include <stdint.h>

// Return zero on empty input or insufficient space. A literal uses two bytes.
size_t smaz_compress(const char *in, size_t inLen, uint8_t *out, size_t capacity);

// Decompress compressed data `in` of length `inLen` into `out`.
// Capacity includes the trailing null. Never return a truncated prefix.
// Returns the number of bytes written to `out`, or 0 on failure.
size_t smaz_decompress(const uint8_t *in, size_t inLen, char *out, size_t outCapacity);
