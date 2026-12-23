/* Copyright LTN Global Communications, Inc. All Rights Reserved. */

/* Standalone unit tests for src/sectionextractor.c / src/libltntstools/sectionextractor.h.
 * Builds against ../src/sectionextractor.c plus ../src/ts.c and ../src/crc32.c.
 *
 * Two real bugs were found while writing these tests (confirmed with
 * standalone repros) and have since been fixed in src/sectionextractor.c:
 *
 * 1. Cross-call data loss: ltntstools_sectionextractor_write_packet()'s
 *    fallback "else" branch used to unconditionally clear ctx->complete for
 *    any packet that didn't start or continue a section -- including when
 *    ctx->complete was already 1 from a previous, still-unqueried
 *    completion. Calling ltntstools_sectionextractor_write() again before
 *    querying a just-completed section would silently discard it. Fixed by
 *    leaving ctx->complete (and the section bytes) untouched whenever a
 *    completed section is already pending.
 *
 * 2. ltntstools_sectionextractor_query() used to copy and report
 *    ctx->sectionLength + 3 bytes, but ctx->sectionLength already IS the
 *    full physical section size (table_id + 2 length bytes + payload +
 *    CRC). The extra +3 copied 3 bytes past the end of the real section,
 *    exposing uninitialized/stale bytes from the 4096-byte internal
 *    buffer. Fixed to use ctx->sectionLength directly.
 *
 * 3. crcValid clobbered within a single write() call: write_packet() used
 *    to unconditionally reset *crcValid = 0 on entry, every time it ran.
 *    ltntstools_sectionextractor_write() calls write_packet() once per
 *    matching-PID TS packet in the batch it's handed. If packet N completed
 *    a section with a valid CRC, but packet N+1 in that same batch hit the
 *    "a section is already complete and pending query" early-return branch
 *    (fix #1), that later call still reset *crcValid = 0 first, clobbering
 *    the true result from packet N even though *complete correctly stayed
 *    1. Callers that batch multiple TS packets per write() call (e.g. a
 *    whole file read in one shot) would see complete==1 with crcValid==0
 *    for a section whose CRC actually checked out. Fixed by only writing
 *    *crcValid when a section actually completes, with the caller
 *    initializing it to 0 once per write() call (matching how *complete is
 *    already handled).
 *
 * Fixed later, in the handling of lengths, which are untrusted input:
 *
 * 4. A section's 12 bit length can claim up to 4098 bytes, but the buffer is
 *    4096, so a malformed section wrote 2 bytes past the end of the heap
 *    buffer. Sections over 4096 bytes are now rejected.
 *
 * 5. The adaptation field length wasn't checked, and up to 183 bytes were
 *    copied whatever the offset, so a packet with an adaptation field was read
 *    past its end. Copies are now limited to what's left in the packet.
 *
 * 6. Continuation packets hold 184 bytes of a section, but only 183 were
 *    copied. Every section over 366 bytes lost data, and failed its CRC.
 *
 * 7. When the end of a section was lost, the sections after it were copied into
 *    it as if they were the missing data, and were lost too. A new section now
 *    replaces an unfinished one. Also, the end of a section wasn't recognised
 *    when it shared a packet with the start of the next one.
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "libltntstools/sectionextractor.h"
#include "libltntstools/ts.h"
#include "libltntstools/crc32.h"

static int g_failures = 0;

#define CHECK(cond) \
	do { \
		if (!(cond)) { \
			fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			g_failures++; \
		} \
	} while (0)

/* Builds a single TS packet containing a complete, standalone section:
 * PUSI=1, pointer_field=0, given table_id, and a valid trailing CRC32.
 * payloadLen must be small enough that table_id+2 len bytes+payload+CRC
 * fits in one packet (<= 183 bytes after the 5-byte TS+pointer header). */
static void build_section_packet(uint8_t *pkt, uint16_t pid, uint8_t tableId, uint8_t cc,
	const uint8_t *payload, int payloadLen)
{
	memset(pkt, 0xFF, 188);
	pkt[0] = 0x47;
	pkt[1] = 0x40 | ((pid >> 8) & 0x1f); /* PUSI=1 */
	pkt[2] = pid & 0xff;
	pkt[3] = 0x10 | (cc & 0x0f); /* payload only, no adaptation */
	pkt[4] = 0x00; /* pointer_field */

	int seclen_field = payloadLen + 4; /* payload + 4-byte CRC */
	pkt[5] = tableId;
	pkt[6] = 0xB0 | ((seclen_field >> 8) & 0x0f);
	pkt[7] = seclen_field & 0xff;
	memcpy(&pkt[8], payload, payloadLen);

	uint32_t crc;
	ltntstools_getCRC32(&pkt[5], 3 + payloadLen, &crc);
	pkt[8 + payloadLen + 0] = (crc >> 24) & 0xff;
	pkt[8 + payloadLen + 1] = (crc >> 16) & 0xff;
	pkt[8 + payloadLen + 2] = (crc >> 8) & 0xff;
	pkt[8 + payloadLen + 3] = crc & 0xff;
}

