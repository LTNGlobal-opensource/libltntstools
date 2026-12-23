/* Copyright LTN Global Communications, Inc. 2026. All Rights Reserved. */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libltntstools/ltntstools.h"
#include "libltntstools/klbitstream_readwriter.h"

#define LAST_PID 0x1fff

/* Allow the first few samples to flow past, before starting a trend. */
#define TREND_WARMUP_COUNT 16

#define PTS_HZ 90000

struct trend_s
{
	struct ltntstools_lineartrend_s *trend; /* Allocated on first use. */
	int allocFailed;
	uint64_t counter;
	int started;
	double first_x;
	double first_y;
};

/* A PTS or DTS clock on one pid. */
struct timestamp_clock_s
{
	struct ltntstools_clock_s clk;
	int64_t previousTicks;
	int64_t previousPidPCR;  /* PCR on this pid, when the previous timestamp arrived */
	struct trend_s trend;
};

struct pid_s
{
	/* Only used by the writer, no lock needed. */
	struct ltn_pes_packet_s pes; /* Working data, holds the most recent header. */
	struct ltntstools_clock_s clk_pcr;
	struct timestamp_clock_s pts, dts;

	int headerSeen;              /* When the current PES began to arrive */
	int64_t headerPCR;
	struct timeval headerTime;
	int continuationSeen;        /* When its most recent packet arrived */
	int64_t continuationPCR;
	struct timeval continuationTime;

	/* Written by the writer with the lock, so the writer can read it without one. */
	struct ltntstools_clock_analyzer_pid_s result;
};

struct clock_analyzer_s
{
	struct ltntstools_clock_analyzer_config_s cfg;

	/* Guards: pids[] (the pointers), each pid's result, and each trend and its pointer.
	 * Never held during a callback.
	 */
	pthread_mutex_t lock;

	struct pid_s *pids[LAST_PID + 1];
};

void ltntstools_clock_analyzer_config_init(struct ltntstools_clock_analyzer_config_s *cfg)
{
	if (!cfg)
		return;

	memset(cfg, 0, sizeof(*cfg));
	cfg->pcrPID = 0x31;
	cfg->maxGapMs = 700;
	cfg->pcrWarmupCount = 100;
}

int ltntstools_clock_analyzer_alloc(void **hdl, const struct ltntstools_clock_analyzer_config_s *cfg)
{
	if (!hdl || !cfg || cfg->pcrPID > LAST_PID)
		return LTNTSTOOLS_CLOCK_ANALYZER_ERR_ARG;

	struct clock_analyzer_s *ctx = calloc(1, sizeof(*ctx));
	if (!ctx)
		return LTNTSTOOLS_CLOCK_ANALYZER_ERR_MEMORY;

	ctx->cfg = *cfg;
	if (pthread_mutex_init(&ctx->lock, NULL) != 0) {
		free(ctx);
		return LTNTSTOOLS_CLOCK_ANALYZER_ERR_LOCK;
	}

	*hdl = ctx;
	return 0;
}

void ltntstools_clock_analyzer_free(void *hdl)
{
	struct clock_analyzer_s *ctx = hdl;
	if (!ctx)
		return;

	for (int i = 0; i <= LAST_PID; i++) {
		struct pid_s *p = ctx->pids[i];
		if (!p)
			continue;

		ltntstools_lineartrend_free(p->pts.trend.trend);
		ltntstools_lineartrend_free(p->dts.trend.trend);
		ltn_pes_packet_init(&p->pes); /* Free anything attached to it. */
		free(p);
	}
	pthread_mutex_destroy(&ctx->lock);
	free(ctx);
}

static struct pid_s *_pid_get(struct clock_analyzer_s *ctx, uint16_t pid)
{
	struct pid_s *p = ctx->pids[pid];
	if (p)
		return p;

	p = calloc(1, sizeof(*p));
	if (!p)
		return NULL;

	ltntstools_clock_initialize(&p->clk_pcr);
	ltntstools_clock_establish_timebase(&p->clk_pcr, PCR_CLOCK_HZ);
	ltntstools_clock_initialize(&p->pts.clk);
	ltntstools_clock_establish_timebase(&p->pts.clk, PTS_HZ);
	ltntstools_clock_initialize(&p->dts.clk);
	ltntstools_clock_establish_timebase(&p->dts.clk, PTS_HZ);

	pthread_mutex_lock(&ctx->lock);
	ctx->pids[pid] = p;
	pthread_mutex_unlock(&ctx->lock);

