/* Copyright LiveTimeNet, Inc. 2017. All Rights Reserved. */

#include "libltntstools/ltntstools.h"

#define LOCAL_DEBUG 0

void ltntstools_clock_initialize(struct ltntstools_clock_s *clk)
{
	memset(clk, 0, sizeof(*clk));
	ltntstools_clock_set_metadata(clk, ltntstools_CLOCK_TYPE_UNKNOWN, NULL);
}

const char *ltntstools_clock_type_name(enum ltntstools_clock_type_e type)
{
	switch (type) {
	case ltntstools_CLOCK_TYPE_PCR:
		return "PCR";
	case ltntstools_CLOCK_TYPE_PTS:
		return "PTS";
	case ltntstools_CLOCK_TYPE_DTS:
		return "DTS";
	case ltntstools_CLOCK_TYPE_RTP:
		return "RTP";
	case ltntstools_CLOCK_TYPE_NTP:
		return "NTP";
	case ltntstools_CLOCK_TYPE_UNKNOWN:
	default:
		return "UNKNOWN";
	}
}

void ltntstools_clock_set_metadata(struct ltntstools_clock_s *clk, enum ltntstools_clock_type_e type, const char *name)
{
	if (!clk) {
		return;
	}

	clk->type = type;
	if (!name || !*name) {
		name = ltntstools_clock_type_name(type);
	}

	snprintf(clk->name, sizeof(clk->name), "%s", name);

	switch (type) {
	case ltntstools_CLOCK_TYPE_PCR:
		ltntstools_clock_establish_timebase(clk, 27000000);
		break;
	case ltntstools_CLOCK_TYPE_PTS:
	case ltntstools_CLOCK_TYPE_DTS:
	case ltntstools_CLOCK_TYPE_RTP:
		ltntstools_clock_establish_timebase(clk, 90000);
		break;
	case ltntstools_CLOCK_TYPE_NTP:
	case ltntstools_CLOCK_TYPE_UNKNOWN:
	default:
		break;
	}
}

enum ltntstools_clock_type_e ltntstools_clock_get_type(struct ltntstools_clock_s *clk)
{
	if (!clk) {
		return ltntstools_CLOCK_TYPE_UNKNOWN;
	}

	return clk->type;
}

const char *ltntstools_clock_get_name(struct ltntstools_clock_s *clk)
{
	if (!clk || !clk->name[0]) {
		return ltntstools_clock_type_name(ltntstools_CLOCK_TYPE_UNKNOWN);
	}

	return clk->name;
}

int ltntstools_clock_is_established_timebase(struct ltntstools_clock_s *clk)
{
	return clk->establishedTimebase;
}

void ltntstools_clock_establish_timebase(struct ltntstools_clock_s *clk, int64_t ticks_per_second)
{
	clk->establishedTimebase = 1;
	clk->ticks_per_second = ticks_per_second;
	clk->establishedTime_ticks = 0;
	clk->currentTime_ticks = 0;
	clk->monotonicTime_ticks = 0;
	clk->monotonicReference_ticks = 0;
	clk->clockWrapOccurences = 0;
	clk->backwardJumpUnder500msCount = 0;
	clk->forwardJumpOver200msCount = 0;
	clk->discontinuityCount = 0;
	clk->pendingDiscontinuity = 0;

	if (clk->ticks_per_second == 90000)
		clk->clockWrapValue = MAX_PTS_VALUE;
	else
	if (clk->ticks_per_second == 27000000)
		clk->clockWrapValue = MAX_SCR_VALUE;
	else
		/* RTMP specifies that two timestamps with a uint32 delta of more than 2^31-1 ms
		 * are regressing, not wrapping, so this (with the check in _compute_delta) is
		 * only correct when timestamps are monotonic (which they usually are) */
		clk->clockWrapValue = (INT64_C(1) << 32);
}

int ltntstools_clock_is_established_wallclock(struct ltntstools_clock_s *clk)
{
	return clk->establishedWT;
}

void ltntstools_clock_establish_wallclock(struct ltntstools_clock_s *clk, int64_t ticks)
{
	struct timeval now;
	gettimeofday(&now, NULL);

	ltntstools_clock_establish_wallclock_at(clk, ticks, &now);
}

void ltntstools_clock_establish_wallclock_at(struct ltntstools_clock_s *clk, int64_t ticks, const struct timeval *walltime)
{
	clk->establishedWT = 1;
	clk->establishedWalltime = *walltime;
	clk->establishedTime_ticks = ticks;
	clk->currentTime_ticks = ticks;
	clk->monotonicTime_ticks = ticks;
	clk->monotonicReference_ticks = ticks;
	clk->clockWrapOccurences = 0;
	clk->backwardJumpUnder500msCount = 0;
	clk->forwardJumpOver200msCount = 0;
	clk->pendingDiscontinuity = 0;
}

