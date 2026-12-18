/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef HT_UTILS_H
#define HT_UTILS_H

#include <linux/limits.h>
#include <linux/types.h>

/* Tag in lsv_lf_list_node::next: 0x1 marks the cell deleted (Harris). */
#define lsv_ht_lcas(ptr, old, new) \
	((__typeof__(*(ptr)))cmpxchg((ptr), (old), (new)))

#define lsv_ht_mark_node(x)	((struct lsv_lf_list_node *)((uintptr_t)(x) | 0x1UL))
#define lsv_ht_has_mark(x)	(!!((uintptr_t)(x) & 0x1UL))
#define lsv_ht_strip_mark(x)	((struct lsv_lf_list_node *)((uintptr_t)(x) & ~0x1UL))

#define LSV_HT_MAX_LOOKUP_RETRIES	100
#define LSV_HT_DEF_BUCKET_LOAD_FACTOR	10
#define LSV_HT_DEF_FILL_THRESHOLD	80

#define LSV_HT_MIN_BUCKET_BITS 12
#define LSV_HT_MAX_BUCKET_BITS 20

#define LSV_HT_KEY_HEAD_SENTINEL ((u64)0)
#define LSV_HT_KEY_TAIL_SENTINEL U64_MAX

struct lsv_ht;
struct lsv_lf_list_node;
struct lsv_lf_list_ops;

static inline bool lsv_ht_key_is_reserved(u64 key)
{
	return key == LSV_HT_KEY_HEAD_SENTINEL || key == LSV_HT_KEY_TAIL_SENTINEL;
}

/*
 * Returns an ERR_PTR: -EOPNOTSUPP when the platform lacks the double-width
 * compare-and-swap [DtA] relies on, -EINVAL on inconsistent ops, -ENOMEM on
 * allocation failure.
 */
struct lsv_ht *lsv_ht_alloc_and_init(u64 size, void *ctx, const struct lsv_lf_list_ops *ops);

/*
 * Once no operation runs on the table, from any thread, a participant's
 * worker included. It waits for the reclaim requests still queued on the
 * workers of the other participants: their queues must keep running until it
 * returns, and none of them may be waiting for the caller meanwhile. A request
 * queued on the worker it runs on is not waited for; it frees the last of the
 * table once it runs, so that queue must not be destroyed before it has run.
 */
void lsv_ht_free(struct lsv_ht *ht);

/*
 * lsv_ht_insert_or_inc_ref() returns the value pinned (its reference was
 * taken, or it is a new value whose initial reference belongs to the caller).
 * lsv_ht_find_value() takes no reference: its caller must keep the value
 * alive by other means. Both may fail spuriously and return NULL.
 *
 * A value whose reference count has reached zero is never handed out by either
 * of them, and its key is not held by it: the table unpublishes such a cell as
 * soon as an operation meets it, and the key can be inserted anew.
 */
void *lsv_ht_find_value(struct lsv_ht *ht, u64 key);
void *lsv_ht_insert_or_inc_ref(struct lsv_ht *ht, u64 key, bool *is_new);

/*
 * Restore path: the caller owns |node|; the returned cell is compared against
 * it to tell insertion from an existing key and must not be dereferenced.
 * NULL is a third outcome, a spurious failure that inserted nothing.
 */
struct lsv_lf_list_node *lsv_ht_insert_node(struct lsv_ht *ht, u64 key,
					    struct lsv_lf_list_node *node);

/*
 * The remove that follows the last put of a value: unpublishes the key only
 * while its value has no reference left. A key whose value is referenced is
 * left alone, whichever value that is -- the one the caller has just released
 * may have been dropped from the table already, and the key inserted anew as
 * a value that is someone else's. Without value_get the key is removed
 * whatever it holds.
 *
 * True when this call unpublished the key. False means the key is not there
 * any more, or is there for a live value; it includes a spurious failure and
 * a cell the table dropped on behalf of a value that had already lost its
 * last reference. The caller must not read it as "the value is still mine".
 *
 * The value may be destroyed from another thread as soon as its last reference
 * is gone, which can happen before this call returns: whatever the caller
 * still needs from the value must be taken out of it beforehand.
 *
 * A removal that fails costs the table the place of that entry until the key
 * is asked for again: the first operation to meet the cell unpublishes it,
 * and nothing else goes looking. A key that is never asked for again keeps
 * its place for as long as the table lives.
 */
bool lsv_ht_remove(struct lsv_ht *ht, u64 key);

bool lsv_ht_is_empty(struct lsv_ht *ht);
size_t lsv_ht_mem_usage(struct lsv_ht *ht, size_t node_size);

#endif
