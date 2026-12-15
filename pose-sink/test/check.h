/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Amodo Design Ltd */

#ifndef POSE_SINK_TEST_CHECK_H
#define POSE_SINK_TEST_CHECK_H
/*
 * The whole test harness: checks that report where they failed and carry on,
 * and RUN, which names the case.  A test program is a list of RUN(case) lines
 * and `return check_result();`, registered with ctest; it prints one line per
 * case and the details of every failed check.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int         check_failures;
static const char *check_case = "";

static inline void check_fail(const char *file, int line, const char *what)
{
    fprintf(stderr, "  %s:%d: %s: %s\n", file, line, check_case, what);
    check_failures++;
}

#define CHECK(cond) \
    do { if (!(cond)) check_fail(__FILE__, __LINE__, #cond); } while (0)

/* Integers, compared and printed as signed 64-bit (return codes, counts). */
#define CHECK_INT(got, want) do { \
    long long g_ = (long long)(got), w_ = (long long)(want); \
    if (g_ != w_) { \
        check_fail(__FILE__, __LINE__, #got " == " #want); \
        fprintf(stderr, "    got %lld, want %lld\n", g_, w_); \
    } } while (0)

/* Addresses and sizes, printed in hex. */
#define CHECK_U64(got, want) do { \
    unsigned long long g_ = (unsigned long long)(got), w_ = (unsigned long long)(want); \
    if (g_ != w_) { \
        check_fail(__FILE__, __LINE__, #got " == " #want); \
        fprintf(stderr, "    got 0x%llx, want 0x%llx\n", g_, w_); \
    } } while (0)

#define CHECK_STR(got, want) do { \
    const char *g_ = (got), *w_ = (want); \
    if (strcmp(g_, w_) != 0) { \
        check_fail(__FILE__, __LINE__, #got " == " #want); \
        fprintf(stderr, "    got  \"%s\"\n    want \"%s\"\n", g_, w_); \
    } } while (0)

/* n bytes; reports the first offset that differs. */
#define CHECK_MEM(got, want, n) do { \
    const uint8_t *g_ = (const uint8_t *)(got), *w_ = (const uint8_t *)(want); \
    size_t n_ = (size_t)(n), i_ = 0; \
    while (i_ < n_ && g_[i_] == w_[i_]) i_++; \
    if (i_ < n_) { \
        check_fail(__FILE__, __LINE__, #got " == " #want); \
        fprintf(stderr, "    first difference at byte %zu of %zu: got 0x%02x, want 0x%02x\n", \
                i_, n_, g_[i_], w_[i_]); \
    } } while (0)

/* n bytes that must all equal one value (guard regions, zeroed labels). */
#define CHECK_FILL(got, byte, n) do { \
    const uint8_t *g_ = (const uint8_t *)(got); \
    size_t n_ = (size_t)(n), i_ = 0; \
    while (i_ < n_ && g_[i_] == (uint8_t)(byte)) i_++; \
    if (i_ < n_) { \
        check_fail(__FILE__, __LINE__, #got " is all " #byte); \
        fprintf(stderr, "    byte %zu of %zu is 0x%02x\n", i_, n_, g_[i_]); \
    } } while (0)

#define RUN(fn) do { \
    int before_ = check_failures; \
    check_case = #fn; \
    fflush(stdout); \
    fn(); \
    fflush(stdout); \
    fprintf(stderr, "%s %s\n", check_failures == before_ ? "ok  " : "FAIL", #fn); \
    } while (0)

static inline int check_result(void)
{
    fprintf(stderr, "%d check(s) failed\n", check_failures);
    return check_failures ? 1 : 0;
}

#endif /* POSE_SINK_TEST_CHECK_H */