/* A step from the top of the clock's range to the bottom is only a wrap if the previous value was
 * within this many seconds of the top and the new one is within this many seconds of the bottom.
 * Anything else that goes backwards is a timestamp restart or reset, not a wrap.
 */
#define WRAP_PROXIMITY_SECONDS 10

static int64_t _wrap_proximity_ticks(struct ltntstools_clock_s *clk)
{
	int64_t slack = clk->ticks_per_second > 0 ? clk->ticks_per_second * WRAP_PROXIMITY_SECONDS : clk->clockWrapValue / 1000;

	/* Never so wide that the top and bottom zones meet. */
	if (slack > clk->clockWrapValue / 4)
		slack = clk->clockWrapValue / 4;

	return slack;
}

/* walltime is only needed to rebase after a discontinuity. When NULL, it's read only then. */
static void _set_ticks(struct ltntstools_clock_s *clk, int64_t ticks, const struct timeval *walltime)
{
	if (clk->pendingDiscontinuity) {
		clk->pendingDiscontinuity = 0;
		clk->clockWrapOccurences = 0;
		clk->currentTime_ticks = ticks;
		clk->monotonicTime_ticks = ticks;
		clk->monotonicReference_ticks = ticks;
		clk->establishedTime_ticks = ticks;
		if (walltime)
			clk->establishedWalltime = *walltime;
		else
			gettimeofday(&clk->establishedWalltime, NULL);
		clk->establishedWT = 1;
		return;
	}

	int64_t ref = clk->monotonicReference_ticks;
	int64_t slack = clk->clockWrapValue > 0 ? _wrap_proximity_ticks(clk) : 0;

	if (clk->clockWrapValue > 0 && ref > clk->clockWrapValue - slack && ticks < slack) {
		/* The previous value was just below the top of the range and this one is just above the bottom:
		 * the counter wrapped. Keep the monotonic timeline climbing.
		 */
		clk->clockWrapOccurences++;
		clk->monotonicTime_ticks += ltntstools_clock_compute_delta(clk, ticks, ref);
		clk->monotonicReference_ticks = ticks;
	} else
	if (clk->clockWrapValue > 0 && ref < slack && ticks > clk->clockWrapValue - slack) {
		/* The counter has just wrapped and this value is from just before that, arriving late
		 * (B frames reorder timestamps). It is behind the reference, so there is nothing to add.
		 */
		clk->backwardJumpUnder500msCount++;
	} else
	if (ticks > ref) {
		if (clk->ticks_per_second > 0 && (ticks - ref) > (clk->ticks_per_second / 5)) {
			clk->forwardJumpOver200msCount++;
		}
		clk->monotonicTime_ticks += ticks - ref;
		clk->monotonicReference_ticks = ticks;
	} else
	if (ticks < ref) {
		if (clk->ticks_per_second > 0 && (ref - ticks) >= (clk->ticks_per_second / 2)) {
			/* A large step backwards that is not a wrap: the timestamps restarted or were reset.
			 * It carries no information about how much time passed, so take the new value as the
			 * reference and leave the monotonic timeline where it is. The old behaviour, to wait
			 * for the new values to climb back past the old high-water mark, made the clock
			 * stall by the size of the step; and a drop to under 2% of the old value was taken
			 * for a wrap, and added the rest of the range, which is hours.
			 */
			clk->discontinuityCount++;
			clk->monotonicReference_ticks = ticks;
		} else
		if (ticks < clk->currentTime_ticks && clk->ticks_per_second > 0) {
			clk->backwardJumpUnder500msCount++;
		}
	}
	clk->currentTime_ticks = ticks;
}

void ltntstools_clock_set_ticks(struct ltntstools_clock_s *clk, int64_t ticks)
{
	_set_ticks(clk, ticks, NULL);
}

void ltntstools_clock_set_ticks_at(struct ltntstools_clock_s *clk, int64_t ticks, const struct timeval *walltime)
{
	_set_ticks(clk, ticks, walltime);
}

int64_t ltntstools_clock_get_ticks(struct ltntstools_clock_s *clk)
{
	return clk->currentTime_ticks;
}

int64_t ltntstools_clock_get_monotonic_ticks(struct ltntstools_clock_s *clk)
{
	return clk->monotonicTime_ticks;
}

int64_t ltntstools_clock_get_wrap_occurences(struct ltntstools_clock_s *clk)
{
	return clk->clockWrapOccurences;
}

