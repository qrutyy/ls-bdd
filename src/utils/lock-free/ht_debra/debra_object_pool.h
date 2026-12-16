/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _LSV_DEBRA_OBJECT_POOL_H
#define _LSV_DEBRA_OBJECT_POOL_H

#include <linux/atomic.h>
#include <linux/cache.h>
#include <linux/hash.h>
#include <linux/stddef.h>
#include <linux/types.h>

#include "ht_debra_pool.h"
#include "atomic_ops.h"

#define LSV_DEBRA_NR_EPOCHS 3
#define LSV_DEBRA_ACTIVE	1ULL
#define lsv_debra_state_epoch(s)	((s) >> 1)
#define lsv_debra_state_active(s)	(!!((s) & LSV_DEBRA_ACTIVE))
#define lsv_debra_state_make(e)		(((u64)(e) << 1) | LSV_DEBRA_ACTIVE)

#define LSV_CHECKS_THRESHOLD 10
#define LSV_INCR_THRESHOLD 100

struct lsv_object_pool;
struct lsv_memory_pool;
struct lsv_block;
struct lsv_block_bag;


/**
 * Limits the amount of records in one block
 */
#define LSV_BLOCK_SIZE 256

/**
 * Limits the number of blocks in a thread's own block bag.
 * When thread's block bag reached this, full blocks are moved
 * to a shared block bag
 */
#define LSV_BLOCKS_IN_LOCAL_BAG 16


/**
 * Limits the number of blocks in a shared block bag.
 */
#define LSV_BLOCKS_IN_SHARED_BAG 16

/**
 * Node of a blockbag and limbo lists of workers
 */
struct lsv_block {
	struct lsv_block *next;
	struct lsv_lf_list_node *block[LSV_BLOCK_SIZE];
};


/**
 * The block bag itself: provides a link to a first head block, counter since
 * head block can be not full, and a link to a tail. Tail is needed to ensure
 * that operations on block bags are done in a constant time
 */
struct lsv_block_bag {
	u64 records_in_head;
	/**
	 * full_blocks is lenght of list not counting head for every block bag but
	 * for bags of block pool it is just a length
	 */
	atomic64_t full_blocks;
	struct lsv_block *head;
	struct lsv_block *tail;
};


/**
 * Object pool, which consists of shared block bag, worker's bags
 */
struct lsv_object_pool {
	struct lsv_block *shared[LSV_BLOCKS_IN_SHARED_BAG];
	struct lsv_block_bag local_block_bag[];
};

/**
 * Record allocator, which either retrieves a block to get record from
 * and returns its address or allocates a new record if no block was found
 */
struct lsv_lf_list_node *lsv_allocate_record(struct lsv_memory_pool *pool, int tid);


#define LSV_BLOCK_POOL_SIZE


struct lsv_local_block_pool {
	struct lsv_block_bag empty_blocks;
	struct lsv_block_bag blocks_with_records;
};


/**
 * Block pool, which is intended to reduce number of block allocations.
 * Consists of a number of blocks (less than LSV_BLOCK_POOL_SIZE), allocated
 * for each process.
 */
struct lsv_global_block_pool {
	DECLARE_FLEX_ARRAY(struct lsv_local_block_pool, pools);
};


void lsv_block_free(struct lsv_global_block_pool *pool, struct lsv_block *block, int tid);
struct lsv_block *lsv_block_alloc_empty(struct lsv_global_block_pool *block_pool, int tid);
struct lsv_block *lsv_block_alloc_with_records(struct lsv_global_block_pool *block_pool, int tid);


struct lsv_memory_pool {
	struct lsv_object_pool *object_pool;
	struct lsv_global_block_pool *block_pool;
};


struct lsv_debra_global_rec {
	u64 epoch;
} ____cacheline_aligned;

struct lsv_debra_local_rec {
	struct lsv_block_bag limbo[LSV_DEBRA_NR_EPOCHS];
	u32 cur_bag_nr;
	unsigned int next_to_check;
	u32 cells_retired;
	u32 operations_since_check;
} ____cacheline_aligned;

struct lsv_debra_limbo_state {
	DECLARE_FLEX_ARRAY(struct lsv_debra_local_rec, rec);
};

struct lsv_debra_state {
	atomic64_t epoch ____cacheline_aligned;
	unsigned int nr_threads;
	struct lsv_debra_global_rec *global;
	struct lsv_debra_limbo_state *limbo_map;
	struct lsv_memory_pool *pool;

	struct lsv_ht *ht;
	const struct lsv_lf_list_ops *ops;
	void *ctx;
};


/**
 * Procedure of adding a record to a limbo list, implemented as a block bag
 */
bool lsv_move_to_limbo(struct lsv_global_block_pool *block_pool, struct lsv_block_bag *limbo,
					   struct lsv_lf_list_node *record, int tid);


/**
 * Procedure of moving full blocks of block bag into another block bag.
 * Intended for moving blocks from limbo to it's own block bag in object
 * pool
 */
void lsv_add_to_block_bag(struct lsv_block_bag *dest, struct lsv_block_bag *src);


/**
 * Prcoedure of moving full blocks from a block bag to a shared block bag
 * of object pool
 */
void lsv_move_blocks_to_shared_pool(struct lsv_object_pool *pool, struct lsv_block_bag *src);

static inline struct lsv_lf_list *ht_bucket(const struct lsv_ht *ht, u64 key)
{
	return &ht->buckets[hash_64(key, ht->bucket_bits)];
}

void lsv_debra_leave_qstate(struct lsv_debra_state *debra, int tid);
void lsv_debra_enter_qstate(struct lsv_debra_state *debra, int tid);
void lsv_debra_retire_range(struct lsv_debra_state *debra, int tid,
				struct lsv_lf_list_node *first, struct lsv_lf_list_node *last);

struct lsv_debra_state *lsv_debra_alloc(struct lsv_ht *ht);
void lsv_debra_destroy(struct lsv_debra_state *debra);
int lsv_debra_tid(const struct lsv_ht *ht);
u64 lsv_debra_epoch(const struct lsv_debra_state *debra);
size_t lsv_debra_mem_usage(const struct lsv_debra_state *debra);
u64 lsv_debra_blocks_in_local(const struct lsv_debra_state *debra, unsigned int tid);
u64 lsv_debra_blocks_in_shared(const struct lsv_debra_state *debra);
bool lsv_debra_is_idle(const struct lsv_debra_state *debra, unsigned int tid);
u64 lsv_debra_nr_threads(const struct lsv_debra_state *debra);
bool lsv_debra_epoch_is_active(const struct lsv_debra_state *debra, unsigned int tid);

#if IS_ENABLED(CONFIG_KUNIT)
void ht_kunit_cell_reached(struct lsv_lf_list_node *cell);
bool ht_debra_is_active(const struct lsv_ht *ht, unsigned int tid);
u32 ht_debra_limbo_cnt(const struct lsv_ht *ht, unsigned int tid);
u32 ht_debra_limbo_total(const struct lsv_ht *ht);
#else
static inline void ht_kunit_cell_reached(struct lsv_lf_list_node *cell) { }
#endif

#endif
