/* Copyright LTN Global Communications, Inc. All Rights Reserved. */

/* Unit tests for src/lineartrend.c / src/libltntstools/lineartrend.h. */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Allow an allocation to be made to fail: 1 is the next one, 0 is never. */
static int g_failAlloc = 0;
static void *test_calloc(size_t n, size_t size)
{
	if (g_failAlloc && --g_failAlloc == 0)
		return NULL;
	return calloc(n, size);
}
#define calloc test_calloc
#include "../src/lineartrend.c"
#undef calloc

#include "testcase-lineartrend-drift.h"
#include "testcase-lineartrend-flat.h"

static int g_failures = 0;

#define CHECK(cond) \
	do { \
		if (!(cond)) { \
			fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			g_failures++; \
		} \
	} while (0)

#define CHECK_NEAR(a, b, tolerance) \
	do { \
		double _a = (a), _b = (b); \
		if (!(fabs(_a - _b) <= (tolerance))) { \
			fprintf(stderr, "FAIL: %s:%d: %s (%.10f) != %s (%.10f)\n", \
				__FILE__, __LINE__, #a, _a, #b, _b); \
			g_failures++; \
		} \
	} while (0)

#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

static void test_perfect_line(void)
{
	struct ltntstools_lineartrend_s *tc = ltntstools_lineartrend_alloc(128, "perfect");
	for (int i = 1; i <= 8; i++)
		ltntstools_lineartrend_add(tc, i, 2.0 * i);

	double slope, intercept, deviation, r2;
	ltntstools_lineartrend_calculate(tc, &slope, &intercept, &deviation);
	ltntstools_lineartrend_calculate_r_squared(tc, slope, intercept, &r2);
	CHECK_NEAR(slope, 2.0, 1e-9);
	CHECK_NEAR(intercept, 0.0, 1e-9);
	CHECK_NEAR(deviation, 14.0, 1e-9);
	CHECK_NEAR(r2, 1.0, 1e-9);
	ltntstools_lineartrend_free(tc);
}

/* Measured data. The expected values were computed independently: ordinary least squares, x = 1..N.
 * A buffer smaller than the data only fits the most recent samples.
 */
static void check_dataset(const double *data, int count, uint32_t maxItems,
	double expSlope, double expIntercept, double expR2, double expDeviation)
{
	struct ltntstools_lineartrend_s *tc = ltntstools_lineartrend_alloc(maxItems, "dataset");
	for (int i = 0; i < count; i++)
		ltntstools_lineartrend_add(tc, i + 1, data[i]);
	CHECK(tc->count == ((uint32_t)count < maxItems ? (uint32_t)count : maxItems));

	double slope, intercept, deviation, r2;
	ltntstools_lineartrend_calculate(tc, &slope, &intercept, &deviation);
	ltntstools_lineartrend_calculate_r_squared(tc, slope, intercept, &r2);
	CHECK_NEAR(slope, expSlope, 1e-6);
	CHECK_NEAR(intercept, expIntercept, 1e-4);
	CHECK_NEAR(r2, expR2, 1e-6);
	CHECK_NEAR(deviation, expDeviation, 1e-4);
	ltntstools_lineartrend_free(tc);
}

static void test_datasets(void)
{
	const double *drift = testcase_lineartrend_drift, *flat = testcase_lineartrend_flat;
	const int driftCount = COUNT(testcase_lineartrend_drift), flatCount = COUNT(testcase_lineartrend_flat);

	check_dataset(drift, driftCount, 512, -0.0663302227, 439.6466962690, 0.9326983158, -17.9091601290);
	check_dataset(drift, driftCount, 128, -0.0665751551, 439.6776962410, 0.7301938700, -8.4550446977);
	check_dataset(flat, flatCount, 512, -0.0070302300, 494.4171186552, 0.1295757639, -1.8981620903);
	check_dataset(flat, flatCount, 128, -0.0079211540, 494.5516160130, 0.0377117658, -1.0059865552);
}

static void test_arguments(void)
{
	CHECK(ltntstools_lineartrend_alloc(0, "zero") == NULL);

	struct ltntstools_lineartrend_s *tc = ltntstools_lineartrend_alloc(8, NULL);
	CHECK(tc != NULL && tc->name[0] == 0);

	double a = 0, b = 0, c = 0;
	ltntstools_lineartrend_calculate(tc, &a, &b, &c); /* Empty: no line */
	CHECK(!isfinite(a) && !isfinite(b) && !isfinite(c));
	ltntstools_lineartrend_free(tc);

	ltntstools_lineartrend_free(NULL);
	ltntstools_lineartrend_add(NULL, 1, 1);
	ltntstools_lineartrend_printf(NULL);
	ltntstools_lineartrend_calculate(NULL, &a, &b, &c);
	CHECK(isnan(a) && isnan(b) && isnan(c));
	ltntstools_lineartrend_calculate(NULL, NULL, NULL, NULL);
	ltntstools_lineartrend_calculate_r_squared(NULL, 0, 0, &a);
	CHECK(isnan(a));
	CHECK(ltntstools_lineartrend_save_csv(NULL, "unused") == -1);
	CHECK(ltntstools_lineartrend_clone(NULL) == NULL);

	struct ltntstools_lineartrend_s nolist;
	memset(&nolist, 0, sizeof(nolist));
	nolist.maxCount = 8;
	CHECK(ltntstools_lineartrend_clone(&nolist) == NULL);
}

static void test_alloc_failures(void)
{
	for (int i = 1; i <= 2; i++) {
		g_failAlloc = i;
		CHECK(ltntstools_lineartrend_alloc(8, "fail") == NULL);
	}
	struct ltntstools_lineartrend_s *tc = ltntstools_lineartrend_alloc(8, "ok");
	g_failAlloc = 1;
	CHECK(ltntstools_lineartrend_clone(tc) == NULL);
	g_failAlloc = 0;
	ltntstools_lineartrend_free(tc);
}

/* 13 samples of y = 2x + 1 in an 8 entry ring: it holds x = 6..13, the oldest at slot 5. */
static void test_ring_clone_and_csv(void)
{
	struct ltntstools_lineartrend_s *tc = ltntstools_lineartrend_alloc(8, "wrap");
	for (int i = 1; i <= 13; i++)
		ltntstools_lineartrend_add(tc, i, (2.0 * i) + 1.0);
	CHECK(tc->count == 8 && tc->idx == 5);
	CHECK(tc->list[5].x == 6.0 && tc->list[4].x == 13.0);

	double slope, intercept, deviation, r2;
	ltntstools_lineartrend_calculate(tc, &slope, &intercept, &deviation);
	ltntstools_lineartrend_calculate_r_squared(tc, slope, intercept, &r2);
	CHECK_NEAR(slope, 2.0, 1e-9);
	CHECK_NEAR(intercept, 1.0, 1e-9);
	CHECK_NEAR(deviation, 14.0, 1e-9);
	CHECK_NEAR(r2, 1.0, 1e-9);

	struct ltntstools_lineartrend_s *dup = ltntstools_lineartrend_clone(tc);
	CHECK(dup && dup->list != tc->list && dup->count == 8 && dup->idx == 5 && !strcmp(dup->name, "wrap"));
	CHECK(dup && !memcmp(dup->list, tc->list, 8 * sizeof(*tc->list)));
	ltntstools_lineartrend_free(dup);

	char fn[] = "/tmp/lineartrend-test-XXXXXX";
	int fd = mkstemp(fn);
	CHECK(fd >= 0);
	if (fd >= 0) {
		close(fd);
		CHECK(ltntstools_lineartrend_save_csv(tc, fn) == 0);

		FILE *fh = fopen(fn, "r");
		char line[256];
		int lines = 0;
		while (fh && fgets(line, sizeof(line), fh)) {
			lines++;
			if (lines == 1)
				CHECK(strncmp(line, "# Created ", 10) == 0 && strlen(line) > 11);
			if (lines == 2)
				CHECK(strstr(line, "       8 entries") != NULL);
			if (lines == 3)
				CHECK(atoi(line) == 5); /* The oldest is first */
		}
		CHECK(lines == 2 + 8);
		if (fh)
			fclose(fh);
		unlink(fn);
	}
	CHECK(ltntstools_lineartrend_save_csv(tc, "/nonexistent-directory/file.csv") == -1);
	ltntstools_lineartrend_free(tc);
}

int main(void)
{
	test_perfect_line();
	test_datasets();
	test_arguments();
	test_alloc_failures();
	test_ring_clone_and_csv();

	if (g_failures == 0) {
		printf("PASS: all lineartrend tests passed\n");
		return 0;
	}
	fprintf(stderr, "FAIL: %d lineartrend test(s) failed\n", g_failures);
	return 1;
}
