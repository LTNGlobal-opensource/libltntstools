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

/* A PTS is 33 bits, and a PCR is the same clock at 300 times the rate. */
#define PTS_WRAP (INT64_C(1) << 33)
#define PCR_WRAP (PTS_WRAP * 300)

/* PES's that have ended, and are waiting for the next PCR. */
#define MAX_PENDING 64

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

/* When a packet arrived, measured by the PCR on config.pcrPID. */
struct arrival_s
{
	uint64_t packet;       /* Packet number */
	uint64_t previousPacket;
	int64_t previousPCR;   /* The PCR before the packet, and which packet that was */
	uint64_t epoch;
	int resolved;          /* pcr is known */
	int approximate;
	int64_t pcr;
};

/* A video PES, from when its header arrives until its arrival has been checked. */
struct video_pes_s
{
	int open;              /* Boolean */
	uint16_t pid;
	uint64_t count;
	int hasDTS;
	int64_t decodeTicks;
	uint64_t epoch;        /* When the header arrived */
	int haveEnd;           /* Boolean, a PCR had been seen by the end of the PES */
	struct arrival_s end;
};

/* What the conformance checks need to know about a pid. */
struct conformance_s
{
	int discontinuity;     /* Boolean, signalled, and waiting for the next PCR. */
	int haveCC;
	uint8_t cc;            /* Of the last packet with a payload. */

	int isAC3;
	int haveDecode;
	int64_t decodeTicks;
	uint64_t decodeEpoch;
	int havePTS;
	int64_t ptsTicks;
	uint64_t ptsEpoch;

	struct video_pes_s video;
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

	struct conformance_s spec;
	struct pid_s *nextVideo;     /* List of the pids that contain video, see ctx->videoPids */
	int isVideo;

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

	/* Conformance. Only used by the writer, no lock needed. */
	uint64_t packetNr;           /* Of the current packet, from the first one written. */
	uint64_t epoch;              /* Changes whenever the stream signals a new clock */
	int haveReference;           /* The most recent PCR on config.pcrPID, and its packet. */
	int64_t referencePCR;
	uint64_t referencePacket;
	struct pid_s *videoPids;
	struct video_pes_s pending[MAX_PENDING];
	int pendingCount;
};

/* a - b, for clocks that wrap. The result is negative if a is behind b. */
static int64_t _clock_step(int64_t a, int64_t b, int64_t wrap)
{
	int64_t diff = (a - b) % wrap;
	if (diff > wrap / 2)
		diff -= wrap;
	else if (diff < -(wrap / 2))
		diff += wrap;
	return diff;
}