static int section_total_len(int payloadLen)
{
	return 3 /* table_id + 2 length bytes */ + payloadLen + 4 /* CRC */;
}

/* -------- lifecycle -------- */

static void test_alloc_free_basic(void)
{
	void *hdl = NULL;
	CHECK(ltntstools_sectionextractor_alloc(&hdl, 0x100, 0xFC) == 0);
	CHECK(hdl != NULL);
	ltntstools_sectionextractor_free(hdl);
}

static void test_free_null_safe(void)
{
	ltntstools_sectionextractor_free(NULL);
	CHECK(1);
}

/* -------- happy path: single-packet section -------- */

static void test_single_packet_section_completes_with_valid_crc(void)
{
	uint16_t pid = 0x100;
	uint8_t tableId = 0xFC;
	uint8_t payload[6] = { 'A', 'A', 'A', 'A', 'A', 'A' };

	uint8_t pkt[188];
	build_section_packet(pkt, pid, tableId, 0, payload, sizeof(payload));

	void *hdl;
	ltntstools_sectionextractor_alloc(&hdl, pid, tableId);

	int complete = 0, crcValid = 0;
	ssize_t ret = ltntstools_sectionextractor_write(hdl, pkt, 1, &complete, &crcValid);

	CHECK(ret == section_total_len(sizeof(payload)));
	CHECK(complete == 1);
	CHECK(crcValid == 1);

	ltntstools_sectionextractor_free(hdl);
}

static void test_query_before_complete_fails(void)
{
	void *hdl;
	ltntstools_sectionextractor_alloc(&hdl, 0x100, 0xFC);

	uint8_t out[64];
	CHECK(ltntstools_sectionextractor_query(hdl, out, sizeof(out)) < 0);

	ltntstools_sectionextractor_free(hdl);
}

static void test_query_content_and_reset(void)
{
	uint16_t pid = 0x100;
	uint8_t tableId = 0xFC;
	uint8_t payload[6] = { 'A', 'B', 'C', 'D', 'E', 'F' };

	uint8_t pkt[188];
	build_section_packet(pkt, pid, tableId, 0, payload, sizeof(payload));

	void *hdl;
	ltntstools_sectionextractor_alloc(&hdl, pid, tableId);

	int complete = 0, crcValid = 0;
	ltntstools_sectionextractor_write(hdl, pkt, 1, &complete, &crcValid);
	CHECK(complete == 1);

	uint8_t out[section_total_len(sizeof(payload)) + 16];
	int qret = ltntstools_sectionextractor_query(hdl, out, sizeof(out));
	CHECK(qret > 0);
	if (qret > 0) {
		CHECK(out[0] == tableId);
		CHECK(memcmp(&out[3], payload, sizeof(payload)) == 0);
	}

	/* Querying again without a new completed section must fail. */
	CHECK(ltntstools_sectionextractor_query(hdl, out, sizeof(out)) < 0);

	ltntstools_sectionextractor_free(hdl);
}

/* query() should copy/report exactly ctx->sectionLength bytes -- the real,
 * full, CRC-verified section size. */
static void test_query_length_matches_actual_section(void)
{
	uint16_t pid = 0x100;
	uint8_t tableId = 0xFC;
	uint8_t payload[6] = { 'A', 'A', 'A', 'A', 'A', 'A' };

	uint8_t pkt[188];
	build_section_packet(pkt, pid, tableId, 0, payload, sizeof(payload));

	void *hdl;
	ltntstools_sectionextractor_alloc(&hdl, pid, tableId);

	int complete = 0, crcValid = 0;
	ltntstools_sectionextractor_write(hdl, pkt, 1, &complete, &crcValid);

	uint8_t out[64];
	int qret = ltntstools_sectionextractor_query(hdl, out, sizeof(out));
	CHECK(qret == section_total_len(sizeof(payload)));

	ltntstools_sectionextractor_free(hdl);
}

/* -------- filtering -------- */

