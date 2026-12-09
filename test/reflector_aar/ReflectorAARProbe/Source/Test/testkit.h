#ifndef TESTKIT_H
#define TESTKIT_H

/* testkit.h -- the smallest possible test harness (docs/host-testing.md). */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int tk_run = 0;
static int tk_fail = 0;

#define CHECK(cond) \
    do { tk_run++; if (!(cond)) { tk_fail++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

#define CHECK_INT(got, want) \
    do { long g_ = (long) (got), w_ = (long) (want); tk_run++; if (g_ != w_) { tk_fail++; \
        printf("FAIL %s:%d: %s = %ld, want %ld\n", __FILE__, __LINE__, #got, g_, w_); } } while (0)

/* As doubles: a long cut a float limit such as 1e-4 to 0, so any error
 * below 1 passed (found 2026-11-07: test_texmap's and test_refl89's float
 * checks could not fail). Exact for the integer counts too. */
#define CHECK_LE(got, limit) \
    do { double g_ = (double) (got), w_ = (double) (limit); tk_run++; if (g_ > w_) { tk_fail++; \
        printf("FAIL %s:%d: %s = %g, want at most %g\n", __FILE__, __LINE__, #got, g_, w_); } } while (0)

#define CHECK_NEAR(got, want, tol) \
    do { double g_ = (double) (got), w_ = (double) (want); tk_run++; \
        if (g_ - w_ > (tol) || w_ - g_ > (tol)) { tk_fail++; \
        printf("FAIL %s:%d: %s = %g, want %g +- %g\n", __FILE__, __LINE__, #got, g_, w_, (double) (tol)); } } while (0)

__attribute__((unused))
static int tk_done(const char *name)
{
    if (tk_fail)
        printf("%s: %d of %d checks FAILED\n", name, tk_fail, tk_run);
    else
        printf("%s: OK (%d checks)\n", name, tk_run);
    return tk_fail ? 1 : 0;
}

/* Reads a whole file; returns its length or -1. *buf is malloc'ed. */
#ifdef __GNUC__
__attribute__((unused))
#endif
static long tk_read_file(const char *path, char **buf)
{
    FILE *f;
    long n;

    *buf = NULL;
    f = fopen(path, "rb");
    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    *buf = (char *) malloc((size_t) n + 1);
    if (!*buf || (long) fread(*buf, 1, (size_t) n, f) != n)
    {
        fclose(f);
        return -1;
    }
    fclose(f);
    (*buf)[n] = '\0';           /* (callers search the text) */
    return n;
}

#endif
