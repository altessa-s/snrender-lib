/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

#include "snr_pdf_internal.h"

/* An incremental update or a fresh rewrite written page by page
 * (spe_pdf_edit.h). The source is parsed once under the update's own job,
 * which also keeps the xref rows; each page's overlays are parsed and
 * imported under a job of their own, released once they are written, so that
 * neither memory nor work grows with the number of pages, and a page costs no
 * more than its own overlays do. An object an overlay imports identical to
 * one an earlier page's did (a grain mask, a color profile) is referred to
 * instead of written again; only a ledger of digests and object numbers,
 * bounded, outlives the page. */
struct spe_pdf_update {
  /* Job that owns the update's records and source parse. */
  job j;
  /* Writer for the output. */
  writer w;
  /* Parsed source. */
  file f;
  /* Source pages by index. */
  page** pages;
  /* Pages written: given overlays, or (fresh) at finish. */
  uint8_t* done;
  /* Fresh: source objects written with their pages. */
  uint8_t* skip;
  /* Object numbers of the open and close content streams, 0 until needed. */
  uint32_t open, close;
  /* Pages given overlays, and the source length in bytes. */
  size_t updated, original;
  /* Whether this is a fresh rewrite, and whether any output was written. */
  bool fresh, started;
  /* Objects the pages' overlays imported. */
  ledger shared;
};

/* The update's failure as an snr_status, filling error. */
static snr_status update_status(spe_pdf_update* u, snr_error* error) {
  job* j = &u->j;
  return j->status == SNR_OK ? SNR_OK
                             : snr_fail(error, j->status, 0,
                                        j->reason  ? j->reason
                                        : u->fresh ? "PDF rewrite failed"
                                                   : "PDF update failed");
}

/* Releases the update and all it holds. */
void spe_pdf_update_free(spe_pdf_update* u) {
  if (!u) return;

  free(u->w.data.bytes);

  for (chunk* c = u->w.chunks; c;) {
    chunk* next = c->next;
    spe_chunk_free(c);
    c = next;
  }

  free(u->shared.slots);
  spe_release(&u->j);
  free(u);
}

/* Writes source object e as it is. */
static void copy_object(writer* w, file* f, entry* e) {
  node* n = spe_object(f, e, 0);

  if (!n) return;

  spe_begin(w, e->number, e->generation);
  spe_value(w, nullptr, n, 0);

  if (e->stream) {
    spe_text(w, "\nstream\n");
    spe_put(w, e->stream, e->stream_size);
    spe_text(w, "\nendstream");
  }

  spe_end(w);
}

