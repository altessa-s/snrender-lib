/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */
#ifndef SNR_PDF_TEXT_H
#define SNR_PDF_TEXT_H
#include "pdf/snr_pdf_edit.h"
/* State of one snr_pdf_page_text call shared by the generic filter and the
 * platform text engines. */
typedef struct {
  /* Validated copy of the caller's options. */
  snr_pdf_text_options options;
  /* Geometry of the selected source page, used to map engine coordinates to
   * the displayed crop. */
  spe_pdf_page_geometry geometry;
  /* Borrowed selection rectangles in displayed crop points. */
  const sn_rect* rects;
  /* Number of rectangles, the zero-based page, and the page count of the
   * source. */
  size_t rect_count, page, page_count;
  /* Work units left; charged per rectangle and per character test. */
  uint64_t remaining;
  /* Collects the extracted UTF-8 under the output byte limit. */
  snr_writer writer;
  /* Last scalar written, used to decide on separators and hyphen joins;
   * zero before the first. */
  uint32_t previous;
  /* Pending separator (space or LF) to write before the next selected
   * character; zero for none. */
  char separator;
  /* Whether a character was passed over since the last selected one, and
   * whether a soft hyphen was seen since then. */
  bool skipped, discretionary;
} snr_pdf_text_state;
/* Charge count units of work to the call; SNR_ERR_LIMIT when the budget is
 * spent. */
snr_status snr_pdf_text_charge(snr_pdf_text_state* state, size_t count);
/* Offer one engine character with its box (PDF page space) to the
 * selection; selected characters are appended to the output with separators
 * and hyphen handling. */
snr_status snr_pdf_text_character(snr_pdf_text_state* state, uint32_t scalar,
                                  double left, double bottom, double right,
                                  double top);
/* Platform entry point: walk the characters of the source PDF page with the
 * engine and pass each to snr_pdf_text_character. */
snr_status snr_source_text(const uint8_t* bytes, size_t size,
                           snr_pdf_text_state* state);
#endif
