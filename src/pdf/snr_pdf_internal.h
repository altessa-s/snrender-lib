/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

#ifndef SNR_PDF_INTERNAL_H
#define SNR_PDF_INTERNAL_H
#include "snr_pdf_edit.h"
#include "spe_sha256.h"

/* Bounded arena; parsed scalar tokens retain their exact source spelling.
 * References are the only scalar rewritten when importing an overlay. */
typedef struct mem {
  /* Next block in the job's allocation chain. */
  struct mem* next;
} mem;

/* State of one PDF operation: limits, first failure, scratch accounting and
 * cancellation. */
typedef struct {
  /* Bounds the operation runs under. */
  spe_limits limits;
  /* First failure, SNR_OK while the job is healthy. */
  snr_status status;
  /* Static text explaining status, or null. */
  const char* reason;
  /* Scratch bytes charged so far, and work units spent so far. */
  size_t allocated, work;
  /* Set once cancellation or exhausted work ends the job; it stays fatal. */
  bool interrupted;
  /* Arena blocks, newest first. */
  mem* memory;
  /* Cancellation callback copied from the limits, or null. */
  snr_cancel_fn cancel;
  /* Argument passed to cancel. */
  void* context;
} job;

/* Parsed object kinds: plain token, name, array, dictionary, indirect
 * reference. */
typedef enum { SCALAR, NAME, ARRAY, DICT, REF } kind;

/* Parsed PDF object, linked into its parent's child list. */
typedef struct node {
  /* What the node holds. */
  kind type;
  /* Source spelling of a scalar or name, not NUL-terminated. */
  const uint8_t* raw;
  /* Length of raw in bytes. */
  size_t length;
  /* First child of an array or dictionary, and the next sibling. Dictionary
   * children alternate key and value. */
  struct node *child, *next;
  /* Object number and generation of a reference. */
  uint32_t number, generation;
} node;

/* Cursor over a byte range being tokenised. */
typedef struct {
  /* Job that is charged for the scan. */
  job* j;
  /* The bytes being read. */
  const uint8_t* data;
  /* Length of data and the current read position in it. */
  size_t size, pos;
} scan;

/* Decoded object stream with its parsed (object number, offset) header. */
typedef struct {
  /* The decoded object stream. */
  const uint8_t* data;
  /* Length of data, offset of the first object body, and number of objects. */
  size_t size, first, count;
  /* Pairs of object number and body offset, in stream order. */
  uint64_t* slots;
} packed;

/* Sorted cross-reference index: newest free entries shadow older live objects.
 * revision counts sections from the newest; table marks classic-table rows. */
typedef struct entry {
  /* Object number and generation, new number written to the output, number of
   * the containing object stream, and index within that stream. */
  uint32_t number, generation, mapped, container, index;
  /* Cross-reference section the row came from, 0 for the newest. */
  size_t revision;
  /* Byte offset of the object in the source file. */
  size_t offset;
  /* Whether the row is in use, being read now, already visited, from a classic
   * table, or found unreadable. */
  bool live, reading, visited, table, bad;
  /* Parsed object, once read. */
  node* object;
  /* Raw stream bytes of a stream object, null when there is none. */
  const uint8_t* stream;
  /* Length of stream. */
  size_t stream_size;
  /* Decoded object stream that holds this object, once opened. */
  packed* packed;
} entry;

/* One page of the page tree with its inherited attributes. */
typedef struct page {
  /* Page dictionary's index entry. */
  entry* object;
  /* Resources, MediaBox, CropBox and Rotate values, own or inherited. */
  node *resources, *media, *crop, *rotate;
  /* Next page in document order. */
  struct page* next;
} page;

/* Each cross-reference stream is decoded once and reused by both index passes.
 */
typedef struct {
  /* Offset of the stream object in the file and its size. */
  size_t offset, size;
  /* Stream dictionary. */
  node* dict;
  /* Decoded stream bytes. */
  const uint8_t* data;
} xref_stream;

/* A parsed PDF: its cross-reference index, trailer and page list. */
typedef struct {
  /* Job charged for parsing and later reads. */
  job* j;
  /* The file bytes. */
  const uint8_t* bytes;
  /* Length of bytes, offset of the newest cross-reference section, and the
   * first object number not in use. */
  size_t size, last, next_number;
  /* Whether any section is a cross-reference stream. */
  bool xref_streams;
  /* Index rows sorted by object number, and their count. */
  entry* entries;
  /* Number of rows in entries. */
  size_t count;
  /* Trailer dictionary and the catalog it names. */
  node *trailer, *root;
  /* First and last page in document order. */
  page *pages, *last_page;
  /* Number of pages. */
  size_t page_count;
  /* Remaining decoded bytes for this file. */
  size_t decoded_budget;
  /* Cross-reference streams decoded so far. */
  xref_stream* streams;
  /* Number of cached cross-reference streams. */
  size_t stream_count;
} file;

