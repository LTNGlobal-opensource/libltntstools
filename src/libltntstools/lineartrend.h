#ifndef LIBLTNTSTOOLS_LINEARTREND_H
#define LIBLTNTSTOOLS_LINEARTREND_H

/**
 * @file        lineartrend.h
 * @author      Steven Toth <stoth@kernellabs.com>
 * @copyright   Copyright (c) 2020-2025 Kernel Labs Inc. All Rights Reserved.
 * @brief       Fit a straight line (least squares) to the most recent N samples, to measure slow
 *              trends such as a clock drifting away from walltime over many hours.
 *
 *              This isn't thread safe. For example, if you want thread#1 calling _add() and
 *              thread#2 calling _calculate(), use your own mutex to prevent conflict, or _clone()
 *              under the mutex and calculate from the clone.
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ltntstools_lineartrend_item_s
{
	double x;
	double y;
};

/**
 * @brief       Ring buffer of samples. Each one needs 16 bytes.
 */
struct ltntstools_lineartrend_s
{
	char name[128];

	uint32_t idx;       /**< Next position to be written */
	uint32_t count;     /**< Number of samples held, never more than maxCount */
	uint32_t maxCount;
	struct ltntstools_lineartrend_item_s *list;
};

/**
 * @brief       Allocate a context.
 * @param[in]   uint32_t maxItems - Ring buffer size, must be non-zero.
 * @param[in]   const char *name - Label, NULL is treated as an empty string.
 * @return      Pointer on success, else NULL (maxItems == 0 or out of memory).
 */
struct ltntstools_lineartrend_s *ltntstools_lineartrend_alloc(uint32_t maxItems, const char *name);

/**
 * @brief       Free a context, and its samples. NULL is ignored.
 * @param[in]   struct ltntstools_lineartrend_s *ctx - context
 */
void ltntstools_lineartrend_free(struct ltntstools_lineartrend_s *ctx);

/**
 * @brief       Duplicate a context, and its samples. The caller owns the result, and must free it.
 * @param[in]   const struct ltntstools_lineartrend_s *ctx - context
 * @return      Pointer on success, else NULL (NULL/invalid ctx or out of memory).
 */
struct ltntstools_lineartrend_s *ltntstools_lineartrend_clone(const struct ltntstools_lineartrend_s *ctx);

/**
 * @brief       Add a sample. When the buffer is full, this replaces the oldest one.
 * @param[in]   struct ltntstools_lineartrend_s *ctx - context
 * @param[in]   double x - Usually time.
 * @param[in]   double y - Measurement.
 */
void ltntstools_lineartrend_add(struct ltntstools_lineartrend_s *ctx, double x, double y);

/**
 * @brief       Print every sample to console, oldest first.
 * @param[in]   const struct ltntstools_lineartrend_s *ctx - context
 */
void ltntstools_lineartrend_printf(const struct ltntstools_lineartrend_s *ctx);

/**
 * @brief       Calculate the best fit line. With fewer than two different x values there isn't one,
 *              and the results aren't finite numbers.
 * @param[in]   const struct ltntstools_lineartrend_s *ctx - context
 * @param[out]  double *slope - Change in y, per unit of x.
 * @param[out]  double *intercept - y when x is zero.
 * @param[out]  double *deviation - slope * (number of samples - 1). This is the total change in y
 *              across the samples when they are one unit of x apart.
 */
void ltntstools_lineartrend_calculate(const struct ltntstools_lineartrend_s *ctx, double *slope, double *intercept, double *deviation);

/**
 * @brief       Calculate how well the line fits: 1.0 is a perfect fit, near 0 is noise.
 *              It takes about twice as long as ltntstools_lineartrend_calculate().
 * @param[in]   const struct ltntstools_lineartrend_s *ctx - context
 * @param[in]   double slope - from ltntstools_lineartrend_calculate()
 * @param[in]   double intercept - from ltntstools_lineartrend_calculate()
 * @param[out]  double *r2 - R squared
 */
void ltntstools_lineartrend_calculate_r_squared(const struct ltntstools_lineartrend_s *ctx, double slope, double intercept, double *r2);

/**
 * @brief       Save every sample to a CSV file, oldest first, replacing any existing file.
 * @param[in]   const struct ltntstools_lineartrend_s *ctx - context
 * @param[in]   const char *fn - filename
 * @return      0 on success, else -1 when an argument is NULL or the file can't be created.
 */
int ltntstools_lineartrend_save_csv(const struct ltntstools_lineartrend_s *ctx, const char *fn);

#ifdef __cplusplus
};
#endif

#endif /* LIBLTNTSTOOLS_LINEARTREND_H */
