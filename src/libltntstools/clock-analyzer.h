#ifndef LIBLTNTSTOOLS_CLOCK_ANALYZER_H
#define LIBLTNTSTOOLS_CLOCK_ANALYZER_H

/**
 * @file        clock-analyzer.h
 * @author      Steven Toth <steven.toth@ltnglobal.com>
 * @copyright   Copyright (c) 2026 LTN Global,Inc. All Rights Reserved.
 * @brief       Measure the PCR, PTS and DTS timing of every pid in a transport stream, and flag the
 *              values that aren't timing conformant.
 *
 *              Write transport packets, and receive a callback for every PCR and every PES header.
 *              Each one has the value of the clock, the change since the previous one, its drift
 *              from walltime, and (PTS/DTS) how far ahead of the PCR it is.
 *
 *              Usage:
 *
 *                  struct ltntstools_clock_analyzer_config_s cfg;
 *                  ltntstools_clock_analyzer_config_init(&cfg);
 *                  cfg.pcrPID = 0x31;
 *                  cfg.callback = my_callback;
 *
 *                  void *hdl;
 *                  if (ltntstools_clock_analyzer_alloc(&hdl, &cfg) < 0)
 *                      return -1;
 *                  ltntstools_clock_analyzer_write(hdl, pkts, 7, NULL);
 *                  ltntstools_clock_analyzer_free(hdl);
 *
 *              Threads:
 *                - Call _write() from one thread at a time. The callback runs on that thread, before
 *                  _write() returns, and no lock is held while it runs.
 *                - _query_pid() and _query_trend() can be called from any thread, including the
 *                  callback.
 *                - Don't call _write() or _free() from the callback, and don't call _free() while any
 *                  other call is running.
 *
 *              Limits:
 *                - The PES header has to be complete in the packet that it starts in. Only its
 *                  timestamps are used, the payload isn't parsed.
 *                - PTS and DTS drift is measured from the value before the current one, so it starts
 *                  with the second PES on each pid.
 *                - minusPCRTicks doesn't compensate for the clocks wrapping (every 26.5 hours). A PTS
 *                  that has wrapped before the PCR did is reported as late, until the PCR wraps.
 *                - The trends use the PTS and DTS as transmitted, so a wrap disturbs the slope until
 *                  the samples from before it have left the buffer.
 *                - A DTS that goes backwards is reported as a gap of up to 26.5 hours.
 */

#include <stdint.h>
#include <sys/time.h>
#include <sys/types.h>

#include <libltntstools/lineartrend.h>
#include <libltntstools/pes.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Result codes. Every function that can fail returns one of these, all < 0. */
#define LTNTSTOOLS_CLOCK_ANALYZER_ERR_ARG       -1 /**< Missing or invalid argument, or configuration. */
#define LTNTSTOOLS_CLOCK_ANALYZER_ERR_MEMORY    -2 /**< Out of memory. */
#define LTNTSTOOLS_CLOCK_ANALYZER_ERR_LOCK      -3 /**< A mutex couldn't be created. */
#define LTNTSTOOLS_CLOCK_ANALYZER_ERR_NOT_FOUND -4 /**< Nothing has been measured for this pid or clock. */

/* Violations, a bitmask. */
#define LTNTSTOOLS_CLOCK_ANALYZER_LATE      0x01 /**< PTS only: it arrived after the PCR had already passed it. */
#define LTNTSTOOLS_CLOCK_ANALYZER_GAP       0x02 /**< The timestamp moved by maxGapMs or more. */
#define LTNTSTOOLS_CLOCK_ANALYZER_GAP_PCR   0x04 /**< maxGapMs or more passed since the previous timestamp, measured by the PCR on the same pid. */

enum ltntstools_clock_analyzer_event_e
{
	LTNTSTOOLS_CLOCK_ANALYZER_EVENT_PCR = 0, /**< A PCR arrived, on any pid. See event->pcr. */
	LTNTSTOOLS_CLOCK_ANALYZER_EVENT_PES,     /**< A PES header arrived, on any pid. See event->pes. */
};

enum ltntstools_clock_analyzer_clock_e
{
	LTNTSTOOLS_CLOCK_ANALYZER_PTS = 0,
	LTNTSTOOLS_CLOCK_ANALYZER_DTS,
};

