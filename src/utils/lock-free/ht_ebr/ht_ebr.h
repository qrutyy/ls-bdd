/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _LSV_HT_EBR_H
#define _LSV_HT_EBR_H

#include <linux/atomic.h>
#include <linux/limits.h>
#include <linux/types.h>

#include "ht_utils.h"

/*
 * Concurrent hash index: every bucket is a Harris non-blocking sorted list,
 * and list cells are reclaimed with epoch-based reclamation (K. Fraser,
 * "Practical lock-freedom", 2004, section 5.2.3; [EBR] below, see ebr.h).
 *
 * Link to the thesis: https://www.cl.cam.ac.uk/techreports/UCAM-CL-TR-579.pdf
 *
 * Two back-ends keep the limbo lists, picked at build time (see ebr.h and
 * docs/ebr.md): ht=ebr gives every participant its own, ht=ebr+ shares
 * three of them among all participants. The table is the same.
 *
 * The interface is the one of the DtA table (ht_dta/ht_dta.h), so that either
 * can back the index; the build picks one, see src/Kbuild. What differs:
 *
 *   - Reclamation blocks on a stalled participant: a worker that is preempted
 *     or sleeps inside a table operation keeps every cell retired from then on
 *     out of reach until it returns. node_copy() is never called: there is no
 *     recovery to copy cells for.
 *   - A cell is smaller: no timestamps.
 *
 * Participants are lsv_shard_wq workers, the worker id being the participant id
 * (lsv_shard_wq_worker_id()). Every lsv_ht_* operation must run on a worker created
 * before the table; any other caller fails the operation. Callbacks in
 * lsv_lf_list_ops must not call back into the same table.
 *
 * Lifetimes: a cell is a pure list element that owns neither its key nor its
 * value. A value must outlive every cell that points at it, and a cell must
 * never be used after the call that found it has returned.
 */

struct lsv_ht;
struct lsv_lf_list;

struct lsv_lf_list_node {
	/* low bit: deleted (Harris) */
	struct lsv_lf_list_node *next;
	/* limbo list link, see ebr_local.c and ebr_global.c */
	struct lsv_lf_list_node *removed_link;
	/* set once when the cell is created, never changed */
	u64 key;
	void *value;
};

typedef struct lsv_lf_list_node *(*lsv_lf_list_node_alloc_op_t)(u64 key, void *ctx);
typedef struct lsv_lf_list_node *(*lsv_lf_list_node_copy_op_t)(struct lsv_lf_list_node *src,
							       void *ctx);
typedef void (*lsv_lf_list_node_dealloc_op_t)(struct lsv_lf_list_node *node, void *ctx);
typedef bool (*lsv_lf_list_value_get_op_t)(struct lsv_lf_list_node *node, void *ctx);
typedef bool (*lsv_lf_list_value_is_dead_op_t)(struct lsv_lf_list_node *node, void *ctx);
typedef void (*lsv_lf_list_value_put_new_op_t)(struct lsv_lf_list_node *node, void *ctx);

struct lsv_lf_list_ops {
	/*
	 * A cell for a new value. Never called with a reserved key: the
	 * sentinels are part of the table and never come from here.
	 *
	 * Retired cells wait in limbo until two epochs have passed. A
	 * participant turned away here advances the epoch as far as it can and
	 * frees what that lets it free: with ht=ebr its own limbo lists only,
	 * and it also asks every other participant with cells in limbo to do
	 * the same, on its own worker; with ht=ebr+ the shared lists, whoever
	 * retired the cells. A bounded pool must carry the entries and the
	 * cells retired during the last two epochs, plus whatever a stalled
	 * participant keeps from reclamation.
	 */
	lsv_lf_list_node_alloc_op_t node_alloc;
	/* Unused by this table: kept so that both tables take the same ops. */
	lsv_lf_list_node_copy_op_t node_copy;
	/*
	 * Gives back a cell; the value is not its to release. A cell of
	 * node_alloc() that an insertion gives back unpublished had its value
	 * made with an initial reference for the caller that never gets it:
	 * with value_put_new, the table drops that reference first.
	 */
	lsv_lf_list_node_dealloc_op_t node_dealloc;
	/*
	 * The value's references: all three, or none when values are not
	 * refcounted. value_get() takes one unless none is left, and a value
	 * that has run out never gets one back; value_is_dead() tells that it
	 * has run out. value_put_new() drops the initial reference of a value
	 * nobody else has seen, the last one it has.
	 */
	lsv_lf_list_value_get_op_t value_get;
	lsv_lf_list_value_is_dead_op_t value_is_dead;
	lsv_lf_list_value_put_new_op_t value_put_new;
};

/*
 * A bucket is its head sentinel and nothing else: the table keeps everything
 * the buckets have in common, the tail sentinel included.
 */
struct lsv_lf_list {
	struct lsv_lf_list_node head;
};

struct lsv_ebr_state;

struct lsv_ht {
	/* |bucket_cnt| buckets */
	struct lsv_lf_list *buckets;
	/* where every bucket ends; never linked behind or marked */
	struct lsv_lf_list_node tail;

	const struct lsv_lf_list_ops *ops;
	void *ctx;

	struct lsv_ebr_state *ebr;

	u64 bucket_cnt;
	u64 bucket_bits;

	atomic64_t entry_cnt;
	u64 max_entry_cnt;
};

/*
 * The cell linked after |cell|, deleted tag stripped. For walking a table no
 * operation runs on any more, such as right before lsv_ht_free().
 */
static inline struct lsv_lf_list_node *lsv_ht_cell_next(const struct lsv_lf_list_node *cell)
{
	return (struct lsv_lf_list_node *)((uintptr_t)READ_ONCE(cell->next) & ~0x1UL);
}

static inline u64 lsv_ht_entry_cnt(const struct lsv_ht *ht)
{
	return atomic64_read(&ht->entry_cnt);
}

static inline bool lsv_ht_is_full(const struct lsv_ht *ht)
{
	return lsv_ht_entry_cnt(ht) >= ht->max_entry_cnt;
}

/* The global epoch, a diagnostic: how far reclamation has got. */
u64 lsv_ht_epoch(const struct lsv_ht *ht);

#endif /* _LSV_HT_EBR_H */
