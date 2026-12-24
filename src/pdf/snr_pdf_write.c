/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

/* mmap's MAP_ANON under a strict C standard on glibc. */
#if !defined(_WIN32) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE
#endif
#include <stdarg.h>

#include "snr_pdf_internal.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/mman.h>
#endif

/* A chunk able to hold size bytes; null when no memory is left. */
static chunk* chunk_new(size_t size) {
  size_t mapped = sizeof(chunk) + size;
#ifdef _WIN32
  chunk* c =
      VirtualAlloc(nullptr, mapped, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
  void* p = mmap(nullptr, mapped, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANON, -1, 0);
  chunk* c = p == MAP_FAILED ? nullptr : p;
#endif
  if (c) *c = (chunk){.size = size, .mapped = mapped};

  return c;
}

/* Releases a chunk's pages. */
void spe_chunk_free(chunk* c) {
#ifdef _WIN32
  VirtualFree(c, 0, MEM_RELEASE);
#else
  munmap(c, c->mapped);
#endif
}

/* Incremental SHA-256 hash in use. */
typedef spe_sha256 digester;

/* Adds n bytes to the digest. */
static void absorb(digester* h, const void* bytes, size_t n) {
  spe_sha256_update(h, bytes, n);
}

/* Adds v as eight bytes. */
static void absorb_size(digester* h, uint64_t v) {
  uint8_t b[8];

  for (unsigned k = 0; k < 8; k++) b[k] = (uint8_t)(v >> (8 * k));

  absorb(h, b, sizeof b);
}

/* The first eight bytes of d, where a table of digests starts looking. */
static size_t digest_slot(const digest* d) {
  uint64_t v = 0;

  for (unsigned k = 0; k < 8; k++) v |= (uint64_t)d->bytes[k] << (8 * k);

  return (size_t)v;
}

/* Most objects the ledger records. */
enum { MAXIMUM_SHARED = 1 << 18 };

/* The number of the object recorded under d; 0 when there is none. */
static uint32_t ledger_find(const ledger* l, digest d) {
  if (!l->capacity) return 0;

  for (size_t at = digest_slot(&d) & (l->capacity - 1); l->slots[at].number;
       at = (at + 1) & (l->capacity - 1))
    if (!memcmp(l->slots[at].d.bytes, d.bytes, sizeof d.bytes))
      return l->slots[at].number;

  return 0;
}

/* Records object number under d, unless the ledger is full. */
static void ledger_add(ledger* l, digest d, uint32_t number) {
  job* j = l->j;

  if (l->count >= MAXIMUM_SHARED || ledger_find(l, d)) return;

  if (l->count + 1 > l->capacity / 2) {
    size_t capacity = l->capacity ? l->capacity * 2 : 1024,
           bytes = capacity * sizeof *l->slots,
           held = l->capacity * sizeof *l->slots;

    if (bytes > j->limits.maximum_plan_bytes / 4 ||
        bytes - held > j->limits.maximum_plan_bytes - j->allocated)
      return;

    shared_object* grown = calloc(capacity, sizeof *grown);

    if (!grown) {
      spe_stop(j, SNR_ERR_OUT_OF_MEMORY, "PDF allocation failed");
      return;
    }

    for (size_t i = 0; i < l->capacity; i++)
      if (l->slots[i].number) {
        size_t at = digest_slot(&l->slots[i].d) & (capacity - 1);

        while (grown[at].number) at = (at + 1) & (capacity - 1);

        grown[at] = l->slots[i];
      }

    free(l->slots);
    j->allocated = j->allocated - held + bytes;
    l->slots = grown;
    l->capacity = capacity;
  }

  size_t at = digest_slot(&d) & (l->capacity - 1);

  while (l->slots[at].number) at = (at + 1) & (l->capacity - 1);

  l->slots[at] = (shared_object){d, number};
  l->count++;
}

/* Size of one chunk of output. */
enum { CHUNK_BYTES = 4 << 20 };

/* Offset in the output of the next byte written. */
static size_t position(const writer* w) { return w->flushed + w->data.size; }

/* Hands n bytes, which follow those buffered, to the writer's output. */
static void emit(writer* w, const void* bytes, size_t n) {
  if (w->j->status != SNR_OK || !n) return;

  snr_status s = w->output->write(w->output->context, bytes, n);

  if (s != SNR_OK)
    spe_stop(w->j, s, "PDF output write failed");
  else
    w->flushed += n;
}

/* Hands what is buffered to the writer's output. */
static void drain(writer* w) {
  size_t n = w->data.size;
  w->data.size = 0;
  emit(w, w->data.bytes, n);
}

/* Appends bytes to the output, growing it up to maximum_pdf_bytes. */
void spe_put(writer* w, const void* bytes, size_t n) {
  if (w->j->status != SNR_OK || !n) return;

  if (n > w->j->limits.maximum_pdf_bytes - position(w)) {
    spe_stop(w->j, SNR_ERR_LIMIT, "output byte limit exceeded");
    return;
  }

  /* Output goes on once a chunk's worth is buffered; as much again or more
   * goes on at once, unbuffered. */
  if (w->output && w->data.size + n > CHUNK_BYTES) {
    drain(w);

    if (n >= CHUNK_BYTES) {
      emit(w, bytes, n);
      return;
    }

    if (w->j->status != SNR_OK) return;
  }

  if (w->chunked && !w->output && w->data.size >= CHUNK_BYTES &&
      n > w->capacity - w->data.size) {
    chunk* c = chunk_new(w->data.size);

    if (!c) {
      spe_stop(w->j, SNR_ERR_OUT_OF_MEMORY, "output allocation failed");
      return;
    }

    memcpy(c->bytes, w->data.bytes, w->data.size);

    if (w->last_chunk)
      w->last_chunk->next = c;
    else
      w->chunks = c;

    w->last_chunk = c;
    w->flushed += w->data.size;
    w->data.size = 0;
  }

  size_t needed = w->data.size + n;

  if (needed > w->capacity) {
    size_t cap = w->capacity ? w->capacity : 4096;

    while (cap < needed) {
      if (cap > w->j->limits.maximum_pdf_bytes / 2) {
        cap = w->j->limits.maximum_pdf_bytes;
        break;
      }

      cap *= 2;
    }

    if (cap > w->j->limits.maximum_pdf_bytes)
      cap = w->j->limits.maximum_pdf_bytes;

    void* p = realloc(w->data.bytes, cap);

    if (!p) {
      spe_stop(w->j, SNR_ERR_OUT_OF_MEMORY, "output allocation failed");
      return;
    }

    w->data.bytes = p;
    w->capacity = cap;
  }

  memcpy(w->data.bytes + w->data.size, bytes, n);
  w->data.size += n;
}

/* Appends a NUL-terminated string. */
void spe_text(writer* w, const char* s) { spe_put(w, s, strlen(s)); }

/* Appends printf-style text; output longer than 511 bytes fails the
 * job. */
void spe_format(writer* w, const char* fmt, ...) {
  char b[512];
  va_list a;
  va_start(a, fmt);
  int n = vsnprintf(b, sizeof b, fmt, a);
  va_end(a);

  if (n < 0 || (size_t)n >= sizeof b) {
    spe_stop(w->j, SNR_ERR_LIMIT, "PDF number formatting");
    return;
  }

  spe_text(w, b);
}

/* C numeric locale may use a comma. PDF decimal tokens always use a dot. */
void spe_real(writer* w, double v) {
  if (!isfinite(v) || fabs(v) > w->j->limits.maximum_coordinate) {
    spe_stop(w->j, SNR_ERR_LIMIT, "PDF coordinate limit");
    return;
  }

  char scientific[64], digits[24], fixed[400];
  int n = snprintf(scientific, sizeof scientific, "%.17e", fabs(v));

  if (n < 0 || (size_t)n >= sizeof scientific) {
    spe_stop(w->j, SNR_ERR_LIMIT, "PDF number formatting");
    return;
  }

  char* exponent = strchr(scientific, 'e');

  if (!exponent) {
    spe_stop(w->j, SNR_ERR_INVALID_ARGUMENT, "PDF numeric locale");
    return;
  }

  size_t nd = 0;

  for (char* p = scientific; p < exponent; p++)
    if (*p >= '0' && *p <= '9') {
      if (nd == sizeof digits) {
        spe_stop(w->j, SNR_ERR_LIMIT, "PDF decimal digits");
        return;
      }

      digits[nd++] = *p;
    }

  int point = 1 + (int)strtol(exponent + 1, nullptr, 10);
  size_t used = 0;

  if (v < 0) fixed[used++] = '-';

  if (point <= 0) {
    fixed[used++] = '0';
    fixed[used++] = '.';

    for (int i = 0; i < -point; i++) fixed[used++] = '0';

    memcpy(fixed + used, digits, nd);
    used += nd;
  } else {
    for (int i = 0; i < point; i++)
      fixed[used++] = (size_t)i < nd ? digits[i] : '0';

    if ((size_t)point < nd) {
      fixed[used++] = '.';
      memcpy(fixed + used, digits + point, nd - (size_t)point);
      used += nd - (size_t)point;
    }
  }

  fixed[used] = 0;

  if (strchr(fixed, '.')) {
    while (used && fixed[used - 1] == '0') fixed[--used] = 0;

    if (used && fixed[used - 1] == '.') fixed[--used] = 0;
  }

  spe_text(w, fixed);
}

/* Next unused object number; 0 after failing the job on exhaustion. */
uint32_t spe_reserve(writer* w) {
  if (w->next_number >= UINT32_MAX) {
    spe_stop(w->j, SNR_ERR_LIMIT, "PDF object number limit");
    return 0;
  }

  return (uint32_t)w->next_number++;
}

/* Opens indirect object id and records its offset for the xref. */
void spe_begin(writer* w, uint32_t id, uint32_t gen) {
  if (!spe_tick(w->j)) return;

  if (!id) {
    spe_stop(w->j, SNR_ERR_INVALID_ARGUMENT, "PDF object number 0 is reserved");
    return;
  }

  update* u = spe_take(w->records ? w->records : w->j, sizeof *u);

  if (!u) {
    if (w->records) spe_stop(w->j, w->records->status, w->records->reason);

    return;
  }

  *u = (update){id, gen, position(w), w->updates};
  w->updates = u;
  w->count++;
  spe_format(w, "%u %u obj\n", id, gen);
}

/* Closes the current indirect object. */
void spe_end(writer* w) { spe_text(w, "\nendobj\n"); }

/* Serializes a node. With import set, references are renumbered to the
 * object numbers assigned to that file's imported objects. */
void spe_value(writer* w, file* import, node* n, unsigned depth) {
  if (!n) {
    spe_text(w, "null");
    return;
  }

  if (!spe_tick(w->j)) return;

  if (depth >= 64) {
    spe_stop(w->j, SNR_ERR_LIMIT, "PDF write nesting");
    return;
  }

  if (n->type == REF && import) {
    entry* e = spe_lookup(import, n->number);

    if (!e || !e->live || !e->mapped || e->generation != n->generation) {
      spe_stop(w->j, SNR_ERR_INVALID_ARGUMENT, "missing imported reference");
      return;
    }

    spe_format(w, "%u 0 R", e->mapped);
  } else if (n->type == ARRAY || n->type == DICT) {
    spe_text(w, n->type == ARRAY ? "[" : "<<");

    for (node* c = n->child; c; c = c->next) {
      spe_value(w, import, c, depth + 1);
      spe_text(w, " ");
    }

    spe_text(w, n->type == ARRAY ? "]" : ">>");
  } else

    spe_put(w, n->raw, n->length);
}

/* Writes the entries of dictionary d except the count keys in skip. */
void spe_fields(writer* w, file* import, node* d, const char* const* skip,
                size_t count) {
  if (!d) return;

  if (d->type != DICT) {
    spe_stop(w->j, SNR_ERR_INVALID_ARGUMENT, "expected PDF dictionary");
    return;
  }

  for (node* k = d->child; k; k = k->next->next) {
    bool omit = false;

    for (size_t i = 0; i < count; i++)
      if (spe_named(k, skip[i])) omit = true;

    if (!omit) {
      spe_value(w, import, k, 0);
      spe_text(w, " ");
      spe_value(w, import, k->next, 0);
      spe_text(w, "\n");
    }
  }
}

/* Writes a new unfiltered stream object holding s; returns its number. */
uint32_t spe_stream_text(writer* w, const char* s) {
  uint32_t id = spe_reserve(w);
  spe_begin(w, id, 0);
  spe_format(w, "<< /Length %zu >>\nstream\n", strlen(s));
  spe_text(w, s);
  spe_text(w, "\nendstream");
  spe_end(w);
  return id;
}

/* Entry of the indirect content stream that contents refers to, either
 * directly or as a one-element array; null after failing the job
 * otherwise. */
static entry* single_stream(file* f, node* contents) {
  if (!contents) return nullptr;

  node* v = spe_resolve(f, contents, 0);

  if (v && v->type == ARRAY) {
    if (!v->child || v->child->next) {
      spe_stop(f->j, SNR_ERR_UNSUPPORTED,
               "overlay PDF needs one content stream");
      return nullptr;
    }

    contents = v->child;
  }

  if (contents->type != REF) {
    spe_stop(f->j, SNR_ERR_INVALID_ARGUMENT, "content stream must be indirect");
    return nullptr;
  }

  entry* e = spe_lookup(f, contents->number);

  if (!e || e->generation != contents->generation || !spe_object(f, e, 0) ||
      !e->stream) {
    spe_stop(f->j, SNR_ERR_INVALID_ARGUMENT, "invalid content stream");
    return nullptr;
  }

  return e;
}

/* Declared early: writes the objects reachable from roots into w. */
static bool import_reachable(writer* w, file* f, node* const* roots,
                             size_t count);

/* Declared early: collects dictionary values other than key except. */
static size_t dict_values(node* d, const char* except, node** out, size_t room);

/* Imports a one-page overlay file and wraps its page as a Form XObject: the
 * objects its resources, box, group and content stream's other entries refer
 * to come along, not the file's catalog, page tree, page or content stream
 * object, which the form replaces. Returns the form's object number, or 0
 * on failure. */
static uint32_t form(writer* w, file* f) {
  page* p = f->pages;
  uint64_t rotation = 0;

  if (p->rotate && (!spe_uint_value(spe_resolve(f, p->rotate, 0), &rotation) ||
                    rotation % 360)) {
    spe_stop(w->j, SNR_ERR_UNSUPPORTED, "rotated overlay PDF");
    return 0;
  }

  entry* e = single_stream(f, spe_get(p->object->object, "Contents"));

  if (!e) {
    spe_stop(w->j, SNR_ERR_INVALID_ARGUMENT,
             "overlay PDF has no content stream");
    return 0;
  }

  node* box = spe_resolve(f, p->media, 0);

  if (!box || box->type != ARRAY) {
    spe_stop(w->j, SNR_ERR_INVALID_ARGUMENT, "overlay has no media box");
    return 0;
  }

  node* group = spe_get(p->object->object, "Group");
  node* roots[64];
  size_t n = 0;
  roots[n++] = p->resources;
  roots[n++] = box;

  if (group) roots[n++] = group;

  n += dict_values(e->object, "Length", roots + n, 64 - n);

  if (!import_reachable(w, f, roots, n)) return 0;

  uint32_t id = spe_reserve(w);
  spe_begin(w, id, 0);
  spe_text(w, "<< /Type /XObject /Subtype /Form /FormType 1\n/BBox ");
  spe_value(w, f, box, 0);
  spe_text(w, "\n/Resources ");
  spe_value(w, f, p->resources, 0);
  const char* skip[] = {"Type",      "Subtype", "FormType", "BBox",
                        "Resources", "Matrix",  "Group",    "Length"};
  spe_text(w, "\n");
  spe_fields(w, f, e->object, skip, sizeof skip / sizeof *skip);

  if (group) {
    spe_text(w, "/Group ");
    spe_value(w, f, group, 0);
    spe_text(w, "\n");
  }

  spe_format(w, "/Length %zu >>\nstream\n", e->stream_size);
  spe_put(w, e->stream, e->stream_size);
  spe_text(w, "\nendstream");
  spe_end(w);
  return id;
}

/* Writes a page's existing content-stream references, each checked to be
 * an indirect stream. */
void spe_contents(writer* w, file* f, node* n) {
  if (!n) return;

  node* v = spe_resolve(f, n, 0);

  if (!v || (v->type == SCALAR && v->length == 4 && !memcmp(v->raw, "null", 4)))
    return;

  if (v->type == ARRAY) {
    for (node* c = v->child; c; c = c->next) {
      if (!single_stream(f, c)) return;

      spe_value(w, nullptr, c, 0);
      spe_text(w, " ");
    }

  } else {
    if (!single_stream(f, n)) return;

    spe_value(w, nullptr, n, 0);
    spe_text(w, " ");
  }
}

/* Writes a rectangle as a PDF [llx lly urx ury] array. */
static void rectangle(writer* w, spe_rect b) {
  spe_text(w, "[");
  spe_real(w, b.x);
  spe_text(w, " ");
  spe_real(w, b.y);
  spe_text(w, " ");
  spe_real(w, b.x + b.width);
  spe_text(w, " ");
  spe_real(w, b.y + b.height);
  spe_text(w, "]");
}

/* Rewrites source page p so that it draws the parts, one-page overlay files
 * each imported with its objects as a Form XObject, in order under the
 * first part's transform, after its own contents between the streams open
 * ("q") and close ("Q"). With the first part's replace_box, also replaces
 * MediaBox/CropBox and keeps the old MediaBox as ArtBox. */
void spe_overlay(writer* w, file* source, page* p, const spe_pdf_overlay* parts,
                 size_t count, uint32_t open, uint32_t close) {
  const spe_pdf_overlay* o = &parts[0];
  uint32_t forms[MAXIMUM_PARTS];

  for (size_t i = 0; i < count && w->j->status == SNR_OK; i++) {
    file imported;

    if (!spe_open_file(&imported, w->j, parts[i].pdf, parts[i].size)) return;

    if (imported.page_count != 1) {
      spe_stop(w->j, SNR_ERR_INVALID_ARGUMENT,
               "overlay PDF must have one page");
      return;
    }

    forms[i] = form(w, &imported);
  }

  if (w->j->status != SNR_OK) return;

  node *resources = spe_resolve(source, p->resources, 0),
       *objects = spe_resolve(source, spe_get(resources, "XObject"), 0);
  if ((resources && resources->type != DICT) ||
      (objects && objects->type != DICT)) {
    spe_stop(w->j, SNR_ERR_INVALID_ARGUMENT, "invalid page resources");
    return;
  }

  char names[MAXIMUM_PARTS][32];

  for (size_t i = 0; i < count; i++) {
    unsigned suffix = 0;

    do {
      if (!spe_tick(w->j)) return;

      snprintf(names[i], sizeof names[i], "RMR%u_%u", forms[i], suffix++);
    } while (spe_get(objects, names[i]));
  }

  /* The overlay lives in its own Form resource scope, so its gs/image/font
   * names can never replace names used by the original page. */
  uint32_t invoke = spe_reserve(w);
  writer content = {.j = w->j};
  spe_text(&content, "/Artifact BMC\nq\n");
  double m[] = {o->transform.a, o->transform.b,  o->transform.c,
                o->transform.d, o->transform.tx, o->transform.ty};

  for (size_t i = 0; i < 6; i++) {
    spe_real(&content, m[i]);
    spe_text(&content, " ");
  }

  spe_text(&content, "cm\n");

  for (size_t i = 0; i < count; i++) spe_format(&content, "/%s Do\n", names[i]);

  spe_text(&content, "Q\nEMC\n");
  spe_begin(w, invoke, 0);
  spe_format(w, "<< /Length %zu >>\nstream\n", content.data.size);
  spe_put(w, content.data.bytes, content.data.size);
  spe_text(w, "\nendstream");
  spe_end(w);
  free(content.data.bytes);

  spe_begin(w, p->object->number, p->object->generation);
  spe_text(w, "<<\n");
  const char* skip[] = {"Contents", "Resources", "MediaBox", "CropBox",
                        "ArtBox"};
  spe_fields(w, nullptr, p->object->object, skip, o->replace_box ? 5 : 2);

  if (o->replace_box) {
    spe_text(w, "/MediaBox ");
    rectangle(w, o->box);
    spe_text(w, "\n/CropBox ");

    if (p->crop && !spe_equal_boxes(source, p->crop, p->media))
      spe_value(w, nullptr, p->crop, 0);
    else
      rectangle(w, o->box);

    if (p->media) {
      spe_text(w, "\n/ArtBox ");
      spe_value(w, nullptr, p->media, 0);
    }

    spe_text(w, "\n");
  }

  spe_format(w, "/Contents [%u 0 R ", open);
  spe_contents(w, source, spe_get(p->object->object, "Contents"));
  spe_format(w, "%u 0 R %u 0 R]\n/Resources <<\n", close, invoke);
  const char* xskip[] = {"XObject"};
  spe_fields(w, nullptr, resources, xskip, 1);
  spe_text(w, "/XObject <<\n");
  spe_fields(w, nullptr, objects, nullptr, 0);

  for (size_t i = 0; i < count; i++)
    spe_format(w, "/%s %u 0 R\n", names[i], forms[i]);

  spe_text(w, ">>\n>>\n>>");
  spe_end(w);
}

/* A new trailer or xref stream dictionary carries only document identity
 * from the source trailer; stream keys such as /F or /DL never transfer. */
static void trailer_fields(writer* w, node* trailer) {
  static const char* const keep[] = {"Root", "Info", "ID"};

  for (node* k = trailer->child; k; k = k->next->next)
    for (size_t i = 0; i < sizeof keep / sizeof *keep; i++)
      if (spe_named(k, keep[i])) {
        spe_value(w, nullptr, k, 0);
        spe_text(w, " ");
        spe_value(w, w->renumber, k->next, 0);
        spe_text(w, "\n");
      }
}

/* qsort order of written objects by object number. */
static int update_order(const void* a, const void* b) {
  const update *x = a, *y = b;
  return (x->id > y->id) - (x->id < y->id);
}

/* Writes the cross-reference section and trailer for the objects written
 * so far: a complete table for a fresh file, otherwise an update chained
 * to the source's last xref, as a table, stream or both (hybrid). */
void spe_finish(writer* w, file* f) {
  size_t offset = position(w);
  bool hybrid = f->xref_streams && spe_get(f->trailer, "XRefStm") != nullptr;
  size_t hybrid_offset = offset;

  if (f->xref_streams) spe_begin(w, spe_reserve(w), 0);

  if (w->count > SIZE_MAX / sizeof(update)) {
    spe_stop(w->j, SNR_ERR_LIMIT, "xref allocation limit");
    return;
  }

  update* list = spe_take(w->j, w->count * sizeof *list);

  if (!list) return;

  size_t i = 0;

  for (update* u = w->updates; u; u = u->next) list[i++] = *u;

  qsort(list, w->count, sizeof *list, update_order);

  if (!f->last) {
    /* A fresh file has no preceding xref to supply missing rows. Include
     * free entries for holes left by packed/xref objects or source gaps. */
    spe_format(w, "xref\n0 %zu\n0000000000 65535 f \n", w->next_number);
    i = 0;

    for (size_t id = 1; id < w->next_number && spe_tick(w->j); id++) {
      if (i < w->count && list[i].id == id) {
        if (list[i].offset > 9999999999ULL) {
          spe_stop(w->j, SNR_ERR_LIMIT, "classic xref offset limit");
          return;
        }

        spe_format(w, "%010zu %05u n \n", list[i].offset, list[i].gen);
        i++;
      } else

        spe_text(w, "0000000000 65535 f \n");
    }

    spe_format(w, "trailer\n<< /Size %zu\n", w->next_number);
    trailer_fields(w, f->trailer);
    spe_format(w, ">>\nstartxref\n%zu\n%%%%EOF\n", offset);
    return;
  }

  if (f->xref_streams) {
    if (w->count > SIZE_MAX / 11) {
      spe_stop(w->j, SNR_ERR_LIMIT, "xref stream length");
      return;
    }

    spe_format(w, "<< /Type /XRef /Size %zu ", w->next_number);

    if (!hybrid) spe_format(w, "/Prev %zu ", f->last);

    spe_text(w, "/W [1 8 2] /Index [");

    for (i = 0; i < w->count; i++) spe_format(w, "%u 1 ", list[i].id);

    spe_format(w, "] /Length %zu\n", w->count * 11);
    trailer_fields(w, f->trailer);

    spe_text(w, ">>\nstream\n");

    for (i = 0; i < w->count; i++) {
      uint8_t row[11] = {1};
      uint64_t at = list[i].offset;

      for (unsigned k = 0; k < 8; k++) row[8 - k] = (uint8_t)(at >> (k * 8));

      row[9] = (uint8_t)(list[i].gen >> 8);
      row[10] = (uint8_t)list[i].gen;
      spe_put(w, row, sizeof row);
    }

    spe_text(w, "\nendstream");
    spe_end(w);

    if (!hybrid) {
      spe_format(w, "startxref\n%zu\n%%%%EOF\n", offset);
      return;
    }

    offset = position(w);
  }

  spe_text(w, "xref\n");

  for (i = 0; i < w->count; i++) {
    if (list[i].offset > 9999999999ULL) {
      spe_stop(w->j, SNR_ERR_LIMIT, "classic xref offset limit");
      return;
    }

    spe_format(w, "%u 1\n%010zu %05u n \n", list[i].id, list[i].offset,
               list[i].gen);
  }

  spe_format(w, "trailer\n<< /Size %zu /Prev %zu\n", w->next_number, f->last);

  if (hybrid) spe_format(w, "/XRefStm %zu\n", hybrid_offset);

  trailer_fields(w, f->trailer);
  spe_format(w, ">>\nstartxref\n%zu\n%%%%EOF\n", offset);
}

/* Writes the file header: the source's own version line when it has a
 * valid one, else %PDF-1.7, then the binary marker line. */
void spe_header(writer* w, const uint8_t* source, size_t size) {
  size_t end = 5, major = 0, minor = 0;

  while (end < size && end < 16 && source[end] >= '0' && source[end] <= '9')
    end++, major++;

  if (end < size && source[end] == '.')
    for (end++;

         end < size && end < 16 && source[end] >= '0' && source[end] <= '9';
         end++)
      minor++;

  bool valid = major && minor && end < size &&
               (source[end] == '\r' || source[end] == '\n');

  if (valid)
    spe_put(w, source, end);
  else
    spe_text(w, "%PDF-1.7");

  spe_text(w, "\n%\342\343\317\323\n");
}

/* Moves the output, chunks first, into one exactly sized buffer, freeing
 * each chunk as it is copied; with an output, hands it the rest instead. */
void spe_assemble(writer* w, snr_buffer* out) {
  if (w->output) {
    drain(w);
    return;
  }

  size_t size = position(w);
  uint8_t* bytes = malloc(size);

  if (!bytes) {
    spe_stop(w->j, SNR_ERR_OUT_OF_MEMORY, "output allocation failed");
    return;
  }

  size_t at = 0;

  for (chunk* c = w->chunks; c;) {
    chunk* next = c->next;
    memcpy(bytes + at, c->bytes, c->size);
    at += c->size;
    spe_chunk_free(c);
    c = next;
  }

  w->chunks = w->last_chunk = nullptr;
  memcpy(bytes + at, w->data.bytes, w->data.size);
  free(w->data.bytes);
  w->data = (snr_buffer){0};
  w->capacity = w->flushed = 0;
  *out = (snr_buffer){bytes, size};
}

/* Reserves new numbers for the objects reachable from n that have none, and
 * pushes them on stack. */
static bool reach(writer* w, file* f, node* n, entry** stack, size_t* top) {
  if (!n || !spe_tick(f->j)) return f->j->status == SNR_OK;

  if (n->type == REF) {
    entry* e = spe_lookup(f, n->number);

    /* A reference to nothing, such as an object Quartz reserves as a live
     * row at offset zero and never writes, fails when written. */
    if (e && e->live && !spe_absent(e) && e->generation == n->generation &&
        !e->mapped) {
      e->mapped = spe_reserve(w);
      stack[(*top)++] = e;
    }

    return true;
  }

  if (n->type == ARRAY || n->type == DICT)
    for (node* c = n->child; c; c = c->next)
      if (!reach(w, f, c, stack, top)) return false;

  return true;
}

/* Marks share() leaves on an import's objects. */
enum { SHARE_OPEN = 1, SHARE_DONE = 2, SHARE_ABLE = 4, SHARE_OWN = 8 };

/* share()'s marks and digests, by entry index of the imported file. */
typedef struct {
  /* Per-entry marks (SHARE_*). */
  uint8_t* marks;
  /* Per-entry digests. */
  digest* sums;
} sharing;

/* Pushes on todo, grown as needed, each object n refers to that share() has
 * not yet opened. */
static bool push_refs(file* f, node* n, const uint8_t* marks, entry*** todo,
                      size_t* top, size_t* room) {
  if (!n || !spe_tick(f->j)) return f->j->status == SNR_OK;

  if (n->type == REF) {
    entry* e = spe_lookup(f, n->number);

    if (!e || !e->live || spe_absent(e) || e->generation != n->generation ||
        marks[e - f->entries] & (SHARE_OPEN | SHARE_DONE))
      return true;

    if (*top == *room) {
      size_t grown = *room ? *room * 2 : 256;
      entry** more = spe_take(f->j, grown * sizeof *more);

      if (!more) return false;
      if (*top) memcpy(more, *todo, *top * sizeof *more);

      *todo = more;
      *room = grown;
    }

    (*todo)[(*top)++] = e;
    return true;
  }

  if (n->type == ARRAY || n->type == DICT)
    for (node* c = n->child; c; c = c->next)
      if (!push_refs(f, c, marks, todo, top, room)) return false;

  return true;
}

/* Adds name token n, its #xx escapes decoded, to h. */
static void absorb_name(digester* h, const node* n) {
  size_t length = 0;

  for (size_t i = 1; i < n->length; i++, length++)
    if (n->raw[i] == '#') i += 2;

  absorb_size(h, length);

  for (size_t i = 1; i < n->length; i++) {
    uint8_t c = n->raw[i];

    if (c == '#') {
      c = (uint8_t)(spe_hex(n->raw[i + 1]) * 16 + spe_hex(n->raw[i + 2]));
      i += 2;
    }

    absorb(h, &c, 1);
  }
}

/* Adds n's canonical form to h: its kind, a dictionary's keys decoded and in
 * order, a reference as the digest of the object referred to. False, the job
 * still fine, when n refers to an object that cannot be shared. */
static bool canonical(file* f, const sharing* s, digester* h, node* n,
                      unsigned depth) {
  if (!spe_tick(f->j) || depth >= 64) return false;

  uint8_t tag = (uint8_t)n->type;
  absorb(h, &tag, 1);

  if (n->type == REF) {
    entry* e = spe_lookup(f, n->number);

    if (!e || e->generation != n->generation ||
        !(s->marks[e - f->entries] & SHARE_ABLE))
      return false;

    absorb(h, s->sums[e - f->entries].bytes, sizeof(digest));
    return true;
  }

  if (n->type == NAME) {
    absorb_name(h, n);
    return true;
  }

  if (n->type == SCALAR) {
    absorb_size(h, n->length);
    absorb(h, n->raw, n->length);
    return true;
  }

  size_t count = 0;

  for (node* c = n->child; c; c = c->next) count++;

  absorb_size(h, count);

  if (n->type == ARRAY) {
    for (node* c = n->child; c; c = c->next)
      if (!canonical(f, s, h, c, depth + 1)) return false;

    return true;
  }

  node *few[16], **keys = few;
  count /= 2;

  if (count > 16) {
    /* Sorting costs work as unique_keys() charges it. */
    size_t bits = 0;

    for (size_t k = count; k; k >>= 1) bits++;

    if (!spe_charge(f->j, count * bits) ||
        !(keys = spe_take(f->j, count * sizeof *keys)))
      return false;
  }

  size_t at = 0;

  for (node* k = n->child; k; k = k->next->next) keys[at++] = k;

  qsort(keys, count, sizeof *keys, spe_key_order);

  for (size_t i = 0; i < count; i++) {
    absorb_name(h, keys[i]);

    if (!canonical(f, s, h, keys[i]->next, depth + 1)) return false;
  }

  return true;
}

/* Objects whose identity matters, never shared: the document's structure,
 * its pages, annotations and optional content. */
static bool distinct(node* n) {
  static const char* const kinds[] = {
      "Catalog", "Pages", "Page",           "Annot",      "OCG",
      "OCMD",    "Sig",   "StructTreeRoot", "StructElem", "Outlines"};
  node* type = spe_get(n, "Type");

  for (size_t i = 0; i < sizeof kinds / sizeof *kinds; i++)
    if (spe_named(type, kinds[i])) return true;

  return spe_get(n, "Subtype") &&
         spe_get(n, "Rect"); /* An annotation untyped. */
}

/* The digest of imported object e: its canonical form, then its stream's
 * bytes as stored. False, the job still fine, when e cannot be shared. */
static bool object_digest(file* f, const sharing* s, entry* e, digest* out) {
  digester h;
  spe_sha256_init(&h);
  absorb(&h, e->stream ? "S" : "O", 1);

  if (!canonical(f, s, &h, e->object, 0)) return false;

  if (e->stream) {
    if (!spe_charge(f->j, e->stream_size / 4096)) return false;

    absorb_size(&h, e->stream_size);
    absorb(&h, e->stream, e->stream_size);
  }

  *out = spe_sha256_final(&h);
  return true;
}

/* Ahead of an import into a writer keeping a ledger: digests every object the
 * roots reach, those it refers to first, and gives each the ledger has seen
 * the number recorded there, so that the import refers to it instead of
 * writing it again, nor what only it refers to. An object is shared when it
 * is neither a page's content nor of distinct identity, takes no part in a
 * reference cycle, and refers only to objects themselves shared. */
static bool share(writer* w, file* f, node* const* roots, size_t count,
                  sharing* s) {
  job* j = f->j;
  s->marks = spe_take(j, f->count);
  s->sums = spe_take(j, f->count * sizeof *s->sums);

  if (!s->marks || !s->sums) return false;

  for (page* p = f->pages; p; p = p->next) {
    node* c = spe_get(p->object->object, "Contents");
    entry* e = c && c->type == REF ? spe_lookup(f, c->number) : nullptr;

    if (e) s->marks[e - f->entries] |= SHARE_OWN;
    if (e && e->object) c = e->object;

    for (node* k = c && c->type == ARRAY ? c->child : nullptr; k; k = k->next)
      if (k->type == REF && (e = spe_lookup(f, k->number)))
        s->marks[e - f->entries] |= SHARE_OWN;
  }

  entry** todo = nullptr;
  size_t top = 0, room = 0;

  for (size_t i = 0; i < count; i++)
    if (!push_refs(f, roots[i], s->marks, &todo, &top, &room)) return false;

  while (top && j->status == SNR_OK) {
    entry* e = todo[top - 1];
    size_t at = (size_t)(e - f->entries);

    if (!(s->marks[at] & (SHARE_OPEN | SHARE_DONE))) {
      s->marks[at] |= SHARE_OPEN;
      node* n = spe_object(f, e, 0);

      if (!n || !push_refs(f, n, s->marks, &todo, &top, &room)) return false;

      continue;
    }

    top--;

    if (s->marks[at] & SHARE_DONE) continue;

    /* Every object e refers to is done, or open: a cycle through e. */
    s->marks[at] = (uint8_t)((s->marks[at] & ~SHARE_OPEN) | SHARE_DONE);

    if (s->marks[at] & SHARE_OWN || distinct(e->object) ||
        !object_digest(f, s, e, &s->sums[at]))
      continue;

    s->marks[at] |= SHARE_ABLE;
    uint32_t number = ledger_find(w->shared, s->sums[at]);

    if (number) e->mapped = number;
  }

  return j->status == SNR_OK;
}

/* Numbers and writes the objects the roots refer to and those they refer to
 * in turn: what a form or page imported from f draws with, without the
 * file's catalog, page tree or document information. Objects numbered
 * before the call (the page, its tree) are referred to, not written; with a
 * ledger, so are those an earlier import wrote, and the objects written are
 * recorded in it. */
static bool import_reachable(writer* w, file* f, node* const* roots,
                             size_t count) {
  sharing s = {0};

  if (w->shared && !share(w, f, roots, count, &s)) return false;

  entry** stack = spe_take(f->j, (f->count + 1) * sizeof *stack);

  if (!stack) return false;

  size_t top = 0, written = 0;

  for (size_t i = 0; i < count; i++)
    if (!reach(w, f, roots[i], stack, &top)) return false;

  entry** order = spe_take(f->j, (f->count + 1) * sizeof *order);

  if (!order) return false;

  while (top) {
    entry* e = stack[--top];
    order[written++] = e;
    node* n = spe_object(f, e, 0);

    if (!n || !reach(w, f, n, stack, &top)) return false;
  }

  for (size_t i = 0; i < written && w->j->status == SNR_OK; i++) {
    entry* e = order[i];
    spe_begin(w, e->mapped, 0);
    spe_value(w, f, e->object, 0);

    if (e->stream) {
      spe_text(w, "\nstream\n");
      spe_put(w, e->stream, e->stream_size);
      spe_text(w, "\nendstream");
    }

    spe_end(w);
  }

  for (size_t i = 0; s.marks && i < written && w->j->status == SNR_OK; i++) {
    size_t at = (size_t)(order[i] - f->entries);

    if (s.marks[at] & SHARE_ABLE)
      ledger_add(w->shared, s.sums[at], order[i]->mapped);
  }

  return w->j->status == SNR_OK && f->j->status == SNR_OK;
}

/* The values of dictionary d other than its key `except`, as roots. */
static size_t dict_values(node* d, const char* except, node** out,
                          size_t room) {
  size_t n = 0;

  for (node* k = d && d->type == DICT ? d->child : nullptr; k && n < room;
       k = k->next->next)
    if (!spe_named(k, except)) out[n++] = k->next;

  return n;
}
