/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */
#include <fpdfview.h>
#include <pthread.h>
#include <snrender/snrender.h>
#include <stdlib.h>
#include <string.h>

#include "source_pdf.h"
/* Host lock that PDFium calls are routed through. */
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
/* Single-threaded render of the test page that every worker must match. */
static snr_bitmap reference;
/* Set while the calling thread owns the host lock. */
static _Thread_local bool held;
/* Lock hook handed to the library; takes the mutex and marks it held. */
static void lock(void* context) {
  (void)context;

  if (pthread_mutex_lock(&mutex)) abort();

  held = true;
}
/* Unlock hook handed to the library; clears the held mark and releases the
 * mutex. */
static void unlock(void* context) {
  (void)context;
  held = false;

  if (pthread_mutex_unlock(&mutex)) abort();
}
/* Cancel callback that takes the host lock itself and aborts if the library
 * calls it with the lock held. */
static bool cancel(void* context) {
  (void)context;

  /* A cancellation callback may take the host lock. The old text scan called
   * it under that same lock; fail immediately instead of hanging the test. */
  if (held) abort();

  lock(nullptr);
  unlock(nullptr);
  return false;
}
/* Renders the test page as a bitmap through the mark page entry point. */
static snr_status preview(snr_bitmap* b) {
  sn_notebook n = {.kind = SN_KIND_MARK, .sheet = {120, 160}};
  return snr_mark_page_bitmap(&n, source_pdf, sizeof source_pdf, 0, nullptr, b,
                              nullptr);
}
/* Worker thread: renders and extracts text repeatedly, comparing each render
 * with the reference. */
static void* render(void* context) {
  (void)context;

  for (unsigned i = 0; i < 30; i++) {
    snr_bitmap b = {0};

    if (preview(&b) || b.width != reference.width ||
        b.height != reference.height ||
        memcmp(b.pixels, reference.pixels, b.stride * b.height))
      abort();

    snr_bitmap_free(&b);
    snr_buffer text = {0};
    sn_rect rect = {0, 0, 120, 160, false};
    snr_pdf_text_options options = snr_pdf_text_options_default();
    options.cancel = cancel;

    if (snr_pdf_page_text(source_pdf, sizeof source_pdf, 0, &rect, 1, &options,
                          &text, nullptr) ||
        !text.bytes || text.size || text.bytes[0])
      abort();

    snr_buffer_free(&text);
  }

  return nullptr;
}
/* Worker thread that drives PDFium directly under the host lock, like an
 * unrelated user of the library. */
static void* foreign(void* context) {
  (void)context;

  for (unsigned i = 0; i < 120; i++) {
    lock(nullptr);
    FPDF_DOCUMENT d =
        FPDF_LoadMemDocument64(source_pdf, sizeof source_pdf, nullptr);

    if (!d) abort();

    FPDF_PAGE p = FPDF_LoadPage(d, 0);
    FPDF_BITMAP b = FPDFBitmap_Create(120, 160, 1);

    if (!p || !b) abort();

    FPDF_RenderPageBitmap(b, p, 0, 0, 120, 160, 0, 0);
    FPDFBitmap_Destroy(b);
    FPDF_ClosePage(p);
    FPDF_CloseDocument(d);
    unlock(nullptr);
  }

  return nullptr;
}
/* Installs the lock hooks, checks a second install is refused, and runs
 * render workers beside a foreign PDFium user. */
int main(void) {
  if (snr_pdfium_set_lock(lock, unlock, nullptr, nullptr)) return 1;
  if (preview(&reference)) return 1;
  if (snr_pdfium_set_lock(lock, unlock, nullptr, nullptr) !=
      SNR_ERR_INVALID_ARGUMENT)
    return 1;

  pthread_t workers[5];

  for (unsigned i = 0; i < 5; i++)
    if (pthread_create(&workers[i], nullptr, i == 4 ? foreign : render,
                       nullptr))
      abort();

  for (unsigned i = 0; i < 5; i++)
    if (pthread_join(workers[i], nullptr)) abort();

  snr_bitmap_free(&reference);
  return 0;
}
