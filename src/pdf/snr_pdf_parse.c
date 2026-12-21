/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

#include <limits.h>
#include <zlib.h>

#include "snr_pdf_internal.h"

/* Records the first failure and its reason; later failures are ignored. */
void spe_stop(job* j, snr_status s, const char* why) {
  if (j->status == SNR_OK) {
    j->status = s;
    j->reason = why;
  }
}

/* Charges one unit of work and polls cancellation. Returns false once the
 * job has failed. */
bool spe_tick(job* j) {
  if (j->status != SNR_OK) return false;

  if (j->cancel && j->cancel(j->context))
    spe_stop(j, SNR_ERR_CANCELLED, "PDF update cancelled");

  if (j->limits.remaining) {
    if (!*j->limits.remaining)
      spe_stop(j, SNR_ERR_LIMIT, "document work limit");
    else
      --*j->limits.remaining;
  }

  if (j->work >= j->limits.maximum_elements)
    spe_stop(j, SNR_ERR_LIMIT, "PDF work limit");
  else
    j->work++;

  j->interrupted = j->status != SNR_OK;
  return j->status == SNR_OK;
}

/* Zeroed arena allocation charged to the scratch budget; freed by
 * spe_release(). Returns null, failing the job, when over budget or out of
 * memory. */
void* spe_take(job* j, size_t n) {
  if (j->status != SNR_OK) return nullptr;

  if (n > SIZE_MAX - sizeof(mem) ||
      n + sizeof(mem) > j->limits.maximum_plan_bytes - j->allocated) {
    spe_stop(j, SNR_ERR_LIMIT, "PDF scratch limit");
    return nullptr;
  }

  mem* m = calloc(1, sizeof *m + n);

  if (!m) {
    spe_stop(j, SNR_ERR_OUT_OF_MEMORY, "PDF allocation failed");
    return nullptr;
  }

  m->next = j->memory;
  j->memory = m;
  j->allocated += sizeof *m + n;
  return m + 1;
}

/* PDF whitespace, which includes NUL. */
static bool space(uint8_t c) {
  return c == 0 || c == 9 || c == 10 || c == 12 || c == 13 || c == 32;
}

/* True for whitespace and the PDF delimiter characters. */
static bool delim(uint8_t c) {
  return space(c) || strchr("()<>[]{}/%", c) != nullptr;
}

/* Skips whitespace and % comments. */
void spe_ws(scan* s) {
  while (s->pos < s->size) {
    uint8_t c = s->data[s->pos];

    if (space(c))
      s->pos++;
    else if (c == '%') {
      while (s->pos < s->size && s->data[s->pos] != '\n' &&
             s->data[s->pos] != '\r')
        s->pos++;

    } else

      break;
  }
}

/* Consumes w if it is the next complete token. */
bool spe_word(scan* s, const char* w) {
  spe_ws(s);
  size_t n = strlen(w);

  if (n > s->size - s->pos || memcmp(s->data + s->pos, w, n) ||
      (s->pos + n < s->size && !delim(s->data[s->pos + n])))
    return false;

  s->pos += n;
  return true;
}

/* Reads an unsigned decimal token without sign. On overflow or a
 * non-delimited token, only leading whitespace is consumed. */
bool spe_integer(scan* s, uint64_t* v) {
  spe_ws(s);
  size_t p = s->pos;
  uint64_t n = 0;

  while (p < s->size && s->data[p] >= '0' && s->data[p] <= '9') {
    unsigned d = (unsigned)(s->data[p++] - '0');

    if (n > (UINT64_MAX - d) / 10) return false;

    n = n * 10 + d;
  }

  if (p == s->pos || (p < s->size && !delim(s->data[p]))) return false;

  s->pos = p;
  *v = n;
  return true;
}

/* A small offset error is recoverable only when a nearby complete header
 * identifies the expected object. The window cannot turn into a rebuild. */
bool spe_header_near(scan* s, uint64_t number, uint64_t generation, bool xref) {
  size_t original = s->pos;

  for (size_t distance = 0; distance <= 32; distance++) {
    for (unsigned side = 0; side < (distance ? 2u : 1u); side++) {
      if (!spe_tick(s->j)) return false;
      if ((!side && distance > original) ||
          (side && distance >= s->size - original))
        continue;

      size_t at = side ? original + distance : original - distance;

      if (at >= s->size || (at && !delim(s->data[at - 1]))) continue;

      scan probe = *s;
      probe.pos = at;

      if (xref && spe_word(&probe, "xref")) {
        s->pos = at;
        return true;
      }

      probe.pos = at;
      uint64_t id, gen;

      if (spe_integer(&probe, &id) && spe_integer(&probe, &gen) &&
          spe_word(&probe, "obj") &&
          (xref ? id && id <= UINT32_MAX && gen <= 65535
                : id == number && gen == generation)) {
        s->pos = xref ? at : probe.pos;
        return true;
      }
    }
  }

  return false;
}

