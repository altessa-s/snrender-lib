/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

#include "snr_pdf_internal.h"

/* A source annotation chosen for a selected page. */
typedef struct {
  /* The source annotation and its copy. */
  node *original, *dict;
  /* Index row of the source annotation. */
  entry* entry;
  /* Object number the copy is written under. */
  uint32_t id;
} selected_annot;

/* A source page chosen for the output, with its copy. */
typedef struct {
  /* The source page. */
  page* original;
  /* New page dictionary. */
  node* dict;
  /* Object number the page is written under. */
  uint32_t id;
  /* Annotations kept on the page, and how many. */
  selected_annot* annots;
  /* Number of entries in annots. */
  size_t count;
} selected_page;

/* New arena node of the given kind whose raw text copies text_value. */
static node* select_token(job* j, kind type, const char* text_value) {
  node* n = spe_take(j, sizeof *n);
  size_t size = strlen(text_value);
  uint8_t* raw = spe_take(j, size);

  if (!n || !raw) return nullptr;

  memcpy(raw, text_value, size);
  *n = (node){.type = type, .raw = raw, .length = size};
  return n;
}

/* New reference node for id and generation. */
static node* select_ref(job* j, uint32_t id, uint32_t generation) {
  char raw[48];
  snprintf(raw, sizeof raw, "%u %u R", id, generation);
  node* n = select_token(j, REF, raw);

  if (n) {
    n->number = id;
    n->generation = generation;
  }

  return n;
}

/* Deep copy of a node into the arena, with its sibling link cleared. */
static node* select_clone(job* j, const node* n, unsigned depth) {
  if (!n || !spe_tick(j)) return nullptr;

  if (depth >= 64) {
    spe_stop(j, SNR_ERR_LIMIT, "page copy nesting");
    return nullptr;
  }

  node* copy = spe_take(j, sizeof *copy);

  if (!copy) return nullptr;

  *copy = *n;
  copy->child = copy->next = nullptr;
  node** tail = &copy->child;

  for (const node* c = n->child; c && j->status == SNR_OK; c = c->next) {
    *tail = select_clone(j, c, depth + 1);
    if (*tail) tail = &(*tail)->next;
  }

  return copy;
}

/* Replaces the value of key in dict, or prepends the key if absent. */
static void select_set(job* j, node* dict, const char* key, node* v) {
  if (!dict || !v || j->status != SNR_OK) return;

  for (node* k = dict->child; k; k = k->next->next)
    if (spe_named(k, key)) {
      v->next = k->next->next;
      k->next = v;
      return;
    }

  char raw[64];
  snprintf(raw, sizeof raw, "/%s", key);
  node* k = select_token(j, NAME, raw);

  if (k) {
    v->next = dict->child;
    k->next = v;
    dict->child = k;
  }
}

/* Unlinks the entry for key from dict, if present. */
static void select_remove(node* dict, const char* key) {
  if (!dict) return;

  for (node** at = &dict->child; *at; at = &(*at)->next->next)
    if (spe_named(*at, key)) {
      *at = (*at)->next->next;
      return;
    }
}

/* Array node that remembers its last child. */
typedef struct {
  /* The array. */
  node value;
  /* Last child, where the next element is linked. */
  node* tail;
} selection_array;

/* New empty array that select_append extends in constant time. */
static node* select_array(job* j) {
  selection_array* a = spe_take(j, sizeof *a);

  if (a) a->value.type = ARRAY;

  return a ? &a->value : nullptr;
}

/* Only arrays created by select_array are appended to. */
static void select_append(node* array, node* item) {
  if (!array || !item) return;

  selection_array* a = (selection_array*)array;

  if (a->tail)
    a->tail->next = item;
  else
    array->child = item;

  a->tail = item;
}

/* True if a widget dictionary also carries field keys (merged field). */
static bool select_merged(node* dict) {
  return spe_get(dict, "T") || spe_get(dict, "FT") || spe_get(dict, "V") ||
         spe_get(dict, "DV");
}