	return p;
}

/* The most recent PCR on the pid that everything is compared with. 0 if there isn't one. */
static int64_t _reference_pcr(struct clock_analyzer_s *ctx, int *havePCR)
{
	struct pid_s *p = ctx->pids[ctx->cfg.pcrPID];

	*havePCR = p && p->result.pcr.count > 0;
	return *havePCR ? p->result.pcr.ticks : 0;
}

static void _event(struct clock_analyzer_s *ctx, const struct ltntstools_clock_analyzer_event_s *event)
{
	if (ctx->cfg.callback)
		ctx->cfg.callback(ctx->cfg.userContext, event);
}

static void _process_pcr(struct clock_analyzer_s *ctx, struct pid_s *p, const uint8_t *pkt,
	struct ltntstools_clock_analyzer_event_s *event)
{
	uint64_t ticks;
	if (ltntstools_scr(pkt, &ticks) < 0)
		return;

	struct ltntstools_clock_analyzer_pcr_s pcr = p->result.pcr;

	if (pcr.count++ == 0) {
		pcr.firstTicks = ticks;
	} else {
		pcr.diffTicks = ltntstools_scr_diff(pcr.ticks, ticks);
	}
	pcr.ticks = ticks;

	if (pcr.count > ctx->cfg.pcrWarmupCount) {
		if (!ltntstools_clock_is_established_wallclock(&p->clk_pcr))
			ltntstools_clock_establish_wallclock_at(&p->clk_pcr, ticks, &event->ts);

		ltntstools_clock_set_ticks_at(&p->clk_pcr, ticks, &event->ts);
		pcr.driftUs = ltntstools_clock_get_drift_us_at(&p->clk_pcr, &event->ts);
		pcr.driftValid = 1;
	}

	pthread_mutex_lock(&ctx->lock);
	p->result.pcr = pcr;
	pthread_mutex_unlock(&ctx->lock);

	event->type = LTNTSTOOLS_CLOCK_ANALYZER_EVENT_PCR;
	event->pcr = pcr;
	_event(ctx, event);
}

/* Called before a new header is parsed, with the timestamp from the previous one. */
static void _timestamp_advance(struct clock_analyzer_s *ctx, struct timestamp_clock_s *t, int64_t ticks,
	const char *trendName, uint16_t pid, const struct timeval *ts)
{
	if (!ltntstools_clock_is_established_wallclock(&t->clk))
		ltntstools_clock_establish_wallclock_at(&t->clk, ticks, ts);
	ltntstools_clock_set_ticks_at(&t->clk, ticks, ts);

	if (ctx->cfg.trendSize && !t->trend.trend && !t->trend.allocFailed) {
		char name[64];
		snprintf(name, sizeof(name), trendName, pid);

		struct ltntstools_lineartrend_s *trend = ltntstools_lineartrend_alloc(ctx->cfg.trendSize, name);
		if (!trend)
			t->trend.allocFailed = 1; /* Carry on without one. */

		pthread_mutex_lock(&ctx->lock);
		t->trend.trend = trend;
		pthread_mutex_unlock(&ctx->lock);
	}
}

static void _trend_add(struct clock_analyzer_s *ctx, struct trend_s *t, int64_t ticks, const struct timeval *ts)
{
	if (++t->counter <= TREND_WARMUP_COUNT || !t->trend)
		return;

	double x = ts->tv_sec + ts->tv_usec / 1000000.0;
	double y = ticks / (double)PTS_HZ;
	if (!t->started) {
		t->started = 1;
		t->first_x = x;
		t->first_y = y;
	}

	pthread_mutex_lock(&ctx->lock);
	ltntstools_lineartrend_add(t->trend, x - t->first_x, y - t->first_y);
	pthread_mutex_unlock(&ctx->lock);
}

static void _process_timestamp(struct clock_analyzer_s *ctx, struct pid_s *p, struct timestamp_clock_s *t, int64_t ticks,
	const struct ltntstools_clock_analyzer_timestamp_s *previous, struct ltntstools_clock_analyzer_timestamp_s *result,
	const struct timeval *ts)
{
	result->present = 1;
	result->ticks = ticks;
	result->count = previous->count + 1;
	result->havePrevious = previous->count > 0;
	result->diffTicks = ltntstools_pts_diff(t->previousTicks, ticks);

	result->pcrElapsedMs = ltntstools_scr_diff(t->previousPidPCR, p->result.pcr.ticks) / 27000;
	t->previousPidPCR = p->result.pcr.ticks;

	result->minusPCRTicks = (ticks * 300) - _reference_pcr(ctx, &result->havePCR);

	if (ltntstools_clock_is_established_wallclock(&t->clk)) {
		result->driftValid = 1;
		result->driftUs = ltntstools_clock_get_drift_us_at(&t->clk, ts);
	}

	_trend_add(ctx, &t->trend, ticks, ts);
}