static void test_wrong_pid_ignored(void)
{
	uint16_t pid = 0x100;
	uint8_t tableId = 0xFC;
	uint8_t payload[4] = { 1, 2, 3, 4 };

	uint8_t pkt[188];
	build_section_packet(pkt, 0x200 /* different pid */, tableId, 0, payload, sizeof(payload));

	void *hdl;
	ltntstools_sectionextractor_alloc(&hdl, pid, tableId);

	int complete = 0, crcValid = 0;
	ssize_t ret = ltntstools_sectionextractor_write(hdl, pkt, 1, &complete, &crcValid);
	CHECK(ret == 0);
	CHECK(complete == 0);

	ltntstools_sectionextractor_free(hdl);
}

static void test_wrong_table_id_ignored(void)
{
	uint16_t pid = 0x100;
	uint8_t payload[4] = { 1, 2, 3, 4 };

	uint8_t pkt[188];
	build_section_packet(pkt, pid, 0xEE /* different table */, 0, payload, sizeof(payload));

	void *hdl;
	ltntstools_sectionextractor_alloc(&hdl, pid, 0xFC);

	int complete = 0, crcValid = 0;
	ltntstools_sectionextractor_write(hdl, pkt, 1, &complete, &crcValid);
	CHECK(complete == 0);

	uint8_t out[64];
	CHECK(ltntstools_sectionextractor_query(hdl, out, sizeof(out)) < 0);

	ltntstools_sectionextractor_free(hdl);
}

static void test_bad_sync_byte_ignored(void)
{
	uint16_t pid = 0x100;
	uint8_t tableId = 0xFC;
	uint8_t payload[4] = { 1, 2, 3, 4 };

	uint8_t pkt[188];
	build_section_packet(pkt, pid, tableId, 0, payload, sizeof(payload));
	pkt[0] = 0x46; /* corrupt sync byte */

	void *hdl;
	ltntstools_sectionextractor_alloc(&hdl, pid, tableId);

	int complete = 0, crcValid = 0;
	ssize_t ret = ltntstools_sectionextractor_write(hdl, pkt, 1, &complete, &crcValid);
	CHECK(ret == 0);
	CHECK(complete == 0);

	ltntstools_sectionextractor_free(hdl);
}

/* -------- CRC validation -------- */

static void test_corrupted_payload_completes_but_crc_invalid(void)
{
	uint16_t pid = 0x100;
	uint8_t tableId = 0xFC;
	uint8_t payload[6] = { 'A', 'A', 'A', 'A', 'A', 'A' };

	uint8_t pkt[188];
	build_section_packet(pkt, pid, tableId, 0, payload, sizeof(payload));
	pkt[9] ^= 0xFF; /* flip a payload byte after CRC was computed */

	void *hdl;
	ltntstools_sectionextractor_alloc(&hdl, pid, tableId);

	int complete = 0, crcValid = 1;
	ltntstools_sectionextractor_write(hdl, pkt, 1, &complete, &crcValid);
	CHECK(complete == 1); /* length still matches, so it's still "complete" */
	CHECK(crcValid == 0);

	ltntstools_sectionextractor_free(hdl);
}

/* -------- adaptation field handling -------- */

static void test_packet_with_adaptation_field_offset(void)
{
	uint16_t pid = 0x100;
	uint8_t tableId = 0xFC;
	uint8_t payload[4] = { 0xAA, 0xBB, 0xCC, 0xDD };

	uint8_t pkt[188];
	memset(pkt, 0xFF, 188);
	pkt[0] = 0x47;
	pkt[1] = 0x40 | ((pid >> 8) & 0x1f); /* PUSI=1 */
	pkt[2] = pid & 0xff;
	pkt[3] = 0x30; /* adaptation + payload, cc=0 */
	pkt[4] = 3;    /* adaptation_field_length */
	pkt[5] = 0x00; pkt[6] = 0x00; pkt[7] = 0x00; /* adaptation stuffing */
	pkt[8] = 0x00; /* pointer_field, right after adaptation */

	int seclen_field = sizeof(payload) + 4;
	pkt[9] = tableId;
	pkt[10] = 0xB0 | ((seclen_field >> 8) & 0x0f);
	pkt[11] = seclen_field & 0xff;
	memcpy(&pkt[12], payload, sizeof(payload));

	uint32_t crc;
	ltntstools_getCRC32(&pkt[9], 3 + sizeof(payload), &crc);
	pkt[12 + sizeof(payload) + 0] = (crc >> 24) & 0xff;
	pkt[12 + sizeof(payload) + 1] = (crc >> 16) & 0xff;
	pkt[12 + sizeof(payload) + 2] = (crc >> 8) & 0xff;
	pkt[12 + sizeof(payload) + 3] = crc & 0xff;

	void *hdl;
	ltntstools_sectionextractor_alloc(&hdl, pid, tableId);

	int complete = 0, crcValid = 0;
	ltntstools_sectionextractor_write(hdl, pkt, 1, &complete, &crcValid);
	CHECK(complete == 1);
	CHECK(crcValid == 1);

	ltntstools_sectionextractor_free(hdl);
}