/**
 * @brief       A PCR, in 27MHz ticks.
 */
struct ltntstools_clock_analyzer_pcr_s
{
	uint64_t count;      /**< Number of PCRs seen on this pid, including this one. */
	int64_t ticks;
	int64_t firstTicks;  /**< The first PCR seen on this pid. */
	int64_t diffTicks;   /**< Change since the previous PCR, 0 for the first. Negative if it went backwards, and didn't wrap. */
	int driftValid;      /**< Boolean. False for the first config.pcrWarmupCount PCRs. */
	int64_t driftUs;     /**< Drift from walltime. Positive when the clock is running ahead. */
};

/**
 * @brief       A PTS or DTS, in 90KHz ticks unless otherwise stated.
 */
struct ltntstools_clock_analyzer_timestamp_s
{
	int present;           /**< Boolean. When false, ignore everything else in this struct. */
	uint64_t count;        /**< Number of these seen on this pid, including this one. */
	int64_t ticks;
	int havePrevious;      /**< Boolean. False for the first one, whose differences are measured from zero. */
	int64_t diffTicks;     /**< Change since the previous one. */
	int64_t pcrElapsedMs;  /**< Time since the previous one, measured by the PCR on the same pid. 0 if this pid has no PCR. */
	int havePCR;           /**< Boolean. A PCR has been seen on config.pcrPID, so minusPCRTicks is meaningful. */
	int64_t minusPCRTicks; /**< This, minus the most recent PCR on config.pcrPID, in 27MHz ticks. Negative when it's late. */
	int driftValid;        /**< Boolean. */
	int64_t driftUs;       /**< Drift from walltime. Positive when the clock is running ahead. */
	uint32_t violations;   /**< Bitmask of LTNTSTOOLS_CLOCK_ANALYZER_LATE, _GAP and _GAP_PCR. */
};

/**
 * @brief       A PES header.
 */
struct ltntstools_clock_analyzer_pes_s
{
	const struct ltn_pes_packet_s *packet; /**< The header fields, without the payload. Only valid during the callback. */
	int parsed;                            /**< Boolean. False if the packet has too little of the PES header to use. pts and dts aren't present. */
	int truncated;                         /**< Boolean. The packet ended part way through the header. If pts or dts are present, they may be wrong. */
	struct ltntstools_clock_analyzer_timestamp_s pts;
	struct ltntstools_clock_analyzer_timestamp_s dts;

	/* How long the PREVIOUS PES on this pid took to arrive, between its first and last packets. */
	int deliveryValid;       /**< Boolean. False when the previous PES was not seen, or arrived in one packet: ignore the two below. */
	int64_t deliveryTicks;   /**< Measured by the PCR on config.pcrPID. 0 if no PCR arrived in between. */
	int64_t deliveryUs;      /**< Measured by walltime. */
};

struct ltntstools_clock_analyzer_event_s
{
	enum ltntstools_clock_analyzer_event_e type;
	uint16_t pid;
	int packetNr;         /**< Which packet in the call to _write() this came from, 0 is the first. */
	struct timeval ts;    /**< When it arrived. */
	union {
		struct ltntstools_clock_analyzer_pcr_s pcr;
		struct ltntstools_clock_analyzer_pes_s pes;
	};
};

typedef void (*ltntstools_clock_analyzer_callback)(void *userContext, const struct ltntstools_clock_analyzer_event_s *event);

struct ltntstools_clock_analyzer_config_s
{
	uint16_t pcrPID;          /**< PTS and DTS on every pid are compared with the PCR on this pid. [def: 0x31] */
	int pcrOnly;              /**< Boolean. Only measure PCRs, and ignore every PES. [def: 0] */
	int64_t maxGapMs;         /**< Flag timestamps that move by this much, or more. [def: 700] */
	uint32_t pcrWarmupCount;  /**< PCRs to ignore on each pid before measuring drift, because buffers in the
	                           *   network can release the start of a stream in a burst. [def: 100] */
	uint32_t trendSize;       /**< Samples in each PTS and DTS trend, 0 for no trends. Each trend uses 16 bytes
	                           *   per sample, and each pid can have two. [def: 0] */

	ltntstools_clock_analyzer_callback callback; /**< Optional */
	void *userContext;                           /**< Passed to the callback */
};

