/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

#include "snr_pdf_internal.h"

/* Caps on cross-reference sections and cross-reference streams followed. */
enum { MAXIMUM_REVISIONS = 256, MAXIMUM_XREF_STREAMS = 2 * MAXIMUM_REVISIONS };

/* Total bytes the cross-reference and object streams of one file may decode
 * to. */
static const size_t decoded_file_budget = (size_t)256 << 20;

/* Index entry for object id, or null when the index has none. */
entry* spe_lookup(file* f, uint32_t id) {
  size_t lo = 0, hi = f->count;

  while (lo < hi) {
    size_t m = lo + (hi - lo) / 2;

    if (f->entries[m].number < id)
      lo = m + 1;
    else
      hi = m;
  }

  return lo < f->count && f->entries[lo].number == id ? &f->entries[lo]
                                                      : nullptr;
}

/* An in-use xref row that names no object: offset 0 outside an object
 * stream. Such rows are skipped when every object is visited. */
bool spe_absent(const entry* e) {
  return e->live && !e->offset && !e->container;
}

/* Decodes an object stream and its header once per file. */
static packed* unpack(file* f, entry* container, unsigned depth) {
  if (!container || container->bad) goto bad;

  /* Cache failure pessimistically, including allocation/header failures. */
  node* d = spe_object(f, container, depth);
  container->bad = true;
  uint64_t count, first;

  if (!d || !container || container->container || container->generation ||
      !spe_named(spe_get(d, "Type"), "ObjStm") ||
      !spe_uint_value(spe_get(d, "N"), &count) ||
      !spe_uint_value(spe_get(d, "First"), &first) || !count ||
      count > f->j->limits.maximum_elements)
    goto bad;

  packed* p = spe_take(f->j, sizeof *p);

  if (!p || !spe_decode_stream(f->j, &f->decoded_budget, d, container->stream,
                               container->stream_size, &p->data, &p->size))
    return nullptr;

  /* Every header pair needs at least four bytes ("1 0 "), bounding the table.
   */
  if (first > p->size || count > (first + 1) / 4) goto bad;

  p->first = (size_t)first;
  p->count = (size_t)count;

  p->slots = spe_take(f->j, p->count * 2 * sizeof *p->slots);

  if (!p->slots) return nullptr;

  scan header = {f->j, p->data, p->first, 0};

  for (size_t i = 0; i < p->count; i++) {
    if (!spe_tick(f->j)) return nullptr;

    uint64_t id, offset;

    if (!spe_integer(&header, &id) || !spe_integer(&header, &offset) || !id ||
        id > UINT32_MAX || offset >= p->size - p->first ||
        (i && offset <= p->slots[2 * i - 1]))
      goto bad;

    p->slots[2 * i] = id;
    p->slots[2 * i + 1] = offset;
  }

  container->bad = false;
  container->packed = p;
  return p;

bad:
  spe_stop(f->j, SNR_ERR_INVALID_ARGUMENT, "invalid PDF object stream");
  return nullptr;
}

/* Parses an indirect object once and caches it on the entry, reading it
 * from the file body or its object stream. For a stream object, also
 * records the raw stream bytes. Fails on free, missing or cyclic
 * objects. */