uint64_t ltntstools_clock_get_backward_jump_under_500ms_count(struct ltntstools_clock_s *clk)
{
	return clk->backwardJumpUnder500msCount;
}

uint64_t ltntstools_clock_get_forward_jump_over_200ms_count(struct ltntstools_clock_s *clk)
{
	return clk->forwardJumpOver200msCount;
}

void ltntstools_clock_mark_discontinuity(struct ltntstools_clock_s *clk)
{
	if (!clk) {
		return;
	}

	clk->discontinuityCount++;
	clk->pendingDiscontinuity = 1;
}

uint64_t ltntstools_clock_get_discontinuity_count(struct ltntstools_clock_s *clk)
{
	if (!clk) {
		return 0;
	}

	return clk->discontinuityCount;
}

void ltntstools_clock_add_ticks(struct ltntstools_clock_s *clk, int64_t ticks)
{
	if (ticks > 0) {
		clk->monotonicTime_ticks += ticks;
	}
	clk->currentTime_ticks += ticks;
	clk->monotonicReference_ticks += ticks;

	if (clk->clockWrapValue > 0) {
		while (clk->currentTime_ticks >= clk->clockWrapValue) {
			clk->currentTime_ticks -= clk->clockWrapValue;
			clk->monotonicReference_ticks -= clk->clockWrapValue;
			clk->clockWrapOccurences++;
		}
		while (clk->currentTime_ticks < 0) {
			clk->currentTime_ticks += clk->clockWrapValue;
			clk->monotonicReference_ticks += clk->clockWrapValue;
			if (clk->clockWrapOccurences > 0)
				clk->clockWrapOccurences--;
		}
	}
}

int64_t ltntstools_clock_get_drift_us(struct ltntstools_clock_s *clk)
{
	/* Can't calculate drift when walltime has not been established yet */
	if (!clk->establishedWT)
		return 0;

	struct timeval now;
	gettimeofday(&now, NULL);

	return ltntstools_clock_get_drift_us_at(clk, &now);
}

int64_t ltntstools_clock_get_drift_us_at(struct ltntstools_clock_s *clk, const struct timeval *walltime)
{
	/* Can't calculate drift when walltime has not been established yet */
	if (!clk->establishedWT)
		return 0;

	/* Establish how many usecs have passed since the established time. */
	struct timeval now = *walltime;
	int64_t elapsedWT = ltn_timeval_subtract_us(&now, &clk->establishedWalltime);

	/* How many timebase ticks have passed since we established time? */
	int64_t ticks = clk->monotonicTime_ticks - clk->establishedTime_ticks;
#if 0
printf("clk->currentTime_ticks %" PRIi64 ",	clk->establishedTime_ticks %" PRIi64 "\n",
	clk->currentTime_ticks,
	clk->establishedTime_ticks);
#endif

	/* ticktime in usecs */
	int64_t tickTime = ticks * 1000000 / clk->ticks_per_second;

	/* ticktime - walltime
	 *        5 - 4    = 1    (pcr was early)
	 *        4 - 6    = -2   (pcr was late)
	 */
	clk->drift_us = tickTime - elapsedWT;

	if (clk->drift_us > clk->drift_us_hwm)
		clk->drift_us_hwm = clk->drift_us;
	if (clk->drift_us <= clk->drift_us_lwm)
		clk->drift_us_lwm = clk->drift_us;

	clk->drift_us_max = clk->drift_us_hwm - clk->drift_us_lwm;

	return clk->drift_us;
}

int64_t ltntstools_clock_get_drift_ms(struct ltntstools_clock_s *clk)
{
	return ltntstools_clock_get_drift_us(clk) / 1000;
}

int64_t ltntstools_clock_compare(struct ltntstools_clock_s *clock_a, struct ltntstools_clock_s *clock_b, int64_t ticks_per_second)
{
	if (!clock_a || !clock_b || ticks_per_second <= 0 ||
		clock_a->ticks_per_second <= 0 || clock_b->ticks_per_second <= 0) {
		return 0;
	}

	long double a = (long double)clock_a->monotonicTime_ticks * (long double)ticks_per_second /
		(long double)clock_a->ticks_per_second;
	long double b = (long double)clock_b->monotonicTime_ticks * (long double)ticks_per_second /
		(long double)clock_b->ticks_per_second;

	return (int64_t)(a - b);
}

int64_t ltntstools_clock_compare_us(struct ltntstools_clock_s *clock_a, struct ltntstools_clock_s *clock_b)
{
	return ltntstools_clock_compare(clock_a, clock_b, 1000000);
}