/**
 * @brief       The most recent measurements for a pid, and totals.
 */
struct ltntstools_clock_analyzer_pid_s
{
	struct ltntstools_clock_analyzer_pcr_s pcr;       /**< pcr.count is 0 if there hasn't been one. */
	struct ltntstools_clock_analyzer_timestamp_s pts; /**< pts.present is false if there hasn't been one. */
	struct ltntstools_clock_analyzer_timestamp_s dts; /**< dts.present is false if there hasn't been one. */

	uint64_t ptsLateCount;      /**< Number of LTNTSTOOLS_CLOCK_ANALYZER_LATE */
	uint64_t ptsGapCount;       /**< Number of PTS with either kind of gap */
	uint64_t dtsGapCount;       /**< Number of DTS with either kind of gap */
	uint64_t pesHeaderErrors;   /**< Number of PES headers that couldn't be parsed */
};

/**
 * @brief       Set every field to its default. Call this first, then change the fields you need.
 * @param[out]  struct ltntstools_clock_analyzer_config_s *cfg - configuration
 */
void ltntstools_clock_analyzer_config_init(struct ltntstools_clock_analyzer_config_s *cfg);

/**
 * @brief       Allocate a new analyzer.
 * @param[out]  void **hdl - handle, free it with ltntstools_clock_analyzer_free()
 * @param[in]   const struct ltntstools_clock_analyzer_config_s *cfg - configuration, which is copied.
 * @return      0 on success, else ERR_ARG, ERR_MEMORY or ERR_LOCK. *hdl is only changed on success.
 */
int ltntstools_clock_analyzer_alloc(void **hdl, const struct ltntstools_clock_analyzer_config_s *cfg);

/**
 * @brief       Free an analyzer, and everything it has measured. NULL is ignored.
 * @param[in]   void *hdl - handle
 */
void ltntstools_clock_analyzer_free(void *hdl);

/**
 * @brief       Analyze transport packets, calling the callback for every PCR and PES header in them.
 * @param[in]   void *hdl - handle
 * @param[in]   const uint8_t *pkts - packets of 188 bytes, each starting with the sync byte.
 * @param[in]   int packetCount - number of packets
 * @param[in]   const struct timeval *ts - when they arrived. NULL reads the current time. Use one or
 *              the other for the life of the handle. Drift is only as accurate as these times, so
 *              write packets as they arrive.
 * @return      packetCount on success, or ERR_ARG. ERR_MEMORY if any packet was skipped, because its pid
 *              was new and couldn't be allocated. The others were analyzed, so don't write them again.
 */
ssize_t ltntstools_clock_analyzer_write(void *hdl, const uint8_t *pkts, int packetCount, const struct timeval *ts);

/**
 * @brief       Query the most recent measurements for a pid.
 * @param[in]   void *hdl - handle
 * @param[in]   uint16_t pid - pid
 * @param[out]  struct ltntstools_clock_analyzer_pid_s *result - only changed on success
 * @return      0 on success, else ERR_ARG, or ERR_NOT_FOUND if the pid hasn't been seen.
 */
int ltntstools_clock_analyzer_query_pid(void *hdl, uint16_t pid, struct ltntstools_clock_analyzer_pid_s *result);

/**
 * @brief       Query the trend of a clock: x is walltime, and y is the clock, both in seconds since the
 *              trend began. A slope of 1.0 is a perfect clock. The first 16 timestamps aren't included.
 * @param[in]   void *hdl - handle
 * @param[in]   uint16_t pid - pid
 * @param[in]   enum ltntstools_clock_analyzer_clock_e clock - PTS or DTS
 * @param[out]  struct ltntstools_lineartrend_s **trend - a copy, that the caller must free with
 *              ltntstools_lineartrend_free(). Only changed on success.
 * @return      0 on success, else ERR_ARG, ERR_MEMORY, or ERR_NOT_FOUND if there isn't a trend.
 */
int ltntstools_clock_analyzer_query_trend(void *hdl, uint16_t pid, enum ltntstools_clock_analyzer_clock_e clock,
	struct ltntstools_lineartrend_s **trend);

#ifdef __cplusplus
};
#endif

#endif /* LIBLTNTSTOOLS_CLOCK_ANALYZER_H */