/* Cross-reference record of an object written by an update. */
typedef struct update {
  /* Object number and generation. */
  uint32_t id, gen;
  /* Byte offset of the object in the output. */
  size_t offset;
  /* Next record, in write order. */
  struct update* next;
} update;

/* Output already moved out of a chunked writer's buffer: mapped pages of
 * their own rather than heap blocks, so that releasing a chunk while the
 * output is assembled returns its memory at once. */
typedef struct chunk {
  /* Next chunk, in output order. */
  struct chunk* next;
  /* Bytes held and size of the mapping. */
  size_t size, mapped;
  /* The output bytes. */
  uint8_t bytes[];
} chunk;

/* Finished SHA-256 digest. */
typedef spe_sha256_digest digest;

/* Objects an update has imported, by digest: an object imported again,
 * identical down to the objects it refers to, is referred to rather than
 * written again. Only SHA-256 digests and object numbers are kept, in an
 * open addressing table charged to j's scratch budget: 18 MiB at most, and no
 * more than a quarter of the budget, so that the update's own records keep
 * the rest. Past MAXIMUM_SHARED entries, or once the table may not grow,
 * objects are no longer recorded, those recorded still shared. */
typedef struct {
  /* Digest of the imported object and everything it refers to. */
  digest d;
  /* Number of the object written for it, 0 for an empty slot. */
  uint32_t number;
} shared_object;

/* Table of imported objects by digest, probed linearly. */
typedef struct ledger {
  /* Job whose scratch budget the table is charged to. */
  job* j;
  /* Slot array, a power of two in size. */
  shared_object* slots;
  /* Size of slots and the number of used slots. */
  size_t capacity, count;
} ledger;

/* renumber, when set, is the file whose objects are written under new numbers
 * (its entries' mapped field), trailer values included. records, when set,
 * is the job holding the xref records instead of j. A chunked writer moves
 * each full megabytes of output aside instead of growing one buffer, so that
 * a long file never needs room for twice its size. A writer with an output
 * hands its bytes on to it instead, a chunk's worth at a time, keeping none
 * once they are written. shared, when set, is the ledger of imported objects
 * that imports refer to instead of writing them again. */
typedef struct {
  /* Job charged for the output. */
  job* j;
  /* Output bytes held in memory. */
  snr_buffer data;
  /* Allocated size of data, and the next object number to hand out. */
  size_t capacity, next_number;
  /* Cross-reference records written so far. */
  update* updates;
  /* Number of records. */
  size_t count;
  /* File whose objects are written under new numbers, or null. */
  file* renumber;
  /* Job holding the records, or null for j. */
  job* records;
  /* Whether full blocks of output are moved into chunks. */
  bool chunked;
  /* First and last chunk. */
  chunk *chunks, *last_chunk;
  /* Bytes already moved out of data into chunks or the output. */
  size_t flushed;
  /* Destination that receives the bytes as they are written, or null. */
  const snr_output* output;
  /* Ledger of imported objects that are referred to again, or null. */
  ledger* shared;
} writer;

/* Most overlay parts drawn on one page. */
enum { MAXIMUM_PARTS = 8 };

/* Records the first failure and its reason; later failures are ignored. */
void spe_stop(job* j, snr_status s, const char* why);

/* Charges one unit of work and polls cancellation. Returns false once the
 * job has failed. */
bool spe_tick(job* j);

/* Zeroed arena allocation charged to the scratch budget; freed by
 * spe_release(). Returns null, failing the job, when over budget or out of
 * memory. */
void* spe_take(job* j, size_t n);

/* Skips whitespace and % comments. */
void spe_ws(scan* s);

/* Consumes w if it is the next complete token. */
bool spe_word(scan* s, const char* w);

/* Reads an unsigned decimal token without sign. On overflow or a
 * non-delimited token, only leading whitespace is consumed. */
bool spe_integer(scan* s, uint64_t* v);

/* A small offset error is recoverable only when a nearby complete header
 * identifies the expected object. The window cannot turn into a rebuild. */
bool spe_header_near(scan* s, uint64_t number, uint64_t generation, bool xref);

/* Value of a hexadecimal digit, or -1. */
int spe_hex(uint8_t c);

/* True if n is a name token equal to name after decoding #xx escapes. */
bool spe_named(const node* n, const char* name);

/* Compares two validated name tokens after decoding #xx escapes. */
bool spe_same_name(const node* a, const node* b);

/* Unresolved value of key in dictionary d; null if absent or d is not a
 * dictionary. */
node* spe_get(node* d, const char* key);

