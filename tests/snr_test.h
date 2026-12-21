/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

/* The test harness shared by the C tests, after snnote-lib's tests/sn_test.h:
 * a check counter, a failure counter, a CHECK macro that says what failed and
 * where, and a report that turns the counts into an exit status.
 *
 * A failed CHECK stops the test, because later checks usually read what the
 * failed one guarded. How it stops is the including file's choice: define
 * SNR_TEST_ON_FAILURE before the include as `return 1`, `abort()` or any other
 * statement; the default is `exit(1)`. A file may also define SNR_TEST_NOTE()
 * as a statement that prints more context to stderr after the failure line. */

#ifndef SNR_TEST_H
#define SNR_TEST_H

#include <stdio.h>
#include <stdlib.h>

#ifndef SNR_TEST_ON_FAILURE
/* Statement that a failed CHECK runs after reporting: leave the process. */
#define SNR_TEST_ON_FAILURE exit(1)
#endif

#ifndef SNR_TEST_NOTE
/* Statement that prints extra failure context; none by default. */
#define SNR_TEST_NOTE() ((void)0)
#endif

/* Count of failed checks in this test binary. */
[[maybe_unused]] static size_t snr_test_failures = 0;
/* Count of checks run in this test binary. */
[[maybe_unused]] static size_t snr_test_checks = 0;

/* Counts one check; when x is false, prints the file, line and expression,
 * counts the failure and runs SNR_TEST_ON_FAILURE. */
#define CHECK(x)                                                   \
  do {                                                             \
    snr_test_checks += 1;                                          \
    if (!(x)) {                                                    \
      snr_test_failures += 1;                                      \
      fprintf(stderr, "%s:%d: FAIL %s\n", __FILE__, __LINE__, #x); \
      SNR_TEST_NOTE();                                             \
      SNR_TEST_ON_FAILURE;                                         \
    }                                                              \
  } while (0)

/* Returns the exit status for the counts so far: 0 when no check failed, or
 * 1 after printing the suite's failure count to stderr. A passing suite prints
 * nothing, because some scripts require a test's stderr to stay empty. */
[[maybe_unused]] static int snr_test_report(const char* suite) {
  if (snr_test_failures == 0) return 0;

  fprintf(stderr, "%s: %zu of %zu checks FAILED\n", suite, snr_test_failures,
          snr_test_checks);
  return 1;
}

#endif /* SNR_TEST_H */
