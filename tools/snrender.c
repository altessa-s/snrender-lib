/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include <ctype.h>
#include <errno.h>
#include <snrender/snrender.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

/* Exclusive creation in the destination directory keeps failed exports from
 * touching the old file and permits an atomic replacement on success. */
static FILE* temporary_output(const char* destination, char** path) {
  *path = nullptr;
#ifdef _WIN32
  DWORD attributes = GetFileAttributesA(destination);

  if (attributes != INVALID_FILE_ATTRIBUTES &&
      (attributes & FILE_ATTRIBUTE_READONLY)) {
    errno = EACCES;
    return nullptr;
  }
#else
  struct stat destination_stat;

  if (stat(destination, &destination_stat) == 0 && access(destination, W_OK))
    return nullptr;
#endif
  size_t size = strlen(destination) + 80;

  *path = malloc(size);
  if (!*path) return nullptr;
#ifdef _WIN32
  for (unsigned i = 0; i < 1000; i++) {
    snprintf(*path, size, "%s.snrender-%d-%u.tmp", destination, _getpid(), i);
    FILE* file = fopen(*path, "wbx");

    if (file) return file;
    if (errno != EEXIST) break;
  }
#else
  snprintf(*path, size, "%s.snrender-XXXXXX", destination);
  int fd = mkstemp(*path);

  if (fd >= 0) {
    struct stat existing;
    mode_t mask = umask(0);
    umask(mask);
    mode_t mode = stat(destination, &existing) == 0 ? existing.st_mode & 07777
                                                    : 0666 & ~mask;

    if (fchmod(fd, mode)) {
      int error = errno;
      fprintf(stderr, "warning: output permissions: %s\n", strerror(error));
    }

    FILE* file = fdopen(fd, "wb");

    if (file) return file;

    int error = errno;
    close(fd);
    remove(*path);
    errno = error;
  }
#endif
  int error = errno;
  free(*path);
  *path = nullptr;
  errno = error;
  return nullptr;
}
/* Move the finished temporary file over the destination, replacing it. */
static bool replace_output(const char* temporary, const char* destination) {
#ifdef _WIN32
  return MoveFileExA(temporary, destination, MOVEFILE_REPLACE_EXISTING) != 0;
#else
  return rename(temporary, destination) == 0;
#endif
}
/* Overlay warnings say when annotations may be misplaced or were dropped;
 * debug notes about omitted optional content stay quiet. */
static void log_message(snr_log_level level, const char* message,
                        void* context) {
  (void)context;

  if (level == SNR_LOG_WARNING) fprintf(stderr, "warning: %s\n", message);
  if (level == SNR_LOG_ERROR) fprintf(stderr, "error: %s\n", message);
}
/* Output callback that writes each chunk to the open file. */
static snr_status write_file(void* context, const uint8_t* bytes, size_t size) {
  return fwrite(bytes, 1, size, context) == size ? SNR_OK : SNR_ERR_BACKEND;
}

/* Read a whole input file into an owned buffer of at most limit bytes;
 * prints the reason and returns false on failure. */
static bool read_input(const char* path, const char* kind, size_t limit,
                       snr_buffer* out) {
  FILE* file = fopen(path, "rb");

  if (!file) {
    perror(path);
    return false;
  }

  snr_buffer bytes = {0};
  const char* problem = nullptr;
  long length = fseek(file, 0, SEEK_END) ? -1 : ftell(file);

  if (length < 0 || fseek(file, 0, SEEK_SET))
    problem = "is unreadable";
  else if (!length)
    problem = "is empty";
  else if ((uintmax_t)length > limit)
    problem = "exceeds the source byte limit";
  else {
    bytes.size = (size_t)length;
    bytes.bytes = malloc(bytes.size);

    if (!bytes.bytes)
      problem = "allocation failed";
    else if (fread(bytes.bytes, 1, bytes.size, file) != bytes.size)
      problem = ferror(file) ? "read failed" : "short read";
  }

  if (fclose(file) && !problem) problem = "close failed";

  if (problem) {
    fprintf(stderr, "%s: %s %s\n", path, kind, problem);
    free(bytes.bytes);
    return false;
  }

  *out = bytes;
  return true;
}