/* Parses the source and starts an update or, when fresh is set, a rewrite. */
snr_status spe_pdf_update_create(const uint8_t* source, size_t size, bool fresh,
                                 const spe_limits* limits, snr_cancel_fn cancel,
                                 void* context, const snr_output* output,
                                 spe_pdf_update** out, snr_error* error) {
  if (!source || !size || !out)
    return snr_fail(
        error, SNR_ERR_INVALID_ARGUMENT, 0,
        fresh ? "missing PDF rewrite input" : "missing PDF update input");

  spe_pdf_update* u = calloc(1, sizeof *u);

  if (!u)
    return snr_fail(error, SNR_ERR_OUT_OF_MEMORY, 0, "PDF update allocation");

  u->j = (job){.limits = limits ? *limits : spe_limits_default(),
               .cancel = cancel,
               .context = context};
  /* Without an output the file is collected in chunks, assembled once. */
  u->shared.j = &u->j;
  u->w = (writer){
      .j = &u->j, .output = output, .chunked = !output, .shared = &u->shared};
  u->fresh = fresh;
  u->original = size;
  job* j = &u->j;
  file* f = &u->f;

  if (spe_tick(j) && spe_open_file(f, j, source, size)) {
    u->w.next_number = f->next_number;

    if (f->page_count > SIZE_MAX / sizeof(page*))
      spe_stop(j, SNR_ERR_LIMIT, "PDF page limit");

    u->pages = spe_take(j, f->page_count * sizeof *u->pages);
    u->done = spe_take(j, f->page_count);

    if (fresh) u->skip = spe_take(j, f->count);

    size_t at = 0;

    for (page* p = f->pages; p && j->status == SNR_OK; p = p->next) {
      u->pages[at++] = p;

      if (fresh) u->skip[p->object - f->entries] = 1;
    }
  }

  if (j->status == SNR_OK && !fresh) spe_put(&u->w, source, size);

  /* A fresh file keeps object identities and generations, but not historical
   * revisions or object streams; its pages are written as they are given
   * their overlays, the rest now. */
  if (j->status == SNR_OK && fresh) {
    spe_header(&u->w, source, size);

    for (size_t i = 0; i < f->count && spe_tick(j); i++) {
      entry* e = &f->entries[i];

      if (!e->live || spe_absent(e) || u->skip[i]) continue;

      node* n = spe_object(f, e, 0);

      if (!n) break;

      node* type = n->type == DICT ? spe_get(n, "Type") : nullptr;

      if (e->stream && (spe_named(type, "ObjStm") || spe_named(type, "XRef")))
        continue;

      copy_object(&u->w, f, e);
    }
  }

  snr_status s = update_status(u, error);

  if (s != SNR_OK) {
    spe_pdf_update_free(u);
    return s;
  }

  *out = u;
  return SNR_OK;
}

/* Writes one page rewritten with the overlay parts drawn on it. */
snr_status spe_pdf_update_page(spe_pdf_update* u, const spe_pdf_overlay* parts,
                               size_t count, snr_error* error) {
  job* j = &u->j;
  writer* w = &u->w;

  if (!parts || !count || count > MAXIMUM_PARTS)
    spe_stop(j, SNR_ERR_INVALID_ARGUMENT, "missing PDF update input");
  else if (u->updated >= j->limits.maximum_draws)
    spe_stop(j, SNR_ERR_LIMIT, "overlay count limit");

  if (!spe_tick(j)) return update_status(u, error);

  const spe_pdf_overlay* o = &parts[0];
  double determinant =
      o->transform.a * o->transform.d - o->transform.b * o->transform.c;
  bool valid =
      isfinite(determinant) && determinant != 0 &&
      (!o->replace_box ||
       (isfinite(o->box.x) && isfinite(o->box.y) && isfinite(o->box.width) &&
        isfinite(o->box.height) && o->box.width > 0 && o->box.height > 0));

  for (size_t i = 0; i < count; i++)
    valid = valid && parts[i].pdf && parts[i].size && parts[i].page == o->page;

  if (!valid)
    spe_stop(j, SNR_ERR_INVALID_ARGUMENT, "invalid overlay transform/box");
  else if (o->page >= u->f.page_count)
    spe_stop(j, SNR_ERR_INVALID_ARGUMENT, "overlay page outside source");
  else if (u->done[o->page])
    spe_stop(j, SNR_ERR_INVALID_ARGUMENT, "duplicate page overlay");
  if (j->status != SNR_OK) return update_status(u, error);

  u->done[o->page] = 1;

  /* An incremental update starts on a line of its own. */
  if (!u->fresh && !u->started) spe_text(w, "\n");

  u->started = true;

  if (!u->open) {
    u->open = spe_stream_text(w, "q\n");
    u->close = spe_stream_text(w, "Q\n");
  }

  /* The overlays' parse, import and work are this page's alone; their xref
   * rows stay with the update. */
  job scratch = {
      .limits = j->limits, .cancel = j->cancel, .context = j->context};

  if (j->status == SNR_OK) {
    w->j = &scratch;
    w->records = j;
    spe_overlay(w, &u->f, u->pages[o->page], parts, count, u->open, u->close);
    w->j = j;
    w->records = nullptr;

    if (scratch.status != SNR_OK)
      spe_stop(j, scratch.status,
               scratch.reason ? scratch.reason : "PDF update failed");

    spe_release(&scratch);
  }

  if (j->status == SNR_OK) u->updated++;

  return update_status(u, error);
}