/* Value of a hexadecimal digit, or -1. */
int spe_hex(uint8_t c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;

  return -1;
}

/* True if n is a name token equal to name after decoding #xx escapes. */
bool spe_named(const node* n, const char* name) {
  if (!n || n->type != NAME) return false;

  size_t k = 0;

  for (size_t i = 1; i < n->length; i++) {
    uint8_t c = n->raw[i];

    if (c == '#') {
      if (i + 2 >= n->length) return false;

      int a = spe_hex(n->raw[++i]), b = spe_hex(n->raw[++i]);

      if (a < 0 || b < 0) return false;

      c = (uint8_t)(a * 16 + b);
    }

    if (!name[k] || c != (uint8_t)name[k++]) return false;
  }

  return name[k] == 0;
}

/* Orders two validated name tokens by their bytes after decoding #xx
 * escapes; 0 when they name the same thing. */
static int name_order(const node* a, const node* b) {
  size_t i = 1, k = 1;

  while (i < a->length && k < b->length) {
    unsigned x = a->raw[i++], y = b->raw[k++];

    if (x == '#') {
      x = (unsigned)(spe_hex(a->raw[i]) * 16 + spe_hex(a->raw[i + 1]));
      i += 2;
    }

    if (y == '#') {
      y = (unsigned)(spe_hex(b->raw[k]) * 16 + spe_hex(b->raw[k + 1]));
      k += 2;
    }

    if (x != y) return x < y ? -1 : 1;
  }

  return (i < a->length) - (k < b->length);
}

/* Compares two validated name tokens after decoding #xx escapes. */
bool spe_same_name(const node* a, const node* b) { return !name_order(a, b); }

/* Unresolved value of key in dictionary d; null if absent or d is not a
 * dictionary. */
node* spe_get(node* d, const char* key) {
  if (!d || d->type != DICT) return nullptr;

  for (node* n = d->child; n && n->next; n = n->next->next)
    if (spe_named(n, key)) return n->next;

  return nullptr;
}

/* Charges n units of work at once, as n ticks would. */
bool spe_charge(job* j, size_t n) {
  if (!spe_tick(j)) return false;

  if (n > j->limits.maximum_elements - j->work) {
    spe_stop(j, SNR_ERR_LIMIT, "PDF work limit");
    j->interrupted = true;
    return false;
  }

  if (j->limits.remaining) {
    if (n > *j->limits.remaining) {
      spe_stop(j, SNR_ERR_LIMIT, "document work limit");
      j->interrupted = true;
      return false;
    }

    *j->limits.remaining -= n;
  }

  j->work += n;
  return true;
}

/* qsort order of dictionary keys by decoded name. */
int spe_key_order(const void* a, const void* b) {
  return name_order(*(const node* const*)a, *(const node* const*)b);
}

/* False when dictionary d, of count keys, names a key twice (the job still
 * fine) or the check fails the job. A small dictionary is checked pair by
 * pair; a larger one sorted, so that its work grows as n log n rather than
 * n², and a page's resources naming each of its thousands of images once
 * stay well inside the work budget. */
static bool unique_keys(job* j, node* d, size_t count) {
  if (count <= 16) {
    for (node* k = d->child; k; k = k->next->next)
      for (node* other = k->next->next; other; other = other->next->next) {
        if (!spe_tick(j)) return false;
        if (spe_same_name(k, other)) return false;
      }

    return true;
  }

  size_t bytes = count * sizeof(node*), depth = 0;

  for (size_t n = count; n; n >>= 1) depth++;

  if (count > SIZE_MAX / sizeof(node*) / 2 ||
      bytes > j->limits.maximum_plan_bytes - j->allocated) {
    spe_stop(j, SNR_ERR_LIMIT, "PDF scratch limit");
    return false;
  }

  if (!spe_charge(j, count * depth)) return false;

  node** keys = malloc(bytes);

  if (!keys) {
    spe_stop(j, SNR_ERR_OUT_OF_MEMORY, "PDF allocation failed");
    return false;
  }

  size_t n = 0;

  for (node* k = d->child; k; k = k->next->next) keys[n++] = k;

  qsort(keys, n, sizeof *keys, spe_key_order);
  bool unique = true;

  for (size_t i = 1; i < n && unique; i++)
    unique = name_order(keys[i - 1], keys[i]) != 0;

  free(keys);
  return unique;
}

