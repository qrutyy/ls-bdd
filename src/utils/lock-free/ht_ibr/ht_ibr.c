// SPDX-License-Identifier: GPL-2.0-only

#include <linux/err.h>
#include <linux/log2.h>
#include <linux/minmax.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <kunit/static_stub.h>
#include <kunit/visibility.h>

#include "ibr.h"
#include "tests/include_static/__static_kunit_lsv_ht.h"

VISIBLE_IF_KUNIT void ht_kunit_cell_linking(struct lsv_lf_list_node *cell)
{
	KUNIT_STATIC_STUB_REDIRECT(ht_kunit_cell_linking, cell);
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

void ht_ibr_cell_marked(struct lsv_lf_list_node *cell)
{
	KUNIT_STATIC_STUB_REDIRECT(ht_ibr_cell_marked, cell);
}

u32 ht_ibr_limbo_cnt(const struct lsv_ht *ht, unsigned int tid)
{
	return READ_ONCE(ht->ibr->limbo_map[tid].cnt);
}

bool ht_kunit_reclaim_requests_pending(const struct lsv_ht *ht)
{
	return atomic_read_acquire(&ht->ibr->reclaim_map->reclaim_pending) != 0;
}
#else
static inline void ht_kunit_cell_reached(struct lsv_lf_list_node *cell) { }
static inline void ht_ibr_cell_marked(struct lsv_lf_list_node *cell) { }
#endif


static struct lsv_lf_list *ht_bucket(const struct lsv_ht *ht, u64 key)
{
	return &ht->buckets[hash_64(key, ht->bucket_bits)];
}


/*
 * Harris find with single-cell helping. An unmarked outgoing link belongs
 * to a cell that hasn't been detached. If the link is marked, don't follow
 * it until the CAS proves that the cell was still linked and makes its
 * successor reachable from the live predecessor.
 */
static struct lsv_lf_list_node *lf_list_lookup(struct lsv_ht *ht, struct lsv_lf_list *list,
					      u64 key, struct lsv_lf_list_node **left_out,
					      int tid)
{
	struct lsv_lf_list_node *left, *right, *next;
	unsigned int retries = 0;

	if (lsv_ht_key_is_reserved(key))
		return NULL;

retry:
	if (++retries > LSV_HT_MAX_LOOKUP_RETRIES)
		return NULL;

	left = &list->head;
	right = lsv_ibr_read_tagged_ptr(ht->ibr, &left->next, tid);
	while (right != &ht->tail) {
		ht_kunit_cell_reached(right);
		next = lsv_ibr_read_tagged_ptr(ht->ibr, &right->next, tid);
		if (lsv_ht_has_mark(next)) {
			next = lsv_ht_strip_mark(next);
			if (lsv_ht_lcas(&left->next, right, next) != right)
				goto retry;

			/* The successful unlinker alone owns this retirement. */
			lsv_ibr_retire(ht->ibr, right, tid);
		} else {
			if (right->key >= key)
				break;
			left = right;
		}
		right = next;
	}

	*left_out = left;
	return right;
}


/*
 * Marking releases the entry count, not the cell. The cell goes into limbo
 * only after a traversal successfully swings the incoming link past it.
 */
static bool lf_node_mark_deleted(struct lsv_ht *ht, struct lsv_lf_list_node *node,
				 struct lsv_lf_list_node *succ)
{
	if (lsv_ht_lcas(&node->next, succ, lsv_ht_mark_node(succ)) != succ)
		return false;

	atomic64_dec(&ht->entry_cnt);
	ht_ibr_cell_marked(node);
	return true;
}


static bool lf_node_is_dead(struct lsv_ht *ht, struct lsv_lf_list_node *node)
{
	return ht->ops->value_is_dead && ht->ops->value_is_dead(node, ht->ctx);
}


static void lf_node_drop_dead(struct lsv_ht *ht, struct lsv_lf_list_node *node)
{
	struct lsv_lf_list_node *succ = READ_ONCE(node->next);

	if (!lsv_ht_has_mark(succ))
		lf_node_mark_deleted(ht, node, succ);
}


static void lf_node_discard_new(struct lsv_ht *ht, struct lsv_lf_list_node *node)
{
	if (ht->ops->value_put_new)
		ht->ops->value_put_new(node, ht->ctx);
	ht->ops->node_dealloc(node, ht->ctx);
}


static void *lf_list_insert_or_inc(struct lsv_ht *ht, struct lsv_lf_list *list, u64 key,
				   bool *is_new, bool *no_cell, int tid)
{
	struct lsv_lf_list_node *new_node = NULL;
	struct lsv_lf_list_node *left, *right;
	void *value = NULL;
	unsigned int retry;

	*is_new = false;
	*no_cell = false;

	for (retry = 0; retry < LSV_HT_MAX_LOOKUP_RETRIES; retry++) {
		right = lf_list_lookup(ht, list, key, &left, tid);
		if (!right)
			break;

		if (right != &ht->tail && right->key == key) {
			if (!ht->ops->value_get || ht->ops->value_get(right, ht->ctx)) {
				value = right->value;
				break;
			}
			lf_node_drop_dead(ht, right);
			continue;
		}

		if (!new_node) {
			if (atomic64_inc_return(&ht->entry_cnt) > (s64)ht->max_entry_cnt) {
				atomic64_dec(&ht->entry_cnt);
				return NULL;
			}
			new_node = ht->ops->node_alloc(key, ht->ctx);
			if (!new_node) {
				atomic64_dec(&ht->entry_cnt);
				*no_cell = true;
				return NULL;
			}
			lsv_ibr_birth(ht->ibr, new_node);
		}

		/* Read the value while the node is private, not after publication. */
		new_node->next = right;
		ht_kunit_cell_linking(new_node);
		value = new_node->value;
		if (lsv_ht_lcas(&left->next, right, new_node) == right) {
			*is_new = true;
			return value;
		}
		value = NULL;
	}

	if (new_node) {
		atomic64_dec(&ht->entry_cnt);
		lf_node_discard_new(ht, new_node);
	}
	return value;
}


static struct lsv_lf_list_node *lf_list_insert(struct lsv_ht *ht, struct lsv_lf_list *list,
					      struct lsv_lf_list_node *new_node, u64 key,
					      int tid)
{
	struct lsv_lf_list_node *left, *right;
	unsigned int retry;

	for (retry = 0; retry < LSV_HT_MAX_LOOKUP_RETRIES; retry++) {
		right = lf_list_lookup(ht, list, key, &left, tid);
		if (!right || (right != &ht->tail && right->key == key))
			return right;
		new_node->next = right;
		if (lsv_ht_lcas(&left->next, right, new_node) == right)
			return new_node;
	}
	return NULL;
}


static bool lf_list_remove(struct lsv_ht *ht, struct lsv_lf_list *list, u64 key, int tid)
{
	struct lsv_lf_list_node *left, *right, *succ;
	unsigned int retry;

	for (retry = 0; retry < LSV_HT_MAX_LOOKUP_RETRIES; retry++) {
		right = lf_list_lookup(ht, list, key, &left, tid);
		if (!right || right == &ht->tail || right->key != key)
			return false;
		if (ht->ops->value_is_dead && !lf_node_is_dead(ht, right))
			return false;

		/* Only the mark CAS uses this snapshot; we do not follow it. */
		succ = READ_ONCE(right->next);
		if (lsv_ht_has_mark(succ))
			return false;
		if (lf_node_mark_deleted(ht, right, succ)) {
			(void)lf_list_lookup(ht, list, key, &left, tid);
			return true;
		}
	}
	return false;
}


struct lsv_ht *lsv_ht_alloc_and_init(u64 size, void *ctx, const struct lsv_lf_list_ops *ops)
{
	struct lsv_ht *ht;
	u64 buckets = max_t(u64, size / LSV_HT_DEF_BUCKET_LOAD_FACTOR, 1);
	u64 i;

	if (WARN_ON(!ops->value_get != !ops->value_is_dead ||
		    !ops->value_get != !ops->value_put_new))
		return ERR_PTR(-EINVAL);

	ht = kzalloc(sizeof(*ht), GFP_KERNEL);
	if (!ht)
		return ERR_PTR(-ENOMEM);
	ht->ops = ops;
	ht->ctx = ctx;
	ht->max_entry_cnt = size;
	ht->bucket_bits = clamp_t(u64, order_base_2(buckets),
				 LSV_HT_MIN_BUCKET_BITS, LSV_HT_MAX_BUCKET_BITS);
	ht->bucket_cnt = 1ULL << ht->bucket_bits;
	ht->tail.key = LSV_HT_KEY_TAIL_SENTINEL;

	ht->ibr = lsv_ibr_alloc(ops, ctx);
	if (!ht->ibr)
		goto err_ht;
	ht->ibr->ht = ht;

	ht->buckets = vcalloc(ht->bucket_cnt, sizeof(*ht->buckets));
	if (!ht->buckets)
		goto err_ibr;
	for (i = 0; i < ht->bucket_cnt; i++) {
		ht->buckets[i].head.key = LSV_HT_KEY_HEAD_SENTINEL;
		ht->buckets[i].head.next = &ht->tail;
	}
	return ht;

err_ibr:
	lsv_ibr_destroy(ht->ibr);
err_ht:
	kfree(ht);
	return ERR_PTR(-ENOMEM);
}


void lsv_ht_free(struct lsv_ht *ht)
{
	u64 i;

	if (!ht)
		return;
	lsv_ibr_destroy(ht->ibr);
	for (i = 0; i < ht->bucket_cnt; i++) {
		struct lsv_lf_list_node *node = lsv_ht_cell_next(&ht->buckets[i].head);

		while (node != &ht->tail) {
			struct lsv_lf_list_node *next = lsv_ht_cell_next(node);

			ht->ops->node_dealloc(node, ht->ctx);
			node = next;
		}
	}
	vfree(ht->buckets);
	kfree(ht);
}


static void ht_op_start(struct lsv_ibr_state *ibr, int tid)
{
	u64 ops = READ_ONCE(ibr->ops_after_advancement);

	while (!try_cmpxchg(&ibr->ops_after_advancement, &ops, ops + 1))
		cpu_relax();
	lsv_ibr_start_op(ibr, tid);
}


static u32 ht_op_end(struct lsv_ibr_state *ibr, int tid, bool no_cell)
{
	struct lsv_ibr_limbo *limbo = &ibr->limbo_map[tid];

	lsv_ibr_end_op(ibr, tid);
	if (!no_cell && (!limbo->cnt || ++limbo->ops_since_scan < LSV_IBR_SCAN_OPS))
		return 0;

	limbo->ops_since_scan = 0;
	return lsv_ibr_reclaim_local(ibr, tid);
}

static void *ht_insert_or_inc_ref(struct lsv_ht *ht, u64 key, bool *is_new, bool *no_cell,
				  u32 *freed, int tid)
{
	void *value;

	ht_op_start(ht->ibr, tid);
	value = lf_list_insert_or_inc(ht, ht_bucket(ht, key), key, is_new, no_cell, tid);
	*freed = ht_op_end(ht->ibr, tid, *no_cell);
	return value;
}

void *lsv_ht_insert_or_inc_ref(struct lsv_ht *ht, u64 key, bool *is_new)
{
	bool no_cell;
	void *value;
	u32 freed;
	int tid;

	*is_new = false;
	if (lsv_ht_key_is_reserved(key))
		return NULL;
	tid = lsv_ibr_tid(ht->ibr);
	if (tid < 0)
		return NULL;

	value = ht_insert_or_inc_ref(ht, key, is_new, &no_cell, &freed, tid);
	if (!value && no_cell && freed)
		value = ht_insert_or_inc_ref(ht, key, is_new, &no_cell, &freed, tid);
	if (!value && no_cell)
		lsv_ibr_request_reclaim(ht->ibr, tid);
	return value;
}

struct lsv_lf_list_node *lsv_ht_insert_node(struct lsv_ht *ht, u64 key,
					   struct lsv_lf_list_node *node)
{
	struct lsv_lf_list_node *cell;
	int tid;

	if (lsv_ht_key_is_reserved(key) || WARN_ON_ONCE(node->key != key))
		return NULL;
	tid = lsv_ibr_tid(ht->ibr);
	if (tid < 0)
		return NULL;

	ht_op_start(ht->ibr, tid);
	lsv_ibr_birth(ht->ibr, node);
	cell = lf_list_insert(ht, ht_bucket(ht, key), node, key, tid);
	ht_op_end(ht->ibr, tid, false);
	if (cell == node)
		atomic64_inc(&ht->entry_cnt);
	return cell;
}

void *lsv_ht_find_value(struct lsv_ht *ht, u64 key)
{
	struct lsv_lf_list_node *node, *left;
	void *value = NULL;
	int tid = lsv_ibr_tid(ht->ibr);

	if (tid < 0)
		return NULL;

	ht_op_start(ht->ibr, tid);
	node = lf_list_lookup(ht, ht_bucket(ht, key), key, &left, tid);
	if (node && node != &ht->tail && node->key == key) {
		if (lf_node_is_dead(ht, node))
			lf_node_drop_dead(ht, node);
		else
			value = node->value;
	}
	ht_op_end(ht->ibr, tid, false);
	return value;
}

bool lsv_ht_remove(struct lsv_ht *ht, u64 key)
{
	bool removed;
	int tid;

	if (lsv_ht_key_is_reserved(key))
		return false;
	tid = lsv_ibr_tid(ht->ibr);
	if (tid < 0)
		return false;

	ht_op_start(ht->ibr, tid);
	removed = lf_list_remove(ht, ht_bucket(ht, key), key, tid);
	ht_op_end(ht->ibr, tid, false);
	return removed;
}

u64 lsv_ht_epoch(const struct lsv_ht *ht)
{
	return lsv_ibr_epoch(ht->ibr);
}

bool lsv_ht_is_empty(struct lsv_ht *ht)
{
	return !lsv_ht_entry_cnt(ht);
}

size_t lsv_ht_mem_usage(struct lsv_ht *ht, size_t node_size)
{
	return sizeof(*ht) + ht->bucket_cnt * sizeof(*ht->buckets) +
	       lsv_ibr_mem_usage(ht->ibr);
}
