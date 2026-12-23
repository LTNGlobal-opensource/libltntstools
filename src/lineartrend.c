/**
 * @file	lineartrend.c
 * @author	Steven Toth <stoth@kernellabs.com>
 * @copyright	Copyright (c) 2020 Kernel Labs Inc. All Rights Reserved.
 */

/* See:
 *  https://stackoverflow.com/questions/43224/how-do-i-calculate-a-trendline-for-a-graph
 */
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "libltntstools/lineartrend.h"

/* val is widened to 64 bits so (start + i) can never wrap for any uint32_t maxCount. */
#define SANITIZE(ctx, val) ((uint32_t)((uint64_t)(val) % (ctx)->maxCount))

/* Return the ring position of the oldest entry and the number of valid entries. */
static void _range(const struct ltntstools_lineartrend_s *ctx, uint32_t *start, uint32_t *n)
{
	if (ctx->count < ctx->maxCount) {
		*start = 0;
		*n = ctx->count;
	} else {
		*start = ctx->idx;
		*n = ctx->maxCount;
	}
}

struct ltntstools_lineartrend_s *ltntstools_lineartrend_alloc(uint32_t maxItems, const char *name)
{
	if (maxItems == 0)
		return NULL;

	struct ltntstools_lineartrend_s *ctx = (struct ltntstools_lineartrend_s *)calloc(1, sizeof(*ctx));
	if (!ctx)
		return NULL;

	ctx->maxCount = maxItems;
	ctx->list = (struct ltntstools_lineartrend_item_s *)calloc(maxItems, sizeof(struct ltntstools_lineartrend_item_s));
	if (!ctx->list) {
		free(ctx);
		return NULL;
	}
	snprintf(&ctx->name[0], sizeof(ctx->name), "%s", name ? name : "");

	return ctx;
}

void ltntstools_lineartrend_free(struct ltntstools_lineartrend_s *ctx)
{
	if (!ctx)
		return;

	free(ctx->list);
	free(ctx);
}

struct ltntstools_lineartrend_s *ltntstools_lineartrend_clone(const struct ltntstools_lineartrend_s *ctx)
{
	if (!ctx || !ctx->list || ctx->maxCount == 0)
		return NULL;

	struct ltntstools_lineartrend_s *p = malloc(sizeof(*ctx));
	if (!p)
		return NULL;

	memcpy(p, ctx, sizeof(*ctx));
	/* calloc checks maxCount * sizeof() for overflow, a bare malloc multiply doesn't. */
	p->list = calloc(ctx->maxCount, sizeof(struct ltntstools_lineartrend_item_s));
	if (!p->list) {
		free(p);
		return NULL;
	}
	memcpy(p->list, ctx->list, (size_t)ctx->maxCount * sizeof(struct ltntstools_lineartrend_item_s));

	return p;
}

void ltntstools_lineartrend_add(struct ltntstools_lineartrend_s *ctx, double x, double y)
{
	if (!ctx || !ctx->list || ctx->maxCount == 0)
		return;

	struct ltntstools_lineartrend_item_s *e = &ctx->list[ SANITIZE(ctx, ctx->idx) ];

	e->x = x;
	e->y = y;

	if (ctx->count < ctx->maxCount)
		ctx->count++;

	ctx->idx = SANITIZE(ctx, (uint64_t)ctx->idx + 1);
}

void ltntstools_lineartrend_printf(const struct ltntstools_lineartrend_s *ctx)
{
	if (!ctx || !ctx->list)
		return;

	uint32_t start, n;
	_range(ctx, &start, &n);

	printf("linear trend: %s\n", ctx->name);
	for (uint32_t i = 0; i < n; i++) {
		uint32_t ptr = SANITIZE(ctx, (uint64_t)start + i);
		struct ltntstools_lineartrend_item_s *e = &ctx->list[ ptr ];
		printf("%6" PRIu32 ": %12.8f %12.8f\n", ptr, e->x, e->y);
	}
}