node* spe_object(file* f, entry* e, unsigned depth) {
  if (!e || !e->live) {
    spe_stop(f->j, SNR_ERR_INVALID_ARGUMENT, "missing PDF object");
    return nullptr;
  }

  if (spe_absent(e)) {
    spe_stop(f->j, SNR_ERR_INVALID_ARGUMENT,
             "reference to an absent PDF object");
    return nullptr;
  }

  if (e->bad) {
    spe_stop(f->j, SNR_ERR_INVALID_ARGUMENT, "previously failed PDF object");
    return nullptr;
  }

  if (e->object) return e->object;

  if (e->reading || depth >= 64) {
    spe_stop(f->j, SNR_ERR_INVALID_ARGUMENT, "cyclic PDF object");
    return nullptr;
  }

  e->reading = true;

  if (e->container) {
    entry* container = spe_lookup(f, e->container);
    packed* p = container ? container->packed : nullptr;

    if (!p && !(p = unpack(f, container, depth + 1))) goto bad;
    if (e->index >= p->count || p->slots[2 * (size_t)e->index] != e->number)
      goto bad;

    uint64_t selected = p->slots[2 * (size_t)e->index + 1];
    uint64_t end = (size_t)e->index + 1 < p->count
                       ? p->slots[2 * (size_t)e->index + 3]
                       : p->size - p->first;
    scan body = {f->j, p->data + p->first + selected, (size_t)(end - selected),
                 0};

    node* n = spe_parse(&body, 0);
    spe_ws(&body);

    if (!n || body.pos != body.size) goto bad;

    e->object = n;
    e->reading = false;
    return n;
  }

  scan s = {f->j, f->bytes, f->size, e->offset};

  if (!spe_header_near(&s, e->number, e->generation, false)) goto bad;

  node* n = spe_parse(&s, 0);

  if (!n) goto bad;

  if (n->type == DICT && spe_word(&s, "stream")) {
    if (s.pos < f->size && s.data[s.pos] == '\r')
      s.pos++;
    else if (s.pos >= f->size || s.data[s.pos] != '\n')
      goto bad;
    if (s.pos < f->size && s.data[s.pos] == '\n') s.pos++;

    uint64_t length;
    node* len = spe_resolve(f, spe_get(n, "Length"), depth + 1);

    if (!spe_uint_value(len, &length) || length > f->size - s.pos) goto bad;

    e->stream = f->bytes + s.pos;
    e->stream_size = (size_t)length;
    s.pos += (size_t)length;

    if (!spe_word(&s, "endstream")) goto bad;
  }

  if (!spe_word(&s, "endobj")) goto bad;

  e->object = n;
  e->reading = false;
  return n;

bad:
  e->reading = false;
  e->bad = true;
  spe_stop(f->j, SNR_ERR_INVALID_ARGUMENT,
           "invalid PDF object or stream length");
  return nullptr;
}

/* Follows references until a direct object; other nodes pass through. */
node* spe_resolve(file* f, node* n, unsigned depth) {
  if (!n || n->type != REF) return n;

  if (depth >= 64) {
    spe_stop(f->j, SNR_ERR_LIMIT, "PDF reference depth");
    return nullptr;
  }

  entry* e = spe_lookup(f, n->number);

  if (!e || e->generation != n->generation) {
    spe_stop(f->j, SNR_ERR_INVALID_ARGUMENT,
             "PDF reference generation mismatch");
    return nullptr;
  }

  node* v = spe_object(f, e, depth);
  return v ? spe_resolve(f, v, depth + 1) : nullptr;
}

/* PDF decimal numbers, without locale-dependent conversion or exponent syntax.
 */
bool spe_decimal(node* n, double* out) {
  if (!n || n->type != SCALAR || !n->length) return false;

  size_t i = 0;
  bool negative = false, dot = false, digit = false;

  if (n->raw[i] == '+' || n->raw[i] == '-') negative = n->raw[i++] == '-';

  double value = 0, fraction = .1;

  for (; i < n->length; i++) {
    unsigned c = n->raw[i];

    if (c == '.' && !dot) {
      dot = true;
      continue;
    }

    if (c < '0' || c > '9') return false;

    digit = true;

    if (dot) {
      value += (double)(c - '0') * fraction;
      fraction *= .1;
    } else

      value = value * 10 + (double)(c - '0');
  }

  *out = negative ? -value : value;
  return digit && isfinite(value);
}

/* True if both values resolve to arrays of four equal numbers. */
bool spe_equal_boxes(file* f, node* a, node* b) {
  a = spe_resolve(f, a, 0);
  b = spe_resolve(f, b, 0);

  if (!a || !b || a->type != ARRAY || b->type != ARRAY) return false;

  a = a->child;
  b = b->child;

  for (size_t i = 0; i < 4; i++) {
    double x, y;

    if (!a || !b || !spe_decimal(spe_resolve(f, a, 0), &x) ||
        !spe_decimal(spe_resolve(f, b, 0), &y) || x != y)
      return false;

    a = a->next;
    b = b->next;
  }

  return !a && !b;
}

/* qsort order: object number, newest revision, table rows before stream
 * rows, then original row order. */
static int entry_order(const void* a, const void* b) {
  const entry *x = a, *y = b;

  if (x->number != y->number) return x->number < y->number ? -1 : 1;
  if (x->revision != y->revision) return x->revision < y->revision ? -1 : 1;
  if (x->table != y->table) return x->table ? -1 : 1;

  return (x->mapped > y->mapped) - (x->mapped < y->mapped);
}

