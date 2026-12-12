#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <stdio.h>
#include <string.h>

#include "datapath_trace.h"

LOG_MODULE_REGISTER(dp_trace, LOG_LEVEL_INF);

/* The hardware cycle counter runs at a fixed, build-time-known rate. */
#define DP_CYC_TO_US(cyc) \
	((uint64_t)(cyc) * 1000000ULL / CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC)

struct dp_region_stats {
	uint64_t cyc; /* accumulated region cycles */
	uint32_t max; /* longest single region invocation (cycles) */
	uint32_t n;   /* region invocation count */
};

struct dp_snapshot {
	uint32_t events[DP_EV_COUNT];
	uint32_t types[DP_TYPE_SLOTS];
	uint64_t bytes[DP_B_COUNT];
	struct dp_region_stats regions[DP_R_COUNT];
};

static uint32_t dp_events[DP_EV_COUNT];
static uint32_t dp_type_counts[DP_TYPE_SLOTS];
static uint64_t dp_byte_counts[DP_B_COUNT];
static struct dp_region_stats dp_regions[DP_R_COUNT];

void dp_count(enum dp_event ev)
{
	if (ev < DP_EV_COUNT) {
		dp_events[ev]++;
	}
}

void dp_count_bytes(enum dp_bytes b, uint64_t n)
{
	if (b < DP_B_COUNT) {
		dp_byte_counts[b] += n;
	}
}

void dp_count_type(uint8_t type)
{
	if (type < DP_TYPE_SLOTS) {
		dp_type_counts[type]++;
	}
}

void dp_region_begin(struct dp_region_cookie *cookie)
{
	cookie->start = k_cycle_get_32();
}

void dp_region_end(enum dp_region region, const struct dp_region_cookie *cookie)
{
	uint32_t dt;

	if (region >= DP_R_COUNT) {
		return;
	}

	dt = k_cycle_get_32() - cookie->start;
	dp_regions[region].cyc += dt;
	dp_regions[region].n++;

	if (dt > dp_regions[region].max) {
		dp_regions[region].max = dt;
	}
}

/*
 * Dump thread. Runs at the same preemptive priority as the hook writers and
 * snapshots the live counters under k_sched_lock(), which excludes all of
 * them for the duration of the copy (no hook writer runs in ISR context).
 */
#define DP_DUMP_STACK_SIZE 2048

K_THREAD_STACK_DEFINE(dp_dump_stack, DP_DUMP_STACK_SIZE);
static struct k_thread dp_dump_thread;

/* Previous window snapshot; owned by the dump thread only. */
static struct dp_snapshot dp_prev;

