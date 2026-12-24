/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */
#ifndef SNR_TEXT_H
#define SNR_TEXT_H
#include <math.h>
#include <snrender/snrender.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
/* Owned sanitized UTF-8 text with its length, or the allocation failure
 * that prevented producing it. */
typedef struct {
  /* Sanitized bytes, NUL-terminated; null when there is no text. */
  char* data;
  /* Byte count of data, without the NUL. */
  size_t length;
  /* SNR_OK, or SNR_ERR_OUT_OF_MEMORY when allocation failed. */
  snr_status status;
} snr_text;
/* Clip before arithmetic in device coordinates so hostile magnitudes never
 * reach platform transforms or attribute formatters. */
bool snr_box_clip(sn_rect* r, double width, double height);
/* Sanitize before either platform sees text so extraction has the same scalar
 * policy even when its decoder accepts UTF-8 encodings of surrogates. */
snr_text snr_recognition_text(sn_string input);

/* Recognition separators are words without boxes. Consume their line breaks
 * in model order. A common mean height and baseline keep an uneven handwritten
 * line together in geometric extractors; individual x positions and widths
 * keep word selections local. Read groups of clipped heights from tallest to
 * shortest, splitting at gaps over 1.4x. Remove a group only if its smallest
 * box exceeds half the page height (two such boxes must overlap vertically)
 * and the shorter boxes outnumber it. A graded chain with no such gap can
 * still raise the height. On the retained boxes, trim a single tallest box
 * over 1.4x its runner-up, then average heights at least a quarter of the
 * remaining mean. This keeps majority punctuation or slivers below that
 * threshold from setting the height. Cap at 1.4x the included minimum with
 * a half-mean floor.
 * A literal intersection can collapse the font size and split a line into
 * columns. The 0.24-box margin below leaves room for PDF coordinate rounding
 * within the quarter-box search tolerance. In a mixed run, only boxes not
 * removed as half-page groups supply the median, preferred centre and
 * vertical windows. All boxes participate in wrap detection. Boxes at
 * least as tall as that median require a strict centre intersection; smaller
 * boxes use the tolerance window. Disjoint full-height boxes and models
 * without separators retain the bounded fallback below. */
typedef struct {
  /* Index one past the current physical line, one past the current
   * coincident-x run, and the next free slot within that run. */
  size_t end, coincident_end, coincident_slot;
  /* Vertical extent of the current line band and its mean height; the
   * tallest height counted as ordinary, the run median height, the shared x
   * of a coincident run and the width share given to each of its words
   * (zero outside a run). */
  double top, bottom, height, ceiling, normal_height, coincident_x,
      coincident_pitch;
  /* Whether the element has explicit line separators, and whether the
   * current band has a usable common centre. */
  bool explicit_lines, valid;
} snr_text_line;
/* Report whether a separator label contains a line break. */
bool snr_text_break(sn_string label);
/* Compute the line state of one recognition element: its explicit-line
 * flag, mean ordinary box height and run ceiling. */
snr_text_line snr_text_line_create(const sn_element* el, double width,
                                   double height);
/* Positive finite IEEE doubles sort by their unsigned representation. Select
 * the upper median with eight radix passes: bounded linear work, no allocation
 * or input mutation, even for adversarial box sequences. */
double snr_text_median_height(const sn_element* el, size_t begin, size_t end,
                              size_t count, double width, double height);
/* Fit the box of word index into the shared band of its physical line and
 * share width among words with equal x. Does nothing without explicit line
 * separators. */
void snr_text_line_box(snr_text_line* line, const sn_element* el, size_t index,
                       double width, double height, sn_rect* box);
/* Runtime operations share the preflight reservation so extra work cannot
 * escape either ceiling when a layout or a glyph map needs more attention. */
typedef struct {
  /* Work charged to the current page and its ceiling. */
  size_t page, page_limit;
  /* Shared document work counter, charged together with the page. */
  uint64_t* document;
  /* Ceiling of the document counter. */
  uint64_t document_limit;
} snr_text_work;
/* Charge one unit of work to the page and document; fail with SNR_ERR_LIMIT
 * when either ceiling is reached. */
snr_status snr_text_charge(snr_text_work* work);
/* A clipped word box with the vertical band its centre falls in. */
typedef struct {
  /* Clipped box in millimetres. */
  sn_rect box;
  /* Index of the band of band_height containing the box centre. */
  double band;
} snr_spacing_box;
/* Sorted, deduplicated word boxes indexed by band, used to limit a word's
 * width against its neighbours. */
typedef struct {
  /* Owned boxes sorted by band, then position; null when empty. */
  snr_spacing_box* boxes;
  /* Number of valid entries in boxes. */
  size_t count;
  /* Height of one band: 3/16 of the tallest box. */
  double band_height;
  /* Borrowed work counter charged by each neighbour visit. */
  snr_text_work* work;
} snr_spacing;
/* Build the spacing index from the visible, non-empty words of a
 * recognition model. */
snr_status snr_spacing_create(const sn_recognition* rec, double width,
                              double height, snr_text_work* work,
                              snr_spacing* out);
/* Thirteen bands cover overlapping boxes even at the maximum clipped
 * height. At most two entries on each side of x provide the immediate
 * separator plus the query's own entry. For an ordered nonoverlapping line,
 * the immediate right edge is the tightest separation constraint; farther
 * words cannot consume that gap. Coincident runs are collapsed beforehand.
 * Overlapping or interleaved lines have no geometric separation guarantee,
 * but still make at most 52 charged visits per word. */
snr_status snr_word_spacing(sn_rect* box, const snr_spacing* spacing);
/* Walks a page's recognition words in model order and yields each one the
 * backends draw: clipped to the page, fitted to its line or spaced against
 * its neighbours, with its label sanitized. Fill it with
 * snr_recognition_words_begin. */
typedef struct {
  /* Borrowed recognition model; null yields no words. */
  const sn_recognition* recognition;
  /* Borrowed spacing index used for words outside explicit lines. */
  const snr_spacing* spacing;
  /* Page size in millimetres that boxes are clipped to. */
  double width, height;
  /* Element being read and the index of its next word. */
  size_t element, word;
  /* Line state of the element being read. */
  snr_text_line line;
  /* Whether line belongs to the current element. */
  bool started;
} snr_recognition_words;
/* One word yielded by snr_recognition_next_word. */
typedef struct {
  /* The model word the entry came from. */
  const sn_word* word;
  /* The word's box clipped to the page, before line fitting or spacing. */
  sn_rect clipped;
  /* The box to draw: clipped, then fitted to its line or spaced. */
  sn_rect box;
  /* Owned label: sanitized, never empty, with one trailing space and the
   * NUL, in an allocation one byte larger still so a caller can prepend a
   * character in place. The caller frees data. */
  snr_text text;
} snr_recognition_word;
/* Start a walk over the recognition words of a page width by height
 * millimetres, spacing them with the given index. */
void snr_recognition_words_begin(snr_recognition_words* words,
                                 const sn_recognition* recognition,
                                 double width, double height,
                                 const snr_spacing* spacing);
/* Yield the next drawable word into out and return true, or return false at
 * the end of the model or on failure, with the failure in status. Words whose
 * box misses the page, or whose label sanitizes to nothing, are skipped; the
 * spacing work of a skipped empty label is still charged. */
bool snr_recognition_next_word(snr_recognition_words* words,
                               snr_recognition_word* out, snr_status* status);
#endif