/* Parses and decodes the cross-reference stream object at offset; cached
 * per file so both index passes share it. */
static xref_stream* load_xref_stream(file* f, size_t offset) {
  for (size_t i = 0; i < f->stream_count; i++)
    if (f->streams[i].offset == offset) return &f->streams[i];

  if (!f->streams &&
      !(f->streams = spe_take(f->j, MAXIMUM_XREF_STREAMS * sizeof *f->streams)))
    return nullptr;

  scan s = {f->j, f->bytes, f->size, offset};
  uint64_t number, gen, length, size;

  if (f->stream_count == MAXIMUM_XREF_STREAMS || !spe_integer(&s, &number) ||
      !number || number > UINT32_MAX || !spe_integer(&s, &gen) || gen > 65535 ||
      !spe_word(&s, "obj"))
    goto bad;

  node* d = spe_parse(&s, 0);

  if (!d || d->type != DICT || !spe_named(spe_get(d, "Type"), "XRef") ||
      !spe_uint_value(spe_get(d, "Length"), &length) ||
      !spe_uint_value(spe_get(d, "Size"), &size) || !size ||
      size > UINT32_MAX || !spe_word(&s, "stream"))
    goto bad;
  if (s.pos >= s.size || (s.data[s.pos] != '\r' && s.data[s.pos] != '\n'))
    goto bad;
  if (s.data[s.pos] == '\r') s.pos++;
  if (s.pos < s.size && s.data[s.pos] == '\n') s.pos++;
  if (length > s.size - s.pos) goto bad;

  xref_stream x = {.offset = offset, .dict = d};

  if (!spe_decode_stream(f->j, &f->decoded_budget, d, s.data + s.pos,
                         (size_t)length, &x.data, &x.size))
    return nullptr;

  s.pos += (size_t)length;

  if (!spe_word(&s, "endstream") || !spe_word(&s, "endobj")) goto bad;

  f->streams[f->stream_count] = x;
  return &f->streams[f->stream_count++];

bad:
  spe_stop(f->j, SNR_ERR_INVALID_ARGUMENT,
           "invalid PDF cross-reference stream");
  return nullptr;
}

/* Counts the rows of the xref stream at offset, also storing them when
 * fill is set. Returns the stream dictionary, which acts as the trailer. */
static node* stream_section(file* f, size_t offset, bool fill, size_t* used,
                            size_t revision) {
  xref_stream* x = load_xref_stream(f, offset);

  if (!x) return nullptr;

  node* d = x->dict;
  const uint8_t* data = x->data;
  size_t count = x->size;

  uint64_t size;

  if (!spe_uint_value(spe_get(d, "Size"), &size)) goto bad;

  node* w = spe_get(d, "W");

  if (!w || w->type != ARRAY) goto bad;

  uint64_t widths[3];
  node* v = w->child;

  for (unsigned i = 0; i < 3; i++) {
    if (!v || !spe_uint_value(v, &widths[i]) || widths[i] > 8) goto bad;

    v = v->next;
  }

  size_t stride = (size_t)(widths[0] + widths[1] + widths[2]);

  if (v || !stride) goto bad;

  node* index = spe_get(d, "Index");

  if (index && (index->type != ARRAY || !index->child)) goto bad;

  node* range = index ? index->child : nullptr;
  size_t cursor = 0;

  do {
    uint64_t first = 0, n = size;

    if (range) {
      if (!spe_uint_value(range, &first) || !range->next ||
          !spe_uint_value(range->next, &n))
        goto bad;

      range = range->next->next;
    }

    if (first > size || n > size - first || n > (count - cursor) / stride)
      goto bad;

    for (uint64_t i = 0; i < n; i++) {
      if (!spe_tick(f->j)) return nullptr;

      uint64_t fields[3] = {widths[0] ? 0 : 1, 0, 0};

      for (unsigned k = 0; k < 3; k++)
        for (uint64_t j = 0; j < widths[k]; j++)
          fields[k] = (fields[k] << 8) | data[cursor++];

      entry e = {.number = (uint32_t)(first + i), .revision = revision};

      if (fields[0] && !e.number) goto bad;

      if (fields[0] == 0) {
        if (fields[2] > 65535) goto bad;

      } else if (fields[0] == 1) {
        /* Offset 0 with generation 0 is an absent object, as in a table. */
        if ((!fields[1] && fields[2]) || fields[1] >= f->size ||
            fields[2] > 65535)
          goto bad;

        e.live = true;
        e.offset = (size_t)fields[1];
        e.generation = (uint32_t)fields[2];
      } else if (fields[0] == 2) {
        if (!fields[1] || fields[1] >= size || fields[2] > UINT32_MAX) goto bad;

        e.live = true;
        e.container = (uint32_t)fields[1];
        e.index = (uint32_t)fields[2];
      } else

        goto bad;

      if (*used == SIZE_MAX) goto bad;

      if (fill) {
        if (*used >= f->count) goto bad;

        f->entries[*used] = e;
      }

      (*used)++;
    }

  } while (range);

  if (cursor != count) goto bad;

  return d;

bad:
  spe_stop(f->j, SNR_ERR_INVALID_ARGUMENT,
           "invalid PDF cross-reference stream");
  return nullptr;
}