/* Parses one direct object into arena nodes. Strings, numbers and keywords
 * stay raw scalars; "n g R" becomes a reference. Rejects duplicate
 * dictionary keys, malformed tokens and nesting of 64 levels. */
node* spe_parse(scan* s, unsigned depth) {
  if (!spe_tick(s->j)) return nullptr;

  if (depth >= 64) {
    spe_stop(s->j, SNR_ERR_LIMIT, "PDF object nesting limit");
    return nullptr;
  }

  spe_ws(s);

  if (s->pos >= s->size) goto bad;

  node* n = spe_take(s->j, sizeof *n);

  if (!n) return nullptr;

  size_t start = s->pos;
  uint8_t c = s->data[s->pos++];
  n->raw = s->data + start;

  if (c == '[' || (c == '<' && s->pos < s->size && s->data[s->pos] == '<')) {
    n->type = c == '[' ? ARRAY : DICT;

    if (n->type == DICT) s->pos++;

    node** tail = &n->child;
    size_t count = 0;

    while (s->j->status == SNR_OK) {
      spe_ws(s);

      if (s->pos >= s->size) goto bad;

      if (n->type == ARRAY && s->data[s->pos] == ']') {
        s->pos++;
        break;
      }

      if (n->type == DICT && s->size - s->pos >= 2 && s->data[s->pos] == '>' &&
          s->data[s->pos + 1] == '>') {
        if (count % 2) goto bad;

        s->pos += 2;

        if (!unique_keys(s->j, n, count / 2)) {
          if (s->j->status != SNR_OK) return nullptr;

          goto bad;
        }

        break;
      }

      node* v = spe_parse(s, depth + 1);

      if (!v) return nullptr;

      if (n->type == DICT && count % 2 == 0 && v->type != NAME) goto bad;

      *tail = v;
      tail = &v->next;
      count++;
    }

  } else if (c == '(') {
    unsigned nesting = 1;

    while (s->pos < s->size && nesting) {
      c = s->data[s->pos++];

      if (c == '\\') {
        if (s->pos == s->size) goto bad;

        s->pos++;
      } else if (c == '(') {
        if (nesting >= 64) goto bad;

        nesting++;
      } else if (c == ')')
        nesting--;
    }

    if (nesting) goto bad;

  } else if (c == '<') {
    while (s->pos < s->size && s->data[s->pos] != '>') {
      c = s->data[s->pos++];

      if (!space(c) && spe_hex(c) < 0) goto bad;
    }

    if (s->pos == s->size) goto bad;

    s->pos++;
  } else {
    if (c == '/')
      n->type = NAME;
    else if (delim(c))
      goto bad;

    while (s->pos < s->size && !delim(s->data[s->pos])) s->pos++;

    if (n->type == NAME) {
      for (size_t i = start + 1; i < s->pos; i++)
        if (s->data[i] == '#') {
          if (s->pos - i < 3 || spe_hex(s->data[i + 1]) < 0 ||
              spe_hex(s->data[i + 2]) < 0)
            goto bad;

          i += 2;
        }

    } else {
      size_t end = s->pos;
      scan t = *s;
      t.pos = start;
      uint64_t a, b;

      if (spe_integer(&t, &a) && spe_integer(&t, &b) && spe_word(&t, "R")) {
        if (a > UINT32_MAX || b > 65535) goto bad;

        n->type = REF;
        n->number = (uint32_t)a;
        n->generation = (uint32_t)b;
        s->pos = t.pos;
      } else {
        bool valid = (end - start == 4 && !memcmp(n->raw, "null", 4)) ||
                     (end - start == 4 && !memcmp(n->raw, "true", 4)) ||
                     (end - start == 5 && !memcmp(n->raw, "false", 5));
        size_t i = start;
        bool digits = false, dot = false;

        if (s->data[i] == '+' || s->data[i] == '-') i++;

        for (; i < end; i++) {
          uint8_t b0 = s->data[i];

          if (b0 >= '0' && b0 <= '9')
            digits = true;
          else if (b0 == '.' && !dot)
            dot = true;
          else {
            digits = false;
            break;
          }
        }

        if (!valid && !digits) goto bad;
      }
    }
  }

  n->length = s->pos - start;
  return n;

bad:
  spe_stop(s->j, SNR_ERR_INVALID_ARGUMENT, "malformed PDF object");
  return nullptr;
}