int ltntstools_lineartrend_save_csv(const struct ltntstools_lineartrend_s *ctx, const char *fn)
{
	if (!ctx || !ctx->list || !fn)
		return -1;

	uint32_t start, n;
	_range(ctx, &start, &n);

	int fd = open(fn, O_CREAT | O_RDWR | O_TRUNC, 0644);
	if (fd < 0) {
		return -1;
	}

	double slope, intersect, deviation, r2;
	ltntstools_lineartrend_calculate(ctx, &slope, &intersect, &deviation);
	ltntstools_lineartrend_calculate_r_squared(ctx, slope, intersect, &r2);

	/* ctime_r: ctime() returns a shared static buffer and isn't thread safe. */
	char t[64] = { 0 };
	time_t now = time(NULL);
	if (ctime_r(&now, t) == NULL)
		t[0] = 0;
	size_t tlen = strlen(t);
	if (tlen > 0 && t[tlen - 1] == '\n')
		t[tlen - 1] = 0;

	dprintf(fd, "# Created %s\n", t);
	dprintf(fd, "# Trend '%s', %8" PRIu32 " entries, Slope %18.8f, Deviation is %12.2f, RSquared %18.8f\n",
		ctx->name,
		ctx->count,
		slope, deviation, r2);

	for (uint32_t i = 0; i < n; i++) {
		uint32_t ptr = SANITIZE(ctx, (uint64_t)start + i);
		struct ltntstools_lineartrend_item_s *e = &ctx->list[ ptr ];
		dprintf(fd, "%8" PRIu32 ",%18.8f,%12.2f,\n", ptr, e->x, e->y);
	}

	close(fd);

	return 0; /* Success */
}

void ltntstools_lineartrend_calculate_r_squared(const struct ltntstools_lineartrend_s *ctx, double slope, double intercept, double *r)
{
	if (!r)
		return;
	*r = NAN;
	if (!ctx || !ctx->list)
		return;

	double ss_total = 0, ss_residual = 0;
	double y_mean = 0, ret;

	uint32_t start, n;
	_range(ctx, &start, &n);

	// Calculate the mean of y
	for (uint32_t i = 0; i < n; i++) {
		struct ltntstools_lineartrend_item_s *e = &ctx->list[ SANITIZE(ctx, (uint64_t)start + i) ];

		y_mean += e->y;
	}
	y_mean /= ctx->count;

	// Calculate SS_total and SS_residual
	for (uint32_t i = 0; i < n; i++) {
		struct ltntstools_lineartrend_item_s *e = &ctx->list[ SANITIZE(ctx, (uint64_t)start + i) ];

		double y_pred = slope * e->x + intercept;
		ss_total += pow(e->y - y_mean, 2);
		ss_residual += pow(e->y - y_pred, 2);
	}

	ret = 1 - (ss_residual / ss_total);

	*r = ret;
}

void ltntstools_lineartrend_calculate(const struct ltntstools_lineartrend_s *ctx, double *slope, double *intercept, double *deviation)
{
	if (!slope || !intercept || !deviation)
		return;
	*slope = *intercept = *deviation = NAN;
	if (!ctx || !ctx->list)
		return;

	uint32_t start, n;
	_range(ctx, &start, &n);

	double count = 0;
	double sumX = 0, sumX2 = 0, sumY = 0, sumXY = 0;

	for (uint32_t i = 0; i < n; i++) {
		struct ltntstools_lineartrend_item_s *e = &ctx->list[ SANITIZE(ctx, (uint64_t)start + i) ];

		count++;

		sumX += e->x;
		sumX2 += (e->x * e->x);
		sumY += e->y;
		sumXY += (e->x * e->y);
	}

	*slope = (sumXY - ((sumX * sumY) / count)) / (sumX2 - ((sumX * sumX) / count));
	*intercept = (sumY / count) - (*slope * (sumX / count));
	/* Fitted change across the window. Uses the sample count, not a ring index. */
	*deviation = *slope * (count - 1);
}
