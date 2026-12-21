// SPDX-License-Identifier: GPL-2.0-only

#include <linux/atomic.h>
#include <linux/minmax.h>
#include <linux/overflow.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <kunit/static_stub.h>
#include <linux/limits.h>
#include <linux/sched.h>

#include "core/wq/shard_wq.h"
#include "ibr.h"


static void lsv_ibr_reclaim(struct lsv_ibr_state *ibr, int tid);


/**
 * Called whenever worker starts operating on a data structure.
 * Is needed to fetch current global epoch and initialize reservation,
 * Tries to increment global epoch once in LSV_IBR_EPOCH_ADVANCE operations.
 */
void lsv_ibr_start_op(struct lsv_ibr_state *ibr, int tid)
{
	u64 global_epoch = atomic64_read(&ibr->epoch);
	u64 ops = READ_ONCE(ibr->ops_after_advancement);

	if (ops >= LSV_IBR_EPOCH_ADVANCE) {
		if (try_cmpxchg(&ibr->ops_after_advancement, &ops, 0)) {
			global_epoch = atomic64_inc_return(&ibr->epoch);
		}
	}

	WRITE_ONCE(ibr->reservations[tid].lower, global_epoch);
	WRITE_ONCE(ibr->reservations[tid].upper, global_epoch);

	/**
	 * No need for barrier since the pointers are grabbed through read procedure,
	 * not right after announcement itself.
	 */
}


/**
 * Invoked on the leave of critical region
 */
void lsv_ibr_end_op(struct lsv_ibr_state *ibr, int tid)
{
	/**
	 * Barrier is to announce worker quiescent and leave
	 */
	smp_mb();

	WRITE_ONCE(ibr->reservations[tid].lower, U64_MAX);
	WRITE_ONCE(ibr->reservations[tid].upper, U64_MAX);
}


/**
 * Put a physically unlinked node on the unlinking workers limbo list.
 */
void lsv_ibr_retire(struct lsv_ibr_state *ibr, struct lsv_lf_list_node *node, int tid)
{
	struct lsv_ibr_limbo *loc_limbo = &ibr->limbo_map[tid];

	node->retire_epoch = atomic64_read(&ibr->epoch);
	node->removed_link = loc_limbo->limbo_head;
	loc_limbo->limbo_head = node;
	loc_limbo->cnt++;
	if (loc_limbo->cnt >= LSV_IBR_RECLAMATION_FREQ)
		lsv_ibr_reclaim(ibr, tid);
}


static bool ibr_node_is_reserved(struct lsv_ibr_state *ibr,
								 const struct lsv_lf_list_node *node)
{
	for (int i = 0; i < ibr->nr_threads; i++) {
		struct lsv_ibr_reservation *res = &ibr->reservations[i];
		u64 lower = smp_load_acquire(&res->lower);

		if (lower == U64_MAX || lower > node->retire_epoch)
			continue;
		if (smp_load_acquire(&res->upper) >= node->birth_epoch)
			return true;
	}

	return false;
}


static void lsv_ibr_reclaim(struct lsv_ibr_state *ibr, int tid)
{
	struct lsv_ibr_limbo *limbo = &ibr->limbo_map[tid];
	struct lsv_lf_list_node **link = &limbo->limbo_head;
	struct lsv_lf_list_node *node;

	/* Order the owner's unlinks before the reservation scan. */
	smp_mb();

	while ((node = *link) != NULL) {
		if (ibr_node_is_reserved(ibr, node)) {
			link = &node->removed_link;
			continue;
		}

		*link = node->removed_link;
		limbo->cnt--;
		ibr->ops->node_dealloc(node, ibr->ctx);
	}
}


/**
 * The point of function is to adjust upper endpoint of reservation.
 * Once node is reserved, the pointer to it is returned.
 */
struct lsv_lf_list_node *lsv_ibr_read_tagged_ptr(struct lsv_ibr_state *ibr, struct lsv_lf_list_node **target_addr, int tid)
{
	struct lsv_lf_list_node *target = *target_addr;
	struct lsv_ibr_reservation *worker_res = &ibr->reservations[tid];
	for (;;) {
		u64 upper = READ_ONCE(worker_res->upper);
		u64 epoch;

		/**
		 * Barrier so updated reservation is published before load.
		 */
		smp_mb();
		target = smp_load_acquire(target_addr);
		epoch = atomic64_read(&ibr->epoch);

		if (upper == epoch)
			return target;

		WRITE_ONCE(worker_res->upper, epoch);
	}
}


void lsv_ibr_birth(struct lsv_ibr_state *ibr, struct lsv_lf_list_node *node)
{
	node->birth_epoch = atomic64_read(&ibr->epoch);
}


u32 lsv_ibr_reclaim_local(struct lsv_ibr_state *ibr, int tid)
{
	struct lsv_ibr_limbo *limbo = &ibr->limbo_map[tid];
	u32 before = limbo->cnt;

	if (before)
		lsv_ibr_reclaim(ibr, tid);
	return before - limbo->cnt;
}