/* Build xrefs in two passes. No allocation proportional to a hostile /Size. */
static bool sections(file* f, bool fill) {
  size_t offset = f->last, used = 0, iterations = 0;
  size_t visited[MAXIMUM_REVISIONS];

  while (f->j->status == SNR_OK) {
    if (++iterations > MAXIMUM_REVISIONS) {
      spe_stop(f->j, SNR_ERR_LIMIT, "PDF revision limit");
      break;
    }

    for (size_t i = 0; i + 1 < iterations; i++)
      if (visited[i] == offset) goto bad;

    visited[iterations - 1] = offset;

    scan s = {f->j, f->bytes, f->size, offset};

    if (!spe_header_near(&s, 0, 0, true)) goto bad;

    offset = s.pos;

    if (iterations == 1) f->last = offset;

    node* d = nullptr;
    bool classic = spe_word(&s, "xref");

    if (!classic) {
      f->xref_streams = true;
      d = stream_section(f, offset, fill, &used, iterations);

      if (!d) return false;
    }

    while (classic && !spe_word(&s, "trailer")) {
      if (!spe_tick(f->j)) return false;

      uint64_t first, count;

      if (!spe_integer(&s, &first) || !spe_integer(&s, &count) ||
          first > UINT32_MAX || count > UINT32_MAX - first)
        goto bad;

      if (count > f->j->limits.maximum_elements) {
        spe_stop(f->j, SNR_ERR_LIMIT, "PDF xref entry limit");
        return false;
      }

      for (uint64_t i = 0; i < count; i++) {
        uint64_t at, gen;

        if (!spe_tick(f->j)) return false;
        if (!spe_integer(&s, &at) || !spe_integer(&s, &gen) || gen > 65535)
          goto bad;

        bool live = spe_word(&s, "n");

        if (!live && !spe_word(&s, "f")) goto bad;

        /* Quartz writes an in-use row at offset 0 for an object number it
         * never emits. The row is kept as an absent object: harmless while
         * unreferenced, an error once anything resolves it. */
        if (live && ((at == 0 && gen != 0) || at >= f->size || first + i == 0))
          goto bad;
        if (used == SIZE_MAX) goto bad;

        if (fill) {
          if (used >= f->count) goto bad;

          f->entries[used] = (entry){.number = (uint32_t)(first + i),
                                     .generation = (uint32_t)gen,
                                     .offset = (size_t)at,
                                     .live = live,
                                     .table = true,
                                     .revision = iterations};
        }

        used++;
      }
    }

    if (classic) d = spe_parse(&s, 0);
    if (!d || d->type != DICT) goto bad;

    if (spe_get(d, "Encrypt")) {
      spe_stop(f->j, SNR_ERR_UNSUPPORTED, "encrypted PDF");
      return false;
    }

    if (classic && spe_get(d, "XRefStm")) {
      f->xref_streams = true;
      uint64_t hybrid;

      if (!spe_uint_value(spe_get(d, "XRefStm"), &hybrid) || !hybrid ||
          hybrid >= f->size || hybrid == offset)
        goto bad;

      /* Companion rows share this revision; open_file prefers the table. */
      node* extra = stream_section(f, (size_t)hybrid, fill, &used, iterations);

      if (!extra) return false;

      if (spe_get(extra, "Encrypt")) {
        spe_stop(f->j, SNR_ERR_UNSUPPORTED, "encrypted PDF");
        return false;
      }
    }

    if (fill) {
      if (!f->trailer)
        f->trailer = d;
      else { /* Carry missing trailer values from earlier revisions. */

        for (node* k = d->child; k; k = k->next->next)
          if ((spe_named(k, "Root") && !spe_get(f->trailer, "Root")) ||
              (spe_named(k, "Info") && !spe_get(f->trailer, "Info")) ||
              (spe_named(k, "ID") && !spe_get(f->trailer, "ID"))) {
            node *key = spe_take(f->j, sizeof *key),
                 *value = spe_take(f->j, sizeof *value);
            if (!key || !value) return false;

            *key = *k;
            *value = *k->next;
            value->next = f->trailer->child;
            key->next = value;
            f->trailer->child = key;
          }
      }
    }

    uint64_t prev;
    node* p = spe_get(d, "Prev");

    if (!p) break;
    if (!spe_uint_value(p, &prev) || prev == 0 || prev >= f->size) goto bad;

    offset = (size_t)prev;
  }

  if (!fill) f->count = used;

  return f->j->status == SNR_OK;

bad:
  spe_stop(f->j, SNR_ERR_INVALID_ARGUMENT, "invalid PDF cross-reference table");
  return false;
}