static void _check_gaps(struct clock_analyzer_s *ctx, struct ltntstools_clock_analyzer_timestamp_s *t)
{
	/* The first one has nothing to be compared with. */
	if (!t->havePrevious)
		return;

	if (PTS_TICKS_TO_MS(t->diffTicks) >= ctx->cfg.maxGapMs)
		t->violations |= LTNTSTOOLS_CLOCK_ANALYZER_GAP;
	if (t->pcrElapsedMs >= ctx->cfg.maxGapMs)
		t->violations |= LTNTSTOOLS_CLOCK_ANALYZER_GAP_PCR;
}

static void _process_pes_header(struct clock_analyzer_s *ctx, struct pid_s *p, const uint8_t *buf, int lengthBytes,
	struct ltntstools_clock_analyzer_event_s *event)
{
	struct ltntstools_clock_analyzer_pes_s *pes = &event->pes;

	/* The clocks advance to the previous timestamp now, so drift is measured one PES behind. */
	if (p->pes.PTS_DTS_flags & 2) {
		p->pts.previousTicks = p->pes.PTS;
		p->dts.previousTicks = p->pes.DTS;
		_timestamp_advance(ctx, &p->pts, p->pes.PTS, "PTS 0x%04x to Wallclock delta", event->pid, &event->ts);
	}
	if (p->pes.PTS_DTS_flags == 3) {
		_timestamp_advance(ctx, &p->dts, p->pes.DTS, "DTS 0x%04x to SCR tick delta", event->pid, &event->ts);
	}

	struct klbs_context_s bs;
	klbs_init(&bs);
	klbs_read_set_buffer(&bs, (uint8_t *)buf, lengthBytes);

	/* On failure, p->pes can still describe the previous header. */
	pes->parsed = ltn_pes_packet_parse(&p->pes, &bs, 1 /* SkipDataExtraction */) > 0;
	pes->truncated = !pes->parsed || bs.overrun;
	pes->packet = &p->pes;

	if (pes->parsed && (p->pes.PTS_DTS_flags & 2)) {
		_process_timestamp(ctx, p, &p->pts, p->pes.PTS, &p->result.pts, &pes->pts, &event->ts);

		/* B frames: a PTS that's a little behind the previous one hasn't wrapped. */
		if (pes->pts.diffTicks > (10 * PTS_HZ))
			pes->pts.diffTicks -= MAX_PTS_VALUE;

		if (pes->pts.minusPCRTicks < 0)
			pes->pts.violations |= LTNTSTOOLS_CLOCK_ANALYZER_LATE;
		_check_gaps(ctx, &pes->pts);
	}
	if (pes->parsed && p->pes.PTS_DTS_flags == 3) {
		_process_timestamp(ctx, p, &p->dts, p->pes.DTS, &p->result.dts, &pes->dts, &event->ts);
		_check_gaps(ctx, &pes->dts);
	}

	const uint32_t gaps = LTNTSTOOLS_CLOCK_ANALYZER_GAP | LTNTSTOOLS_CLOCK_ANALYZER_GAP_PCR;

	pthread_mutex_lock(&ctx->lock);
	if (!pes->parsed)
		p->result.pesHeaderErrors++;
	if (pes->pts.present) {
		p->result.pts = pes->pts;
		p->result.ptsLateCount += (pes->pts.violations & LTNTSTOOLS_CLOCK_ANALYZER_LATE) != 0;
		p->result.ptsGapCount += (pes->pts.violations & gaps) != 0;
	}
	if (pes->dts.present) {
		p->result.dts = pes->dts;
		p->result.dtsGapCount += (pes->dts.violations & gaps) != 0;
	}
	pthread_mutex_unlock(&ctx->lock);

	event->type = LTNTSTOOLS_CLOCK_ANALYZER_EVENT_PES;
	_event(ctx, event);
}

