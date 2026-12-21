/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _LSV_HT_IBR_H
#define _LSV_HT_IBR_H

#include <linux/atomic.h>
#include <linux/limits.h>
#include <linux/types.h>

#include "ht_utils.h"


struct lsv_ht;
struct lsv_lf_list;

struct lsv_lf_list_node {
	/* low bit: deleted (Harris) */
	struct lsv_lf_list_node *next;
	/* limbo list link, see ebr_local.c and ebr_global.c */
	struct lsv_lf_list_node *removed_link;
	/* set once when the cell is created, never changed */
	u64 key;
    u64 birth_epoch;
    u64 retire_epoch;
	void *value;
};

struct lsv_lf_list_ops {
	void (*node_dealloc)(struct lsv_lf_list_node *node, void *ctx);
	struct lsv_lf_list_node *(*node_alloc)(u64 key, void *ctx);
	struct lsv_lf_list_node *(*node_copy)(struct lsv_lf_list_node *src, void *ctx);
	bool (*value_get)(struct lsv_lf_list_node *node, void *ctx);
	bool (*value_is_dead)(struct lsv_lf_list_node *node, void *ctx);
	void (*value_put_new)(struct lsv_lf_list_node *node, void *ctx);
};

struct lsv_lf_list {
	struct lsv_lf_list_node head;
};

struct lsv_ibr_state;

struct lsv_ht {
	struct lsv_lf_list *buckets;
	struct lsv_lf_list_node tail;
	const struct lsv_lf_list_ops *ops;
	void *ctx;
	struct lsv_ibr_state *ibr;
	u64 bucket_cnt;
	u64 bucket_bits;
	atomic64_t entry_cnt;
	u64 max_entry_cnt;
};

/* For walks after the table is quiescent, not concurrent traversal. */
static inline struct lsv_lf_list_node *lsv_ht_cell_next(const struct lsv_lf_list_node *cell)
{
	return lsv_ht_strip_mark(READ_ONCE(cell->next));
}

static inline u64 lsv_ht_entry_cnt(const struct lsv_ht *ht)
{
	return atomic64_read(&ht->entry_cnt);
}

static inline bool lsv_ht_is_full(const struct lsv_ht *ht)
{
	return lsv_ht_entry_cnt(ht) >= ht->max_entry_cnt;
}

u64 lsv_ht_epoch(const struct lsv_ht *ht);

#endif