/* -------- multi-packet section spanning -------- */

static void test_section_spanning_two_packets(void)
{
	uint16_t pid = 0x100;
	uint8_t tableId = 0xFC;

	/* 200-byte payload forces the section (3 + 200 + 4 = 207 bytes) past
	 * the 183-byte single-packet cap. */
	int payloadLen = 200;
	uint8_t *payload = malloc(payloadLen);
	for (int i = 0; i < payloadLen; i++) {
		payload[i] = (uint8_t)i;
	}

	int seclen_field = payloadLen + 4;
	uint8_t *section = malloc(3 + payloadLen + 4);
	section[0] = tableId;
	section[1] = 0xB0 | ((seclen_field >> 8) & 0x0f);
	section[2] = seclen_field & 0xff;
	memcpy(&section[3], payload, payloadLen);
	uint32_t crc;
	ltntstools_getCRC32(section, 3 + payloadLen, &crc);
	section[3 + payloadLen + 0] = (crc >> 24) & 0xff;
	section[3 + payloadLen + 1] = (crc >> 16) & 0xff;
	section[3 + payloadLen + 2] = (crc >> 8) & 0xff;
	section[3 + payloadLen + 3] = crc & 0xff;
	int totalSectionBytes = 3 + payloadLen + 4;

	uint8_t pkt1[188], pkt2[188];
	memset(pkt1, 0xFF, 188);
	pkt1[0] = 0x47;
	pkt1[1] = 0x40 | ((pid >> 8) & 0x1f);
	pkt1[2] = pid & 0xff;
	pkt1[3] = 0x10;
	pkt1[4] = 0x00; /* pointer_field */
	int firstChunk = totalSectionBytes < 183 ? totalSectionBytes : 183;
	memcpy(&pkt1[5], section, firstChunk);

	memset(pkt2, 0xFF, 188);
	pkt2[0] = 0x47;
	pkt2[1] = (pid >> 8) & 0x1f; /* PUSI=0, this is a continuation */
	pkt2[2] = pid & 0xff;
	pkt2[3] = 0x11;
	int remaining = totalSectionBytes - firstChunk;
	memcpy(&pkt2[4], section + firstChunk, remaining);

	void *hdl;
	ltntstools_sectionextractor_alloc(&hdl, pid, tableId);

	int complete = 0, crcValid = 0;
	ltntstools_sectionextractor_write(hdl, pkt1, 1, &complete, &crcValid);
	CHECK(complete == 0); /* not enough yet */

	complete = 0;
	ltntstools_sectionextractor_write(hdl, pkt2, 1, &complete, &crcValid);
	CHECK(complete == 1);
	CHECK(crcValid == 1);

	uint8_t out[300];
	int qret = ltntstools_sectionextractor_query(hdl, out, sizeof(out));
	CHECK(qret > 0);
	if (qret > 0) {
		CHECK(out[0] == tableId);
		CHECK(memcmp(&out[3], payload, payloadLen) == 0);
	}

	free(payload);
	free(section);
	ltntstools_sectionextractor_free(hdl);
}

/* -------- correct usage pattern: query immediately after each completion -------- */

static void test_multiple_sections_with_query_between_each(void)
{
	uint16_t pid = 0x100;
	uint8_t tableId = 0xFC;

	void *hdl;
	ltntstools_sectionextractor_alloc(&hdl, pid, tableId);

	const char *payloads[3] = { "AAAAAA", "BBBBBB", "CCCCCC" };
	for (int n = 0; n < 3; n++) {
		uint8_t pkt[188];
		build_section_packet(pkt, pid, tableId, (uint8_t)n, (const uint8_t *)payloads[n], 6);

		int complete = 0, crcValid = 0;
		ltntstools_sectionextractor_write(hdl, pkt, 1, &complete, &crcValid);
		CHECK(complete == 1);
		CHECK(crcValid == 1);

		uint8_t out[64];
		int qret = ltntstools_sectionextractor_query(hdl, out, sizeof(out));
		CHECK(qret > 0);
		if (qret > 0) {
			CHECK(memcmp(&out[3], payloads[n], 6) == 0);
		}
	}

	ltntstools_sectionextractor_free(hdl);
}