/* PDF integers may carry an explicit plus sign. */
bool spe_uint_value(node* n, uint64_t* out) {
  if (!n || n->type != SCALAR) return false;

  scan s = {.data = n->raw,
            .size = n->length,
            .pos = n->length > 1 && n->raw[0] == '+'};
  return spe_integer(&s, out) && s.pos == s.size;
}

/* zlib state is heap memory charged to the scratch budget and released by
 * inflateEnd; each block records its accounted size in front of the payload. */
typedef struct {
  /* Bytes the block was accounted for, kept in front of the payload. */
  size_t size;
  /* Forces the payload that follows to maximum alignment. */
  max_align_t align;
} zblock;

/* zlib allocator charged to the job's scratch budget. */
static voidpf pdf_zalloc(voidpf context, uInt count, uInt size) {
  job* j = context;

  if (j->status != SNR_OK) return nullptr;

  if (size && count > (SIZE_MAX - sizeof(zblock)) / size) {
    spe_stop(j, SNR_ERR_LIMIT, "zlib allocation overflow");
    return nullptr;
  }

  size_t n = (size_t)count * size + sizeof(zblock);

  if (n > j->limits.maximum_plan_bytes - j->allocated) {
    spe_stop(j, SNR_ERR_LIMIT, "PDF scratch limit");
    return nullptr;
  }

  zblock* b = calloc(1, n);

  if (!b) {
    spe_stop(j, SNR_ERR_OUT_OF_MEMORY, "zlib allocation failed");
    return nullptr;
  }

  b->size = n;
  j->allocated += n;
  return b + 1;
}

/* zlib deallocator; returns the block's size to the scratch budget. */
static void pdf_zfree(voidpf context, voidpf address) {
  job* j = context;

  if (!address) return;

  zblock* b = (zblock*)address - 1;
  j->allocated -= b->size;
  free(b);
}

/* Grows an arena block that is not yet linked into the arena list. *held is
 * the size already charged to the scratch budget. */
static bool grow_block(job* j, mem** block, size_t* held, size_t bytes) {
  size_t total = sizeof(mem) + bytes;

  if (total > *held &&
      total - *held > j->limits.maximum_plan_bytes - j->allocated) {
    spe_stop(j, SNR_ERR_LIMIT, "PDF scratch limit");
    return false;
  }

  mem* m = realloc(*block, total);

  if (!m) {
    spe_stop(j, SNR_ERR_OUT_OF_MEMORY, "PDF allocation failed");
    return false;
  }

  j->allocated = j->allocated - *held + total;
  *block = m;
  *held = total;
  return true;
}

/* Most bytes a single stream may inflate to. */
enum { DECODED_STREAM_LIMIT = 64 << 20 };

/* Decode only the filters needed by xref/object streams. Flate output is
 * inflated once into a single growing buffer, bounded per stream and by the
 * caller's per-file decoded-byte budget, then adopted by the request arena. */