/* Reads an array of exactly count numbers. */
static bool numbers(file* f, node* array, double* out, size_t count) {
  node* a = spe_resolve(f, array, 0);

  if (!a || a->type != ARRAY) return false;

  size_t i = 0;

  for (node* c = a->child; c; c = c->next) {
    if (i == count || !spe_decimal(spe_resolve(f, c, 0), &out[i])) return false;

    i++;
  }

  return i == count;
}

/* The normal appearance stream an annotation shows, or null. A dictionary of
 * appearance states selects the one named by /AS. */
static node* normal_appearance(file* f, node* annotation) {
  node* ap = spe_resolve(f, spe_get(annotation, "AP"), 0);
  node* n = spe_get(ap, "N");

  if (n && n->type != REF) {
    node* states = spe_resolve(f, n, 0);
    node* state = spe_get(annotation, "AS");
    n = nullptr;

    if (states && states->type == DICT && state && state->type == NAME)
      for (node* k = states->child; k && k->next; k = k->next->next)
        if (spe_same_name(k, state)) n = k->next;
  }

  if (!n || n->type != REF) return nullptr;

  entry* e = spe_lookup(f, n->number);

  if (!e || e->generation != n->generation || !spe_object(f, e, 0) ||
      !e->stream)
    return nullptr;

  return n;
}

/* True when a widget, through its /Parent chain, belongs to a field listed in
 * the AcroForm. Form renderers draw only such widgets; a widget outside the
 * field tree is still an annotation with an appearance that viewers draw. */
static bool form_field(writer* w, file* f, node* annotation) {
  node* form = spe_resolve(f, spe_get(f->root, "AcroForm"), 0);
  node* fields = form && form->type == DICT
                     ? spe_resolve(f, spe_get(form, "Fields"), 0)
                     : nullptr;

  if (!fields || fields->type != ARRAY || !annotation ||
      annotation->type != REF)
    return false;

  uint32_t top = annotation->number;
  node* dict = spe_resolve(f, annotation, 0);

  for (unsigned depth = 0; depth < 64 && dict && dict->type == DICT; depth++) {
    node* parent = spe_get(dict, "Parent");

    if (!parent || parent->type != REF) break;

    top = parent->number;
    dict = spe_resolve(f, parent, 0);
  }

  for (node* c = fields->child; c && spe_tick(w->j); c = c->next)
    if (c->type == REF && c->number == top) return true;

  return false;
}

/* Rewrites page p so that, after its own content, it invokes the normal
 * appearance of each visible annotation, placed as PDF 32000-1 12.5.5
 * defines: the appearance's bounding box, transformed by its /Matrix, is
 * mapped onto the annotation's /Rect. Hidden, NoView and Popup annotations
 * are not drawn, as viewers do not draw them either. With orphans_only, only
 * widgets outside the form's field tree are drawn, for a renderer that draws
 * every other annotation itself. The appearances stay the file's own objects,
 * referred to by the page's extended resources. */
