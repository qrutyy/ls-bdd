// SPDX-License-Identifier: GPL-2.0-only

#include <linux/atomic.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <kunit/static_stub.h>

#include "core/wq/shard_wq.h"
#include "tests/include_static/__static_kunit_lsv_ht.h"
#include "debra_object_pool.h"

int lsv_debra_tid(const struct lsv_ht *ht);
void lsv_block_free(struct lsv_global_block_pool *pool, struct lsv_block *block, int tid);
struct lsv_block *lsv_block_alloc_empty(struct lsv_global_block_pool *block_pool, int tid);
struct lsv_block *lsv_block_alloc_with_records(struct lsv_global_block_pool *block_pool, int tid);


bool lsv_move_to_limbo(struct lsv_global_block_pool *block_pool, struct lsv_block_bag *limbo, struct lsv_lf_list_node *record, int tid)
{
	u64 head_records = limbo->records_in_head;
	// increment counter in head
	// assign node to block

	limbo->records_in_head++;
	limbo->head->block[head_records] = record;

	if (limbo->records_in_head == LSV_BLOCK_SIZE) {
		// current head is a full block now
		// allocate new head and link it

		struct lsv_block *new_head = lsv_block_alloc_empty(block_pool, tid);

		if (new_head == NULL)
			return false;

		new_head->next = limbo->head;
		limbo->head = new_head;

		atomic64_inc(&limbo->full_blocks);
		limbo->records_in_head = 0;
	}

	return true;
}


void lsv_add_to_block_bag(struct lsv_block_bag *dest, struct lsv_block_bag *src)
{
	// src tail block's next is a dest head block's next
	// dest's head is a next of src's head
	// src head's block next is NULL and src's tail is head now

	if (src->head->next == NULL)
		return;

	if (dest->head->next == NULL)
		dest->tail = src->tail;

	src->tail->next = dest->head->next;
	dest->head->next = src->head->next;
	src->head->next = NULL;
	src->tail = src->head;

	atomic64_add(atomic64_read(&src->full_blocks), &dest->full_blocks);
	atomic64_set(&src->full_blocks, 0);
}


void lsv_move_blocks_to_shared_pool(struct lsv_object_pool *pool, struct lsv_block_bag *src)
{
	for (unsigned int i = 0; i < LSV_BLOCKS_IN_SHARED_BAG; i++) {
		struct lsv_block *block = src->head->next;
		struct lsv_block *next;

		if (block == NULL)
			return;
		next = block->next;
		if (cmpxchg(&pool->shared[i], NULL, block) != NULL)
			continue;

		src->head->next = next;
		if (!next)
			src->tail = src->head;
		atomic64_dec(&src->full_blocks);
	}
}


struct lsv_lf_list_node *lsv_allocate_record(struct lsv_memory_pool *pool, int tid)
{
	/**
	 * Try to find a record in a local bag's block.
	 * Check head first
	 */
	struct lsv_block_bag *local_bag = &pool->object_pool->local_block_bag[tid];

	if (local_bag->records_in_head != 0) {
take_record_from_head:
		local_bag->records_in_head--;
		return local_bag->head->block[local_bag->records_in_head];
	}


	/**
	 * If head is empty, deallocate it, take the next block's
	 * record and make it a new head
	 */
	u64 blocks_in_local = atomic64_read(&local_bag->full_blocks);

	if (blocks_in_local != 0) {
		struct lsv_block *new_head = local_bag->head->next;

		lsv_block_free(pool->block_pool, local_bag->head, tid);
		local_bag->head = new_head;
		local_bag->records_in_head = LSV_BLOCK_SIZE;
		atomic64_dec(&local_bag->full_blocks);
		goto take_record_from_head;
	}


	/**
	 * If local block bag has no records at all, try the same
	 * with shared bag --- take some of it's full blocks,
	 * make it own local head and take record from there
	 */
	for (unsigned int i = 0; i < LSV_BLOCKS_IN_SHARED_BAG; i++) {
		struct lsv_block *new_head = xchg(&pool->object_pool->shared[i], NULL);

		if (!new_head)
			continue;
		new_head->next = NULL;
		lsv_block_free(pool->block_pool, local_bag->head, tid);
		local_bag->head = new_head;
		local_bag->tail = new_head;
		local_bag->records_in_head = LSV_BLOCK_SIZE;
		goto take_record_from_head;
	}


