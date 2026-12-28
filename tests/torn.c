/* Dhara - NAND flash management layer
 * Copyright (C) 2026 Chung-Wei Lan
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <stdlib.h>
#include <stdio.h>
#include <assert.h>
#include "dhara/map.h"
#include "util.h"
#include "sim.h"

#define NUM_SECTORS		60
#define NUM_COLD		3
#define NUM_REWRITES		5000
#define GC_RATIO		4

static uint8_t page_buf[1 << 9];
static struct dhara_map map;
static int seeds[NUM_SECTORS];
static int log2_ppc;

static void start(void)
{
	assert(sizeof(page_buf) == 1 << sim_nand.log2_page_size);
	dhara_map_init(&map, &sim_nand, page_buf, GC_RATIO);
	assert(log2_ppc <= map.journal.log2_ppc);
	map.journal.log2_ppc = log2_ppc;
	dhara_map_resume(&map, NULL);
}

static int mt_write(dhara_sector_t s, int seed, dhara_error_t *err)
{
	uint8_t buf[sizeof(page_buf)];

	seq_gen(seed, buf, sizeof(buf));
	return dhara_map_write(&map, s, buf, err);
}

static void must_write(dhara_sector_t s, int seed)
{
	dhara_error_t err;

	if (mt_write(s, seed, &err) < 0)
		dabort("map_write", err);
	seeds[s] = seed;
}

static void must_sync(void)
{
	dhara_error_t err;

	if (dhara_map_sync(&map, &err) < 0)
		dabort("map_sync", err);
}

static void must_read(dhara_sector_t s)
{
	uint8_t buf[sizeof(page_buf)];
	dhara_error_t err;

	if (dhara_map_read(&map, s, buf, &err) < 0)
		dabort("map_read", err);
	seq_assert(seeds[s], buf, sizeof(buf));
}

/* Write all sectors but the last few, and stop at the start of the
 * second checkpoint group in a block. (A block which has nothing but a
 * bad first group is erased again.)
 */
static void fill(void)
{
	const int group = 1 << log2_ppc;
	const int block = 1 << sim_nand.log2_ppb;
	int i;

	for (i = 0; i < NUM_SECTORS - NUM_COLD; i++)
		must_write(i, i);
	must_sync();

	for (i = 0; (map.journal.head & (block - 1)) != group; i++) {
		int j;

		for (j = 0; j < group - 1; j++)
			must_write(j, 100 + i * group + j);
	}

	assert(dhara_journal_is_clean(&map.journal));
}

/* The power fails while a checkpoint is being programmed, and again at
 * each of the others up to the end of the block
 */
static void test_torn_checkpoint(void)
{
	const int group = 1 << log2_ppc;
	const int block = 1 << sim_nand.log2_ppb;
	dhara_error_t err;
	int i;

	printf("Torn checkpoint, %d groups in a block...\n", block / group);
	sim_reset();
	start();
	fill();

	while (map.journal.head & (block - 1)) {
		const dhara_page_t head = map.journal.head;

		for (i = 0; i < group - 1; i++)
			if (mt_write(i, 200 + i, &err) < 0)
				dabort("map_write", err);
		assert(map.journal.head != head);
		sim_set_unreadable(head + group - 1);

		printf("  back to the checkpoint before it\n");
		start();
		for (i = 0; i < NUM_SECTORS - NUM_COLD; i++)
			must_read(i);
	}

	printf("  and on\n");
	for (i = 0; i < NUM_REWRITES; i++)
		must_write(i % NUM_SECTORS, 1000 + i);
	must_sync();
	start();
	for (i = 0; i < NUM_SECTORS; i++)
		must_read(i);
}

/* A checkpoint was good, and its group is in use. Then it goes bad. The
 * data can't be saved, but nobody must get other data for them.
 */
static void test_lost_checkpoint(void)
{
	const int group = 1 << log2_ppc;
	dhara_page_t head;
	dhara_error_t err;
	int i;

	printf("Lost checkpoint...\n");
	sim_reset();
	start();
	fill();

	head = map.journal.head;
	for (i = NUM_SECTORS - NUM_COLD; i < NUM_SECTORS; i++)
		must_write(i, i);
	assert(NUM_COLD == group - 1 && map.journal.head != head);

	for (i = 0; i < NUM_SECTORS - NUM_COLD; i++)
		must_write(i, 300 + i);
	must_sync();
	sim_set_unreadable(head + group - 1);

	for (i = 0; i < NUM_REWRITES; i++)
		if (mt_write(i % (NUM_SECTORS - NUM_COLD), 1000 + i, &err) < 0)
			break;
	printf("  %d more writes\n", i);
	assert(i == NUM_REWRITES || err == DHARA_E_ECC);

	for (i = NUM_SECTORS - NUM_COLD; i < NUM_SECTORS; i++) {
		uint8_t buf[sizeof(page_buf)];

		if (dhara_map_read(&map, i, buf, &err) < 0)
			assert(err == DHARA_E_ECC);
		else
			seq_assert(seeds[i], buf, sizeof(buf));
	}
}

/* No checkpoint can be read any more. The error must come after a few
 * reads, and not after a look at the whole journal.
 */
static void test_no_checkpoints(void)
{
	const int block = 1 << sim_nand.log2_ppb;
	dhara_page_t p;
	dhara_error_t err;
	int before;
	int ret;

	printf("No checkpoints...\n");
	sim_reset();
	start();
	fill();

	for (p = 0; p < sim_nand.num_blocks << sim_nand.log2_ppb; p++)
		sim_set_unreadable(p);

	before = sim_num_reads();
	ret = dhara_map_gc(&map, &err);
	printf("  %d reads\n", sim_num_reads() - before);
	assert(ret < 0 && err == DHARA_E_ECC);
	assert(sim_num_reads() - before <= block);
}

int main(void)
{
	/* This is what dhara chooses for pages of this size */
	log2_ppc = 2;
	test_torn_checkpoint();
	test_lost_checkpoint();
	test_no_checkpoints();

	/* Smaller groups, so that a block has more of them */
	log2_ppc = 1;
	test_torn_checkpoint();
	return 0;
}