static void appearances(writer* w, file* f, page* p, uint32_t open,
                        uint32_t close, bool orphans_only, size_t* drawn) {
  node* annots = spe_resolve(f, spe_get(p->object->object, "Annots"), 0);

  if (!annots || annots->type != ARRAY) return;

  size_t count = 0;

  for (node* c = annots->child; c; c = c->next) count++;

  node** forms = spe_take(w->j, count * sizeof *forms);
  double (*placement)[6] = spe_take(w->j, count * sizeof *placement);

  if (count && (!forms || !placement)) return;

  size_t used = 0;

  for (node* c = annots->child; c && spe_tick(w->j); c = c->next) {
    node* a = spe_resolve(f, c, 0);

    if (!a || a->type != DICT) continue;
    if (spe_named(spe_get(a, "Subtype"), "Popup")) continue;
    if (orphans_only &&
        (!spe_named(spe_get(a, "Subtype"), "Widget") || form_field(w, f, c)))
      continue;

    double flags = 0;

    if (spe_get(a, "F") &&
        spe_decimal(spe_resolve(f, spe_get(a, "F"), 0), &flags) && flags >= 0 &&
        flags < 4294967296.0 && ((uint32_t)flags & (2u | 32u)))
      continue;

    node* form = normal_appearance(f, a);
    double rect[4], box[4], m[6] = {1, 0, 0, 1, 0, 0};

    if (!form || !numbers(f, spe_get(a, "Rect"), rect, 4)) continue;

    node* dict = spe_lookup(f, form->number)->object;

    if (!numbers(f, spe_get(dict, "BBox"), box, 4)) continue;
    if (spe_get(dict, "Matrix") && !numbers(f, spe_get(dict, "Matrix"), m, 6))
      continue;

    double x0 = INFINITY, y0 = INFINITY, x1 = -INFINITY, y1 = -INFINITY;

    for (unsigned corner = 0; corner < 4; corner++) {
      double x = box[corner & 1 ? 2 : 0], y = box[corner & 2 ? 3 : 1];
      double tx = m[0] * x + m[2] * y + m[4], ty = m[1] * x + m[3] * y + m[5];
      x0 = fmin(x0, tx);
      y0 = fmin(y0, ty);
      x1 = fmax(x1, tx);
      y1 = fmax(y1, ty);
    }

    double left = fmin(rect[0], rect[2]), right = fmax(rect[0], rect[2]);
    double bottom = fmin(rect[1], rect[3]), top = fmax(rect[1], rect[3]);

    if (!(x1 - x0 > 0) || !(y1 - y0 > 0) || !(right - left > 0) ||
        !(top - bottom > 0))
      continue;

    double sx = (right - left) / (x1 - x0), sy = (top - bottom) / (y1 - y0);
    double* t = placement[used];
    t[0] = sx;
    t[1] = 0;
    t[2] = 0;
    t[3] = sy;
    t[4] = left - x0 * sx;
    t[5] = bottom - y0 * sy;
    bool finite = true;

    for (size_t i = 0; i < 6; i++)
      finite = finite && isfinite(t[i]) &&
               fabs(t[i]) <= w->j->limits.maximum_coordinate;

    if (finite) forms[used++] = form;
  }

  if (w->j->status != SNR_OK || !used) return;

  node *resources = spe_resolve(f, p->resources, 0),
       *objects = spe_resolve(f, spe_get(resources, "XObject"), 0);
  if ((resources && resources->type != DICT) ||
      (objects && objects->type != DICT)) {
    spe_stop(w->j, SNR_ERR_INVALID_ARGUMENT, "invalid page resources");
    return;
  }

  char (*names)[32] = spe_take(w->j, used * sizeof *names);

  if (!names) return;

  for (size_t i = 0; i < used; i++) {
    unsigned suffix = 0;

    do {
      if (!spe_tick(w->j)) return;

      snprintf(names[i], sizeof names[i], "SNRAP%zu_%u", i, suffix++);
    } while (spe_get(objects, names[i]));
  }

  uint32_t invoke = spe_reserve(w);
  writer content = {.j = w->j};

  for (size_t i = 0; i < used; i++) {
    spe_text(&content, "q\n");

    for (size_t k = 0; k < 6; k++) {
      spe_real(&content, placement[i][k]);
      spe_text(&content, " ");
    }

    spe_format(&content, "cm\n/%s Do\nQ\n", names[i]);
  }

  spe_begin(w, invoke, 0);
  spe_format(w, "<< /Length %zu >>\nstream\n", content.data.size);
  spe_put(w, content.data.bytes, content.data.size);
  spe_text(w, "\nendstream");
  spe_end(w);
  free(content.data.bytes);

  spe_begin(w, p->object->number, p->object->generation);
  spe_text(w, "<<\n");
  const char* skip[] = {"Contents", "Resources"};
  spe_fields(w, nullptr, p->object->object, skip, 2);
  spe_format(w, "/Contents [%u 0 R ", open);
  spe_contents(w, f, spe_get(p->object->object, "Contents"));
  spe_format(w, "%u 0 R %u 0 R]\n/Resources <<\n", close, invoke);
  const char* xskip[] = {"XObject"};
  spe_fields(w, nullptr, resources, xskip, 1);
  spe_text(w, "/XObject <<\n");
  spe_fields(w, nullptr, objects, nullptr, 0);

  for (size_t i = 0; i < used; i++) {
    spe_format(w, "/%s ", names[i]);
    spe_value(w, nullptr, forms[i], 0);
    spe_text(w, "\n");
  }

  spe_text(w, ">>\n>>\n>>");
  spe_end(w);
  *drawn = used;
}

