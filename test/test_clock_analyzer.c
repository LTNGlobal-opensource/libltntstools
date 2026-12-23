/* Copyright LTN Global Communications, Inc. All Rights Reserved. */

/* Unit tests for src/clock-analyzer.c / src/libltntstools/clock-analyzer.h.
 *
 * Every packet is written with an explicit arrival time, so all of the results are exact.
 *
 * NOTABLE BEHAVIOUR PINNED HERE, inherited from tstools_clock_inspector. These are limitations to be
 * fixed deliberately, and not by accident. See test_known_limitations().
 */

#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
#include "../src/clock-analyzer.c"
#undef calloc

static int g_failures = 0;

#define CHECK(cond) \
	do { \
		if (!(cond)) { \
			fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			g_failures++; \
		} \
	} while (0)

#define CHECK_EQ(a, b) \
	do { \
		int64_t _a = (int64_t)(a), _b = (int64_t)(b); \
		if (_a != _b) { \
			fprintf(stderr, "FAIL: %s:%d: %s (%" PRId64 ") != %s (%" PRId64 ")\n", \
				__FILE__, __LINE__, #a, _a, #b, _b); \
			g_failures++; \
		} \
	} while (0)

#define PCR_PID   0x31
#define VIDEO_PID 0x100
#define LATE      LTNTSTOOLS_CLOCK_ANALYZER_LATE
#define GAP       LTNTSTOOLS_CLOCK_ANALYZER_GAP
#define GAP_PCR   LTNTSTOOLS_CLOCK_ANALYZER_GAP_PCR
#define SECOND    90000LL
#define NONE      -1

/* ---- Packets ---- */

static void put_timestamp(uint8_t *p, int prefix, int64_t v)
{
	p[0] = (prefix << 4) | (((v >> 30) & 0x07) << 1) | 1;
	p[1] = v >> 22;
	p[2] = (((v >> 15) & 0x7f) << 1) | 1;
	p[3] = v >> 7;
	p[4] = ((v & 0x7f) << 1) | 1;
}

/* The start of a PES, optionally with a PCR in the same packet. DTS or PCR can be NONE. */
static void pes_packet(uint8_t *pkt, uint16_t pid, int64_t pts, int64_t dts, int64_t pcr)
{
	memset(pkt, 0xff, 188);
	pkt[0] = 0x47;
	pkt[1] = 0x40 | (pid >> 8);
	pkt[2] = pid;
	pkt[3] = 0x10;

	uint8_t *p = pkt + 4;
	if (pcr != NONE) {
		pkt[3] = 0x30;
		p[0] = 7;
		p[1] = 0x10;
		ltntstools_pcr_packTo(p + 2, 6, pcr);
		p += 8;
	}

	const uint8_t hdr[] = { 0, 0, 1, 0xe0, 0, 0, 0x80 };
	memcpy(p, hdr, sizeof(hdr));
	p[7] = pts == NONE ? 0 : dts == NONE ? 0x80 : 0xc0;
	p[8] = pts == NONE ? 0 : dts == NONE ? 5 : 10;
	if (pts != NONE)
		put_timestamp(p + 9, dts == NONE ? 2 : 3, pts);
	if (dts != NONE)
		put_timestamp(p + 14, 1, dts);
}

static void continuation_packet(uint8_t *pkt, uint16_t pid)
{
	memset(pkt, 0xaa, 188);
	pkt[0] = 0x47;
	pkt[1] = pid >> 8;
	pkt[2] = pid;
	pkt[3] = 0x10;
}

/* ---- An analyzer, that remembers its events ---- */

#define MAX_EVENTS 512
static struct ltntstools_clock_analyzer_event_s g_events[MAX_EVENTS];
static int g_eventCount;
static void *g_hdl;

static void record_event(void *userContext, const struct ltntstools_clock_analyzer_event_s *event)
{
	CHECK(userContext == &g_eventCount);

	/* This would deadlock if a lock was held during the callback. */
	struct ltntstools_clock_analyzer_pid_s r;
	CHECK_EQ(ltntstools_clock_analyzer_query_pid(g_hdl, event->pid, &r), 0);

	if (g_eventCount < MAX_EVENTS)
		g_events[g_eventCount++] = *event;
}

static struct ltntstools_clock_analyzer_config_s default_config(void)
{
	struct ltntstools_clock_analyzer_config_s cfg;
	ltntstools_clock_analyzer_config_init(&cfg);
	cfg.callback = record_event;
	cfg.userContext = &g_eventCount;
	cfg.pcrWarmupCount = 0;
	return cfg;
}

static void open_analyzer(const struct ltntstools_clock_analyzer_config_s *cfg)
{
	g_eventCount = 0;
	g_hdl = NULL;
	CHECK_EQ(ltntstools_clock_analyzer_alloc(&g_hdl, cfg), 0);
}

static void close_analyzer(void)
{
	ltntstools_clock_analyzer_free(g_hdl);
	g_hdl = NULL;
}

static struct timeval at_ms(int64_t ms)
{
	struct timeval tv;
	tv.tv_sec = 1000 + (ms / 1000);
	tv.tv_usec = (ms % 1000) * 1000;
	return tv;
}

static const struct ltntstools_clock_analyzer_event_s *last_event(void)
{
	static const struct ltntstools_clock_analyzer_event_s none;
	CHECK(g_eventCount > 0);
	return g_eventCount ? &g_events[g_eventCount - 1] : &none;
}

static const struct ltntstools_clock_analyzer_pcr_s *write_pcr(int64_t pcr, int64_t ms)
{
	static uint8_t cc = 0;
	uint8_t pkt[188];
	struct timeval ts = at_ms(ms);
	ltntstools_generatePCROnlyPacket(pkt, sizeof(pkt), PCR_PID, &cc, pcr);
	CHECK_EQ(ltntstools_clock_analyzer_write(g_hdl, pkt, 1, &ts), 1);
	CHECK_EQ(last_event()->type, LTNTSTOOLS_CLOCK_ANALYZER_EVENT_PCR);
	return &last_event()->pcr;
}

static const struct ltntstools_clock_analyzer_pes_s *write_pes(int64_t pts, int64_t dts, int64_t ms)
{
	uint8_t pkt[188];
	struct timeval ts = at_ms(ms);
	pes_packet(pkt, VIDEO_PID, pts, dts, NONE);
	CHECK_EQ(ltntstools_clock_analyzer_write(g_hdl, pkt, 1, &ts), 1);
	CHECK_EQ(last_event()->type, LTNTSTOOLS_CLOCK_ANALYZER_EVENT_PES);
	CHECK_EQ(last_event()->pid, VIDEO_PID);
	return &last_event()->pes;
}

/* ---- Tests ---- */

static void test_arguments(void)
{
	struct ltntstools_clock_analyzer_config_s cfg;
	ltntstools_clock_analyzer_config_init(NULL);
	ltntstools_clock_analyzer_config_init(&cfg);
	CHECK_EQ(cfg.pcrPID, 0x31);
	CHECK_EQ(cfg.maxGapMs, 700);
	CHECK_EQ(cfg.pcrWarmupCount, 100);
	CHECK_EQ(cfg.trendSize, 0);
	CHECK_EQ(cfg.pcrOnly, 0);

	void *hdl = &cfg;
	CHECK_EQ(ltntstools_clock_analyzer_alloc(NULL, &cfg), LTNTSTOOLS_CLOCK_ANALYZER_ERR_ARG);
	CHECK_EQ(ltntstools_clock_analyzer_alloc(&hdl, NULL), LTNTSTOOLS_CLOCK_ANALYZER_ERR_ARG);
	cfg.pcrPID = 0x2000;
	CHECK_EQ(ltntstools_clock_analyzer_alloc(&hdl, &cfg), LTNTSTOOLS_CLOCK_ANALYZER_ERR_ARG);
	CHECK(hdl == &cfg); /* Untouched */
	cfg.pcrPID = 0x1fff;
	CHECK_EQ(ltntstools_clock_analyzer_alloc(&hdl, &cfg), 0);

	uint8_t pkt[188];
	continuation_packet(pkt, VIDEO_PID);
	CHECK_EQ(ltntstools_clock_analyzer_write(NULL, pkt, 1, NULL), LTNTSTOOLS_CLOCK_ANALYZER_ERR_ARG);
	CHECK_EQ(ltntstools_clock_analyzer_write(hdl, NULL, 1, NULL), LTNTSTOOLS_CLOCK_ANALYZER_ERR_ARG);
	CHECK_EQ(ltntstools_clock_analyzer_write(hdl, pkt, -1, NULL), LTNTSTOOLS_CLOCK_ANALYZER_ERR_ARG);
	CHECK_EQ(ltntstools_clock_analyzer_write(hdl, pkt, 0, NULL), 0);

	struct ltntstools_clock_analyzer_pid_s r;
	CHECK_EQ(ltntstools_clock_analyzer_query_pid(hdl, VIDEO_PID, &r), LTNTSTOOLS_CLOCK_ANALYZER_ERR_NOT_FOUND);
	CHECK_EQ(ltntstools_clock_analyzer_write(hdl, pkt, 1, NULL), 1); /* Current time, no callback */
	CHECK_EQ(ltntstools_clock_analyzer_query_pid(hdl, VIDEO_PID, &r), 0);
	CHECK(r.pcr.count == 0 && !r.pts.present && !r.dts.present);
	CHECK_EQ(ltntstools_clock_analyzer_query_pid(hdl, 0x2000, &r), LTNTSTOOLS_CLOCK_ANALYZER_ERR_ARG);
	CHECK_EQ(ltntstools_clock_analyzer_query_pid(hdl, 0, NULL), LTNTSTOOLS_CLOCK_ANALYZER_ERR_ARG);
	CHECK_EQ(ltntstools_clock_analyzer_query_pid(NULL, 0, &r), LTNTSTOOLS_CLOCK_ANALYZER_ERR_ARG);

	struct ltntstools_lineartrend_s *t = NULL;
	CHECK_EQ(ltntstools_clock_analyzer_query_trend(hdl, VIDEO_PID, LTNTSTOOLS_CLOCK_ANALYZER_PTS, &t), LTNTSTOOLS_CLOCK_ANALYZER_ERR_NOT_FOUND);
	CHECK_EQ(ltntstools_clock_analyzer_query_trend(hdl, 5, LTNTSTOOLS_CLOCK_ANALYZER_PTS, &t), LTNTSTOOLS_CLOCK_ANALYZER_ERR_NOT_FOUND);
	CHECK_EQ(ltntstools_clock_analyzer_query_trend(hdl, 5, 9, &t), LTNTSTOOLS_CLOCK_ANALYZER_ERR_ARG);
	CHECK_EQ(ltntstools_clock_analyzer_query_trend(hdl, 0x2000, LTNTSTOOLS_CLOCK_ANALYZER_PTS, &t), LTNTSTOOLS_CLOCK_ANALYZER_ERR_ARG);
	CHECK_EQ(ltntstools_clock_analyzer_query_trend(hdl, 5, LTNTSTOOLS_CLOCK_ANALYZER_PTS, NULL), LTNTSTOOLS_CLOCK_ANALYZER_ERR_ARG);
	CHECK_EQ(ltntstools_clock_analyzer_query_trend(NULL, 5, LTNTSTOOLS_CLOCK_ANALYZER_PTS, &t), LTNTSTOOLS_CLOCK_ANALYZER_ERR_ARG);
	CHECK(t == NULL);

	ltntstools_clock_analyzer_free(hdl);
	ltntstools_clock_analyzer_free(NULL);
}

static void test_pcr(void)
{
	struct ltntstools_clock_analyzer_config_s cfg = default_config();
	cfg.pcrWarmupCount = 2;
	open_analyzer(&cfg);

	const struct ltntstools_clock_analyzer_pcr_s *pcr = write_pcr(1000, 0);
	CHECK_EQ(pcr->count, 1);
	CHECK_EQ(pcr->ticks, 1000);
	CHECK_EQ(pcr->diffTicks, 0);
	CHECK_EQ(pcr->driftValid, 0);

	CHECK_EQ(write_pcr(1000 + 27000 * 40, 500)->driftValid, 0);

	/* The clock starts here */
	pcr = write_pcr(1000 + 27000 * 80, 1000);
	CHECK_EQ(pcr->count, 3);
	CHECK_EQ(pcr->firstTicks, 1000);
	CHECK_EQ(pcr->diffTicks, 27000 * 40);
	CHECK_EQ(pcr->driftValid, 1);
	CHECK_EQ(pcr->driftUs, 0);

	CHECK_EQ(write_pcr(1000 + 27000 * 120, 1030)->driftUs, 10000);  /* 40ms of clock in 30ms */
	CHECK_EQ(write_pcr(1000 + 27000 * 160, 1100)->driftUs, -20000); /* 80ms in 100ms */
	close_analyzer();

	/* Across a wrap */
	cfg.pcrWarmupCount = 0;
	open_analyzer(&cfg);
	write_pcr(MAX_SCR_VALUE - 27000 * 20, 0);
	pcr = write_pcr(27000 * 20, 40);
	CHECK_EQ(pcr->diffTicks, 27000 * 40);
	CHECK_EQ(pcr->driftUs, 0);
	close_analyzer();
}

static void test_timestamps(void)
{
	struct ltntstools_clock_analyzer_config_s cfg = default_config();
	open_analyzer(&cfg);

	/* Before any PCR */
	const struct ltntstools_clock_analyzer_pes_s *pes = write_pes(10 * SECOND, 9 * SECOND, 0);
	CHECK(pes->parsed && pes->pts.present && pes->dts.present);
	CHECK_EQ(pes->pts.ticks, 10 * SECOND);
	CHECK_EQ(pes->dts.ticks, 9 * SECOND);
	CHECK_EQ(pes->pts.count, 1);
	CHECK(!pes->pts.havePrevious && !pes->pts.havePCR && !pes->pts.driftValid);
	CHECK(!pes->dts.havePrevious && !pes->dts.havePCR && !pes->dts.driftValid);
	CHECK_EQ(pes->pts.violations, 0); /* Nothing to compare the first with */
	CHECK_EQ(pes->dts.violations, 0);

	write_pcr(9 * SECOND * 300, 20);
	pes = write_pes(10 * SECOND + 3600, 9 * SECOND + 1800, 40);
	CHECK_EQ(pes->pts.count, 2);
	CHECK(pes->pts.havePrevious && pes->pts.havePCR && pes->pts.driftValid);
	CHECK_EQ(pes->pts.diffTicks, 3600);
	CHECK_EQ(pes->dts.diffTicks, 1800);
	CHECK_EQ(pes->pts.minusPCRTicks, (SECOND + 3600) * 300);
	CHECK_EQ(pes->dts.minusPCRTicks, 1800 * 300);
	CHECK_EQ(pes->pts.driftUs, 0);
	CHECK_EQ(pes->pts.pcrElapsedMs, 0); /* No PCR on this pid */

	/* A B frame: the PTS goes backwards, and there's no DTS */
	pes = write_pes(10 * SECOND + 1800, NONE, 50);
	CHECK_EQ(pes->pts.diffTicks, -1800);
	CHECK(!pes->dts.present);

	/* No timestamps at all */
	pes = write_pes(NONE, NONE, 60);
	CHECK(pes->parsed && !pes->pts.present && !pes->dts.present);
	CHECK_EQ(pes->packet->stream_id, 0xe0);

	/* Differences are measured from the last PES that had that timestamp */
	pes = write_pes(10 * SECOND + 7200, 9 * SECOND + 5400, 80);
	CHECK_EQ(pes->pts.diffTicks, 5400);
	CHECK_EQ(pes->dts.diffTicks, 3600);
	CHECK_EQ(pes->pts.count, 4);
	CHECK_EQ(pes->dts.count, 3);

	struct ltntstools_clock_analyzer_pid_s r;
	CHECK_EQ(ltntstools_clock_analyzer_query_pid(g_hdl, VIDEO_PID, &r), 0);
	CHECK_EQ(r.pts.ticks, 10 * SECOND + 7200);
	CHECK_EQ(r.dts.count, 3);
	CHECK(r.ptsGapCount == 0 && r.dtsGapCount == 0 && r.ptsLateCount == 0 && r.pesHeaderErrors == 0);
	close_analyzer();
}

static void test_pts_drift(void)
{
	struct ltntstools_clock_analyzer_config_s cfg = default_config();
	open_analyzer(&cfg);

	/* Measured from the previous PTS, and the second PES starts the clock. */
	write_pes(SECOND, SECOND, 0);
	CHECK_EQ(write_pes(2 * SECOND, 2 * SECOND, 100)->pts.driftUs, 0);
	const struct ltntstools_clock_analyzer_pes_s *pes = write_pes(3 * SECOND, 3 * SECOND, 600);
	CHECK_EQ(pes->pts.driftUs, 500000);
	CHECK_EQ(pes->dts.driftUs, 500000);
	CHECK_EQ(write_pes(4 * SECOND, 4 * SECOND, 3100)->pts.driftUs, -1000000);
	close_analyzer();
}

static void test_violations(void)
{
	struct ltntstools_clock_analyzer_config_s cfg = default_config();
	open_analyzer(&cfg);
	const int64_t t = 100 * SECOND, ms = 90;

	/* Gaps: one millisecond less than the limit, and then the limit. */
	write_pes(t, t, 0);
	const struct ltntstools_clock_analyzer_pes_s *pes = write_pes(t + 699 * ms, t + 699 * ms, 1);
	CHECK_EQ(pes->pts.violations, 0);
	CHECK_EQ(pes->dts.violations, 0);
	pes = write_pes(t + 1399 * ms, t + 700 * ms, 2);
	CHECK_EQ(pes->pts.violations, GAP);
	CHECK_EQ(pes->dts.violations, 0);
	pes = write_pes(t + 1400 * ms, t + 1400 * ms, 3);
	CHECK_EQ(pes->pts.violations, 0);
	CHECK_EQ(pes->dts.violations, GAP);

	/* Late: the same as the PCR isn't late, one tick less is. A DTS isn't checked. */
	write_pcr((t + 1500 * ms) * 300, 4);
	pes = write_pes(t + 1500 * ms, t + 1400 * ms, 5);
	CHECK_EQ(pes->pts.violations, 0);
	pes = write_pes(t + 1500 * ms - 1, t + 1401 * ms, 6);
	CHECK_EQ(pes->pts.violations, LATE);
	CHECK_EQ(pes->pts.minusPCRTicks, -300);
	CHECK_EQ(pes->dts.violations, 0);

	struct ltntstools_clock_analyzer_pid_s r;
	CHECK_EQ(ltntstools_clock_analyzer_query_pid(g_hdl, VIDEO_PID, &r), 0);
	CHECK_EQ(r.ptsGapCount, 1);
	CHECK_EQ(r.dtsGapCount, 1);
	CHECK_EQ(r.ptsLateCount, 1);
	close_analyzer();
}

/* The PCR and PES in the same packet, with several packets in one write. */
static void test_shared_pid_and_batches(void)
{
	struct ltntstools_clock_analyzer_config_s cfg = default_config();
	cfg.pcrPID = VIDEO_PID;
	open_analyzer(&cfg);

	uint8_t pkts[4 * 188];
	pes_packet(pkts, VIDEO_PID, 10 * SECOND, NONE, 9 * SECOND * 300);
	continuation_packet(pkts + 188, VIDEO_PID);
	pes_packet(pkts + 2 * 188, VIDEO_PID, 10 * SECOND + 699 * 90, NONE, (9 * SECOND + 699 * 90) * 300);
	pes_packet(pkts + 3 * 188, VIDEO_PID, 10 * SECOND + 700 * 90, NONE, (9 * SECOND + 1399 * 90) * 300);
	struct timeval ts = at_ms(0);
	CHECK_EQ(ltntstools_clock_analyzer_write(g_hdl, pkts, 4, &ts), 4);

	CHECK_EQ(g_eventCount, 6); /* PCR then PES, three times */
	for (int i = 0; i < 6; i++)
		CHECK_EQ(g_events[i].type, i & 1 ? LTNTSTOOLS_CLOCK_ANALYZER_EVENT_PES : LTNTSTOOLS_CLOCK_ANALYZER_EVENT_PCR);
	CHECK_EQ(g_events[1].packetNr, 0);
	CHECK_EQ(g_events[3].packetNr, 2);
	CHECK_EQ(g_events[5].packetNr, 3);

	/* Compared with the PCR in its own packet */
	CHECK_EQ(g_events[1].pes.pts.minusPCRTicks, SECOND * 300);
	CHECK_EQ(g_events[3].pes.pts.minusPCRTicks, SECOND * 300);

	CHECK_EQ(g_events[1].pes.pts.violations, 0);
	CHECK_EQ(g_events[3].pes.pts.pcrElapsedMs, 699);
	CHECK_EQ(g_events[3].pes.pts.violations, 0);
	CHECK_EQ(g_events[5].pes.pts.pcrElapsedMs, 700);
	CHECK_EQ(g_events[5].pes.pts.violations, GAP_PCR);
	close_analyzer();
}

static void test_pcr_only(void)
{
	struct ltntstools_clock_analyzer_config_s cfg = default_config();
	cfg.pcrOnly = 1;
	open_analyzer(&cfg);

	uint8_t pkt[188];
	struct timeval ts = at_ms(0);
	pes_packet(pkt, VIDEO_PID, SECOND, SECOND, SECOND * 300);
	CHECK_EQ(ltntstools_clock_analyzer_write(g_hdl, pkt, 1, &ts), 1);
	CHECK_EQ(g_eventCount, 1);
	CHECK_EQ(g_events[0].type, LTNTSTOOLS_CLOCK_ANALYZER_EVENT_PCR);

	struct ltntstools_clock_analyzer_pid_s r;
	CHECK_EQ(ltntstools_clock_analyzer_query_pid(g_hdl, VIDEO_PID, &r), 0);
	CHECK(r.pcr.count == 1 && !r.pts.present);
	close_analyzer();
}

static void test_pes_delivery(void)
{
	struct ltntstools_clock_analyzer_config_s cfg = default_config();
	open_analyzer(&cfg);
	uint8_t pkt[188];
	continuation_packet(pkt, VIDEO_PID);
	struct timeval ts;

	/* Joined in the middle of a PES */
	ts = at_ms(0);
	ltntstools_clock_analyzer_write(g_hdl, pkt, 1, &ts);
	write_pcr(27000 * 10, 10);
	CHECK_EQ(write_pes(SECOND, NONE, 10)->deliveryValid, 0);

	write_pcr(27000 * 30, 30);
	ts = at_ms(35);
	ltntstools_clock_analyzer_write(g_hdl, pkt, 1, &ts);
	const struct ltntstools_clock_analyzer_pes_s *pes = write_pes(SECOND + 3600, NONE, 50);
	CHECK_EQ(pes->deliveryValid, 1);
	CHECK_EQ(pes->deliveryTicks, 27000 * 20);
	CHECK_EQ(pes->deliveryUs, 25000);

	/* The previous PES was a single packet */
	CHECK_EQ(write_pes(SECOND + 7200, NONE, 90)->deliveryValid, 0);
	close_analyzer();
}

static void test_trends(void)
{
	struct ltntstools_clock_analyzer_config_s cfg = default_config();
	cfg.trendSize = 50;
	open_analyzer(&cfg);

	/* The clock runs 1% fast */
	for (int i = 0; i < 100; i++)
		write_pes(SECOND + i * 3636, i < 50 ? NONE : SECOND + i * 3636, i * 40);

	struct ltntstools_lineartrend_s *t = NULL;
	CHECK_EQ(ltntstools_clock_analyzer_query_trend(g_hdl, VIDEO_PID, LTNTSTOOLS_CLOCK_ANALYZER_PTS, &t), 0);
	if (t) {
		double slope, intercept, deviation;
		CHECK_EQ(t->count, 50);
		CHECK(strcmp(t->name, "PTS 0x0100 to Wallclock delta") == 0);
		ltntstools_lineartrend_calculate(t, &slope, &intercept, &deviation);
		CHECK(fabs(slope - 1.01) < 1e-6);
		ltntstools_lineartrend_free(t);
	}
	t = NULL;
	CHECK_EQ(ltntstools_clock_analyzer_query_trend(g_hdl, VIDEO_PID, LTNTSTOOLS_CLOCK_ANALYZER_DTS, &t), 0);
	if (t) {
		CHECK_EQ(t->count, 50 - 16); /* The first 16 are ignored */
		CHECK(t->list[0].x == 0 && t->list[0].y == 0);
		ltntstools_lineartrend_free(t);
	}
	close_analyzer();
}

/* PES headers that are cut short, at every length. Run with AddressSanitizer. */
static void test_truncated_headers(void)
{
	struct ltntstools_clock_analyzer_config_s cfg = default_config();
	open_analyzer(&cfg);
	struct timeval ts = at_ms(0);

	int errors = 0;
	for (int payload = 0; payload <= 183; payload++) {
		uint8_t whole[188];
		pes_packet(whole, VIDEO_PID, SECOND, SECOND, NONE);

		/* On the heap, so that reading past the end is detected. */
		uint8_t *pkt = malloc(188);
		memset(pkt, 0xff, 188);
		memcpy(pkt, whole, 4);
		pkt[3] = 0x30;
		pkt[4] = 183 - payload;
		if (pkt[4])
			pkt[5] = 0;
		memcpy(pkt + 188 - payload, whole + 4, payload);

		g_eventCount = 0;
		CHECK_EQ(ltntstools_clock_analyzer_write(g_hdl, pkt, 1, &ts), 1);
		if (g_eventCount && !g_events[0].pes.parsed) {
			errors++;
			CHECK(!g_events[0].pes.pts.present && !g_events[0].pes.dts.present);
		}
		if (payload >= 19)
			CHECK(g_eventCount == 1 && g_events[0].pes.pts.ticks == SECOND && !g_events[0].pes.truncated);
		else if (g_eventCount)
			CHECK(g_events[0].pes.truncated);
		free(pkt);
	}
	CHECK(errors > 0);

	struct ltntstools_clock_analyzer_pid_s r;
	CHECK_EQ(ltntstools_clock_analyzer_query_pid(g_hdl, VIDEO_PID, &r), 0);
	CHECK_EQ(r.pesHeaderErrors, errors);
	close_analyzer();
}

/* Random packets on every pid must not crash, or read out of bounds. */
static void test_random_packets(void)
{
	struct ltntstools_clock_analyzer_config_s cfg = default_config();
	cfg.trendSize = 4;
	cfg.callback = NULL;
	open_analyzer(&cfg);

	uint32_t seed = 1;
	uint8_t *pkt = malloc(188);
	for (int i = 0; i < 200000; i++) {
		for (int j = 0; j < 188; j++) {
			seed = seed * 1103515245 + 12345;
			pkt[j] = seed >> 16;
		}
		if (i & 1)
			pkt[0] = 0x47;
		if (i & 2) { /* A PES header somewhere */
			int at = 4 + (seed >> 8) % 181;
			pkt[1] |= 0x40;
			pkt[at] = pkt[at + 1] = 0;
			pkt[at + 2] = 1;
		}
		struct timeval ts = at_ms(i);
		CHECK_EQ(ltntstools_clock_analyzer_write(g_hdl, pkt, 1, &ts), 1);
	}
	free(pkt);
	close_analyzer();
}

static void test_alloc_failures(void)
{
	struct ltntstools_clock_analyzer_config_s cfg = default_config();
	void *hdl = NULL;
	g_failAlloc = 1;
	CHECK_EQ(ltntstools_clock_analyzer_alloc(&hdl, &cfg), LTNTSTOOLS_CLOCK_ANALYZER_ERR_MEMORY);
	CHECK(hdl == NULL);

	/* A new pid can't be allocated: that packet is skipped, the next one isn't */
	cfg.trendSize = 10;
	open_analyzer(&cfg);
	uint8_t pkts[2 * 188];
	pes_packet(pkts, 0x200, SECOND, NONE, NONE);
	pes_packet(pkts + 188, 0x201, SECOND, NONE, NONE);
	struct timeval ts = at_ms(0);
	g_failAlloc = 1;
	CHECK_EQ(ltntstools_clock_analyzer_write(g_hdl, pkts, 2, &ts), LTNTSTOOLS_CLOCK_ANALYZER_ERR_MEMORY);
	CHECK_EQ(g_eventCount, 1);
	CHECK_EQ(g_events[0].pid, 0x201);
	CHECK_EQ(ltntstools_clock_analyzer_write(g_hdl, pkts, 2, &ts), 2); /* Recovers */

	/* A trend can't be allocated: everything else still works */
	write_pes(SECOND, NONE, 0);
	g_failAlloc = 1;
	for (int i = 1; i < 40; i++)
		CHECK_EQ(write_pes(SECOND + i, NONE, i)->pts.diffTicks, 1);
	struct ltntstools_lineartrend_s *t = NULL;
	CHECK_EQ(ltntstools_clock_analyzer_query_trend(g_hdl, VIDEO_PID, LTNTSTOOLS_CLOCK_ANALYZER_PTS, &t), LTNTSTOOLS_CLOCK_ANALYZER_ERR_NOT_FOUND);

	/* A trend can't be copied */
	CHECK_EQ(ltntstools_clock_analyzer_query_trend(g_hdl, 0x201, LTNTSTOOLS_CLOCK_ANALYZER_PTS, &t), 0);
	ltntstools_lineartrend_free(t);
	t = NULL;
	g_failAlloc = 1;
	CHECK_EQ(ltntstools_clock_analyzer_query_trend(g_hdl, 0x201, LTNTSTOOLS_CLOCK_ANALYZER_PTS, &t), LTNTSTOOLS_CLOCK_ANALYZER_ERR_MEMORY);
	CHECK(t == NULL);
	g_failAlloc = 0;
	close_analyzer();
}

/* The same results as tstools_clock_inspector, right or wrong. Change these deliberately. */
/* The PTS and DTS minus the PCR, when each clock wraps at a different time. */
static void test_minus_pcr_wrap(void)
{
	struct ltntstools_clock_analyzer_config_s cfg = default_config();
	const int64_t pcrs[] = { SECOND * 100, PTS_WRAP - SECOND, PTS_WRAP - 1, 0, SECOND };
	const int64_t offsets[] = { SECOND * 2, SECOND, 1, 0, -1, -SECOND, -SECOND * 2 };

	for (int i = 0; i < 5; i++) {
		for (int j = 0; j < 7; j++) {
			const int64_t pts = (pcrs[i] + offsets[j] + PTS_WRAP) % PTS_WRAP;
			const int64_t dts = (pts - 1800 + PTS_WRAP) % PTS_WRAP;

			open_analyzer(&cfg);
			write_pcr(pcrs[i] * 300 + 7, 0);
			const struct ltntstools_clock_analyzer_pes_s *pes = write_pes(pts, dts, 1);
			CHECK_EQ(pes->pts.havePCR, 1);
			CHECK_EQ(pes->pts.minusPCRTicks, offsets[j] * 300 - 7);
			CHECK_EQ(pes->dts.minusPCRTicks, (offsets[j] - 1800) * 300 - 7);
			CHECK_EQ(pes->pts.violations & LATE, offsets[j] <= 0 ? LATE : 0);

			struct ltntstools_clock_analyzer_pid_s r;
			CHECK_EQ(ltntstools_clock_analyzer_query_pid(g_hdl, VIDEO_PID, &r), 0);
			CHECK_EQ(r.ptsLateCount, offsets[j] <= 0);
			close_analyzer();
		}
	}

	/* Without a PCR there's nothing to compare, and it's never late. */
	open_analyzer(&cfg);
	const struct ltntstools_clock_analyzer_pes_s *pes = write_pes(PTS_WRAP - 1, NONE, 0);
	CHECK_EQ(pes->pts.havePCR, 0);
	CHECK_EQ(pes->pts.minusPCRTicks, (PTS_WRAP - 1) * 300);
	CHECK_EQ(pes->pts.violations, 0);
	close_analyzer();
}

static void test_known_limitations(void)
{
	struct ltntstools_clock_analyzer_config_s cfg = default_config();

	/* The PTS wraps at 2^33, but MAX_PTS_VALUE is one less: 3599 instead of 3600. */
	open_analyzer(&cfg);
	write_pes((1LL << 33) - 1800, NONE, 0);
	CHECK_EQ(write_pes(1800, NONE, 40)->pts.diffTicks, 3599);
	close_analyzer();

	/* A DTS that goes backwards by one frame is a gap of 26 hours. */
	open_analyzer(&cfg);
	write_pes(20 * SECOND, 20 * SECOND, 0);
	const struct ltntstools_clock_analyzer_pes_s *pes = write_pes(20 * SECOND, 20 * SECOND - 3600, 40);
	CHECK_EQ(pes->dts.diffTicks, MAX_PTS_VALUE - 3600);
	CHECK_EQ(pes->dts.violations, GAP);
	close_analyzer();
}

/* One thread writes, while others query. Run with ThreadSanitizer. */
static int g_stop;
static void *query_thread(void *arg)
{
	void *hdl = arg;
	uint64_t last = 0;
	while (!__atomic_load_n(&g_stop, __ATOMIC_RELAXED)) {
		struct ltntstools_clock_analyzer_pid_s r;
		if (ltntstools_clock_analyzer_query_pid(hdl, VIDEO_PID, &r) == 0 && r.pts.present) {
			CHECK(r.pts.count >= last);
			CHECK_EQ(r.pts.ticks, r.pts.count * 3600); /* Never half updated */
			CHECK_EQ(r.dts.ticks, r.pts.ticks);
			last = r.pts.count;
		}
		struct ltntstools_lineartrend_s *t = NULL;
		if (ltntstools_clock_analyzer_query_trend(hdl, VIDEO_PID, LTNTSTOOLS_CLOCK_ANALYZER_PTS, &t) == 0) {
			CHECK(t->count <= t->maxCount);
			ltntstools_lineartrend_free(t);
		}
	}
	return NULL;
}

static void test_threads(void)
{
	struct ltntstools_clock_analyzer_config_s cfg = default_config();
	cfg.callback = NULL;
	cfg.trendSize = 64;
	open_analyzer(&cfg);

	pthread_t threads[2];
	g_stop = 0;
	for (int i = 0; i < 2; i++)
		CHECK_EQ(pthread_create(&threads[i], NULL, query_thread, g_hdl), 0);

	for (int i = 1; i <= 50000; i++) {
		uint8_t pkt[188];
		struct timeval ts = at_ms(i * 40);
		pes_packet(pkt, VIDEO_PID, i * 3600LL, i * 3600LL, i * 3600LL * 300);
		CHECK_EQ(ltntstools_clock_analyzer_write(g_hdl, pkt, 1, &ts), 1);
	}
	__atomic_store_n(&g_stop, 1, __ATOMIC_RELAXED);
	for (int i = 0; i < 2; i++)
		pthread_join(threads[i], NULL);
	close_analyzer();
}

/* ---- Conformance ---- */

#define SPEC_ALL 0xff00
#define SPEC(x)  LTNTSTOOLS_CLOCK_ANALYZER_SPEC_##x

enum { NO_FLAGS = 0, DISCONTINUITY = 1, DUPLICATE = 2, LOST = 4 };
static uint8_t g_cc[8192];

/* Unlike write_pes() and write_pcr(), the continuity counters are correct. ts isn't used by these checks.
 * streamId 0 is a continuation. pcr is in 27MHz ticks. Clocks are wrapped here.
 */
static void feed(uint16_t pid, int streamId, int64_t pts, int64_t dts, int64_t pcr, int flags)
{
	uint8_t pkt[188];
	struct timeval ts = at_ms(0);

	if (pts != NONE)
		pts = (pts + PTS_WRAP) % PTS_WRAP;
	if (dts != NONE)
		dts = (dts + PTS_WRAP) % PTS_WRAP;
	if (pcr != NONE)
		pcr = (pcr + PCR_WRAP) % PCR_WRAP;

	pes_packet(pkt, pid, pts, dts, pcr);
	uint8_t *pes = pkt + (pcr == NONE ? 4 : 12);
	if (streamId) {
		pes[3] = streamId;
	} else {
		pkt[1] &= ~0x40;
		memset(pes, 0xaa, pkt + 188 - pes);
	}
	if (flags & DISCONTINUITY) {
		CHECK(pcr != NONE);
		pkt[5] |= 0x80;
	}
	if (flags & LOST)
		g_cc[pid]++;
	if (!(flags & DUPLICATE))
		g_cc[pid]++;
	pkt[3] |= g_cc[pid] & 0x0f;

	CHECK_EQ(ltntstools_clock_analyzer_write(g_hdl, pkt, 1, &ts), 1);
}

static void feed_pcr(int64_t pcr, int flags) { feed(PCR_PID, 0, NONE, NONE, pcr, flags); }
static void feed_more(int flags)             { feed(VIDEO_PID, 0, NONE, NONE, NONE, flags); }

static struct ltntstools_clock_analyzer_pid_s query(uint16_t pid)
{
	struct ltntstools_clock_analyzer_pid_s r;
	memset(&r, 0, sizeof(r));
	CHECK_EQ(ltntstools_clock_analyzer_query_pid(g_hdl, pid, &r), 0);
	return r;
}

static void open_spec(void)
{
	struct ltntstools_clock_analyzer_config_s cfg = default_config();
	CHECK_EQ(cfg.maxPCRIntervalMs, 40);
	CHECK_EQ(cfg.maxPCRJumpMs, 100);
	CHECK_EQ(cfg.maxPTSIntervalMs, 700);
	memset(g_cc, 0, sizeof(g_cc));
	open_analyzer(&cfg);
}

static uint32_t pcr_step(int64_t from, int64_t step, int flags)
{
	open_spec();
	feed_pcr(from, NO_FLAGS);
	CHECK_EQ(last_event()->pcr.violations, 0); /* Nothing to compare it with */
	feed_pcr(from + step, flags);
	const struct ltntstools_clock_analyzer_pcr_s pcr = last_event()->pcr;
	CHECK_EQ(pcr.stepTicks, flags & DISCONTINUITY ? 0 : step);
	CHECK_EQ(pcr.discontinuity, (flags & DISCONTINUITY) != 0);

	struct ltntstools_clock_analyzer_pid_s r = query(PCR_PID);
	CHECK_EQ(r.pcrIntervalCount, (pcr.violations & SPEC(PCR_INTERVAL)) != 0);
	CHECK_EQ(r.pcrJumpCount, (pcr.violations & SPEC(PCR_JUMP)) != 0);
	CHECK_EQ(r.discontinuityCount, (flags & DISCONTINUITY) != 0);
	close_analyzer();
	return pcr.violations;
}

static void test_spec_pcr(void)
{
	const int64_t starts[] = { SECOND * 300, PCR_WRAP - 1, PCR_WRAP - 27000 * 20 };
	for (int i = 0; i < 3; i++) {
		CHECK_EQ(pcr_step(starts[i], 40 * 27000, NO_FLAGS), 0);
		CHECK_EQ(pcr_step(starts[i], 40 * 27000 + 1, NO_FLAGS), SPEC(PCR_INTERVAL));
		CHECK_EQ(pcr_step(starts[i], 100 * 27000, NO_FLAGS), SPEC(PCR_INTERVAL));
		CHECK_EQ(pcr_step(starts[i], 100 * 27000 + 1, NO_FLAGS), SPEC(PCR_INTERVAL) | SPEC(PCR_JUMP));
		CHECK_EQ(pcr_step(starts[i], 0, NO_FLAGS), 0);
		CHECK_EQ(pcr_step(starts[i], -1, NO_FLAGS), SPEC(PCR_JUMP));
		CHECK_EQ(pcr_step(starts[i], 3600LL * 27000000, DISCONTINUITY), 0);
		CHECK_EQ(pcr_step(starts[i], -1, DISCONTINUITY), 0);
	}

	/* The indicator only excuses one PCR. */
	open_spec();
	feed_pcr(0, NO_FLAGS);
	feed_pcr(SECOND * 300, DISCONTINUITY);
	feed_pcr(SECOND * 600, NO_FLAGS);
	CHECK_EQ(last_event()->pcr.violations, SPEC(PCR_INTERVAL) | SPEC(PCR_JUMP));
	close_analyzer();
}

/* Two PES's on a pid. The result has the violations from the second one, PTS and DTS. */
static uint32_t pes_step(int streamId, int64_t pts1, int64_t dts1, int64_t pts2, int64_t dts2, int flags)
{
	open_spec();
	feed(VIDEO_PID, streamId, pts1, dts1, NONE, NO_FLAGS);
	CHECK_EQ(last_event()->pes.pts.violations & (SPEC(DTS_ORDER) | SPEC(PTS_INTERVAL)), 0);
	const uint64_t before = query(VIDEO_PID).ptsBeforeDTSCount;
	if (flags & DISCONTINUITY) {
		feed_pcr(0, NO_FLAGS);
		feed_pcr(SECOND * 3000, DISCONTINUITY);
	}
	feed(VIDEO_PID, streamId, pts2, dts2, NONE, flags & ~DISCONTINUITY);
	const uint32_t v = (last_event()->pes.pts.violations | last_event()->pes.dts.violations) & SPEC_ALL;

	struct ltntstools_clock_analyzer_pid_s r = query(VIDEO_PID);
	CHECK_EQ(r.dtsOrderCount, (v & SPEC(DTS_ORDER)) != 0);
	CHECK_EQ(r.ptsBeforeDTSCount - before, (v & SPEC(PTS_BEFORE_DTS)) != 0);
	CHECK_EQ(r.ptsIntervalCount, (v & SPEC(PTS_INTERVAL)) != 0);
	close_analyzer();
	return v;
}

static void test_spec_timestamps(void)
{
	const int video = 0xe0, audio = 0xc0, private1 = 0xbd;
	const int64_t starts[] = { SECOND, PTS_WRAP - 1, PTS_WRAP - 1800 }; /* The others wrap */
	for (int i = 0; i < 3; i++) {
		const int64_t s = starts[i];

		/* Decode order, with a DTS and then with only a PTS */
		CHECK_EQ(pes_step(video, s + 9000, s, s + 9000, s + 1, NO_FLAGS), 0);
		CHECK_EQ(pes_step(video, s + 9000, s, s + 9000, s, NO_FLAGS), SPEC(DTS_ORDER));
		CHECK_EQ(pes_step(video, s + 9000, s, s + 9000, s - 1, NO_FLAGS), SPEC(DTS_ORDER));
		CHECK_EQ(pes_step(video, s, NONE, s + 1, NONE, NO_FLAGS), 0);
		CHECK_EQ(pes_step(video, s, NONE, s, NONE, NO_FLAGS), SPEC(DTS_ORDER));
		/* B frames: the PTS goes backwards, and it's the decode time of the second one. */
		CHECK_EQ(pes_step(video, s + 9000, s, s + 3600, NONE, NO_FLAGS), 0);

		/* PTS before DTS */
		CHECK_EQ(pes_step(video, s, s, s + 3600, s + 3600, NO_FLAGS), 0);
		CHECK_EQ(pes_step(video, s, s, s + 3599, s + 3600, NO_FLAGS), SPEC(PTS_BEFORE_DTS));

		/* Interval */
		CHECK_EQ(pes_step(video, s, NONE, s + 63000, NONE, NO_FLAGS), 0);
		CHECK_EQ(pes_step(video, s, NONE, s + 63001, NONE, NO_FLAGS), SPEC(PTS_INTERVAL));
		CHECK_EQ(pes_step(audio, s, NONE, s + 63001, NONE, NO_FLAGS), SPEC(PTS_INTERVAL));

		/* Sparse streams, such as subtitles, can have gaps and repeats, but can't go backwards. */
		CHECK_EQ(pes_step(private1, s, NONE, s + 63001, NONE, NO_FLAGS), 0);
		CHECK_EQ(pes_step(private1, s, NONE, s, NONE, NO_FLAGS), 0);
		CHECK_EQ(pes_step(private1, s, NONE, s - 1, NONE, NO_FLAGS), SPEC(DTS_ORDER));

		/* A new clock, and a duplicate packet, are legal. */
		CHECK_EQ(pes_step(video, s, NONE, s - SECOND * 100, NONE, DISCONTINUITY), 0);
		CHECK_EQ(pes_step(video, s, NONE, s + SECOND * 100, NONE, DISCONTINUITY), 0);
		CHECK_EQ(pes_step(video, s, NONE, s, NONE, DUPLICATE), 0);
	}

	/* AC-3 is audio in a private stream. */
	open_spec();
	uint8_t pkt[188];
	struct timeval ts = at_ms(0);
	for (int i = 0; i < 2; i++) {
		pes_packet(pkt, VIDEO_PID, SECOND * (i + 1), NONE, NONE);
		pkt[3] |= i;
		pkt[4 + 3] = 0xbd;
		pkt[4 + 14] = 0x0b;
		pkt[4 + 15] = 0x77;
		CHECK_EQ(ltntstools_clock_analyzer_write(g_hdl, pkt, 1, &ts), 1);
	}
	CHECK_EQ(last_event()->pes.pts.violations & SPEC_ALL, SPEC(PTS_INTERVAL));
	close_analyzer();
}

/* The arrival event. NULL, if there isn't exactly one. */
static const struct ltntstools_clock_analyzer_arrival_s *arrival(void)
{
	const struct ltntstools_clock_analyzer_arrival_s *found = NULL;
	int count = 0;
	for (int i = 0; i < g_eventCount; i++) {
		if (g_events[i].type == LTNTSTOOLS_CLOCK_ANALYZER_EVENT_ARRIVAL) {
			CHECK_EQ(g_events[i].pid, VIDEO_PID);
			found = &g_events[i].arrival;
			count++;
		}
	}
	return count == 1 ? found : NULL;
}

/* 1ms per packet: the PES ends 4 packets after the first PCR, and the next PCR is 10 packets after it. */
static void feed_arrival(int streamId, int64_t start90k, int64_t decodeOffset, int useDTS, int flags)
{
	const int64_t t = start90k + decodeOffset;
	open_spec();
	feed_pcr(start90k * 300, NO_FLAGS);
	feed(VIDEO_PID, streamId, useDTS ? t + 9000 : t, useDTS ? t : NONE, NONE, NO_FLAGS);
	feed_more(NO_FLAGS);
	feed_more(flags & LOST);
	feed_more(NO_FLAGS);
	feed(VIDEO_PID, streamId, t + 9000 + 3600, t + 3600, NONE, NO_FLAGS);
	CHECK(arrival() == NULL); /* It isn't known until the next PCR */
	for (int i = 0; i < 4; i++)
		feed(0x1fff, 0, NONE, NONE, NONE, NO_FLAGS);
	feed_pcr((start90k + 900) * 300, flags & DISCONTINUITY);
}

static void test_spec_arrival(void)
{
	const int64_t starts[] = { SECOND, -1, -180, -400 }; /* The PCR and the DTS wrap at different times */
	for (int i = 0; i < 4; i++) {
		for (int useDTS = 0; useDTS < 2; useDTS++) {
			for (int64_t offset = 359; offset <= 361; offset++) {
				feed_arrival(0xe0, starts[i], offset, useDTS, NO_FLAGS);
				const struct ltntstools_clock_analyzer_arrival_s *a = arrival();
				CHECK(a != NULL);
				if (a) {
					CHECK_EQ(a->count, 1);
					CHECK_EQ(a->hasDTS, useDTS);
					CHECK_EQ(a->approximate, 0);
					CHECK_EQ(a->decodeTicks, (starts[i] + offset + PTS_WRAP) % PTS_WRAP);
					CHECK_EQ(a->pcrTicks, ((starts[i] + 360) * 300 + PCR_WRAP) % PCR_WRAP);
					CHECK_EQ(a->marginTicks, (offset - 360) * 300);
					CHECK_EQ(a->violations, offset < 360 ? SPEC(PES_LATE) : 0);
				}
				struct ltntstools_clock_analyzer_pid_s r = query(VIDEO_PID);
				CHECK_EQ(r.arrivalCount, 1);
				CHECK_EQ(r.pesLateCount, offset < 360);
				CHECK_EQ(r.arrivalMarginTicks, (offset - 360) * 300);
				CHECK_EQ(r.arrivalMarginMinTicks, (offset - 360) * 300);
				close_analyzer();
			}
		}
	}

	/* The reason for this check: the PTS is on time when the PES starts, so it isn't LATE. */
	feed_arrival(0xe0, SECOND, 300, 1, NO_FLAGS);
	CHECK_EQ(query(VIDEO_PID).ptsLateCount, 0);
	CHECK_EQ(query(VIDEO_PID).pesLateCount, 1);
	close_analyzer();

	/* The next PCR is a new clock: it arrived after the previous PCR, at the earliest. */
	feed_arrival(0xe0, SECOND, -1, 1, DISCONTINUITY);
	const struct ltntstools_clock_analyzer_arrival_s *a = arrival();
	CHECK(a && a->approximate && a->marginTicks == -300 && a->violations == SPEC(PES_LATE));
	close_analyzer();

	/* Audio isn't checked, and neither is a PES with lost packets. */
	feed_arrival(0xc0, SECOND, 0, 1, NO_FLAGS);
	CHECK(arrival() == NULL);
	close_analyzer();
	feed_arrival(0xe0, SECOND, 0, 1, LOST);
	CHECK(arrival() == NULL);
	CHECK_EQ(query(VIDEO_PID).arrivalCount, 0);
	close_analyzer();

	/* A new clock while the PES is arriving. */
	open_spec();
	feed_pcr(SECOND * 300, NO_FLAGS);
	feed(VIDEO_PID, 0xe0, SECOND + 9000, NONE, NONE, NO_FLAGS);
	feed_pcr(SECOND * 300000, DISCONTINUITY);
	feed_more(NO_FLAGS);
	feed(VIDEO_PID, 0xe0, SECOND * 1000 + 9000, NONE, NONE, NO_FLAGS);
	feed_pcr(SECOND * 300000 + 27000, NO_FLAGS);
	CHECK(arrival() == NULL);
	close_analyzer();

	/* The PCR is on the video pid, and a duplicate of the last packet arrives later. */
	open_spec();
	struct ltntstools_clock_analyzer_config_s cfg = default_config();
	cfg.pcrPID = VIDEO_PID;
	close_analyzer();
	open_analyzer(&cfg);
	feed(VIDEO_PID, 0xe0, SECOND + 89, NONE, SECOND * 300, NO_FLAGS);
	feed_more(NO_FLAGS);
	feed_more(DUPLICATE);
	feed(VIDEO_PID, 0xe0, SECOND + 9000, NONE, (SECOND + 270) * 300, NO_FLAGS);
	a = arrival();
	CHECK(a && !a->approximate && a->pcrTicks == (SECOND + 90) * 300 && a->marginTicks == -300);
	/* A single packet PES, with a PCR, arrives at that PCR. */
	g_eventCount = 0;
	feed(VIDEO_PID, 0xe0, SECOND + 18000, NONE, (SECOND + 540) * 300, NO_FLAGS);
	a = arrival();
	CHECK(a && a->count == 2 && a->pcrTicks == (SECOND + 270) * 300);
	close_analyzer();

	/* Without any PCR there's nothing to compare. */
	open_spec();
	for (int i = 0; i < 100; i++)
		feed(VIDEO_PID, 0xe0, i * 3600, NONE, NONE, NO_FLAGS);
	CHECK_EQ(query(VIDEO_PID).arrivalCount, 0);
	/* When the PCRs stop, only a limited number of PES's wait for the next one. */
	feed_pcr(SECOND * 300, NO_FLAGS);
	for (int i = 0; i < 200; i++)
		feed(VIDEO_PID, 0xe0, SECOND + i * 3600, NONE, NONE, NO_FLAGS);
	CHECK_EQ(query(VIDEO_PID).arrivalCount, 199 - MAX_PENDING);
	feed_pcr(SECOND * 300 + 27000, NO_FLAGS);
	CHECK_EQ(query(VIDEO_PID).arrivalCount, 199);
	CHECK_EQ(query(VIDEO_PID).pesLateCount, 0);
	close_analyzer();
}

int main(void)
{
	test_arguments();
	test_pcr();
	test_timestamps();
	test_pts_drift();
	test_violations();
	test_shared_pid_and_batches();
	test_pcr_only();
	test_pes_delivery();
	test_trends();
	test_truncated_headers();
	test_random_packets();
	test_alloc_failures();
	test_minus_pcr_wrap();
	test_known_limitations();
	test_spec_pcr();
	test_spec_timestamps();
	test_spec_arrival();
	test_threads();

	if (g_failures == 0) {
		printf("PASS: all clock_analyzer tests passed\n");
		return 0;
	}
	fprintf(stderr, "FAIL: %d clock_analyzer test(s) failed\n", g_failures);
	return 1;
}