	/**
	 * Then reuse head by allocating new records for it.
	 */
	struct lsv_block *new_head = lsv_block_alloc_with_records(pool->block_pool, tid);

	if (new_head == NULL) {
		local_bag->records_in_head = 0;
		return NULL;
	}

	lsv_block_free(pool->block_pool, local_bag->head, tid);

	local_bag->head = new_head;
	local_bag->tail = new_head;
	local_bag->records_in_head = LSV_BLOCK_SIZE;
	goto take_record_from_head;
}


/**
 * Freeing a block makes it go to remover's
 * block pool. It has given out pointers to records now
 * and can be reused when remover asks for a block
 * with records with lsv_block_alloc_empty.
 */
void lsv_block_free(struct lsv_global_block_pool *block_pool, struct lsv_block *block, int tid)
{
	struct lsv_block_bag *target = &block_pool->pools[tid].empty_blocks;

	block->next = target->head;
	target->head = block;
	target->tail = (target->tail == NULL) ? block : target->tail;
	atomic64_inc(&target->full_blocks);
}


/**
 * Returns a block without records. Such block is either taken from
 * object pool (either worker's pool or  shared) or allocated as a block
 * without memory for records if no block was found.
 */
struct lsv_block *lsv_block_alloc_empty(struct lsv_global_block_pool *block_pool, int tid)
{
	struct lsv_block_bag *empty_blocks_list = &block_pool->pools[tid].empty_blocks;
	u64 empty_blocks = atomic64_read(&empty_blocks_list->full_blocks);

	if (empty_blocks == 0)
		return kzalloc_obj(struct lsv_block);


	struct lsv_block *block_to_return = empty_blocks_list->head;

	atomic64_dec(&empty_blocks_list->full_blocks);
	empty_blocks_list->head = (empty_blocks - 1) == 0 ? NULL : block_to_return->next;
	empty_blocks_list->tail = (empty_blocks - 1) <= 1 ? empty_blocks_list->head : empty_blocks_list->tail;
	return block_to_return;
}


/**
 * Returns a block with records: either from block pool or allocates new block
 * with memory for reccords allocated as well.
 */
struct lsv_block *lsv_block_alloc_with_records(struct lsv_global_block_pool *block_pool, int tid)
{
	struct lsv_block *return_block;
	struct lsv_block_bag *full_blocks_list = &block_pool->pools[tid].blocks_with_records;
	u64 blocks_in_full_blocks_list = atomic64_read(&full_blocks_list->full_blocks);

	if (blocks_in_full_blocks_list == 0) {
		return_block = kzalloc_obj(struct lsv_block);
		if (return_block == NULL)
			return return_block;

		/**
		 * TODO: check if it is better to allocate a huge arena at once and
		 * assign offsets to block members or to have separate allocator's call for
		 * every entry of block
		 */

		struct lsv_lf_list_node *arena_of_records = kzalloc_objs(struct lsv_lf_list_node, LSV_BLOCK_SIZE);

		if (arena_of_records == NULL) {
			kfree(return_block);
			return NULL;
		}

		for (int record = 0; record < LSV_BLOCK_SIZE; record++)
			return_block->block[record] = arena_of_records + record;

		return return_block;
	}

	return_block = full_blocks_list->head;
	full_blocks_list->head = return_block->next;
	atomic64_dec(&full_blocks_list->full_blocks);
	full_blocks_list->tail = (blocks_in_full_blocks_list - 1) == 0 ? NULL : full_blocks_list->tail;

	return return_block;
}


static void debra_rotate_and_reclaim(struct lsv_debra_state *debra,
					 struct lsv_debra_local_rec *loc);


static inline bool debra_local_rec_epoch_matches_global(u64 global_epoch, u64 worker_epoch)
{
	return global_epoch == lsv_debra_state_epoch(worker_epoch);
}


static inline bool debra_can_scan_next_announcement(struct lsv_debra_global_rec *next_worker, u64 global_epoch)
{
	u64 next_worker_epoch = READ_ONCE(next_worker->epoch);
	return global_epoch == lsv_debra_state_epoch(next_worker_epoch) || !lsv_debra_state_active(next_worker_epoch);
}


