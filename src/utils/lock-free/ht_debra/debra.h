/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _LSV_DEBRA_H
#define _LSV_DEBRA_H

#include <linux/atomic.h>
#include <linux/cache.h>
#include <linux/hash.h>
#include <linux/stddef.h>
#include <linux/types.h>

#include "core/wq/wq.h"
#include "ht_debra.h"
#include "atomic_ops.h"

#define LSV_DEBRA_NR_EPOCHS 3

/* lsv_debra_global_rec::state: (observed epoch << 1) | ACTIVE */
#define LSV_DEBRA_ACTIVE	1ULL
#define lsv_debra_state_epoch(s)	((s) >> 1)
#define lsv_debra_state_active(s)	(!!((s) & LSV_DEBRA_ACTIVE))
#define lsv_debra_state_make(e)		(((u64)(e) << 1) | LSV_DEBRA_ACTIVE)

/**
 * How many times announcement of other thread must be checked
 * to view announcement of next thread
 */
 #define LSV_CHECKS_THRESHOLD 10

/**
 * How many scans have to be done to scan advance global epoch
 */
#define LSV_INCR_THRESHOLD 100

/*
 * Per-participant record that every participant reads when it tries to
 * advance the epoch, and that only its owner writes. A record takes a cache
 * line of its own: two sharing one would have each owner's entry invalidate
 * the other's line.
 */
struct lsv_debra_global_rec {
	u64 epoch;
} ____cacheline_aligned;

struct lsv_debra_limbo {
	struct lsv_lf_list_node *head;
	u32 cnt;
};

struct lsv_debra_local_rec {
	struct lsv_debra_limbo limbo[LSV_DEBRA_NR_EPOCHS];
	/* index of the bag being filled; rotate-and-reclaim moves it on */
	u32 cur_bag_nr;
	/* participants checked for the current epoch, may pass nr_threads */
	unsigned int next_to_check;
	/* cells in all three limbo lists */
	u32 cells_retired;
	/* leave_qstate calls since another announcement was read */
	u32 operations_since_check;
} ____cacheline_aligned;

/* The limbo bags of every participant. */
struct lsv_debra_limbo_state {
	DECLARE_FLEX_ARRAY(struct lsv_debra_local_rec, rec);
};

struct lsv_debra_state {
	/* the global epoch: written rarely, read by every operation */
	atomic64_t epoch ____cacheline_aligned;

	unsigned int nr_threads;
	struct lsv_debra_global_rec *global;

	struct lsv_debra_limbo_state *limbo_map;

	/* the table this state reclaims for */
	struct lsv_ht *ht;
	const struct lsv_lf_list_ops *ops;
	void *ctx;
};

static inline struct lsv_lf_list *ht_bucket(const struct lsv_ht *ht, u64 key)
{
	return &ht->buckets[hash_64(key, ht->bucket_bits)];
}

/**
 * Internals needed for the reclamation based on DEBRA scheme
 */

void lsv_debra_leave_qstate(struct lsv_debra_state *debra, int tid);
void lsv_debra_enter_qstate(struct lsv_debra_state *debra, int tid);

void lsv_debra_retire_range(struct lsv_debra_state *debra, int tid,
		       struct lsv_lf_list_node *first, struct lsv_lf_list_node *last);

struct lsv_debra_state *lsv_debra_alloc(struct lsv_ht *ht);
void lsv_debra_destroy(struct lsv_debra_state *debra);
int lsv_debra_tid(const struct lsv_ht *ht);
u64 lsv_debra_epoch(const struct lsv_debra_state *debra);
size_t lsv_debra_mem_usage(const struct lsv_debra_state *debra);

#if IS_ENABLED(CONFIG_KUNIT)
void ht_kunit_cell_reached(struct lsv_lf_list_node *cell);
bool ht_debra_is_active(const struct lsv_ht *ht, unsigned int tid);
u32 ht_debra_limbo_cnt(const struct lsv_ht *ht, unsigned int tid);
u32 ht_debra_limbo_total(const struct lsv_ht *ht);
#else
static inline void ht_kunit_cell_reached(struct lsv_lf_list_node *cell) { }
#endif

#endif