/* Parse a decimal command-line number not above maximum; rejects signs,
 * junk and overflow. */
static bool unsigned_argument(const char* text, uint64_t maximum,
                              uint64_t* result) {
  while (isspace((unsigned char)*text)) text++;

  /* strtoull accepts a minus sign and converts the magnitude to unsigned. */
  if (*text == '-') return false;

  char* end;
  errno = 0;
  unsigned long long value = strtoull(text, &end, 10);

  if (errno || end == text || *end || value > maximum) return false;

  *result = (uint64_t)value;
  return true;
}

/* Parse the command line, load the notebook or source PDF and write the
 * rendered page or document to the output path chosen by its extension. */
int main(int argc, char** argv) {
  if (argc < 3) {
    fprintf(stderr,
            "usage: snrender INPUT OUTPUT.{png,pdf,svg} [PAGE (1-based)] "
            "[SCALE] [--maximum-pixels N] [--maximum-decoded-pixels N]\n"
            "[--maximum-document-work N] [--maximum-pages N] [--maximum-work "
            "N] [--maximum-output-bytes N]\n"
            "[--minimum-scale N] [--maximum-scale N] [--strict-images] "
            "[--source-pdf FILE] [--source-kind pdf|epub] [--strict] "
            "[--maximum-source-bytes N]\n");
    return 2;
  }

  snr_buffer notebook = {0};

  if (!read_input(argv[1], "notebook", 536870912, &notebook)) return 1;

  sn_notebook* n = nullptr;
  sn_error err;
  sn_status parsed = sn_parse_notebook(notebook.bytes, notebook.size, &n, &err);
  free(notebook.bytes);

  if (parsed) {
    fprintf(stderr, "%s\n", err.message);
    return 1;
  }

  snr_overlay_options overlay = snr_overlay_options_default();
  const char* source_path = nullptr;
  size_t page = 0;
  snr_options o = snr_options_default();
  char* end = nullptr;
  int next = 3;
  bool single_page = false;
  /* Overlay options apply only with a source PDF; naming the last one given
   * lets the tool refuse them rather than ignore them. */
  const char* overlay_option = nullptr;

  if (next < argc && strncmp(argv[next], "--", 2)) {
    single_page = true;
    uint64_t value;

    if (!unsigned_argument(argv[next++], SIZE_MAX, &value) || !value) {
      sn_notebook_free(n);
      return 2;
    }

    page = (size_t)value - 1;
  }

  if (next < argc && strncmp(argv[next], "--", 2)) {
    const char* scale = argv[next++];
    o.scale = strtod(scale, &end);

    if (end == scale || *end) {
      sn_notebook_free(n);
      return 2;
    }
  }

  while (next < argc) {
    const char* key = argv[next++];

    if (!strcmp(key, "--strict")) {
      overlay.strict = true;
      overlay_option = "--strict";
      continue;
    }

    if (!strcmp(key, "--strict-images")) {
      o.strict_images = true;
      continue;
    }

    if (next == argc) {
      sn_notebook_free(n);
      return 2;
    }

    const char* value = argv[next++];

    if (!strcmp(key, "--source-pdf")) {
      source_path = value;
      continue;
    }

    if (!strcmp(key, "--source-kind")) {
      if (!strcmp(value, "pdf"))
        overlay.source_kind = SNR_DOCUMENT_PDF;
      else if (!strcmp(value, "epub"))
        overlay.source_kind = SNR_DOCUMENT_EPUB;
      else {
        fprintf(stderr, "--source-kind must be pdf or epub, not %s\n", value);
        sn_notebook_free(n);
        return 2;
      }

      overlay_option = "--source-kind";
      continue;
    }

    size_t* limit = nullptr;

    if (!strcmp(key, "--maximum-pixels"))
      limit = &o.limits.maximum_pixels;
    else if (!strcmp(key, "--maximum-decoded-pixels"))
      limit = &o.limits.maximum_decoded_pixels;
    else if (!strcmp(key, "--maximum-pages"))
      limit = &o.limits.maximum_pages;
    else if (!strcmp(key, "--maximum-work"))
      limit = &o.limits.maximum_work;
    else if (!strcmp(key, "--maximum-output-bytes"))
      limit = &o.limits.maximum_output_bytes;
    else if (!strcmp(key, "--maximum-source-bytes"))
      limit = &overlay.limits.maximum_source_bytes;

    if (limit || !strcmp(key, "--maximum-document-work")) {
      uint64_t value_limit;

      if (!unsigned_argument(value, limit ? SIZE_MAX : UINT64_MAX,
                             &value_limit)) {
        sn_notebook_free(n);
        return 2;
      }

      if (limit)
        *limit = (size_t)value_limit;
      else
        o.limits.maximum_document_work = value_limit;

    } else {
      errno = 0;
      double parsed_limit = strtod(value, &end);

      if (errno || value == end || *end) {
        sn_notebook_free(n);
        return 2;
      }

      if (!strcmp(key, "--minimum-scale"))
        o.limits.minimum_scale = parsed_limit;
      else if (!strcmp(key, "--maximum-scale"))
        o.limits.maximum_scale = parsed_limit;
      else {
        sn_notebook_free(n);
        return 2;
      }
    }
  }

  if (!source_path && overlay_option) {
    fprintf(stderr, "%s requires --source-pdf\n", overlay_option);
    sn_notebook_free(n);
    return 2;
  }

  if (!source_path && page >= n->page_count) {
    sn_notebook_free(n);
    return 2;
  }

  const char* ext = strrchr(argv[2], '.');

  if (!ext ||
      (strcmp(ext, ".pdf") && strcmp(ext, ".png") && strcmp(ext, ".svg"))) {
    sn_notebook_free(n);
    return 2;
  }

  snr_buffer source = {0};

  if (source_path) {
    // Checked before opening: Windows refuses to open a directory with
    // "Permission denied", which would hide what is wrong with the path.
    struct stat info;

    if (stat(source_path, &info)) {
      perror(source_path);
      sn_notebook_free(n);
      return 1;
    }

    if (!S_ISREG(info.st_mode)) {
      fprintf(stderr, "%s: source PDF is not a regular file\n", source_path);
      sn_notebook_free(n);
      return 1;
    }

    if (!read_input(source_path, "source PDF",
                    overlay.limits.maximum_source_bytes, &source)) {
      sn_notebook_free(n);
      return 1;
    }
  }

  char* temporary = nullptr;
  FILE* f = temporary_output(argv[2], &temporary);

  if (!f) {
    perror(argv[2]);
    snr_buffer_free(&source);
    sn_notebook_free(n);
    return 1;
  }

  snr_output output = {SNR_OUTPUT_ABI, sizeof output, write_file, f};
  snr_error error = {0};
  snr_status s;

  if (source_path) snr_log_install(log_message, nullptr);

  overlay.render = o;

  if (source_path && !strcmp(ext, ".pdf"))
    s = snr_mark_document_pdf_to_output(n, source.bytes, source.size, page,
                                        single_page ? 1 : SIZE_MAX, &overlay,
                                        &output, &error);
  else if (source_path && !strcmp(ext, ".png"))
    s = snr_mark_page_png_to_output(n, source.bytes, source.size, page,
                                    &overlay, &output, &error);
  else if (source_path) {
    s = SNR_ERR_UNSUPPORTED;
    snprintf(error.message, sizeof error.message,
             "source PDF supports PDF and PNG output");
  } else if (!strcmp(ext, ".pdf"))
    s = snr_document_pdf_to_output(n, page, single_page ? 1 : SIZE_MAX, &o,
                                   &output, &error);
  else if (!strcmp(ext, ".png"))
    s = snr_page_png_to_output(n, page, &o, &output, &error);
  else
    s = snr_page_svg_to_output(n, page, &o, &output, &error);
  snr_buffer_free(&source);

  if (fclose(f) && !s) s = SNR_ERR_BACKEND;

  sn_notebook_free(n);

  if (!s && !replace_output(temporary, argv[2])) {
    s = SNR_ERR_BACKEND;
    snprintf(error.message, sizeof error.message,
             "destination replacement failed");
  }

  if (s) {
    remove(temporary);
    free(temporary);
    fprintf(stderr, "%s: %s\n", snr_status_string(s), error.message);
    return 1;
  }

  free(temporary);
  return 0;
}
