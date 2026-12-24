/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

#ifndef SNR_INTERNAL_H
#define SNR_INTERNAL_H
#include <math.h>
#include <snrender/snrender.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* Validated render plan of one page: the notebook and page, resolved
 * options, source and output pixel sizes, the work charged for it, and the
 * PDF scale. */
typedef struct {
  /* Borrowed notebook. */
  const sn_notebook* notebook;
  /* Borrowed page within the notebook. */
  const sn_page* page;
  /* Copy of the caller's options with defaults applied and validated. */
  snr_options options;
  /* Output and stored sheet pixel sizes, the work units charged by the
   * plan, and the zero-based page index. */
  size_t width, height, source_width, source_height, work, index;
  /* PDF points per sheet pixel, from the page's DPI. */
  double points_per_pixel;
} snr_plan;
/* Where a writer's first failure came from. The status alone cannot say: a
 * caller's callback may return any status, including SNR_ERR_LIMIT. */
typedef enum snr_origin : uint32_t {
  /* No failure has occurred. */
  SNR_ORIGIN_NONE,
  /* maximum_output_bytes would be exceeded */
  SNR_ORIGIN_LIMIT,
  /* the caller's write callback returned non-OK */
  SNR_ORIGIN_CALLBACK,
  /* growing the owned output buffer failed */
  SNR_ORIGIN_ALLOCATION,
} snr_origin;
/* Sink for encoded bytes: either the caller's output callback or an owned
 * growing buffer, bounded by a byte limit, that remembers its first
 * failure. */
typedef struct {
  /* Borrowed caller callback, or null to collect into buffer. */
  const snr_output* output;
  /* Collected bytes when there is no callback. */
  snr_buffer buffer;
  /* Maximum output bytes, bytes accepted so far, and allocated size of buffer.
   */
  size_t limit, total, capacity;
  /* Work units charged by the page plans of the whole document. */
  uint64_t document_work;
  /* First failure; every later write is dropped. */
  snr_status status;
  /* Which kind of failure set status. */
  snr_origin origin;
} snr_writer;
/* Store status, page index and message in the optional error and return
 * status. */
snr_status snr_fail(snr_error* error, snr_status status, size_t index,
                    const char* message);
/* Copy options (null selects defaults) into out after checking ABI, scale
 * limits and background; fills error on failure. */
snr_status snr_options_read(const snr_options* input, snr_options* out,
                            snr_error* error);
/* Build the plan of one page for an image output, ignoring PDF recognition. */
snr_status snr_image_plan(const sn_notebook*, size_t, const snr_options*,
                          snr_plan*, snr_error*);
/* Validate a page and its options and compute sizes and work, within the
 * configured limits. */
snr_status snr_plan_make(const sn_notebook* notebook, size_t page,
                         const snr_options* options, snr_plan* out,
                         snr_error* error);
/* Draw the planned page into a new premultiplied bitmap. */
snr_status snr_compose(const snr_plan* plan, snr_bitmap* out, snr_error* error);
/* Blend a straight source pixel, channels rgb at coverage a, over the
 * straight RGBA pixel d with source-over; the composition of every layer. */
void snr_blend_over(uint8_t d[4], const unsigned rgb[3], unsigned a);
/* Report whether the options' cancel callback asks to stop. */
bool snr_cancelled(const snr_options* options);
/* Send a message to the installed log sink, if any. */
void snr_log(snr_log_level level, const char* message);
/* Append bytes to the writer; after the first failure it drops all later
 * writes and returns that failure. */
snr_status snr_write(snr_writer* writer, const void* bytes, size_t size);
/* Diagnostic for the writer's first failure, or null when it has none. */
const char* snr_writer_message(const snr_writer* writer);
#ifdef SNR_TESTING
/* Test builds only: the buffer growth this many growths from now fails. */
extern size_t snr_test_growth_failure;
#endif
/* Check that an output descriptor has the right ABI and a write callback. */
snr_status snr_output_validate(const snr_output* output, snr_error* error);
/* Find the size of the first complete PNG or JPEG in the source bytes,
 * ignoring trailing data. */
snr_status snr_image_frame(const sn_bitmap* image, const snr_options* options,
                           size_t* size);
/* Read the pixel dimensions of a PNG or JPEG header and check them against
 * the decoded-pixel limit before any decoder runs. */
snr_status snr_image_size(const sn_bitmap* image, size_t limit,
                          const snr_options* options, size_t* width,
                          size_t* height);
/* Decode a PNG or JPEG layer with the platform decoder into a bitmap; refuse
 * images over limit pixels. */
snr_status snr_decode(const sn_bitmap* encoded, size_t limit,
                      const snr_options* options, snr_bitmap* out);
/* Encode a bitmap as an RGBA PNG into the writer. */
snr_status snr_encode_png(const snr_bitmap* bitmap, snr_writer* writer);
/* Write pages first..first+count-1 of the notebook as a PDF through the
 * platform renderer. */
snr_status snr_backend_pdf(const sn_notebook* notebook, size_t first,
                           size_t count, const snr_options* options,
                           snr_writer* writer, snr_error* error);
/* Write one bitmap as a single-page PDF of the given size in points. */
snr_status snr_encode_pdf_bitmap(const snr_bitmap* bitmap, double width,
                                 double height, snr_writer* writer);
/* Write an SVG of the given size that embeds the bitmap as a base64 PNG. */
snr_status snr_encode_svg(const snr_bitmap* bitmap, double width, double height,
                          const snr_options* options, snr_writer* writer);
/* Render the planned page and write it as SVG. */
snr_status snr_svg(const snr_plan* plan, snr_writer* writer, snr_error* error);
/* Return the index, within first..first+count-1, of the page an internal
 * link points to, or SIZE_MAX when it has no target there. */
size_t snr_link_target(const sn_notebook* notebook, const sn_link* link,
                       size_t first, size_t count);
#include "snr_text.h"
/* Report whether a link URI uses the http, https or mailto scheme, ignoring
 * case. */
bool snr_uri_allowed(sn_string uri);
/* Return the device DPI of a page: 226 for A5X, otherwise 300. */
double snr_page_dpi(const sn_notebook* notebook, const sn_page* page);
#endif