/* Page and annotation references are remapped without traversing indirect
 * objects. Self-links and popup/reply relations use the current page copy. */
static void select_refs(file* f, node* n, const selected_page* local,
                        unsigned depth) {
  if (!n || !spe_tick(f->j)) return;

  if (depth >= 64) {
    spe_stop(f->j, SNR_ERR_LIMIT, "page reference nesting");
    return;
  }

  if (n->type == REF) {
    entry* e = spe_lookup(f, n->number);

    if (!e || !e->live || e->generation != n->generation) return;

    uint32_t id = e->mapped;

    if (local) {
      if (e == local->original->object) id = local->id;

      for (size_t i = 0; i < local->count && spe_tick(f->j); i++)
        if (e == local->annots[i].entry) id = local->annots[i].id;
    }

    bool is_page = e->object && spe_named(spe_get(e->object, "Type"), "Page");

    if (id || is_page) {
      node* replacement =
          id ? select_ref(f->j, id, 0) : select_token(f->j, SCALAR, "null");

      if (replacement) {
        replacement->next = n->next;
        *n = *replacement;
      }
    }

  } else if (n->type == DICT) {
    bool widget = spe_named(spe_get(n, "Subtype"), "Widget");

    for (node* k = n->child; k && f->j->status == SNR_OK; k = k->next->next)
      if (!(widget && spe_named(k, "Parent")))
        select_refs(f, k->next, local, depth + 1);

  } else

    for (node* c = n->child; c && f->j->status == SNR_OK; c = c->next)
      select_refs(f, c, local, depth + 1);
}

/* Rebuilds a form field array for the selected pages. Widgets become their
 * page copies and merged field/widgets keep the field with per-copy kids.
 * Fields left without widgets are dropped unless no source page held
 * them. Retained fields are marked 2 in seen. */
static node* select_fields(file* f, node* array, node** widgets, uint8_t* seen,
                           const uint8_t* attached, unsigned depth) {
  array = spe_resolve(f, array, 0);

  if (!array || array->type != ARRAY || depth >= 64) {
    spe_stop(f->j, SNR_ERR_INVALID_ARGUMENT, "invalid form field tree");
    return nullptr;
  }

  node* result = select_array(f->j);

  for (node* ref = array->child; ref && spe_tick(f->j); ref = ref->next) {
    entry* e = ref->type == REF ? spe_lookup(f, ref->number) : nullptr;
    node* dict = spe_resolve(f, ref, 0);

    if (!e || !dict || dict->type != DICT || seen[e - f->entries]) {
      spe_stop(f->j, SNR_ERR_INVALID_ARGUMENT,
               "invalid or repeated form field");
      break;
    }

    size_t index = (size_t)(e - f->entries);
    seen[index] = 1;

    if (spe_named(spe_get(dict, "Subtype"), "Widget")) {
      node* copies = widgets[index];

      if (!copies || !copies->child) {
        /* Fields with no widget in any source page can carry hidden
         * values used by calculations; page removal must not drop them. */
        if (!attached[index]) {
          seen[index] = 2;
          select_append(result, select_clone(f->j, ref, 0));
        }

        continue;
      }

      if (!select_merged(dict)) {
        for (node* c = copies->child; c && spe_tick(f->j); c = c->next)
          select_append(result, select_clone(f->j, c, 0));

        seen[index] = 2;
        continue;
      }

      /* Split a merged field/widget: retain its field identity and
       * values, and give each selected page its own child widget. */
      const char* keys[] = {
          "Type",   "Subtype", "Rect", "P", "AP",           "AS", "F",    "BS",
          "Border", "MK",      "H",    "A", "StructParent", "OC", "Popup"};

      for (size_t k = 0; k < sizeof keys / sizeof *keys; k++)
        select_remove(dict, keys[k]);

      select_set(f->j, dict, "Kids", select_clone(f->j, copies, 0));
    } else if (spe_get(dict, "Kids")) {
      node* kids = select_fields(f, spe_get(dict, "Kids"), widgets, seen,
                                 attached, depth + 1);

      if (!kids || !kids->child) continue;

      select_set(f->j, dict, "Kids", kids);
    }

    seen[index] = 2;
    select_append(result, select_clone(f->j, ref, 0));
  }

  return result;
}

