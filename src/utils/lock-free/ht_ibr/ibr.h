/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef LSV_IBR_H
#define LSV_IBR_H

#include <linux/atomic.h>
#include <linux/cache.h>
#include <linux/hash.h>
#include <linux/stddef.h>
#include <linux/types.h>

#include "core/wq/wq.h"
#include "ht_ibr.h"
#include "atomic_ops.h"
#include "core/wq/shard_wq.h"


#define LSV_IBR_EPOCH_ADVANCE 100
/**
 * Defines the threshold of nodes
 * in limbo bags, which triggers
 * reclamation.
 */
#define LSV_IBR_RECLAMATION_FREQ 64


struct lsv_ibr_reservation {
    u64 lower;
    u64 upper;
} ____cacheline_aligned;


struct lsv_ibr_limbo {
    struct lsv_lf_list_node *limbo_head;
    u32 cnt;

    struct lsv_ibr_limbo_map *map;
    unsigned int tid;
    u32 ops_since_scan;
    atomic_t reclaim_queued;
    struct lsv_shard_wq_work reclaim_work;
};


struct lsv_ibr_state {
    atomic64_t epoch ____cacheline_aligned;
    u64 ops_after_advancement;

    unsigned int nr_threads;
    struct lsv_ibr_reservation *reservations;

    struct lsv_ibr_limbo *limbo_map;

	struct lsv_ht *ht;
	const struct lsv_lf_list_ops *ops;
	void *ctx;

    struct lsv_ibr_limbo_map *reclaim_map;
};


struct lsv_ibr_limbo_map {
    struct lsv_ibr_state *ibr;
    atomic_t reclaim_pending;
    struct lsv_ibr_limbo records[];
};


void lsv_ibr_start_op(struct lsv_ibr_state *ibr, int tid);
void lsv_ibr_end_op(struct lsv_ibr_state *ibr, int tid);

void lsv_ibr_retire(struct lsv_ibr_state *ibr, struct lsv_lf_list_node *node, int tid);

struct lsv_lf_list_node *lsv_ibr_read_tagged_ptr(struct lsv_ibr_state *ibr, struct lsv_lf_list_node **target, int tid);


struct lsv_ibr_state *lsv_ibr_alloc(const struct lsv_lf_list_ops *ops, void *ctx);
/* No operations may be active; queues with outstanding requests must run. */
void lsv_ibr_destroy(struct lsv_ibr_state *ibr);
int lsv_ibr_tid(const struct lsv_ibr_state *ibr);
u64 lsv_ibr_epoch(const struct lsv_ibr_state *ibr);
size_t lsv_ibr_mem_usage(const struct lsv_ibr_state *ibr);

/* Stamp each new node once, before publishing it. */
void lsv_ibr_birth(struct lsv_ibr_state *ibr, struct lsv_lf_list_node *node);
/* Synchronously reclaim the caller's limbo list after it ends its operation. */
u32 lsv_ibr_reclaim_local(struct lsv_ibr_state *ibr, int tid);
/* Ask other workers to scan their own limbo lists. */
void lsv_ibr_request_reclaim(struct lsv_ibr_state *ibr, int my_tid);

#define LSV_IBR_SCAN_OPS 64

#endif