/* Walks the page tree depth-first, appending each page with its inherited
 * Resources, MediaBox, CropBox and Rotate. Refuses cycles, bad nodes and
 * a /UserUnit other than 1. */
static bool tree(file* f, node* ref, node* resources, node* media, node* crop,
                 node* rotate, unsigned depth) {
  if (!spe_tick(f->j)) return false;
  if (depth >= 64 || !ref || ref->type != REF) goto bad;

  entry* e = spe_lookup(f, ref->number);

  if (!e || e->visited || e->generation != ref->generation) goto bad;

  e->visited = true;
  node* d = spe_object(f, e, 0);

  if (!d || d->type != DICT) goto bad;

  node* v;

  if ((v = spe_get(d, "Resources"))) resources = v;
  if ((v = spe_get(d, "MediaBox"))) media = v;
  if ((v = spe_get(d, "CropBox"))) crop = v;
  if ((v = spe_get(d, "Rotate"))) rotate = v;

  if (spe_get(d, "UserUnit")) {
    double unit;

    if (!spe_decimal(spe_resolve(f, spe_get(d, "UserUnit"), 0), &unit) ||
        unit != 1) {
      spe_stop(f->j, SNR_ERR_UNSUPPORTED, "non-unit PDF UserUnit");
      return false;
    }
  }

  if (spe_named(spe_get(d, "Type"), "Pages")) {
    node* kids = spe_resolve(f, spe_get(d, "Kids"), 0);

    if (!kids || kids->type != ARRAY) goto bad;

    for (node* k = kids->child; k; k = k->next)
      if (!tree(f, k, resources, media, crop, rotate, depth + 1)) return false;

  } else if (spe_named(spe_get(d, "Type"), "Page")) {
    if (f->page_count >= f->j->limits.maximum_draws) {
      spe_stop(f->j, SNR_ERR_LIMIT, "PDF page limit");
      return false;
    }

    page* p = spe_take(f->j, sizeof *p);

    if (!p) return false;

    *p = (page){e, resources, media, crop, rotate, nullptr};
    if (f->last_page)
      f->last_page->next = p;
    else
      f->pages = p;

    f->last_page = p;
    f->page_count++;
  } else

    goto bad;

  return true;

bad:
  spe_stop(f->j, SNR_ERR_INVALID_ARGUMENT, "invalid or cyclic PDF page tree");
  return false;
}

/* Indexes every xref revision of a PDF (newest row per object wins),
 * resolves the catalog and collects the pages. Refuses encryption and
 * catalog /Perms. Allocations live in the job's arena. */