void ltntstools_clock_analyzer_config_init(struct ltntstools_clock_analyzer_config_s *cfg)
{
	if (!cfg)
		return;

	memset(cfg, 0, sizeof(*cfg));
	cfg->pcrPID = 0x31;
	cfg->maxGapMs = 700;
	cfg->pcrWarmupCount = 100;
	cfg->maxPCRIntervalMs = 40;
	cfg->maxPCRJumpMs = 100;
	cfg->maxPTSIntervalMs = 700;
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

/* ---- Conformance: when the end of each video PES arrived ---- */

static void _video_pes_check(struct clock_analyzer_s *ctx, const struct video_pes_s *v,
	const struct ltntstools_clock_analyzer_event_s *current)
{
	/* The clock changed while it was arriving, its timestamps belong to the old one. */
	if (v->epoch != v->end.epoch)
		return;

	struct ltntstools_clock_analyzer_event_s event;
	memset(&event, 0, sizeof(event));
	event.type = LTNTSTOOLS_CLOCK_ANALYZER_EVENT_ARRIVAL;
	event.pid = v->pid;
	event.packetNr = current->packetNr;
	event.ts = current->ts;

	struct ltntstools_clock_analyzer_arrival_s *a = &event.arrival;
	a->count = v->count;
	a->hasDTS = v->hasDTS;
	a->decodeTicks = v->decodeTicks;
	a->pcrTicks = v->end.pcr;
	a->approximate = v->end.approximate;
	a->marginTicks = _clock_step(v->decodeTicks * 300, v->end.pcr, PCR_WRAP);
	if (a->marginTicks < 0)
		a->violations |= LTNTSTOOLS_CLOCK_ANALYZER_SPEC_PES_LATE;

	struct pid_s *p = ctx->pids[v->pid];
	pthread_mutex_lock(&ctx->lock);
	if (p->result.arrivalCount++ == 0 || a->marginTicks < p->result.arrivalMarginMinTicks)
		p->result.arrivalMarginMinTicks = a->marginTicks;
	p->result.arrivalMarginTicks = a->marginTicks;
	p->result.pesLateCount += a->violations != 0;
	pthread_mutex_unlock(&ctx->lock);

	_event(ctx, &event);
}

/* ISO13818-1 2.4.2.2: a byte arrives at a time interpolated between the PCRs either side of it.
 * Without a usable next PCR, it can't have arrived before the previous one.
 */
static void _arrival_resolve(struct arrival_s *a, int usable, int64_t stepTicks, uint64_t packet)
{
	if (a->resolved)
		return;

	a->resolved = 1;
	a->pcr = a->previousPCR;
	if (usable && packet > a->previousPacket) {
		double fraction = (double)(a->packet - a->previousPacket) / (double)(packet - a->previousPacket);
		a->pcr = (a->previousPCR + (int64_t)(stepTicks * fraction)) % PCR_WRAP;
	} else {
		a->approximate = 1;
	}
}

/* A PCR arrived on config.pcrPID. */
static void _reference_update(struct clock_analyzer_s *ctx, const struct ltntstools_clock_analyzer_pcr_s *pcr,
	const struct ltntstools_clock_analyzer_event_s *event)
{
	const int usable = !pcr->discontinuity && !(pcr->violations & LTNTSTOOLS_CLOCK_ANALYZER_SPEC_PCR_JUMP);

	for (struct pid_s *p = ctx->videoPids; p; p = p->nextVideo) {
		if (p->spec.video.open && p->spec.video.haveEnd)
			_arrival_resolve(&p->spec.video.end, usable, pcr->stepTicks, ctx->packetNr);
	}
	for (int i = 0; i < ctx->pendingCount; i++) {
		_arrival_resolve(&ctx->pending[i].end, usable, pcr->stepTicks, ctx->packetNr);
		_video_pes_check(ctx, &ctx->pending[i], event);
	}
	ctx->pendingCount = 0;

	ctx->haveReference = 1;
	ctx->referencePCR = pcr->ticks;
	ctx->referencePacket = ctx->packetNr;
}

/* The current packet is the latest one in this PES. */
static void _video_pes_extend(struct clock_analyzer_s *ctx, struct video_pes_s *v)
{
	if (!ctx->haveReference)
		return;

	v->haveEnd = 1;
	memset(&v->end, 0, sizeof(v->end));
	v->end.packet = ctx->packetNr;
	v->end.previousPacket = ctx->referencePacket;
	v->end.previousPCR = ctx->referencePCR;
	v->end.epoch = ctx->epoch;
	if (ctx->referencePacket == ctx->packetNr) {
		v->end.resolved = 1;
		v->end.pcr = ctx->referencePCR;
	}
}

/* The next PES has started, so this one is complete. */
static void _video_pes_close(struct clock_analyzer_s *ctx, struct video_pes_s *v,
	const struct ltntstools_clock_analyzer_event_s *event)
{
	if (!v->open)
		return;
	v->open = 0;
	if (!v->haveEnd)
		return;

	if (v->end.resolved) {
		_video_pes_check(ctx, v, event);
		return;
	}

	if (ctx->pendingCount == MAX_PENDING) {
		/* The PCRs have stopped. Don't wait any longer for the oldest. */
		struct video_pes_s oldest = ctx->pending[0];
		memmove(&ctx->pending[0], &ctx->pending[1], (MAX_PENDING - 1) * sizeof(ctx->pending[0]));
		ctx->pendingCount--;
		_arrival_resolve(&oldest.end, 0, 0, 0);
		_video_pes_check(ctx, &oldest, event);
	}
	ctx->pending[ctx->pendingCount++] = *v;
}

/* ---- Conformance: each value ---- */

static void _check_pcr(struct clock_analyzer_s *ctx, struct pid_s *p, struct ltntstools_clock_analyzer_pcr_s *pcr, int64_t previousTicks)
{
	pcr->violations = 0;
	pcr->stepTicks = 0;
	pcr->discontinuity = p->spec.discontinuity;
	p->spec.discontinuity = 0;

	if (pcr->discontinuity) {
		ctx->epoch++;
		return;
	}
	if (pcr->count < 2)
		return;

	pcr->stepTicks = _clock_step(pcr->ticks, previousTicks, PCR_WRAP);
	if (pcr->stepTicks > (int64_t)ctx->cfg.maxPCRIntervalMs * 27000)
		pcr->violations |= LTNTSTOOLS_CLOCK_ANALYZER_SPEC_PCR_INTERVAL;
	if (pcr->stepTicks < 0 || pcr->stepTicks > (int64_t)ctx->cfg.maxPCRJumpMs * 27000)
		pcr->violations |= LTNTSTOOLS_CLOCK_ANALYZER_SPEC_PCR_JUMP;
}

static int _is_video(const struct ltn_pes_packet_s *pes)
{
	return pes->stream_id >= 0xe0 && pes->stream_id <= 0xef;
}

/* buf starts with the PES header. */
static int _is_audio_or_video(struct pid_s *p, const uint8_t *buf, int lengthBytes)
{
	if (p->pes.stream_id >= 0xc0 && p->pes.stream_id <= 0xef)
		return 1;

	if (p->pes.stream_id == 0xbd && lengthBytes > 9) {
		const int payload = 9 + buf[8];
		if (payload + 1 < lengthBytes && buf[payload] == 0x0b && buf[payload + 1] == 0x77)
			p->spec.isAC3 = 1;
	}
	return p->spec.isAC3;
}

/* Called after the PES header has been parsed. */
static void _check_timestamps(struct clock_analyzer_s *ctx, struct pid_s *p, const uint8_t *buf, int lengthBytes,
	struct ltntstools_clock_analyzer_pes_s *pes)
{
	struct conformance_s *spec = &p->spec;
	struct ltntstools_clock_analyzer_timestamp_s *pts = &pes->pts;
	struct ltntstools_clock_analyzer_timestamp_s *decode = pes->dts.present ? &pes->dts : &pes->pts;
	const int isAV = _is_audio_or_video(p, buf, lengthBytes);

	if (pes->dts.present && _clock_step(pts->ticks, pes->dts.ticks, PTS_WRAP) < 0)
		pts->violations |= LTNTSTOOLS_CLOCK_ANALYZER_SPEC_PTS_BEFORE_DTS;

	/* Values either side of a new clock can't be compared. */
	if (spec->haveDecode && spec->decodeEpoch == ctx->epoch) {
		decode->decodeStepTicks = _clock_step(decode->ticks, spec->decodeTicks, PTS_WRAP);
		if (decode->decodeStepTicks < 0 || (decode->decodeStepTicks == 0 && isAV))
			decode->violations |= LTNTSTOOLS_CLOCK_ANALYZER_SPEC_DTS_ORDER;
	}
	spec->haveDecode = 1;
	spec->decodeTicks = decode->ticks;
	spec->decodeEpoch = ctx->epoch;

	if (spec->havePTS && spec->ptsEpoch == ctx->epoch) {
		pts->stepTicks = _clock_step(pts->ticks, spec->ptsTicks, PTS_WRAP);
		if (isAV && pts->stepTicks > (int64_t)ctx->cfg.maxPTSIntervalMs * 90)
			pts->violations |= LTNTSTOOLS_CLOCK_ANALYZER_SPEC_PTS_INTERVAL;
	}
	spec->havePTS = 1;
	spec->ptsTicks = pts->ticks;
	spec->ptsEpoch = ctx->epoch;
}

/* Called for every packet, before anything else. Returns true if it's a duplicate, which is legal. */
static int _track_packet(struct pid_s *p, const uint8_t *pkt)
{
	struct conformance_s *spec = &p->spec;
	const uint8_t afc = ltntstools_adaption_field_control(pkt);

	int discontinuity = 0;
	if ((afc & 2) && ltntstools_adaption_field_length(pkt) > 0 && (pkt[5] & 0x80)) {
		discontinuity = 1;
		spec->discontinuity = 1;
	}

	if ((afc & 1) == 0)
		return 0; /* The counter only counts payloads */

	const uint8_t cc = ltntstools_continuity_counter(pkt);
	const int duplicate = spec->haveCC && !discontinuity && cc == spec->cc;
	const int lost = spec->haveCC && !discontinuity && !duplicate && cc != ((spec->cc + 1) & 0x0f);
	spec->haveCC = 1;
	spec->cc = cc;

	/* The start of the next PES may have been lost, so it's not known when this one ended. */
	if (lost)
		spec->video.open = 0;

	return duplicate;
}

static void _process_pcr(struct clock_analyzer_s *ctx, struct pid_s *p, const uint8_t *pkt,
	struct ltntstools_clock_analyzer_event_s *event)
{
	uint64_t ticks;
	if (ltntstools_scr(pkt, &ticks) < 0)
		return;

	struct ltntstools_clock_analyzer_pcr_s pcr = p->result.pcr;
	const int64_t previousTicks = pcr.ticks;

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

	_check_pcr(ctx, p, &pcr, previousTicks);

	pthread_mutex_lock(&ctx->lock);
	p->result.pcr = pcr;
	p->result.pcrIntervalCount += (pcr.violations & LTNTSTOOLS_CLOCK_ANALYZER_SPEC_PCR_INTERVAL) != 0;
	p->result.pcrJumpCount += (pcr.violations & LTNTSTOOLS_CLOCK_ANALYZER_SPEC_PCR_JUMP) != 0;
	p->result.discontinuityCount += pcr.discontinuity;
	pthread_mutex_unlock(&ctx->lock);

	event->type = LTNTSTOOLS_CLOCK_ANALYZER_EVENT_PCR;
	event->pcr = pcr;
	_event(ctx, event);

	if (event->pid == ctx->cfg.pcrPID)
		_reference_update(ctx, &pcr, event);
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

	/* The PTS and PCR wrap at different times, so allow for only one of them having wrapped. */
	const int64_t pcr = _reference_pcr(ctx, &result->havePCR);
	result->minusPCRTicks = result->havePCR ? _clock_step(ticks * 300, pcr, PCR_WRAP) : ticks * 300;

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
	int checkSpec, struct ltntstools_clock_analyzer_event_s *event)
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

	/* A truncated header can have the wrong timestamps. */
	if (checkSpec && pes->pts.present && !pes->truncated) {
		_check_timestamps(ctx, p, buf, lengthBytes, pes);

		if (_is_video(&p->pes)) {
			if (!p->isVideo) {
				p->isVideo = 1;
				p->nextVideo = ctx->videoPids;
				ctx->videoPids = p;
			}

			struct video_pes_s *v = &p->spec.video;
			memset(v, 0, sizeof(*v));
			v->open = 1;
			v->pid = event->pid;
			v->count = pes->pts.count;
			v->hasDTS = pes->dts.present;
			v->decodeTicks = pes->dts.present ? pes->dts.ticks : pes->pts.ticks;
			v->epoch = ctx->epoch;
			_video_pes_extend(ctx, v);
		}
	}

	const uint32_t gaps = LTNTSTOOLS_CLOCK_ANALYZER_GAP | LTNTSTOOLS_CLOCK_ANALYZER_GAP_PCR;

	pthread_mutex_lock(&ctx->lock);
	if (!pes->parsed)
		p->result.pesHeaderErrors++;
	if (pes->pts.present) {
		p->result.pts = pes->pts;
		p->result.ptsLateCount += (pes->pts.violations & LTNTSTOOLS_CLOCK_ANALYZER_LATE) != 0;
		p->result.ptsGapCount += (pes->pts.violations & gaps) != 0;
		p->result.dtsOrderCount += ((pes->pts.violations | pes->dts.violations) & LTNTSTOOLS_CLOCK_ANALYZER_SPEC_DTS_ORDER) != 0;
		p->result.ptsBeforeDTSCount += (pes->pts.violations & LTNTSTOOLS_CLOCK_ANALYZER_SPEC_PTS_BEFORE_DTS) != 0;
		p->result.ptsIntervalCount += (pes->pts.violations & LTNTSTOOLS_CLOCK_ANALYZER_SPEC_PTS_INTERVAL) != 0;
	}
	if (pes->dts.present) {
		p->result.dts = pes->dts;
		p->result.dtsGapCount += (pes->dts.violations & gaps) != 0;
	}
	pthread_mutex_unlock(&ctx->lock);

	event->type = LTNTSTOOLS_CLOCK_ANALYZER_EVENT_PES;
	_event(ctx, event);
}