static void _process_pes(struct clock_analyzer_s *ctx, struct pid_s *p, const uint8_t *pkt,
	struct ltntstools_clock_analyzer_event_s *event)
{
	int havePCR;
	int64_t pcr = _reference_pcr(ctx, &havePCR);

	if (!ltntstools_payload_unit_start_indicator(pkt)) {
		p->continuationSeen = 1;
		p->continuationPCR = pcr;
		p->continuationTime = event->ts;
		return;
	}

	memset(&event->pes, 0, sizeof(event->pes));
	event->pes.deliveryValid = p->headerSeen && p->continuationSeen;
	event->pes.deliveryTicks = p->continuationPCR - p->headerPCR;
	event->pes.deliveryUs = ltn_timeval_subtract_us(&p->continuationTime, &p->headerTime);

	p->headerSeen = 1;
	p->headerPCR = pcr;
	p->headerTime = event->ts;
	p->continuationSeen = 0;

	int offset = ltntstools_contains_pes_header(pkt + 4, 188 - 4);
	if (offset >= 0 && event->pid > 0)
		_process_pes_header(ctx, p, pkt + 4 + offset, 188 - 4 - offset, event);
}

ssize_t ltntstools_clock_analyzer_write(void *hdl, const uint8_t *pkts, int packetCount, const struct timeval *ts)
{
	struct clock_analyzer_s *ctx = hdl;
	if (!ctx || !pkts || packetCount < 0)
		return LTNTSTOOLS_CLOCK_ANALYZER_ERR_ARG;

	struct timeval now;
	if (ts)
		now = *ts;
	else
		gettimeofday(&now, NULL);

	ssize_t ret = packetCount;

	for (int i = 0; i < packetCount; i++) {
		const uint8_t *pkt = pkts + ((size_t)i * 188);

		struct ltntstools_clock_analyzer_event_s event;
		event.pid = ltntstools_pid(pkt);
		event.packetNr = i;
		event.ts = now;

		struct pid_s *p = _pid_get(ctx, event.pid);
		if (!p) {
			ret = LTNTSTOOLS_CLOCK_ANALYZER_ERR_MEMORY;
			continue;
		}

		/* In this order: a PES is compared with the PCR in the same packet. */
		_process_pcr(ctx, p, pkt, &event);
		if (!ctx->cfg.pcrOnly)
			_process_pes(ctx, p, pkt, &event);
	}

	return ret;
}

int ltntstools_clock_analyzer_query_pid(void *hdl, uint16_t pid, struct ltntstools_clock_analyzer_pid_s *result)
{
	struct clock_analyzer_s *ctx = hdl;
	if (!ctx || !result || pid > LAST_PID)
		return LTNTSTOOLS_CLOCK_ANALYZER_ERR_ARG;

	int ret = LTNTSTOOLS_CLOCK_ANALYZER_ERR_NOT_FOUND;

	pthread_mutex_lock(&ctx->lock);
	if (ctx->pids[pid]) {
		*result = ctx->pids[pid]->result;
		ret = 0;
	}
	pthread_mutex_unlock(&ctx->lock);

	return ret;
}

int ltntstools_clock_analyzer_query_trend(void *hdl, uint16_t pid, enum ltntstools_clock_analyzer_clock_e clock,
	struct ltntstools_lineartrend_s **trend)
{
	struct clock_analyzer_s *ctx = hdl;
	if (!ctx || !trend || pid > LAST_PID ||
		(clock != LTNTSTOOLS_CLOCK_ANALYZER_PTS && clock != LTNTSTOOLS_CLOCK_ANALYZER_DTS))
		return LTNTSTOOLS_CLOCK_ANALYZER_ERR_ARG;

	int ret = LTNTSTOOLS_CLOCK_ANALYZER_ERR_NOT_FOUND;

	pthread_mutex_lock(&ctx->lock);
	struct pid_s *p = ctx->pids[pid];
	if (p) {
		const struct ltntstools_lineartrend_s *src =
			clock == LTNTSTOOLS_CLOCK_ANALYZER_PTS ? p->pts.trend.trend : p->dts.trend.trend;
		if (src) {
			struct ltntstools_lineartrend_s *dup = ltntstools_lineartrend_clone(src);
			if (dup) {
				*trend = dup;
				ret = 0;
			} else {
				ret = LTNTSTOOLS_CLOCK_ANALYZER_ERR_MEMORY;
			}
		}
	}
	pthread_mutex_unlock(&ctx->lock);

	return ret;
}