static inline bool debra_can_advance_global_epoch(struct lsv_debra_local_rec *worker_rec, unsigned int threads)
{
	return worker_rec->next_to_check >= threads && worker_rec->next_to_check >= LSV_INCR_THRESHOLD;
}


/**
 * Entering a critical region
 */
void lsv_debra_leave_qstate(struct lsv_debra_state *debra, int tid)
{
	/**
	 * First get the current global epoch and compare it with previous announcement.
	 * If they differ then worker should rotate it's current limbo bag and reclaim it,
	 * after that update own announcement
	 */
	u64 global_epoch = atomic64_read(&debra->epoch);
	struct lsv_debra_global_rec *worker_global_rec = &debra->global[tid];
	struct lsv_debra_local_rec *worker_local_rec = &debra->limbo_map->rec[tid];
	u64 worker_epoch = READ_ONCE(worker_global_rec->epoch);

	/**
	 * Memory barrier for scanner side
	 */
	smp_mb();

	if (!debra_local_rec_epoch_matches_global(global_epoch, worker_epoch)) {
		worker_local_rec->operations_since_check = 0;
		worker_local_rec->next_to_check = 0;
		debra_rotate_and_reclaim(debra, worker_local_rec);
	}

	/**
	 * Incrementally scan all other announcements.
	 * If all of them are either quiescent or equal to current epoch,
	 * can try to advance global epoch.
	 */
	if (++worker_local_rec->operations_since_check >= LSV_CHECKS_THRESHOLD) {
		worker_local_rec->operations_since_check = 0;
		int next_inc_worker = worker_local_rec->next_to_check % debra->nr_threads;

		if (debra_can_scan_next_announcement(&debra->global[next_inc_worker], global_epoch)) {
			worker_local_rec->next_to_check++;
			if (debra_can_advance_global_epoch(worker_local_rec, debra->nr_threads))
				ATOMIC_LCAS(&debra->epoch, global_epoch, global_epoch + 1);
		}
	}

	WRITE_ONCE(debra->global[tid].epoch, lsv_debra_state_make(global_epoch));

	/**
	 * Need a full barrier after announcement to fix the global epoch before grabbing any pointers.
	 */
	smp_mb();
}


/**
 * Leaving critical region
 */
void lsv_debra_enter_qstate(struct lsv_debra_state *debra, int tid)
{
	struct lsv_debra_global_rec *worker_global_rec = &debra->global[tid];

	/**
	 * Barrier to announce worker quiescent and leave critical region
	 */
	smp_store_release(&worker_global_rec->epoch, lsv_debra_state_epoch(READ_ONCE(worker_global_rec->epoch)) << 1);
}


static void debra_retire(struct lsv_debra_state *debra, int tid, struct lsv_lf_list_node *node)
{
	struct lsv_debra_local_rec *loc = &debra->limbo_map->rec[tid];

	lsv_move_to_limbo(debra->pool->block_pool, &loc->limbo[loc->cur_bag_nr], node, tid);
	loc->cells_retired++;
}


void lsv_debra_retire_range(struct lsv_debra_state *debra, int tid,
			   struct lsv_lf_list_node *first, struct lsv_lf_list_node *last)
{
	struct lsv_lf_list_node *node;
	struct lsv_lf_list_node *next;

	for (node = lsv_ht_strip_mark(first); node != last; node = next) {
		next = lsv_ht_strip_mark(READ_ONCE(node->next));
		debra_retire(debra, tid, node);
	}
}


static void debra_rotate_and_reclaim(struct lsv_debra_state *debra, struct lsv_debra_local_rec *loc)
{
	unsigned int tid = loc - debra->limbo_map->rec;
	struct lsv_block_bag *local = &debra->pool->object_pool->local_block_bag[tid];
	struct lsv_block_bag *limbo;

	loc->cur_bag_nr = (loc->cur_bag_nr + 1) % LSV_DEBRA_NR_EPOCHS;
	limbo = &loc->limbo[loc->cur_bag_nr];
	loc->cells_retired -= atomic64_read(&limbo->full_blocks) * LSV_BLOCK_SIZE;
	lsv_add_to_block_bag(local, limbo);
	if (atomic64_read(&local->full_blocks) > LSV_BLOCKS_IN_LOCAL_BAG)
		lsv_move_blocks_to_shared_pool(debra->pool->object_pool, local);
}


