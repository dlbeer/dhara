/* Dhara - NAND flash management layer
 * Copyright (C) 2013 Daniel Beer <dlbeer@gmail.com>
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

#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include <string.h>
#include "dhara/journal.h"
#include "sim.h"
#include "util.h"
#include "jtutil.h"

static void suspend_resume(struct dhara_journal *j)
{
	const dhara_page_t old_root = dhara_journal_root(j);
	const dhara_page_t old_tail = j->tail;
	const dhara_page_t old_head = j->head;
	dhara_error_t err;

	dhara_journal_clear(j);
	assert(dhara_journal_root(j) == DHARA_PAGE_NONE);

	if (dhara_journal_resume(j, &err) < 0)
		dabort("resume", err);

	assert(old_root == dhara_journal_root(j));
	assert(old_tail == j->tail);
	assert(old_head == j->head);
}

static void dump_info(struct dhara_journal *j)
{
	printf("    log2_ppc   = %d\n", j->log2_ppc);
	printf("    size       = %d\n", dhara_journal_size(j));
	printf("    capacity   = %d\n", dhara_journal_capacity(j));
	printf("    bb_current = %d\n", j->bb_current);
	printf("    bb_last    = %d\n", j->bb_last);
}

int main(void)
{
	struct dhara_journal journal;
	const size_t page_size = 1 << sim_nand.log2_page_size;
	uint8_t page_buf[page_size];
	int rep;

	sim_reset();
	sim_inject_bad(20);

	printf("Journal init\n");
	dhara_journal_init(&journal, &sim_nand, page_buf);
	dhara_journal_resume(&journal, NULL);
	dump_info(&journal);
	printf("\n");

	printf("Enqueue/dequeue, 100 pages x20\n");
	for (rep = 0; rep < 20; rep++) {
		int count;

		count = jt_enqueue_sequence(&journal, 0, 100);
		assert(count == 100);

		printf("    size     = %d -> ", dhara_journal_size(&journal));
		jt_dequeue_sequence(&journal, 0, count);
		printf("%d\n", dhara_journal_size(&journal));
	}
	printf("\n");

	printf("Journal stats:\n");
	dump_info(&journal);
	printf("\n");

	printf("Enqueue/dequeue, ~100 pages x20 (resume)\n");
	for (rep = 0; rep < 20; rep++) {
		uint8_t *cookie = dhara_journal_cookie(&journal);
		int count;

		cookie[0] = rep;
		count = jt_enqueue_sequence(&journal, 0, 100);
		assert(count == 100);

		while (!dhara_journal_is_clean(&journal)) {
			const int c = jt_enqueue_sequence(&journal,
				count++, 1);

			assert(c == 1);
		}

		printf("    size     = %d -> ", dhara_journal_size(&journal));
		suspend_resume(&journal);
		jt_dequeue_sequence(&journal, 0, count);
		printf("%d\n", dhara_journal_size(&journal));

		assert(cookie[0] == rep);
	}
	printf("\n");

	printf("Journal stats:\n");
	dump_info(&journal);
	printf("\n");

	sim_dump();

	printf("Resume at block boundary with log2_ppc = 1\n");
	{
		const dhara_page_t chip_pages =
			sim_nand.num_blocks << sim_nand.log2_ppb;
		const dhara_page_t ppb = 1 << sim_nand.log2_ppb;
		int checked_mid = 0;
		int checked_wrap = 0;
		int step = 0;

		sim_reset();
		dhara_journal_init(&journal, &sim_nand, page_buf);
		journal.log2_ppc = 1;
		dhara_journal_resume(&journal, NULL);

		while (!(checked_mid && checked_wrap) &&
		       step < (int)chip_pages * 2) {
			uint8_t data[1 << 9];
			dhara_error_t err;

			if (step > 0)
				dhara_journal_dequeue(&journal);
			memset(data, step & 0xff, sizeof(data));
			if (dhara_journal_enqueue(&journal, data, NULL, &err) < 0)
				dabort("enqueue", err);
			step++;

			/* Check after a full wrap so the next block holds old data */
			if (journal.epoch >= 1 && (journal.head & (ppb - 1)) == 0) {
				if (journal.head == 0 && !checked_wrap) {
					const uint8_t old_epoch = journal.epoch;
					suspend_resume(&journal);
					assert(journal.epoch == old_epoch);
					checked_wrap = 1;
				} else if (journal.head != 0 && !checked_mid) {
					const uint8_t old_epoch = journal.epoch;
					suspend_resume(&journal);
					assert(journal.epoch == old_epoch);
					checked_mid = 1;
				}
			}
		}

		assert(checked_mid && checked_wrap);

		/* Also verify tail in next block is not dropped on resume */
		sim_reset();
		dhara_journal_init(&journal, &sim_nand, page_buf);
		journal.log2_ppc = 1;
		dhara_journal_resume(&journal, NULL);
		for (step = 0; journal.epoch == 0; step++) {
			uint8_t data[1 << 9];
			dhara_error_t err;

			if (journal.tail < ppb && journal.head >= ppb)
				dhara_journal_dequeue(&journal);
			memset(data, step & 0xff, sizeof(data));
			if (dhara_journal_enqueue(&journal, data, NULL, &err) < 0)
				dabort("enqueue", err);
		}
		assert(journal.head == 0 && journal.tail == ppb);
		suspend_resume(&journal);
		assert(journal.epoch == 1);
	}

	return 0;
}
