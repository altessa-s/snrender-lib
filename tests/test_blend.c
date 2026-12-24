/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

#include <stdint.h>

#include "../src/snr_internal.h"
#include "snr_test.h"

/* One gray source-over case: a source of gray g at coverage a over a
 * destination of gray dg at coverage da, and the gray and coverage the
 * blend must leave behind. */
typedef struct blend_case {
  /* Source gray. */
  unsigned g;
  /* Source coverage. */
  unsigned a;
  /* Destination gray before the blend. */
  uint8_t dg;
  /* Destination coverage before the blend. */
  uint8_t da;
  /* Expected destination gray. */
  uint8_t want_g;
  /* Expected destination coverage. */
  uint8_t want_a;
} blend_case;

/* The inputs and results of snnote-lib's raster test in tests/test_bitmap.c,
 * which checks sn_raster_over in tools/sn_composition.c: half coverage over
 * opaque white, an opaque source over a transparent destination, and a
 * transparent source over a partly covered one. A change to either blend
 * that breaks one of these rows makes the two libraries disagree. */
static const blend_case snnote_cases[] = {
    {0, 128, 255, 255, 127, 255},
    {100, 255, 0, 0, 100, 255},
    {90, 0, 33, 100, 33, 100},
};

/* Blends every snnote_cases row with snr_blend_over and checks that each
 * gray channel and the coverage come out as snnote-lib computes them. */
int main(void) {
  for (size_t i = 0; i < sizeof snnote_cases / sizeof *snnote_cases; i++) {
    const blend_case* c = &snnote_cases[i];
    uint8_t d[4] = {c->dg, c->dg, c->dg, c->da};
    const unsigned rgb[3] = {c->g, c->g, c->g};
    snr_blend_over(d, rgb, c->a);
    CHECK(d[0] == c->want_g && d[1] == c->want_g && d[2] == c->want_g);
    CHECK(d[3] == c->want_a);
  }

  return snr_test_report("blend");
}