int lsv_debra_tid(const struct lsv_ht *ht)
{
	struct lsv_shard_wq_worker *worker = lsv_shard_wq_current_worker();
	unsigned int id;

	if (WARN_ON_ONCE(!worker))
		return -1;

	id = lsv_shard_wq_worker_id(worker);
	if (unlikely(id >= ht->debra->nr_threads)) {
		pr_warn_ratelimited("lsv_ht: worker %u is not a participant of a table sized for %u\n",
					id, ht->debra->nr_threads);
		return -1;
	}

	return id;
}


struct lsv_debra_state *lsv_debra_alloc(struct lsv_ht *ht)
{
	unsigned int nr_threads = max_t(unsigned int, lsv_shard_wq_worker_id_limit(), 1);
	struct lsv_debra_state *debra = kzalloc(sizeof(*debra), GFP_KERNEL);
	struct lsv_memory_pool *pool;
	unsigned int i, j;

	if (!debra)
		return NULL;

	pool = kzalloc_obj(*pool, GFP_KERNEL);
	debra->pool = pool;
	debra->nr_threads = nr_threads;
	debra->ht = ht;
	debra->ops = ht->ops;
	debra->ctx = ht->ctx;

	debra->global = kvzalloc_objs(*debra->global, nr_threads, GFP_KERNEL);
	debra->limbo_map = kvzalloc(struct_size(debra->limbo_map, rec, nr_threads), GFP_KERNEL);
	if (!pool)
		goto fail;
	pool->object_pool = kvzalloc(struct_size(pool->object_pool, local_block_bag, nr_threads),
					 GFP_KERNEL);
	pool->block_pool = kvzalloc(struct_size(pool->block_pool, pools, nr_threads), GFP_KERNEL);
	if (!debra->global || !debra->limbo_map || !pool->object_pool || !pool->block_pool)
		goto fail;

	/* Every bag owns a head block from the start, so that a fresh bag's
	 * head is never NULL when a record is written into it.
	 */
	for (i = 0; i < nr_threads; i++) {
		struct lsv_block_bag *local = &pool->object_pool->local_block_bag[i];

		local->head = kzalloc_obj(*local->head, GFP_KERNEL);
		if (!local->head)
			goto fail;
		local->tail = local->head;

		for (j = 0; j < LSV_DEBRA_NR_EPOCHS; j++) {
			struct lsv_block_bag *limbo = &debra->limbo_map->rec[i].limbo[j];

			limbo->head = kzalloc_obj(*limbo->head, GFP_KERNEL);
			if (!limbo->head)
				goto fail;
			limbo->tail = limbo->head;
		}
	}

	return debra;

fail:
	if (debra->limbo_map)
		for (i = 0; i < nr_threads; i++)
			for (j = 0; j < LSV_DEBRA_NR_EPOCHS; j++)
				kfree(debra->limbo_map->rec[i].limbo[j].head);
	if (pool && pool->object_pool)
		for (i = 0; i < nr_threads; i++)
			kfree(pool->object_pool->local_block_bag[i].head);
	kvfree(debra->global);
	kvfree(debra->limbo_map);
	if (pool) {
		kvfree(pool->object_pool);
		kvfree(pool->block_pool);
	}
	kfree(pool);
	kfree(debra);
	return NULL;
}

static void lsv_release_block_values(struct lsv_debra_state *debra,
					 struct lsv_block *block, unsigned int count)
{
	unsigned int i;

	for (i = 0; i < count; i++) {
		struct lsv_lf_list_node *record = block->block[i];

		if (record->value)
			debra->ops->value_put(record, debra->ctx);
	}
}

static void lsv_release_bag_values(struct lsv_debra_state *debra,
				   struct lsv_block_bag *bag)
{
	struct lsv_block *block;

	if (!bag->head)
		return;
	lsv_release_block_values(debra, bag->head, bag->records_in_head);
	for (block = bag->head->next; block; block = block->next)
		lsv_release_block_values(debra, block, LSV_BLOCK_SIZE);
}