/* Page labels are keyed by page index. Each output page keeps the label its
 * source page showed: it starts a range copied from the source range, with
 * /St advanced to the source page's position in that range. */
typedef struct label_range {
  /* First page index of the range. */
  uint64_t key;
  /* Label dictionary starting at key. */
  node* dict;
  /* Next range, in key order. */
  struct label_range* next;
} label_range;

/* Collects every (first page index, label dictionary) pair of a page
 * label number tree into a list. */
static void select_label_ranges(file* f, node* tree, label_range** out,
                                unsigned depth) {
  tree = spe_resolve(f, tree, 0);

  if (!tree || !spe_tick(f->j)) return;

  if (depth >= 64 || tree->type != DICT) {
    spe_stop(f->j, depth >= 64 ? SNR_ERR_LIMIT : SNR_ERR_INVALID_ARGUMENT,
             "invalid page labels");
    return;
  }

  node *nums = spe_resolve(f, spe_get(tree, "Nums"), 0),
       *kids = spe_resolve(f, spe_get(tree, "Kids"), 0);
  if ((nums && nums->type != ARRAY) || (kids && kids->type != ARRAY)) {
    spe_stop(f->j, SNR_ERR_INVALID_ARGUMENT, "invalid page labels");
    return;
  }

  for (node* k = nums ? nums->child : nullptr; k && spe_tick(f->j);
       k = k->next->next) {
    uint64_t key;
    node* d = k->next ? spe_resolve(f, k->next, 0) : nullptr;
    label_range* r = d && d->type == DICT && spe_uint_value(k, &key)
                         ? spe_take(f->j, sizeof *r)
                         : nullptr;

    if (!r) {
      if (f->j->status == SNR_OK)
        spe_stop(f->j, SNR_ERR_INVALID_ARGUMENT, "invalid page labels");

      return;
    }

    *r = (label_range){key, d, *out};
    *out = r;
  }

  for (node* k = kids ? kids->child : nullptr; k && f->j->status == SNR_OK;
       k = k->next)
    select_label_ranges(f, k, out, depth + 1);
}

/* New /PageLabels number tree giving each selected page the label it had
 * in the source; null on failure. */
static node* select_labels(file* f, const size_t* indices, size_t count) {
  job* j = f->j;
  label_range* ranges = nullptr;
  select_label_ranges(f, spe_get(f->root, "PageLabels"), &ranges, 0);
  node *nums = select_array(j), *labels = spe_take(j, sizeof *labels);
  const label_range* previous = nullptr;

  for (size_t i = 0; i < count && j->status == SNR_OK && spe_tick(j); i++) {
    const label_range* best = nullptr;

    for (const label_range* r = ranges; r && spe_tick(j); r = r->next)
      if (r->key <= indices[i] && (!best || r->key > best->key)) best = r;

    if (i && best == previous && indices[i] == indices[i - 1] + 1) continue;

    previous = best;
    char raw[32];
    snprintf(raw, sizeof raw, "%zu", i);
    select_append(nums, select_token(j, SCALAR, raw));

    if (!best) {
      select_append(nums, select_token(j, DICT, ""));
      continue;
    }

    uint64_t start = 1;
    node* st = spe_resolve(f, spe_get(best->dict, "St"), 0);

    if (st && (!spe_uint_value(st, &start) || !start || start > INT32_MAX)) {
      spe_stop(j, SNR_ERR_INVALID_ARGUMENT, "invalid page label start");
      break;
    }

    if (indices[i] - best->key > INT32_MAX - start) {
      spe_stop(j, SNR_ERR_LIMIT, "page label start limit");
      break;
    }

    start += indices[i] - best->key;

    node* d = select_clone(j, best->dict, 0);
    snprintf(raw, sizeof raw, "%llu", (unsigned long long)start);
    select_set(j, d, "St", select_token(j, SCALAR, raw));
    select_append(nums, d);
  }

  if (!labels || j->status != SNR_OK) return nullptr;

  *labels = (node){.type = DICT};
  select_set(j, labels, "Nums", nums);
  return labels;
}