/* Two packets for the same PID/table, both complete standalone sections,
 * delivered in a SINGLE ltntstools_sectionextractor_write() call (as
 * happens when a caller reads/decodes more than one TS packet at a time).
 * The first packet completes section A with a valid CRC; the second packet
 * -- processed within that same write() call, before the caller has any
 * chance to query() -- hits the "already complete, pending query" branch.
 * That must not clobber the valid CRC result already recorded for A. */
static void test_crcvalid_not_clobbered_by_later_packet_in_same_batch(void)
{
	uint16_t pid = 0x100;
	uint8_t tableId = 0xFC;
	uint8_t payloadA[6] = { 'A', 'A', 'A', 'A', 'A', 'A' };
	uint8_t payloadB[6] = { 'B', 'B', 'B', 'B', 'B', 'B' };

	uint8_t pkts[2][188];
	build_section_packet(pkts[0], pid, tableId, 0, payloadA, sizeof(payloadA));
	build_section_packet(pkts[1], pid, tableId, 1, payloadB, sizeof(payloadB));

	void *hdl;
	ltntstools_sectionextractor_alloc(&hdl, pid, tableId);

	int complete = 0, crcValid = 0;
	ssize_t ret = ltntstools_sectionextractor_write(hdl, &pkts[0][0], 2, &complete, &crcValid);
	CHECK(ret == section_total_len(sizeof(payloadA)));
	CHECK(complete == 1);
	CHECK(crcValid == 1);

	uint8_t out[64];
	int qret = ltntstools_sectionextractor_query(hdl, out, sizeof(out));
	CHECK(qret > 0);
	if (qret > 0) {
		CHECK(memcmp(&out[3], payloadA, sizeof(payloadA)) == 0);
	}

	ltntstools_sectionextractor_free(hdl);
}

static void test_write_without_query_between_calls_loses_section(void)
{
	uint16_t pid = 0x100;
	uint8_t tableId = 0xFC;
	uint8_t payloadA[6] = { 'A', 'A', 'A', 'A', 'A', 'A' };
	uint8_t payloadB[6] = { 'B', 'B', 'B', 'B', 'B', 'B' };

	uint8_t pktA[188], pktB[188];
	build_section_packet(pktA, pid, tableId, 0, payloadA, sizeof(payloadA));
	build_section_packet(pktB, pid, tableId, 1, payloadB, sizeof(payloadB));

	void *hdl;
	ltntstools_sectionextractor_alloc(&hdl, pid, tableId);

	int complete = 0, crcValid = 0;
	ltntstools_sectionextractor_write(hdl, pktA, 1, &complete, &crcValid);
	CHECK(complete == 1); /* section A is ready */

	/* Caller doesn't query yet -- a second _write() call (e.g. the next
	 * batch of incoming TS packets) arrives first. Intended behaviour:
	 * section A should still be queryable afterward, since it was never
	 * retrieved. */
	complete = 0;
	ltntstools_sectionextractor_write(hdl, pktB, 1, &complete, &crcValid);

	uint8_t out[64];
	int qret = ltntstools_sectionextractor_query(hdl, out, sizeof(out));
	CHECK(qret > 0);
	if (qret > 0) {
		CHECK(memcmp(&out[3], payloadA, sizeof(payloadA)) == 0);
	}

	ltntstools_sectionextractor_free(hdl);
}

/* -------- untrusted lengths -------- */

/* Writes one packet from its own, exactly sized allocation, so that ASan or
 * valgrind catch any read past the end of the packet. */
static ssize_t write_exact(void *hdl, const uint8_t *pkt, int *complete, int *crcValid)
{
	uint8_t *p = malloc(188);
	memcpy(p, pkt, 188);
	ssize_t ret = ltntstools_sectionextractor_write(hdl, p, 1, complete, crcValid);
	free(p);
	return ret;
}

/* Builds a valid section of exactly totalBytes, header and CRC included, splits it
 * into packets that each start with adaptationBytes of adaptation field, and checks
 * that it's extracted intact. */
