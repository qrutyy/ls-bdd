// SPDX-License-Identifier: GPL-2.0-only

#include <linux/completion.h>
#include <linux/jiffies.h>
#include <kunit/test.h>

#include "utils/lock-free/ht_tests/lsv_kunit_ht.h"

/* Park the shared stall scenario inside allocation, as the EBR adapter does. */
void lsv_ht_test_stall_participant(struct lsv_ht_test_ctx *ctx, struct lsv_ht_test_job *job,
				   u64 key)
{
	init_completion(&ctx->parked);
	init_completion(&ctx->release);
	atomic_set(&ctx->park_in_alloc, 1);
	job->key = key;
	lsv_ht_test_job_start(ctx, job, 0, 1, lsv_ht_test_insert_fn);
	KUNIT_ASSERT_TRUE(ctx->test,
			  wait_for_completion_timeout(&ctx->parked,
						      msecs_to_jiffies(LSV_HT_TEST_WAIT_MS)));
}

void lsv_ht_test_resume_participant(struct lsv_ht_test_ctx *ctx, struct lsv_ht_test_job *job)
{
	complete(&ctx->release);
	KUNIT_ASSERT_TRUE(ctx->test, lsv_ht_test_job_wait(job));
	KUNIT_ASSERT_TRUE(ctx->test, job->result);
}