/* The /Annots array of source page p, resolved; null when the page has
 * none. A value that is not an array fails the job and also gives null. */
static node* annots_of(file* f, const page* p) {
  node* annots = spe_resolve(f, spe_get(p->object->object, "Annots"), 0);

  if (annots && annots->type != ARRAY) {
    spe_stop(f->j, SNR_ERR_INVALID_ARGUMENT, "invalid annotations");
    return nullptr;
  }

  return annots;
}

/* Copies the annotations of selected page p and reserves an object number
 * for each copy. A widget's copy is listed under its source row in widgets;
 * any other indirect annotation maps its source object to the first copy. */
static void collect_annots(file* f, writer* w, selected_page* p,
                           node** widgets) {
  job* j = f->j;
  node* annots = annots_of(f, p->original);

  if (j->status != SNR_OK) return;

  for (node* n = annots ? annots->child : nullptr; n && spe_tick(j);
       n = n->next)
    p->count++;

  if (p->count > SIZE_MAX / sizeof *p->annots) {
    spe_stop(j, SNR_ERR_LIMIT, "annotation count limit");
    return;
  }

  p->annots = spe_take(j, p->count * sizeof *p->annots);
  size_t k = 0;

  for (node* n = annots ? annots->child : nullptr; n && spe_tick(j);
       n = n->next, k++) {
    selected_annot* a = &p->annots[k];
    a->original = spe_resolve(f, n, 0);
    a->entry = n->type == REF ? spe_lookup(f, n->number) : nullptr;

    if (!a->original || a->original->type != DICT) {
      spe_stop(j, SNR_ERR_INVALID_ARGUMENT, "invalid annotation dictionary");
      return;
    }

    a->id = spe_reserve(w);
    a->dict = select_clone(j, a->original, 0);

    if (spe_named(spe_get(a->original, "Subtype"), "Widget")) {
      if (!a->entry) {
        spe_stop(j, SNR_ERR_INVALID_ARGUMENT, "widget must be indirect");
        return;
      }

      size_t index = (size_t)(a->entry - f->entries);

      if (!widgets[index]) widgets[index] = select_array(j);

      select_append(widgets[index], select_ref(j, a->id, 0));
    } else if (a->entry && !a->entry->mapped)
      a->entry->mapped = a->id;
  }
}

/* Builds the page dictionaries of the selection: each copy hangs under the
 * new page tree tree_id, carries its inherited attributes itself and lists
 * its copied annotations. Merged field/widget copies drop their field keys
 * and point at the source field as parent. */
static void clone_pages(file* f, selected_page* copies, size_t count,
                        uint32_t tree_id) {
  job* j = f->j;

  for (size_t i = 0; i < count && spe_tick(j); i++) {
    selected_page* p = &copies[i];
    p->dict = select_clone(j, p->original->object->object, 0);
    select_set(j, p->dict, "Parent", select_ref(j, tree_id, 0));
    const char* names[] = {"Resources", "MediaBox", "CropBox", "Rotate"};
    node* inherited[] = {p->original->resources, p->original->media,
                         p->original->crop, p->original->rotate};

    for (size_t k = 0; k < 4; k++)
      if (inherited[k])
        select_set(j, p->dict, names[k], select_clone(j, inherited[k], 0));

    node* annots = select_array(j);

    for (size_t k = 0; k < p->count && spe_tick(j); k++) {
      selected_annot* a = &p->annots[k];
      select_refs(f, a->dict, p, 0);
      select_set(j, a->dict, "P", select_ref(j, p->id, 0));

      if (spe_named(spe_get(a->original, "Subtype"), "Widget") &&
          select_merged(a->original)) {
        const char* keys[] = {"FT", "T", "TU", "TM", "Ff", "V", "DV", "Kids"};

        for (size_t q = 0; q < sizeof keys / sizeof *keys; q++)
          select_remove(a->dict, keys[q]);

        select_set(j, a->dict, "Parent",
                   select_ref(j, a->entry->number, a->entry->generation));
      }

      select_append(annots, select_ref(j, a->id, 0));
    }

    select_set(j, p->dict, "Annots", annots);
    select_refs(f, p->dict, p, 0);
  }
}