static void check_section_roundtrip(int totalBytes, int adaptationBytes)
{
	const uint16_t pid = 0x100;
	const uint8_t tableId = 0xFC;

	uint8_t *section = malloc(totalBytes);
	section[0] = tableId;
	section[1] = 0xB0 | (((totalBytes - 3) >> 8) & 0x0f);
	section[2] = (totalBytes - 3) & 0xff;
	for (int i = 3; i < totalBytes - 4; i++)
		section[i] = (uint8_t)(i * 7);
	uint32_t crc;
	ltntstools_getCRC32(section, totalBytes - 4, &crc);
	for (int i = 0; i < 4; i++)
		section[totalBytes - 4 + i] = (crc >> (24 - i * 8)) & 0xff;

	void *hdl;
	ltntstools_sectionextractor_alloc(&hdl, pid, tableId);

	int complete = 0, crcValid = 0, sent = 0, cc = 0;
	while (sent < totalBytes) {
		CHECK(complete == 0);

		uint8_t pkt[188];
		memset(pkt, 0xFF, sizeof(pkt));
		pkt[0] = 0x47;
		pkt[1] = (sent == 0 ? 0x40 : 0) | ((pid >> 8) & 0x1f);
		pkt[2] = pid & 0xff;
		pkt[3] = (adaptationBytes ? 0x30 : 0x10) | (cc++ & 0x0f);
		int offset = 4;
		if (adaptationBytes) {
			pkt[offset] = adaptationBytes - 1;
			memset(&pkt[offset + 1], 0, adaptationBytes - 1);
			offset += adaptationBytes;
		}
		if (sent == 0)
			pkt[offset++] = 0; /* pointer_field */

		int n = 188 - offset;
		if (n > totalBytes - sent)
			n = totalBytes - sent;
		memcpy(&pkt[offset], section + sent, n);
		sent += n;

		CHECK(write_exact(hdl, pkt, &complete, &crcValid) == n);
	}

	uint8_t out[4096];
	int len = -1;
	int ok = complete == 1 && crcValid == 1;
	if (ok)
		len = ltntstools_sectionextractor_query(hdl, out, sizeof(out));
	if (!ok || len != totalBytes || memcmp(out, section, totalBytes) != 0) {
		fprintf(stderr, "FAIL: %d byte section, %d bytes of adaptation: complete %d, crcValid %d, length %d\n",
			totalBytes, adaptationBytes, complete, crcValid, len);
		g_failures++;
	}

	ltntstools_sectionextractor_free(hdl);
	free(section);
}

static void test_section_sizes(void)
{
	/* 183 bytes fit in the first packet, then 184 in each continuation. */
	const int sizes[] = { 7, 100, 182, 183, 184, 185, 366, 367, 368, 551, 552, 1024, 1025, 4095, 4096 };
	const int adaptations[] = { 0, 1, 2, 100, 170 };

	for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
		for (size_t j = 0; j < sizeof(adaptations) / sizeof(adaptations[0]); j++)
			check_section_roundtrip(sizes[i], adaptations[j]);
}

static void test_oversized_section_rejected(void)
{
	const uint16_t pid = 0x100;
	const uint8_t payload[6] = { 'A', 'B', 'C', 'D', 'E', 'F' };

	/* section_length 4094 and 4095 mean 4097 and 4098 bytes in total. */
	for (int length = 4094; length <= 4095; length++) {
		void *hdl;
		ltntstools_sectionextractor_alloc(&hdl, pid, 0xFC);

		int complete = 0, crcValid = 0;
		uint8_t pkt[188];
		memset(pkt, 0, sizeof(pkt));
		pkt[0] = 0x47;
		pkt[1] = 0x40 | ((pid >> 8) & 0x1f);
		pkt[2] = pid & 0xff;
		pkt[3] = 0x10;
		pkt[5] = 0xFC;
		pkt[6] = 0xB0 | (length >> 8);
		pkt[7] = length & 0xff;
		CHECK(write_exact(hdl, pkt, &complete, &crcValid) <= 0);
		pkt[1] &= ~0x40; /* Continuations */
		pkt[5] = 0;
		for (int i = 1; i < 30; i++) {
			pkt[3] = 0x10 | (i & 0x0f);
			CHECK(write_exact(hdl, pkt, &complete, &crcValid) <= 0);
			CHECK(complete == 0);
		}

		/* A good section straight afterwards must still work. */
		build_section_packet(pkt, pid, 0xFC, 0, payload, sizeof(payload));
		write_exact(hdl, pkt, &complete, &crcValid);
		CHECK(complete == 1 && crcValid == 1);

		ltntstools_sectionextractor_free(hdl);
	}
}

/* Every possible adaptation field length, valid or not, at the start and in the middle
 * of a section. Run under ASan or valgrind to catch reads past the packet. */