int64_t ltntstools_clock_compare_ms(struct ltntstools_clock_s *clock_a, struct ltntstools_clock_s *clock_b)
{
	return ltntstools_clock_compare(clock_a, clock_b, 1000);
}

int64_t ltntstools_clock_compute_delta(struct ltntstools_clock_s *clk, int64_t ticksnow, int64_t ticksthen)
{
	/* We have to be able to deal with clock wrapping. */
	if (ticksnow >= ticksthen) {
		return ticksnow - ticksthen;
	}

	return (clk->clockWrapValue - ticksthen) + ticksnow;
}

/* JITTER_MAX: backward tolerance before clamping (optional). 0 = strict monotonic */
#define JITTER_MAX (90000/2)

/* Signed minimal delta on the 33-bit ring: result in (-2^32, +2^32] */
static inline int64_t pts33_signed_delta(struct ltntstools_corrected_clock_s *ctx, uint64_t curr, uint64_t prev)
{
    uint64_t a = curr & ctx->clk_mask;
	uint64_t b = prev & ctx->clk_mask;
    uint64_t diff = (a - b) & ctx->clk_mask;

	if (diff & ctx->clk_half) {
		return (int64_t)diff - (int64_t)ctx->clk_mod;
	} else {
		return (int64_t)diff;
	}
}

int ltntstools_corrected_clock_init(struct ltntstools_corrected_clock_s *ctx, unsigned int hz)
{
	if (hz == 90000) {
		ctx->clk_bits    = 33;
    	ctx->clkMaxTicks = (1ULL << (ctx->clk_bits));     /* 0x1ffffffff */
		ctx->clk_mod     = (1ULL << (ctx->clk_bits));     /* 0x1ffffffff */
		ctx->clk_mask    = ctx->clk_mod - 1;              /* 0x1fffffffe */
		ctx->clk_half    = (1ULL << (ctx->clk_bits - 1)); /* 0x0ffffffff */
	} else {
		/* No PCR support yet */
		return -1;
	}

    ctx->initialized = 1;
    ctx->lastTickValue = 0;
    ctx->unwrapped = 0;
    ctx->correctedClk = 0;

	return 0; /* Success */
}

/* Return an error if we think something unusual happened to the clock.
 * zero on success else < 0
 */
int ltntstools_corrected_clock_update(struct ltntstools_corrected_clock_s *ctx, int64_t ticks)
{
	if (!ctx || !ctx->initialized) {
		return -1; /* Failure */
	}

	int ret = 0; /* Success */

#if LOCAL_DEBUG
	printf("%s(%13" PRId64 ") ltv %13" PRId64 "\n", __func__, ticks, ctx->lastTickValue);
#endif
    uint64_t p33 = ((uint64_t)ticks) & ctx->clk_mask;

    if (ctx->initialized == 0) {
        ctx->initialized = 1;
        ctx->lastTickValue = p33;
        ctx->unwrapped = (int64_t)p33;
        ctx->correctedClk = (uint64_t)ctx->unwrapped;
        return ret;
    }

    int64_t d = pts33_signed_delta(ctx, p33, ctx->lastTickValue);
	//printf("%" PRIi64 "\n", d);

    /* Extend into 64-bit (can go slightly backward with B-frames) */
    ctx->unwrapped += d;

    /* Monotonic clamp (optionally allow small backward wiggle) */
	if (ctx->unwrapped < 0) {
#if LOCAL_DEBUG
		printf("Massive clock correction last ticks %13" PRId64 " new ticks %13" PRId64 ", corrected %13" PRId64 " unwrapped %13" PRId64 "\n",
			ctx->lastTickValue, p33,
			(int64_t)ctx->correctedClk, ctx->unwrapped);
#endif
		/* Effeective reset of the clocks */
		ctx->correctedClk = p33;
		ctx->unwrapped = p33;
		ret = -1;
	} else
    if ((int64_t)ctx->correctedClk - ctx->unwrapped > (int64_t)JITTER_MAX) {
        /* Large backward jump treat as reordering glitch: hold */
		//int64_t x = (int64_t)ctx->correctedClk - ctx->unwrapped;
    } else {
        if ((uint64_t)ctx->unwrapped > ctx->correctedClk) {
            ctx->correctedClk = (uint64_t)ctx->unwrapped;
		}
        /* within tolerance, keep previous */
    }
    ctx->lastTickValue = p33;

    return ret;
}

uint64_t ltntstools_corrected_clock_unwrapped(const struct ltntstools_corrected_clock_s *ctx)
{
	if (!ctx || !ctx->initialized) {
		return 0;
	}

    return (uint64_t)ctx->unwrapped;
}