bool spe_decode_stream(job* j, size_t* budget, node* dict, const uint8_t* raw,
                       size_t length, const uint8_t** out, size_t* size) {
  node* filter = spe_get(dict, "Filter");

  *out = raw;
  *size = length;
  if (!filter) return true;
  if (filter->type == ARRAY && filter->child && !filter->child->next)
    filter = filter->child;

  if (!spe_named(filter, "FlateDecode")) {
    spe_stop(j, SNR_ERR_UNSUPPORTED, "PDF stream filter");
    return false;
  }

  if (length > UINT_MAX) {
    spe_stop(j, SNR_ERR_LIMIT, "encoded PDF stream limit");
    return false;
  }

  z_stream codec = {.zalloc = pdf_zalloc,
                    .zfree = pdf_zfree,
                    .opaque = j,
                    .next_in = (Bytef*)(uintptr_t)raw,
                    .avail_in = (uInt)length};

  if (inflateInit(&codec) != Z_OK) {
    spe_stop(j, SNR_ERR_OUT_OF_MEMORY, "zlib initialisation failed");
    return false;
  }

  mem* block = nullptr;
  size_t held = 0, capacity = 0;
  int status = Z_OK;

  while (spe_tick(j)) {
    if (!codec.avail_out) {
      size_t next = capacity ? capacity * 2 : length < 1024 ? 1024 : length;

      if (next > DECODED_STREAM_LIMIT) next = DECODED_STREAM_LIMIT;

      if (next <= capacity) {
        spe_stop(j, SNR_ERR_LIMIT, "decoded PDF stream limit");
        break;
      }

      if (next > *budget) {
        spe_stop(j, SNR_ERR_LIMIT, "decoded PDF data budget");
        break;
      }

      if (!grow_block(j, &block, &held, next)) break;

      codec.next_out = (Bytef*)(block + 1) + capacity;
      codec.avail_out = (uInt)(next - capacity);
      capacity = next;
    }

    size_t before = (size_t)codec.total_out;
    status = inflate(&codec, Z_NO_FLUSH);

    if (!spe_charge(j, (size_t)codec.total_out - before)) break;
    if (status != Z_OK && !(status == Z_BUF_ERROR && !codec.avail_out)) break;
  }

  *budget -= (size_t)codec.total_out;
  inflateEnd(&codec);
  bool incomplete_xref = spe_named(spe_get(dict, "Type"), "XRef") &&
                         !codec.avail_in && status == Z_BUF_ERROR;

  if (j->status == SNR_OK && status != Z_STREAM_END && !incomplete_xref)
    spe_stop(j,
             status == Z_MEM_ERROR ? SNR_ERR_OUT_OF_MEMORY
                                   : SNR_ERR_INVALID_ARGUMENT,
             "invalid Flate stream");

  if (j->status != SNR_OK) {
    free(block);
    j->allocated -= held;
    return false;
  }

  block->next = j->memory;
  j->memory = block;
  *size = (size_t)codec.total_out;
  uint8_t* decoded = (uint8_t*)(block + 1);
  *out = decoded;

  node* params = spe_get(dict, "DecodeParms");

  if (params && params->type == ARRAY && params->child && !params->child->next)
    params = params->child;
  if (!params || (params->type == SCALAR && params->length == 4 &&
                  !memcmp(params->raw, "null", 4)))
    return true;
  if (params->type != DICT) goto bad;

  uint64_t predictor = 1, columns = 1, colors = 1, bits = 8;

  if ((spe_get(params, "Predictor") &&
       !spe_uint_value(spe_get(params, "Predictor"), &predictor)) ||
      (spe_get(params, "Columns") &&
       !spe_uint_value(spe_get(params, "Columns"), &columns)) ||
      (spe_get(params, "Colors") &&
       !spe_uint_value(spe_get(params, "Colors"), &colors)) ||
      (spe_get(params, "BitsPerComponent") &&
       !spe_uint_value(spe_get(params, "BitsPerComponent"), &bits)))
    goto bad;
  if (predictor == 1) return true;
  if (bits != 8 || !colors || !columns || columns > SIZE_MAX / colors) goto bad;

  size_t width = (size_t)(columns * colors);

  if (!width || width >= 64u * 1024u * 1024u) goto bad;

  if (predictor == 2) {
    if (*size % width) goto bad;

    for (size_t row = 0; row < *size; row += width) {
      if (!spe_tick(j)) return false;

      for (size_t x = (size_t)colors; x < width; x++)
        decoded[row + x] =
            (uint8_t)(decoded[row + x] + decoded[row + x - colors]);
    }

    return true;
  }

  if (predictor < 10 || predictor > 15 || *size % (width + 1)) goto bad;

  size_t rows = *size / (width + 1);

  for (size_t row = 0; row < rows; row++) {
    if (!spe_tick(j)) return false;

    unsigned row_filter = decoded[row * (width + 1)];

    if (row_filter > 4) goto bad;

    for (size_t x = 0; x < width; x++) {
      unsigned raw_value = decoded[row * (width + 1) + 1 + x];
      int left = x >= colors ? decoded[row * width + x - colors] : 0;
      int up = row ? decoded[(row - 1) * width + x] : 0;
      int corner =
          row && x >= colors ? decoded[(row - 1) * width + x - colors] : 0;
      int prediction = 0;

      if (row_filter == 1) prediction = left;
      if (row_filter == 2) prediction = up;
      if (row_filter == 3) prediction = (left + up) / 2;

      if (row_filter == 4) {
        int p = left + up - corner;
        int a = abs(p - left), b = abs(p - up), c = abs(p - corner);
        prediction = a <= b && a <= c ? left : b <= c ? up : corner;
      }

      decoded[row * width + x] = (uint8_t)(raw_value + (unsigned)prediction);
    }
  }

  *size = rows * width;
  return true;

bad:
  spe_stop(j, SNR_ERR_INVALID_ARGUMENT, "invalid PDF predictor");
  return false;
}

/* Frees every arena block owned by the job. */
void spe_release(job* j) {
  while (j->memory) {
    mem* next = j->memory->next;
    free(j->memory);
    j->memory = next;
  }
}