static void test_adaptation_lengths_stay_in_bounds(void)
{
	const uint16_t pid = 0x100;

	for (int pusi = 0; pusi <= 1; pusi++) {
		for (int length = 0; length <= 255; length++) {
			void *hdl;
			ltntstools_sectionextractor_alloc(&hdl, pid, 0xFC);

			int complete = 0, crcValid = 0;
			uint8_t pkt[188];

			/* Start a 1000 byte section, so that the next packet continues it. */
			memset(pkt, 0, sizeof(pkt));
			pkt[0] = 0x47;
			pkt[1] = 0x40 | ((pid >> 8) & 0x1f);
			pkt[2] = pid & 0xff;
			pkt[3] = 0x10;
			pkt[5] = 0xFC;
			pkt[6] = 0xB0 | (997 >> 8);
			pkt[7] = 997 & 0xff;
			if (!pusi)
				write_exact(hdl, pkt, &complete, &crcValid);

			memset(pkt + 4, 0xFC, sizeof(pkt) - 4); /* Looks like our table everywhere */
			pkt[1] = (pusi ? 0x40 : 0) | ((pid >> 8) & 0x1f);
			pkt[3] = 0x31;
			pkt[4] = length;
			if (pusi && 5 + length < 188)
				pkt[5 + length] = 0; /* pointer_field */

			ssize_t ret = write_exact(hdl, pkt, &complete, &crcValid);
			CHECK(ret <= 188 - 5 - length || ret <= 0);
			CHECK(complete == 0);

			ltntstools_sectionextractor_free(hdl);
		}
	}
}

/* -------- a new section starting while another is unfinished -------- */

/* Starts a section of totalBytes, valid if the rest of it arrives. Returns the whole section,
 * having put its first 183 bytes in pkt. */
static uint8_t *start_long_section(uint8_t *pkt, uint16_t pid, uint8_t tableId, int totalBytes)
{
	uint8_t *section = calloc(1, totalBytes);
	section[0] = tableId;
	section[1] = 0xB0 | (((totalBytes - 3) >> 8) & 0x0f);
	section[2] = (totalBytes - 3) & 0xff;
	for (int i = 3; i < totalBytes - 4; i++)
		section[i] = (uint8_t)(i * 5);
	uint32_t crc;
	ltntstools_getCRC32(section, totalBytes - 4, &crc);
	for (int i = 0; i < 4; i++)
		section[totalBytes - 4 + i] = (crc >> (24 - i * 8)) & 0xff;

	memset(pkt, 0xFF, 188);
	pkt[0] = 0x47;
	pkt[1] = 0x40 | ((pid >> 8) & 0x1f);
	pkt[2] = pid & 0xff;
	pkt[3] = 0x10;
	pkt[4] = 0;
	memcpy(&pkt[5], section, 183);
	return section;
}

static void test_lost_end_doesnt_swallow_later_sections(void)
{
	const uint16_t pid = 0x100;
	const int sizes[] = { 184, 400, 2000, 4096 };

	for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
		void *hdl;
		ltntstools_sectionextractor_alloc(&hdl, pid, 0xFC);

		uint8_t pkt[188];
		int complete = 0, crcValid = 0;
		free(start_long_section(pkt, pid, 0xFC, sizes[s]));
		write_exact(hdl, pkt, &complete, &crcValid);
		CHECK(complete == 0);

		/* The rest never arrives. Every section after it must. */
		for (int i = 0; i < 30; i++) {
			uint8_t payload[6] = { i, i, i, i, i, i }, out[4096];
			build_section_packet(pkt, pid, 0xFC, i, payload, sizeof(payload));
			write_exact(hdl, pkt, &complete, &crcValid);
			CHECK(complete == 1 && crcValid == 1);
			CHECK(ltntstools_sectionextractor_query(hdl, out, sizeof(out)) == section_total_len(sizeof(payload)));
			CHECK(memcmp(&out[3], payload, sizeof(payload)) == 0);
		}
		ltntstools_sectionextractor_free(hdl);
	}
}

/* The same, but the next section is for another table, which we don't want. */
static void test_lost_end_then_another_table(void)
{
	const uint16_t pid = 0x100;
	uint8_t payload[6] = { 'A', 'B', 'C', 'D', 'E', 'F' };
	void *hdl;
	ltntstools_sectionextractor_alloc(&hdl, pid, 0xFC);

	uint8_t pkt[188];
	int complete = 0, crcValid = 0;
	free(start_long_section(pkt, pid, 0xFC, 200));
	write_exact(hdl, pkt, &complete, &crcValid);
	build_section_packet(pkt, pid, 0x42, 1, payload, sizeof(payload));
	write_exact(hdl, pkt, &complete, &crcValid);
	CHECK(complete == 0);
	build_section_packet(pkt, pid, 0xFC, 2, payload, sizeof(payload));
	write_exact(hdl, pkt, &complete, &crcValid);
	CHECK(complete == 1 && crcValid == 1);
	ltntstools_sectionextractor_free(hdl);
}