/* Charges n units of work at once, as n ticks would. */
bool spe_charge(job* j, size_t n);

/* qsort order of dictionary keys by decoded name. */
int spe_key_order(const void* a, const void* b);

/* Parses one direct object into arena nodes. Strings, numbers and keywords
 * stay raw scalars; "n g R" becomes a reference. Rejects duplicate
 * dictionary keys, malformed tokens and nesting of 64 levels. */
node* spe_parse(scan* s, unsigned depth);

/* PDF integers may carry an explicit plus sign. */
bool spe_uint_value(node* n, uint64_t* out);

/* Decode only the filters needed by xref/object streams. Flate output is
 * inflated once into a single growing buffer, bounded per stream and by the
 * caller's per-file decoded-byte budget, then adopted by the request arena. */
bool spe_decode_stream(job* j, size_t* budget, node* dict, const uint8_t* raw,
                       size_t length, const uint8_t** out, size_t* size);

/* Index entry for object id, or null when the index has none. */
entry* spe_lookup(file* f, uint32_t id);

/* An in-use xref row that names no object: offset 0 outside an object
 * stream. Such rows are skipped when every object is visited. */
bool spe_absent(const entry* e);

/* Parses an indirect object once and caches it on the entry, reading it
 * from the file body or its object stream. For a stream object, also
 * records the raw stream bytes. Fails on free, missing or cyclic
 * objects. */
node* spe_object(file* f, entry* e, unsigned depth);

/* Follows references until a direct object; other nodes pass through. */
node* spe_resolve(file* f, node* n, unsigned depth);

/* PDF decimal numbers, without locale-dependent conversion or exponent syntax.
 */
bool spe_decimal(node* n, double* out);

/* True if both values resolve to arrays of four equal numbers. */
bool spe_equal_boxes(file* f, node* a, node* b);

/* Indexes every xref revision of a PDF (newest row per object wins),
 * resolves the catalog and collects the pages. Refuses encryption and
 * catalog /Perms. Allocations live in the job's arena. */
bool spe_open_file(file* f, job* j, const uint8_t* bytes, size_t size);

/* Releases a chunk's pages. */
void spe_chunk_free(chunk* c);

/* Appends bytes to the output, growing it up to maximum_pdf_bytes. */
void spe_put(writer* w, const void* bytes, size_t n);

/* Appends a NUL-terminated string. */
void spe_text(writer* w, const char* s);

/* Appends printf-style text; output longer than 511 bytes fails the
 * job. */
void spe_format(writer* w, const char* fmt, ...);

/* C numeric locale may use a comma. PDF decimal tokens always use a dot. */
void spe_real(writer* w, double v);

/* Next unused object number; 0 after failing the job on exhaustion. */
uint32_t spe_reserve(writer* w);

/* Opens indirect object id and records its offset for the xref. */
void spe_begin(writer* w, uint32_t id, uint32_t gen);

/* Closes the current indirect object. */
void spe_end(writer* w);

/* Serializes a node. With import set, references are renumbered to the
 * object numbers assigned to that file's imported objects. */
void spe_value(writer* w, file* import, node* n, unsigned depth);

/* Writes the entries of dictionary d except the count keys in skip. */
void spe_fields(writer* w, file* import, node* d, const char* const* skip,
                size_t count);

/* Writes a new unfiltered stream object holding s; returns its number. */
uint32_t spe_stream_text(writer* w, const char* s);

/* Writes a page's existing content-stream references, each checked to be
 * an indirect stream. */
void spe_contents(writer* w, file* f, node* n);

/* Rewrites source page p so that it draws the parts, one-page overlay files
 * each imported with its objects as a Form XObject, in order under the
 * first part's transform, after its own contents between the streams open
 * ("q") and close ("Q"). With the first part's replace_box, also replaces
 * MediaBox/CropBox and keeps the old MediaBox as ArtBox. */
void spe_overlay(writer* w, file* source, page* p, const spe_pdf_overlay* parts,
                 size_t count, uint32_t open, uint32_t close);

/* Writes the cross-reference section and trailer for the objects written
 * so far: a complete table for a fresh file, otherwise an update chained
 * to the source's last xref, as a table, stream or both (hybrid). */
void spe_finish(writer* w, file* f);

/* Frees every arena block owned by the job. */
void spe_release(job* j);

/* Writes the file header: the source's own version line when it has a
 * valid one, else %PDF-1.7, then the binary marker line. */
void spe_header(writer* w, const uint8_t* source, size_t size);

/* Moves the output, chunks first, into one exactly sized buffer, freeing
 * each chunk as it is copied; with an output, hands it the rest instead. */
void spe_assemble(writer* w, snr_buffer* out);

#endif