void lsv_debra_destroy(struct lsv_debra_state *debra)
{
	struct lsv_memory_pool *pool = debra->pool;
	unsigned int i, j;

	/* Release the values of every record still held in limbo or the pool,
	 * so that each value's cell claim reaches zero once.
	 */
	if (debra->ops->value_put) {
		for (i = 0; i < debra->nr_threads; i++)
			for (j = 0; j < LSV_DEBRA_NR_EPOCHS; j++)
				lsv_release_bag_values(debra, &debra->limbo_map->rec[i].limbo[j]);
		for (i = 0; i < debra->nr_threads; i++)
			lsv_release_bag_values(debra, &pool->object_pool->local_block_bag[i]);
		for (i = 0; i < LSV_BLOCKS_IN_SHARED_BAG; i++)
			if (pool->object_pool->shared[i])
				lsv_release_block_values(debra, pool->object_pool->shared[i],
							 LSV_BLOCK_SIZE);
	}

	kvfree(debra->global);
	kvfree(debra->limbo_map);
	for (i = 0; i < LSV_BLOCKS_IN_SHARED_BAG; i++)
		kfree(pool->object_pool->shared[i]);
	kvfree(pool->object_pool);
	kvfree(pool->block_pool);
	kfree(pool);
	kfree(debra);
}

u64 lsv_debra_blocks_in_local(const struct lsv_debra_state *debra, unsigned int tid)
{
	return atomic64_read(&debra->pool->object_pool->local_block_bag[tid].full_blocks);
}

u64 lsv_debra_blocks_in_shared(const struct lsv_debra_state *debra)
{
	unsigned int i;
	u64 count = 0;

	for (i = 0; i < LSV_BLOCKS_IN_SHARED_BAG; i++)
		if (READ_ONCE(debra->pool->object_pool->shared[i]))
			count++;
	return count;
}

bool lsv_debra_is_idle(const struct lsv_debra_state *debra, unsigned int tid)
{
	return !lsv_debra_state_active(READ_ONCE(debra->global[tid].epoch));
}

u64 lsv_debra_nr_threads(const struct lsv_debra_state *debra)
{
	return debra->nr_threads;
}

bool lsv_debra_epoch_is_active(const struct lsv_debra_state *debra, unsigned int tid)
{
	return lsv_debra_state_active(READ_ONCE(debra->global[tid].epoch));
}

u64 lsv_debra_epoch(const struct lsv_debra_state *debra)
{
	return atomic64_read(&debra->epoch);
}


size_t lsv_debra_mem_usage(const struct lsv_debra_state *debra)
{
	unsigned int n = debra->nr_threads;

	return sizeof(*debra) + n * sizeof(*debra->global) +
		   struct_size(debra->limbo_map, rec, n) + sizeof(*debra->pool) +
		   struct_size(debra->pool->object_pool, local_block_bag, n) +
		   struct_size(debra->pool->block_pool, pools, n);
}

#if IS_ENABLED(CONFIG_KUNIT)
void (*g_lsv_ht_kunit_cell_check)(struct lsv_lf_list_node *cell);

void ht_kunit_cell_reached(struct lsv_lf_list_node *cell)
{
	void (*check)(struct lsv_lf_list_node *cell) = READ_ONCE(g_lsv_ht_kunit_cell_check);

	if (check)
		check(cell);
	KUNIT_STATIC_STUB_REDIRECT(ht_kunit_cell_reached, cell);
}

bool ht_debra_is_active(const struct lsv_ht *ht, unsigned int tid)
{
	return lsv_debra_state_active(READ_ONCE(ht->debra->global[tid].epoch));
}

u32 ht_debra_limbo_cnt(const struct lsv_ht *ht, unsigned int tid)
{
	return READ_ONCE(ht->debra->limbo_map->rec[tid].cells_retired);
}

u32 ht_debra_limbo_total(const struct lsv_ht *ht)
{
	u32 total = 0;
	unsigned int i;

	for (i = 0; i < ht->debra->nr_threads; i++)
		total += ht_debra_limbo_cnt(ht, i);

	return total;
}

bool ht_kunit_reclaim_requests_pending(const struct lsv_ht *ht)
{
	return false;
}
#endif