/* A section can end in the packet that the next one starts in, before the byte that the
 * pointer field points to. */
static void test_end_shares_packet_with_next_start(void)
{
	const uint16_t pid = 0x100;
	const int totalBytes = 250, tail = 250 - 183;
	uint8_t payload[6] = { 'A', 'B', 'C', 'D', 'E', 'F' };

	/* missing: how many bytes short the tail is, because a packet was lost */
	for (int missing = 0; missing <= 1; missing++) {
		void *hdl;
		ltntstools_sectionextractor_alloc(&hdl, pid, 0xFC);

		uint8_t pkt[188], next[188], out[4096];
		int complete = 0, crcValid = 0;
		uint8_t *section = start_long_section(pkt, pid, 0xFC, totalBytes);
		write_exact(hdl, pkt, &complete, &crcValid);

		build_section_packet(next, pid, 0xFC, 1, payload, sizeof(payload));
		const int nextLen = section_total_len(sizeof(payload)), pointer = tail - missing;
		memset(&pkt[4], 0xFF, 184);
		pkt[4] = pointer;
		memcpy(&pkt[5], section + 183, pointer);
		memcpy(&pkt[5 + pointer], &next[5], nextLen);
		write_exact(hdl, pkt, &complete, &crcValid);
		CHECK(complete == 1 && crcValid == 1);

		int len = ltntstools_sectionextractor_query(hdl, out, sizeof(out));
		if (missing) {
			/* The first can't be completed, so we get the second. */
			CHECK(len == nextLen && memcmp(out, &next[5], nextLen) == 0);
		} else {
			CHECK(len == totalBytes && memcmp(out, section, totalBytes) == 0);
		}
		free(section);
		ltntstools_sectionextractor_free(hdl);
	}
}

/* Every pointer field, valid or not, at every stage of a section in progress. Run under
 * ASan or valgrind to catch reads past the packet. */
static void test_pointer_fields_stay_in_bounds(void)
{
	const uint16_t pid = 0x100;

	for (int totalBytes = 184; totalBytes <= 400; totalBytes += 3) {
		for (int pointer = 0; pointer <= 255; pointer++) {
			for (int adaptation = 0; adaptation <= 183; adaptation += 61) {
				void *hdl;
				ltntstools_sectionextractor_alloc(&hdl, pid, 0xFC);

				uint8_t pkt[188];
				int complete = 0, crcValid = 0;
				free(start_long_section(pkt, pid, 0xFC, totalBytes));
				write_exact(hdl, pkt, &complete, &crcValid);

				memset(&pkt[4], 0xFC, 184);
				int offset = 4;
				if (adaptation) {
					pkt[3] = 0x31;
					pkt[4] = adaptation - 1;
					offset += adaptation;
				}
				if (offset < 188)
					pkt[offset] = pointer;
				CHECK(write_exact(hdl, pkt, &complete, &crcValid) <= 188 - offset);
				ltntstools_sectionextractor_free(hdl);
			}
		}
	}
}

int main(void)
{
	test_alloc_free_basic();
	test_free_null_safe();

	test_single_packet_section_completes_with_valid_crc();
	test_query_before_complete_fails();
	test_query_content_and_reset();
	test_query_length_matches_actual_section();

	test_wrong_pid_ignored();
	test_wrong_table_id_ignored();
	test_bad_sync_byte_ignored();

	test_corrupted_payload_completes_but_crc_invalid();

	test_packet_with_adaptation_field_offset();

	test_section_spanning_two_packets();
	test_section_sizes();
	test_oversized_section_rejected();
	test_adaptation_lengths_stay_in_bounds();
	test_lost_end_doesnt_swallow_later_sections();
	test_lost_end_then_another_table();
	test_end_shares_packet_with_next_start();
	test_pointer_fields_stay_in_bounds();

	test_multiple_sections_with_query_between_each();
	test_write_without_query_between_calls_loses_section();
	test_crcvalid_not_clobbered_by_later_packet_in_same_batch();

	if (g_failures == 0) {
		printf("PASS: all sectionextractor tests passed\n");
		return 0;
	}

	fprintf(stderr, "FAIL: %d sectionextractor test(s) failed\n", g_failures);
	return 1;
}