/* Writes the selection as a complete file: header, the new page tree with
 * kids, the page and annotation copies, then every other live source object
 * except object and xref streams, with signature values removed so that no
 * signature claims to cover the new bytes. Ends with a fresh xref. */
static void write_selection(writer* w, file* f, const uint8_t* source,
                            size_t size, node* kids,
                            const selected_page* copies, size_t count,
                            uint32_t tree_id) {
  job* j = f->j;

  if (j->status == SNR_OK) {
    spe_header(w, source, size);
    spe_begin(w, tree_id, 0);
    spe_format(w, "<< /Type /Pages /Count %zu /Kids ", count);
    spe_value(w, nullptr, kids, 0);
    spe_text(w, " >>");
    spe_end(w);
  }

  for (size_t i = 0; i < count && spe_tick(j); i++) {
    const selected_page* p = &copies[i];
    spe_begin(w, p->id, 0);
    spe_value(w, nullptr, p->dict, 0);
    spe_end(w);

    for (size_t k = 0; k < p->count && spe_tick(j); k++) {
      spe_begin(w, p->annots[k].id, 0);
      spe_value(w, nullptr, p->annots[k].dict, 0);
      spe_end(w);
    }
  }

  for (size_t i = 0; i < f->count && spe_tick(j); i++) {
    entry* e = &f->entries[i];

    if (!e->live || spe_absent(e)) continue;

    node* type = spe_get(e->object, "Type");

    if (e->stream && (spe_named(type, "ObjStm") || spe_named(type, "XRef")))
      continue;

    if (spe_named(spe_get(e->object, "FT"), "Sig"))
      select_remove(e->object, "V");

    if (spe_named(type, "Sig")) {
      select_remove(e->object, "ByteRange");
      select_remove(e->object, "Contents");
    }

    select_refs(f, e->object, nullptr, 0);
    spe_begin(w, e->number, e->generation);
    spe_value(w, nullptr, e->object, 0);

    if (e->stream) {
      spe_text(w, "\nstream\n");
      spe_put(w, e->stream, e->stream_size);
      spe_text(w, "\nendstream");
    }

    spe_end(w);
  }

  if (j->status == SNR_OK) {
    f->last = 0;
    f->xref_streams = false;
    spe_finish(w, f);
  }
}