bool spe_open_file(file* f, job* j, const uint8_t* bytes, size_t size) {
  *f = (file){.j = j,
              .bytes = bytes,
              .size = size,
              .decoded_budget = decoded_file_budget};

  if (size > j->limits.maximum_pdf_bytes) {
    spe_stop(j, SNR_ERR_LIMIT, "PDF input size limit");
    return false;
  }

  if (!bytes || size < 9 || memcmp(bytes, "%PDF-", 5)) goto bad;

  size_t at = size - 9;
  bool found = false;

  for (;;) {
    if (!memcmp(bytes + at, "startxref", 9)) {
      found = true;
      break;
    }

    if (at == 0 || size - at > 65536) break;

    at--;
  }

  if (!found) goto bad;

  scan s = {j, bytes, size, at + 9};
  uint64_t offset;

  if (!spe_integer(&s, &offset) || offset == 0 || offset >= size) goto bad;

  f->last = (size_t)offset;

  if (!sections(f, false)) return false;
  if (f->count > SIZE_MAX / sizeof(entry) || f->count > UINT32_MAX) goto bad;

  f->entries = spe_take(j, f->count * sizeof(entry));

  if (!f->entries) return false;

  if (!sections(f, true)) return false;

  for (size_t i = 0; i < f->count; i++) f->entries[i].mapped = (uint32_t)i;

  /* Rows sort by object, then newest revision, then classic table before
   * stream rows; a row repeated within one section is adjacent. */
  qsort(f->entries, f->count, sizeof(entry), entry_order);
  size_t unique = 0;

  for (size_t i = 0; i < f->count;) {
    size_t end = i + 1;

    while (end < f->count && f->entries[end].number == f->entries[i].number) {
      if (!spe_tick(j)) return false;
      if (f->entries[end].revision == f->entries[end - 1].revision &&
          f->entries[end].table == f->entries[end - 1].table)
        goto bad;

      end++;
    }

    /* Hybrid files (ISO 32000-1 7.5.8.4): the table wins; its companion
     * stream supplies an object only where the table marks it free. */
    size_t best = i;

    if (f->entries[i].table && !f->entries[i].live && i + 1 < end &&
        f->entries[i + 1].revision == f->entries[i].revision)
      best = i + 1;

    f->entries[unique] = f->entries[best];
    f->entries[unique++].mapped = 0;
    i = end;
  }

  f->count = unique;
  uint64_t declared;

  if (!spe_uint_value(spe_get(f->trailer, "Size"), &declared) ||
      declared > UINT32_MAX || !declared)
    goto bad;

  f->next_number = (size_t)declared;

  if (unique && f->entries[unique - 1].number >= f->next_number)
    f->next_number = (size_t)f->entries[unique - 1].number + 1;

  node* root = spe_get(f->trailer, "Root");
  f->root = root && root->type == REF ? spe_resolve(f, root, 0) : nullptr;

  if (!f->root || f->root->type != DICT) goto bad;

  if (spe_get(f->root, "Perms")) {
    spe_stop(
        j, SNR_ERR_UNSUPPORTED,
        "certified/rights-managed PDF requires signature permission handling");
    return false;
  }

  return tree(f, spe_get(f->root, "Pages"), nullptr, nullptr, nullptr, nullptr,
              0);

bad:
  spe_stop(j, SNR_ERR_INVALID_ARGUMENT, "invalid PDF file");
  return false;
}

/* A page's inherited MediaBox, normalised to positive size, and /Rotate
 * reduced to 0-270. False if either is malformed or not a multiple of
 * 90. */
static bool geometry(file* f, const page* p, spe_pdf_page_geometry* out) {
  *out = (spe_pdf_page_geometry){0};

  if (p->media) {
    node *box = spe_resolve(f, p->media, 0),
         *c = box && box->type == ARRAY ? box->child : nullptr;
    double v[4];

    for (size_t k = 0; k < 4; k++, c = c->next)
      if (!c || !spe_decimal(spe_resolve(f, c, 0), &v[k])) return false;

    if (c) return false;

    out->has_media = true;
    out->media = (spe_rect){fmin(v[0], v[2]), fmin(v[1], v[3]),
                            fabs(v[2] - v[0]), fabs(v[3] - v[1])};
  }

  out->crop = out->media;

  if (p->crop) {
    node* box = spe_resolve(f, p->crop, 0);
    node* c = box && box->type == ARRAY ? box->child : nullptr;
    double v[4];

    for (size_t k = 0; k < 4; k++, c = c->next)
      if (!c || !spe_decimal(spe_resolve(f, c, 0), &v[k])) return false;

    if (c) return false;

    double x = fmax(out->media.x, fmin(v[0], v[2]));
    double y = fmax(out->media.y, fmin(v[1], v[3]));
    out->crop = (spe_rect){
        x, y, fmin(out->media.x + out->media.width, fmax(v[0], v[2])) - x,
        fmin(out->media.y + out->media.height, fmax(v[1], v[3])) - y};
  }

  if (p->rotate) {
    double r;

    if (!spe_decimal(spe_resolve(f, p->rotate, 0), &r) || fabs(r) > 1e9 ||
        fmod(r, 90) != 0)
      return false;

    long quarter = (long)r % 360;
    out->rotate = (int32_t)(quarter < 0 ? quarter + 360 : quarter);
  }

  return true;
}