static void dp_dump_window(const struct dp_snapshot *cur, int win_s)
{
	uint32_t d_events[DP_EV_COUNT];
	uint32_t d_types[DP_TYPE_SLOTS];
	uint64_t d_bytes[DP_B_COUNT];
	struct dp_region_stats d_regions[DP_R_COUNT];
	char type_str[128];
	size_t off = 0;
	int i;

	for (i = 0; i < DP_EV_COUNT; i++) {
		d_events[i] = cur->events[i] - dp_prev.events[i];
	}

	for (i = 0; i < DP_TYPE_SLOTS; i++) {
		d_types[i] = cur->types[i] - dp_prev.types[i];
	}

	for (i = 0; i < DP_B_COUNT; i++) {
		d_bytes[i] = cur->bytes[i] - dp_prev.bytes[i];
	}

	for (i = 0; i < DP_R_COUNT; i++) {
		d_regions[i].cyc = cur->regions[i].cyc - dp_prev.regions[i].cyc;
		/* max is reset per window by the dump thread (see below), so
		 * the snapshot value already is this window's maximum. */
		d_regions[i].max = cur->regions[i].max;
		d_regions[i].n = cur->regions[i].n - dp_prev.regions[i].n;
	}

	/* Per-type dispatch breakdown, nonzero slots only. */
	for (i = 0; i < DP_TYPE_SLOTS; i++) {
		if (d_types[i] == 0) {
			continue;
		}
		off += (size_t)snprintf(&type_str[off], sizeof(type_str) - off,
					"%s t%d=%u", off ? "," : "", i,
					(unsigned int)d_types[i]);
	}

	type_str[0] = '\0';

	LOG_INF("dp[%ds] rxf: recv=%u sent=%u fail=%u drop[ea=%u mc=%u bc=%u car=%u] "
		"bytes=%llu send_us=%llu send_max=%u n=%u",
		win_s,
		(unsigned int)d_events[DP_EV_RXF_RECV],
		(unsigned int)d_events[DP_EV_RXF_SENT],
		(unsigned int)d_events[DP_EV_RXF_SEND_FAIL],
		(unsigned int)d_events[DP_EV_RXF_DROP_EAPOL],
		(unsigned int)d_events[DP_EV_RXF_DROP_MCAST],
		(unsigned int)d_events[DP_EV_RXF_DROP_BCAST],
		(unsigned int)d_events[DP_EV_RXF_DROP_NOCAR],
		(unsigned long long)d_bytes[DP_B_RXF],
		(unsigned long long)DP_CYC_TO_US(d_regions[DP_R_RXF_SEND].cyc),
		(unsigned int)DP_CYC_TO_US(d_regions[DP_R_RXF_SEND].max),
		(unsigned int)d_regions[DP_R_RXF_SEND].n);

	LOG_INF("dp[%ds] lrx: bytes=%llu sleep=%u crc=%u seq=%u buf=%u badtype=%u "
		"disp=[%s] dispatch_us=%llu dispatch_max=%u n=%u",
		win_s,
		(unsigned long long)d_bytes[DP_B_LRX],
		(unsigned int)d_events[DP_EV_LRX_SLEEP],
		(unsigned int)d_events[DP_EV_LRX_CRC_ERR],
		(unsigned int)d_events[DP_EV_LRX_SEQ_ERR],
		(unsigned int)d_events[DP_EV_LRX_BUF_FAIL],
		(unsigned int)d_events[DP_EV_LRX_BADTYPE],
		type_str,
		(unsigned long long)DP_CYC_TO_US(d_regions[DP_R_LRX_DISPATCH].cyc),
		(unsigned int)DP_CYC_TO_US(d_regions[DP_R_LRX_DISPATCH].max),
		(unsigned int)d_regions[DP_R_LRX_DISPATCH].n);

	LOG_INF("dp[%ds] ltx: bytes=%llu acks=%u ack_us=%llu ack_max=%u "
		"write_us=%llu write_max=%u write_n=%u | "
		"txf: allocfail=%u l2fail=%u",
		win_s,
		(unsigned long long)d_bytes[DP_B_LTX],
		(unsigned int)d_events[DP_EV_LTX_ACK],
		(unsigned long long)DP_CYC_TO_US(d_regions[DP_R_LTX_ACK].cyc),
		(unsigned int)DP_CYC_TO_US(d_regions[DP_R_LTX_ACK].max),
		(unsigned long long)DP_CYC_TO_US(d_regions[DP_R_LTX_WRITE].cyc),
		(unsigned int)DP_CYC_TO_US(d_regions[DP_R_LTX_WRITE].max),
		(unsigned int)d_regions[DP_R_LTX_WRITE].n,
		(unsigned int)d_events[DP_EV_TXF_ALLOC_FAIL],
		(unsigned int)d_events[DP_EV_TXF_L2_FAIL]);

	dp_prev = *cur;
}

static void dp_dump_thread_fn(void *p1, void *p2, void *p3)
{
	struct dp_snapshot cur;
	int64_t win_start;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		win_start = k_uptime_get();
		k_sleep(K_SECONDS(CONFIG_EMBEDDED80211_DATAPATH_TRACE_INTERVAL_S));

		k_sched_lock();
		memcpy(&cur.events, &dp_events, sizeof(cur.events));
		memcpy(&cur.types, &dp_type_counts, sizeof(cur.types));
		memcpy(&cur.bytes, &dp_byte_counts, sizeof(cur.bytes));
		memcpy(&cur.regions, &dp_regions, sizeof(cur.regions));
		/* Reset the per-region maxima: the next window reports its own
		 * maximum, not the running since-boot one. */
		for (int i = 0; i < DP_R_COUNT; i++) {
			dp_regions[i].max = 0;
		}
		k_sched_unlock();

		dp_dump_window(&cur, (int)((k_uptime_get() - win_start) / 1000));
	}
}

static int dp_trace_init(void)
{
	k_thread_create(&dp_dump_thread, dp_dump_stack, DP_DUMP_STACK_SIZE,
			(k_thread_entry_t)dp_dump_thread_fn,
			NULL, NULL, NULL,
			K_PRIO_PREEMPT(7), 0, K_NO_WAIT);
	k_thread_name_set(&dp_dump_thread, "dp_trace");
	return 0;
}

SYS_INIT(dp_trace_init, POST_KERNEL, CONFIG_APPLICATION_INIT_PRIORITY);