static void _process_pes(struct clock_analyzer_s *ctx, struct pid_s *p, const uint8_t *pkt, int duplicate,
	struct ltntstools_clock_analyzer_event_s *event)
{
	const int afc = ltntstools_adaption_field_control(pkt);
	const int payload = (afc & 2) ? 5 + ltntstools_adaption_field_length(pkt) : 4;
	const int hasPayload = (afc & 1) && payload < 188;

	if (hasPayload && !duplicate && p->spec.video.open) {
		if (ltntstools_payload_unit_start_indicator(pkt))
			_video_pes_close(ctx, &p->spec.video, event);
		else
			_video_pes_extend(ctx, &p->spec.video);
	}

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
	if (offset >= 0 && event->pid > 0) {
		/* The search can find something that isn't a PES header, in a table for example. */
		const int checkSpec = hasPayload && !duplicate && 4 + offset == payload;
		_process_pes_header(ctx, p, pkt + 4 + offset, 188 - 4 - offset, checkSpec, event);
	}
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
		ctx->packetNr++;

		struct ltntstools_clock_analyzer_event_s event;
		event.pid = ltntstools_pid(pkt);
		event.packetNr = i;
		event.ts = now;

		struct pid_s *p = _pid_get(ctx, event.pid);
		if (!p) {
			ret = LTNTSTOOLS_CLOCK_ANALYZER_ERR_MEMORY;
			continue;
		}

		const int duplicate = _track_packet(p, pkt);

		/* In this order: a PES is compared with the PCR in the same packet. */
		_process_pcr(ctx, p, pkt, &event);
		if (!ctx->cfg.pcrOnly)
			_process_pes(ctx, p, pkt, duplicate, &event);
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