/* Writes page index so that it also draws its annotations' appearances. */
snr_status spe_pdf_update_appearances(spe_pdf_update* u, size_t index,
                                      bool orphans_only, size_t* drawn,
                                      snr_error* error) {
  job* j = &u->j;
  writer* w = &u->w;

  *drawn = 0;

  if (u->fresh || index >= u->f.page_count || u->done[index])
    spe_stop(j, SNR_ERR_INVALID_ARGUMENT, "invalid appearance page");

  if (!spe_tick(j)) return update_status(u, error);
  if (!u->started) spe_text(w, "\n");

  if (!u->open) {
    u->open = spe_stream_text(w, "q\n");
    u->close = spe_stream_text(w, "Q\n");
  }

  u->started = true;
  appearances(w, &u->f, u->pages[index], u->open, u->close, orphans_only,
              drawn);

  if (j->status == SNR_OK) u->done[index] = 1;

  return update_status(u, error);
}

/* Writes the cross-reference data and trailer and delivers the result. */
snr_status spe_pdf_update_finish(spe_pdf_update* u, snr_buffer* out,
                                 spe_pdf_incremental_report* report,
                                 snr_error* error) {
  job* j = &u->j;
  writer* w = &u->w;
  file* f = &u->f;

  if (!out && !w->output)
    spe_stop(j, SNR_ERR_INVALID_ARGUMENT, "missing PDF update output");

  if (u->fresh) {
    for (size_t i = 0; i < f->page_count && spe_tick(j); i++)
      if (!u->done[i]) copy_object(w, f, u->pages[i]->object);

    if (j->status == SNR_OK) {
      f->last = 0;
      f->xref_streams = false;
      spe_finish(w, f);
    }

  } else if (u->started && j->status == SNR_OK) {
    /* A soft mask needs PDF 1.4 even when the original header predates it.
     * The catalog override leaves the original revision's bytes intact. */
    node* version = spe_get(f->root, "Version");
    bool old_version = !version || spe_named(version, "1.0") ||
                       spe_named(version, "1.1") || spe_named(version, "1.2") ||
                       spe_named(version, "1.3");

    if (f->size >= 8 && !memcmp(f->bytes, "%PDF-1.", 7) && f->bytes[7] < '4' &&
        old_version) {
      node* ref = spe_get(f->trailer, "Root");
      spe_begin(w, ref->number, ref->generation);
      spe_text(w, "<< /Version /1.4 ");
      const char* skip[] = {"Version"};
      spe_fields(w, nullptr, f->root, skip, 1);
      spe_text(w, ">>");
      spe_end(w);
    }

    spe_finish(w, f);
  }

  /* Zero overlays leave an exact copy of the source. */
  if (j->status == SNR_OK) spe_assemble(w, out);

  snr_status s = update_status(u, error);

  if (s == SNR_OK && report)
    *report = (spe_pdf_incremental_report){u->updated, u->original, !u->fresh};

  spe_stop(j, SNR_ERR_INVALID_ARGUMENT, "PDF update already finished");
  return s;
}
