/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include <limits.h>
#include <stdio.h>

/* Model a file losing its last byte between the size check and fread.
 * The remaining bytes are a complete seed notebook that the parser accepts. */
static long original_length(FILE* input) {
  long size = ftell(input);
  return size >= 0 && size < LONG_MAX ? size + 1 : size;
}
/* Make the tool see one byte more than the file holds, so its read comes up
 * short. */
#define ftell original_length
#include "../tools/snrender.c"
