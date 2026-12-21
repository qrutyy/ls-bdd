// SPDX-License-Identifier: GPL-2.0-only

/*
 * Local-limbo cases from the EBR suite, with the shared hash-table fixture.
 * IBR does not wait a fixed number of epochs and a parked reader does not
 * prevent epoch advancement.
 */
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/jiffies.h>

#include "utils/kunit.h"
#include "utils/lock-free/ht_tests/lsv_kunit_ht.h"

static int ibr_test_create_table(struct lsv_ht_test_ctx *ctx, int cells)
{
	return lsv_ht_test_create_table_ops(ctx, 1024, cells, &g_lsv_ht_test_ops_norefs);
}

static unsigned int ibr_test_tid(struct lsv_ht_test_ctx *ctx, unsigned int worker)
{
	return lsv_shard_wq_worker_id(lsv_ht_test_worker(ctx, 0, worker));
}

static struct lsv_ht_test_job *
ibr_test_start(struct lsv_ht_test_ctx *ctx, unsigned int worker,
	       lsv_ht_test_job_fn_t fn, u64 key, unsigned int iterations)
{
	struct lsv_ht_test_job *job = lsv_ht_test_job_new(ctx->test);

	job->key = key;
	job->iterations = iterations;
	lsv_ht_test_job_start(ctx, job, 0, worker, fn);
	return job;
}

static void ibr_test_idle_fn(struct lsv_ht_test_job *job)
{
	unsigned int i;

	for (i = 0; i < job->iterations; i++)
		(void)lsv_ht_find_value(job->ctx->ht, job->key);
}

static void ibr_test_idle(struct lsv_ht_test_ctx *ctx, unsigned int worker, unsigned int ops)
{
	struct lsv_ht_test_job *job = ibr_test_start(ctx, worker, ibr_test_idle_fn,
						    LSV_HT_KEY_TAIL_SENTINEL, ops);

	KUNIT_ASSERT_TRUE(ctx->test, lsv_ht_test_job_wait(job));
}

static void LSV_KTEST(ibr_reclaim_alone)(struct kunit *test)
{
	struct lsv_ht_test_ctx *ctx = test->priv;
	bool is_new;

	KUNIT_ASSERT_EQ(test, ibr_test_create_table(ctx, 1), 0);
	KUNIT_ASSERT_NOT_NULL(test, lsv_ht_test_insert(ctx, 1, &is_new));
	KUNIT_ASSERT_TRUE(test, is_new);
	KUNIT_ASSERT_TRUE(test, lsv_ht_test_remove(ctx, 1));
	ibr_test_idle(ctx, 0, LSV_IBR_SCAN_OPS);
	KUNIT_EXPECT_EQ(test, ht_ibr_limbo_cnt(ctx->ht, ibr_test_tid(ctx, 0)), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->nodes_freed), 1);
}

static void LSV_KTEST(ibr_idle_participant_garbage)(struct kunit *test)
{
	struct lsv_ht_test_ctx *ctx = test->priv;
	unsigned int owner;
	bool is_new;

	if (ctx->worker_cnt < 2)
		kunit_skip(test, "needs two online CPUs");
	KUNIT_ASSERT_EQ(test, ibr_test_create_table(ctx, 1), 0);
	owner = ibr_test_tid(ctx, 0);
	KUNIT_ASSERT_NOT_NULL(test, lsv_ht_test_insert(ctx, 1, &is_new));
	KUNIT_ASSERT_TRUE(test, lsv_ht_test_remove(ctx, 1));
	KUNIT_ASSERT_EQ(test, ht_ibr_limbo_cnt(ctx->ht, owner), 1);

	ibr_test_idle(ctx, 1, LSV_IBR_SCAN_OPS);
	KUNIT_EXPECT_EQ(test, ht_ibr_limbo_cnt(ctx->ht, owner), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->nodes_freed), 0);
	KUNIT_EXPECT_FALSE(test, ht_kunit_reclaim_requests_pending(ctx->ht));
}

static void LSV_KTEST(ibr_out_of_cells)(struct kunit *test)
{
	struct lsv_ht_test_ctx *ctx = test->priv;
	struct lsv_ht_test_job *job;
	unsigned int owner;
	bool is_new;

	if (ctx->worker_cnt < 2)
		kunit_skip(test, "needs two online CPUs");
	KUNIT_ASSERT_EQ(test, ibr_test_create_table(ctx, 1), 0);
	owner = ibr_test_tid(ctx, 0);
	KUNIT_ASSERT_NOT_NULL(test, lsv_ht_test_insert(ctx, 1, &is_new));
	KUNIT_ASSERT_TRUE(test, lsv_ht_test_remove(ctx, 1));
	KUNIT_ASSERT_EQ(test, ht_ibr_limbo_cnt(ctx->ht, owner), 1);

	job = ibr_test_start(ctx, 1, lsv_ht_test_insert_fn, 2, 1);
	KUNIT_ASSERT_TRUE(test, lsv_ht_test_job_wait(job));
	KUNIT_EXPECT_NULL(test, job->value);

	/* This job runs on the owner behind the queued reclaim request. */
	ibr_test_idle(ctx, 0, 1);
	KUNIT_EXPECT_FALSE(test, ht_kunit_reclaim_requests_pending(ctx->ht));
	KUNIT_EXPECT_EQ(test, ht_ibr_limbo_cnt(ctx->ht, owner), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->nodes_freed), 1);

	job = ibr_test_start(ctx, 1, lsv_ht_test_insert_fn, 2, 1);
	KUNIT_ASSERT_TRUE(test, lsv_ht_test_job_wait(job));
	KUNIT_EXPECT_NOT_NULL(test, job->value);
	KUNIT_EXPECT_EQ(test, job->result, 1L);
}