/* Signature diagnostics are best effort. Malformed optional objects must not
 * prevent rendering; cancellation and work exhaustion still end the job. */
static void signature_recover(job* j) {
  if (!j->interrupted) {
    j->status = SNR_OK;
    j->reason = nullptr;
  }
}

/* Follows references from n for signature counting; an unreadable object
 * gives null and clears the job's error unless it was interrupted. seen,
 * when set, marks index rows already followed. */
static node* signature_resolve(file* f, node* n, uint8_t* seen) {
  for (unsigned depth = 0; n && n->type == REF; depth++) {
    if (depth >= 64 || !spe_tick(f->j)) return nullptr;

    entry* e = spe_lookup(f, n->number);

    if (!e || !e->live || e->generation != n->generation || spe_absent(e))
      return nullptr;

    if (seen) {
      if (seen[e - f->entries]) return nullptr;

      seen[e - f->entries] = 1;
    }

    n = spe_object(f, e, 0);

    if (f->j->status != SNR_OK) {
      signature_recover(f->j);
      return nullptr;
    }
  }

  return n;
}

/* Track arrays as well as fields so shared Kids never multiply traversal. */
static void signature_fields(file* f, node* array, size_t depth, uint8_t* seen,
                             size_t* count) {
  if (!array || depth >= 64 || !spe_tick(f->j)) return;

  array = signature_resolve(f, array, seen);

  if (!array || array->type != ARRAY) return;

  for (node* c = array->child; c && spe_tick(f->j); c = c->next) {
    node* field = signature_resolve(f, c, seen);

    if (spe_named(signature_resolve(f, spe_get(field, "FT"), nullptr), "Sig"))
      (*count)++;

    signature_fields(f, spe_get(field, "Kids"), depth + 1, seen, count);
  }
}

/* Reads the geometry of every page into a new array, and counts the
 * signature fields. */
snr_status spe_pdf_pages(const uint8_t* source, size_t size,
                         const spe_limits* given, spe_pdf_page_geometry** pages,
                         size_t* count, size_t* signatures, snr_error* error) {
  if (!source || !size || !count || !pages)
    return snr_fail(error, SNR_ERR_INVALID_ARGUMENT, 0,
                    "missing PDF page input");

  job j = {.limits = given ? *given : spe_limits_default()};
  j.cancel = j.limits.cancel;
  j.context = j.limits.context;
  file f;

  spe_pdf_page_geometry* result = nullptr;

  if (spe_tick(&j) && spe_open_file(&f, &j, source, size)) {
    if (f.page_count > j.limits.maximum_plan_bytes / sizeof *result)
      spe_stop(&j, SNR_ERR_LIMIT, "PDF geometry allocation limit");
    else if (f.page_count && !(result = calloc(f.page_count, sizeof *result)))
      spe_stop(&j, SNR_ERR_OUT_OF_MEMORY, "PDF geometry allocation failed");

    size_t i = 0;

    for (page* p = f.pages; p && spe_tick(&j); p = p->next, i++) {
      spe_pdf_page_geometry g;

      if (!geometry(&f, p, &g))
        spe_stop(&j, SNR_ERR_INVALID_ARGUMENT,
                 "invalid PDF page box or rotation");
      else
        result[i] = g;
    }

    if (j.status == SNR_OK) *count = f.page_count;

    if (signatures && j.status == SNR_OK) {
      *signatures = 0;
      uint8_t* seen = spe_take(&j, f.count);

      if (seen) {
        node* form =
            signature_resolve(&f, spe_get(f.root, "AcroForm"), nullptr);
        signature_fields(&f, spe_get(form, "Fields"), 0, seen, signatures);
      } else {
        signature_recover(&j);
      }
    }
  }

  if (j.status == SNR_OK)
    *pages = result;
  else
    free(result);

  spe_release(&j);
  return j.status == SNR_OK
             ? SNR_OK
             : snr_fail(error, j.status, 0,
                        j.reason ? j.reason : "PDF inspection failed");
}