/* Writes a new PDF with only the pages at indices, in order, to out. */
snr_status spe_pdf_select_pages(const uint8_t* source, size_t size,
                                const size_t* indices, size_t count,
                                const spe_limits* limits, snr_cancel_fn cancel,
                                void* context, snr_buffer* out,
                                snr_error* error) {
  if (!source || !size || !indices || !count || !out)
    return snr_fail(error, SNR_ERR_INVALID_ARGUMENT, 0,
                    "missing PDF selection input");

  job j = {.limits = limits ? *limits : spe_limits_default(),
           .cancel = cancel,
           .context = context};
  writer w = {.j = &j};
  file f;

  if (count > j.limits.maximum_draws ||
      count > SIZE_MAX / sizeof(selected_page))
    spe_stop(&j, SNR_ERR_LIMIT, "PDF selection page limit");

  if (spe_tick(&j) && spe_open_file(&f, &j, source, size)) {
    w.next_number = f.next_number;

    if (f.page_count > SIZE_MAX / sizeof(page*) ||
        f.count > SIZE_MAX / sizeof(node*))
      spe_stop(&j, SNR_ERR_LIMIT, "PDF selection object limit");

    selected_page* copies = spe_take(&j, count * sizeof *copies);
    page** pages = spe_take(&j, f.page_count * sizeof *pages);
    node** widgets = spe_take(&j, f.count * sizeof *widgets);
    uint8_t* seen = spe_take(&j, f.count);
    uint8_t* attached = spe_take(&j, f.count);
    uint32_t tree_id = spe_reserve(&w);
    node* kids = select_array(&j);

    /* Load objects before installing new references: every imported
     * object remains bounded by the same parser and work limits. */
    for (size_t i = 0; i < f.count && spe_tick(&j); i++)
      if (f.entries[i].live && !spe_absent(&f.entries[i]))
        spe_object(&f, &f.entries[i], 0);

    if (j.status == SNR_OK) {
      size_t pi = 0;

      for (page* p = f.pages; p && spe_tick(&j); p = p->next) {
        pages[pi++] = p;
        node* annots = annots_of(&f, p);

        for (node* n = annots ? annots->child : nullptr; n && spe_tick(&j);
             n = n->next) {
          entry* e = n->type == REF ? spe_lookup(&f, n->number) : nullptr;

          if (e && e->generation == n->generation) attached[e - f.entries] = 1;
        }
      }

      for (size_t i = 0; i < count && spe_tick(&j); i++) {
        if (indices[i] >= f.page_count) {
          spe_stop(&j, SNR_ERR_INVALID_ARGUMENT, "selected page out of range");
          break;
        }

        selected_page* p = &copies[i];
        p->original = pages[indices[i]];
        p->id = spe_reserve(&w);

        if (!p->original->object->mapped) p->original->object->mapped = p->id;

        select_append(kids, select_ref(&j, p->id, 0));
        collect_annots(&f, &w, p, widgets);
      }
    }

    node* form = j.status == SNR_OK
                     ? spe_resolve(&f, spe_get(f.root, "AcroForm"), 0)
                     : nullptr;

    if (form && (form->type != DICT || spe_get(form, "XFA")))
      spe_stop(&j, SNR_ERR_UNSUPPORTED,
               "page selection requires an AcroForm without XFA");

    /* Clone pages before modifying merged field dictionaries. */
    clone_pages(&f, copies, count, tree_id);

    if (form && j.status == SNR_OK) {
      node* fields = select_fields(&f, spe_get(form, "Fields"), widgets, seen,
                                   attached, 0);
      select_set(&j, form, "Fields", fields);
      node* order = spe_resolve(&f, spe_get(form, "CO"), 0);

      if (order) {
        node* retained = select_array(&j);

        if (order->type != ARRAY)
          spe_stop(&j, SNR_ERR_INVALID_ARGUMENT, "invalid calculation order");

        for (node* n = order->child; n && spe_tick(&j); n = n->next) {
          entry* e = n->type == REF ? spe_lookup(&f, n->number) : nullptr;

          if (e && seen[e - f.entries] == 2)
            select_append(retained, select_clone(&j, n, 0));
        }

        select_set(&j, form, "CO", retained);
      }
    }

    for (size_t i = 0; i < f.count && spe_tick(&j); i++)
      if (widgets[i] && !seen[i])
        spe_stop(&j, SNR_ERR_INVALID_ARGUMENT,
                 "widget missing from form field tree");

    if (spe_get(f.root, "PageLabels"))
      select_set(&j, f.root, "PageLabels", select_labels(&f, indices, count));

    select_set(&j, f.root, "Pages", select_ref(&j, tree_id, 0));
    write_selection(&w, &f, source, size, kids, copies, count, tree_id);
  }

  if (j.status == SNR_OK)
    *out = w.data;
  else
    free(w.data.bytes);

  spe_release(&j);
  return j.status == SNR_OK
             ? SNR_OK
             : snr_fail(error, j.status, 0,
                        j.reason ? j.reason : "PDF page selection failed");
}