static void ibr_reclaim_request_run(struct lsv_shard_wq_work *work)
{
	struct lsv_ibr_limbo *limbo = container_of(work, struct lsv_ibr_limbo, reclaim_work);
	struct lsv_ibr_limbo_map *map = limbo->map;
	struct lsv_ibr_state *ibr = READ_ONCE(map->ibr);

	/* Destroy ran on this worker and left the queued job its storage. */
	if (!ibr) {
		kvfree(map);
		return;
	}

	lsv_ibr_reclaim_local(ibr, limbo->tid);
	atomic_set(&limbo->reclaim_queued, 0);
	/* Last access to the map and state. */
	atomic_dec_return(&map->reclaim_pending);
}


void lsv_ibr_request_reclaim(struct lsv_ibr_state *ibr, int my_tid)
{
	struct lsv_ibr_limbo_map *map = ibr->reclaim_map;
	unsigned int i;

	for (i = 0; i < ibr->nr_threads; i++) {
		struct lsv_ibr_limbo *limbo = &map->records[i];

		if ((int)i == my_tid || !READ_ONCE(limbo->cnt))
			continue;
		if (atomic_cmpxchg(&limbo->reclaim_queued, 0, 1))
			continue;

		atomic_inc(&map->reclaim_pending);
		if (!lsv_shard_wq_queue_work_by_id(i, &limbo->reclaim_work)) {
			atomic_dec(&map->reclaim_pending);
			atomic_set(&limbo->reclaim_queued, 0);
		}
	}
}

struct lsv_ibr_state *lsv_ibr_alloc(const struct lsv_lf_list_ops *ops, void *ctx)
{
	struct lsv_ibr_limbo_map *map;
	struct lsv_ibr_state *ibr;
	unsigned int i;

	ibr = kzalloc(sizeof(*ibr), GFP_KERNEL);
	if (!ibr)
		return NULL;

	ibr->nr_threads = max_t(unsigned int, lsv_shard_wq_worker_id_limit(), 1);
	ibr->ops = ops;
	ibr->ctx = ctx;
	ibr->reservations = kvcalloc(ibr->nr_threads, sizeof(*ibr->reservations), GFP_KERNEL);
	if (!ibr->reservations)
		goto err_free;

	map = kvzalloc(struct_size(map, records, ibr->nr_threads), GFP_KERNEL);
	if (!map)
		goto err_reservations;

	ibr->limbo_map = map->records;
	ibr->reclaim_map = map;
	map->ibr = ibr;
	for (i = 0; i < ibr->nr_threads; i++) {
		struct lsv_ibr_limbo *limbo = &map->records[i];

		ibr->reservations[i].lower = U64_MAX;
		ibr->reservations[i].upper = U64_MAX;
		limbo->map = map;
		limbo->tid = i;
		lsv_shard_wq_init_work(&limbo->reclaim_work, ibr_reclaim_request_run);
	}
	return ibr;

err_reservations:
	kvfree(ibr->reservations);
err_free:
	kfree(ibr);
	return NULL;
}


static bool ibr_own_request_queued(const struct lsv_ibr_state *ibr)
{
	struct lsv_shard_wq_worker *worker = lsv_shard_wq_current_worker();
	unsigned int tid;

	if (!worker)
		return false;

	tid = lsv_shard_wq_worker_id(worker);
	return tid < ibr->nr_threads &&
		   atomic_read(&ibr->limbo_map[tid].reclaim_queued);
}


void lsv_ibr_destroy(struct lsv_ibr_state *ibr)
{
	struct lsv_ibr_limbo_map *map = ibr->reclaim_map;
	bool own_request = ibr_own_request_queued(ibr);
	unsigned int i;

	/* Wait for other workers, but not for a job queued behind this call. */
	while (atomic_read_acquire(&map->reclaim_pending) > own_request)
		cond_resched();

	for (i = 0; i < ibr->nr_threads; i++) {
		struct lsv_lf_list_node *node = map->records[i].limbo_head;

		while (node) {
			struct lsv_lf_list_node *next = node->removed_link;

			ibr->ops->node_dealloc(node, ibr->ctx);
			node = next;
		}
	}

	if (own_request)
		WRITE_ONCE(map->ibr, NULL);
	else
		kvfree(map);
	kvfree(ibr->reservations);
	kfree(ibr);
}


int lsv_ibr_tid(const struct lsv_ibr_state *ibr)
{
	struct lsv_shard_wq_worker *worker = lsv_shard_wq_current_worker();
	unsigned int tid;

	if (WARN_ON_ONCE(!worker))
		return -1;

	tid = lsv_shard_wq_worker_id(worker);
	if (unlikely(tid >= ibr->nr_threads)) {
		pr_warn_ratelimited("lsv_ht: worker %u is not a participant of a table sized for %u\n",
					tid, ibr->nr_threads);
		return -1;
	}

	return tid;
}


u64 lsv_ibr_epoch(const struct lsv_ibr_state *ibr)
{
	return atomic64_read(&ibr->epoch);
}


size_t lsv_ibr_mem_usage(const struct lsv_ibr_state *ibr)
{
	return sizeof(*ibr) + ibr->nr_threads * sizeof(*ibr->reservations) +
		   struct_size(ibr->reclaim_map, records, ibr->nr_threads);
}