static void LSV_KTEST(ibr_retire_only_after_unlink)(struct kunit *test)
{
	struct lsv_ht_test_ctx *ctx = test->priv;
	struct lsv_ht_test_job *remover;
	struct lsv_lf_list_node *head;
	bool is_new;

	if (ctx->worker_cnt < 2)
		kunit_skip(test, "needs two online CPUs");
	KUNIT_ASSERT_EQ(test, ibr_test_create_table(ctx, 1), 0);
	KUNIT_ASSERT_NOT_NULL(test, lsv_ht_test_insert(ctx, 1, &is_new));
	head = &ctx->ht->buckets[hash_64(1, ctx->ht->bucket_bits)].head;

	/* Stop worker 1 after the mark CAS, before it can unlink. */
	ctx->park_key = 1;
	atomic_set(&ctx->park_armed, 1);
	kunit_activate_static_stub(test, ht_ibr_cell_marked, lsv_ht_test_cell_reached_stub);
	remover = lsv_ht_test_job_new(test);
	remover->key = 1;
	remover->stub_visible = true;
	lsv_ht_test_job_start(ctx, remover, 0, 1, lsv_ht_test_remove_fn);
	KUNIT_ASSERT_TRUE(test, wait_for_completion_timeout(&ctx->parked,
					msecs_to_jiffies(LSV_HT_TEST_WAIT_MS)));
	KUNIT_EXPECT_PTR_EQ(test, lsv_ht_cell_next(head), ctx->held_cell);
	KUNIT_EXPECT_EQ(test, ht_ibr_limbo_cnt(ctx->ht, ibr_test_tid(ctx, 1)), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->nodes_freed), 0);

	/* Worker 0 helps, and only its limbo receives the unlinked cell. */
	KUNIT_EXPECT_NULL(test, lsv_ht_test_find(ctx, 1));
	KUNIT_EXPECT_PTR_EQ(test, lsv_ht_cell_next(head), &ctx->ht->tail);
	KUNIT_EXPECT_EQ(test, ht_ibr_limbo_cnt(ctx->ht, ibr_test_tid(ctx, 0)), 1);
	KUNIT_EXPECT_EQ(test, ht_ibr_limbo_cnt(ctx->ht, ibr_test_tid(ctx, 1)), 0);
	complete(&ctx->release);
	KUNIT_ASSERT_TRUE(test, lsv_ht_test_job_wait(remover));
	KUNIT_EXPECT_EQ(test, remover->result, 1L);
	ibr_test_idle(ctx, 0, LSV_IBR_SCAN_OPS);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->nodes_freed), 1);
}

static void LSV_KTEST(ibr_stalled_reader)(struct kunit *test)
{
	struct lsv_ht_test_ctx *ctx = test->priv;
	struct lsv_ht_test_job *reader;
	u64 keys[2], epoch;
	bool is_new;

	if (ctx->worker_cnt < 2)
		kunit_skip(test, "needs two online CPUs");
	KUNIT_ASSERT_EQ(test, ibr_test_create_table(ctx, 2), 0);
	lsv_ht_test_bucket_keys(ctx, keys, ARRAY_SIZE(keys));
	KUNIT_ASSERT_NOT_NULL(test, lsv_ht_test_insert(ctx, keys[0], &is_new));

	reader = lsv_ht_test_job_new(test);
	lsv_ht_test_park_lookup(ctx, reader, keys[0], keys[1]);
	epoch = lsv_ht_epoch(ctx->ht);
	ibr_test_idle(ctx, 0, LSV_IBR_EPOCH_ADVANCE);
	KUNIT_ASSERT_GT(test, lsv_ht_epoch(ctx->ht), epoch);

	/* The successor is born after the parked reader's reserved interval. */
	KUNIT_ASSERT_NOT_NULL(test, lsv_ht_test_insert(ctx, keys[1], &is_new));
	KUNIT_ASSERT_TRUE(test, lsv_ht_test_remove(ctx, keys[0]));
	KUNIT_ASSERT_TRUE(test, lsv_ht_test_remove(ctx, keys[1]));
	ibr_test_idle(ctx, 0, LSV_IBR_SCAN_OPS);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->nodes_freed), 1);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ctx->held_cell_freed));

	/* The detached predecessor now points at the reclaimed successor. */
	complete(&ctx->release);
	KUNIT_ASSERT_TRUE(test, lsv_ht_test_job_wait(reader));
	KUNIT_EXPECT_NULL(test, reader->value);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->touched_freed), 0);
	ibr_test_idle(ctx, 0, LSV_IBR_SCAN_OPS);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->nodes_freed), 2);
}

static struct kunit_case g_lsv_ht_ibr_cases[] = {
	LSV_KUNIT_CASE(ibr_reclaim_alone),
	LSV_KUNIT_CASE(ibr_idle_participant_garbage),
	LSV_KUNIT_CASE(ibr_out_of_cells),
	LSV_KUNIT_CASE(ibr_retire_only_after_unlink),
	LSV_KUNIT_CASE(ibr_stalled_reader),
	{}
};

static struct kunit_suite g_lsv_ht_ibr_suite = {
	.name = "lsv_ht_ibr_local",
	.init = lsv_ht_test_init,
	.exit = lsv_ht_test_exit,
	.test_cases = g_lsv_ht_ibr_cases,
};

kunit_test_suites(&g_lsv_ht_ibr_suite);
