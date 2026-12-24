/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */
#ifndef SNR_PDF_EDIT_H
#define SNR_PDF_EDIT_H
#include "../snr_internal.h"
/* Resource and work bounds for one PDF operation; zero-initialized fields
 * are not valid, start from spe_limits_default. */
typedef struct {
  /* Caps on parsed elements, scratch bytes, output bytes and overlay pages. */
  size_t maximum_elements, maximum_plan_bytes, maximum_pdf_bytes, maximum_draws;
  /* Largest absolute coordinate accepted in an overlay transform or box. */
  double maximum_coordinate;
  /* Optional shared work counter across operations, or null. */
  uint64_t* remaining;
  /* Polled cancellation callback, or null. */
  snr_cancel_fn cancel;
  /* Argument passed to cancel. */
  void* context;
} spe_limits;
/* Returns the default limits: generous caps, no shared counter or
 * cancellation. */
static inline spe_limits spe_limits_default(void) {
  return (spe_limits){10000000, 268435456, 536870912, 10000,
                      1000000,  nullptr,   nullptr,   nullptr};
}
/* Axis-aligned rectangle in PDF user space units. */
typedef struct {
  /* Lower-left corner and size. */
  double x, y, width, height;
} spe_rect;
/* Affine matrix in PDF order: [a b c d tx ty]. */
typedef struct {
  /* Matrix coefficients; tx and ty are the translation. */
  double a, b, c, d, tx, ty;
} spe_transform;
/* One overlay PDF to draw on a source page. */
typedef struct {
  /* Zero-based index of the source page to draw on. */
  size_t page;
  /* Bytes of the one-page overlay PDF. */
  const uint8_t* pdf;
  /* Length of pdf in bytes. */
  size_t size;
  /* Placement of the overlay on the page. */
  spe_transform transform;
  /* Whether to replace the page's MediaBox and CropBox with box. */
  bool replace_box;
  /* The new page box, used when replace_box is set. */
  spe_rect box;
} spe_pdf_overlay;
/* Summary of an incremental update. */
typedef struct {
  /* Pages given overlays, and length of the untouched source file. */
  size_t pages_updated, original_bytes;
  /* True when the original bytes were kept as an unchanged prefix. */
  bool original_revision_preserved;
} spe_pdf_incremental_report;
/* Page size and rotation read from a source page. */
typedef struct {
  /* Normalised MediaBox and CropBox. */
  spe_rect media, crop;
  /* Whether the page has a MediaBox; media and crop are zero otherwise. */
  bool has_media;
  /* Page rotation in degrees: 0, 90, 180 or 270. */
  int32_t rotate;
} spe_pdf_page_geometry;
/* Opaque page-by-page update or rewrite session. */
typedef struct spe_pdf_update spe_pdf_update;
/* On success, returns caller-owned geometry (free with free) and its count
 * from one parse. On failure, the geometry pointer remains unchanged. */
snr_status spe_pdf_pages(const uint8_t*, size_t, const spe_limits*,
                         spe_pdf_page_geometry**, size_t*, size_t*, snr_error*);
/* Writes a new PDF holding only the pages at the given indices, in that
 * order, to the buffer. */
snr_status spe_pdf_select_pages(const uint8_t*, size_t, const size_t*, size_t,
                                const spe_limits*, snr_cancel_fn, void*,
                                snr_buffer*, snr_error*);
/* Opens an update session over a source PDF: an incremental update, or a
 * fresh rewrite when the bool is set. Streams to the output if given. */
snr_status spe_pdf_update_create(const uint8_t*, size_t, bool,
                                 const spe_limits*, snr_cancel_fn, void*,
                                 const snr_output*, spe_pdf_update**,
                                 snr_error*);
/* Adds overlays to one source page (all parts share the page index). */
snr_status spe_pdf_update_page(spe_pdf_update*, const spe_pdf_overlay*, size_t,
                               snr_error*);
/* Makes a page also draw its visible annotations' normal appearances, for
 * renderers that draw page content only, or with orphans_only just the
 * widgets outside the AcroForm field tree, for renderers that draw every
 * other annotation; drawn receives their number. */
snr_status spe_pdf_update_appearances(spe_pdf_update*, size_t,
                                      bool orphans_only, size_t*, snr_error*);
/* Finishes the session, writing the result to the buffer or the output and
 * filling the report if given. */
snr_status spe_pdf_update_finish(spe_pdf_update*, snr_buffer*,
                                 spe_pdf_incremental_report*, snr_error*);
/* Frees the session and everything it holds. */
void spe_pdf_update_free(spe_pdf_update*);
#endif
