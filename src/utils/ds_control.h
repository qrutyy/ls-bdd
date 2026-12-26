/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef DS_CONTROL_H
#define DS_CONTROL_H

/* General data structures API */

#include <linux/limits.h>
#include <linux/types.h>

struct kmem_cache;

enum lsv_ds_type { BTREE_TYPE, SKIPLIST_TYPE, HASHTABLE_TYPE, RBTREE_TYPE };

struct lsv_ds {
	enum lsv_ds_type type;
	union {
		struct kcds_btree *map_btree;
		struct kcds_skiplist *map_list;
		struct kcds_hashtable *map_hash;
		struct kcds_ht *map_lsv_ht;
		struct kcds_rbtree *map_rbtree;
	} structure;
};

/* Caches the index implementations allocate their nodes from. */
struct lsv_cache_mng {
	struct kmem_cache *ht_cache;
	struct kmem_cache *sl_cache;
	struct kmem_cache *bt_cache;
	struct kmem_cache *rb_cache;
};

/* Node caches plus the cache the mapping cells themselves come from. */
/* TODO(qrutyy): make it generic so every caller can pass it. think about verification */
struct lsv_lmap_cache {
	struct lsv_cache_mng *entry_cache_mng;
	struct kmem_cache *cell_cachep;
};

/*
 * |max_entries| sizes the indexes that are bounded (the lock-free hashtable,
 * which refuses insertions beyond it); the others ignore it.
 */
s32 lsv_ds_init(struct lsv_ds *ds, char *sel_ds, struct lsv_cache_mng *cache_mng, u64 max_entries);
void lsv_ds_free(struct lsv_ds *ds, struct lsv_lmap_cache *map_cache);

void *lsv_ds_lookup(struct lsv_ds *ds, sector_t key);
s32 lsv_ds_insert(struct lsv_ds *ds, sector_t key, void *value, struct lsv_lmap_cache *map_cache);
void lsv_ds_remove(struct lsv_ds *ds, sector_t key, struct kmem_cache *cell_cachep);

sector_t lsv_ds_last(struct lsv_ds *ds, sector_t key);
void *lsv_ds_prev(struct lsv_ds *ds, sector_t key, sector_t *prev_key);
bool lsv_ds_empty_check(struct lsv_ds *ds);

bool lsv_ds_check_available(char *sel_ds);

/*
 * Keys no index is guaranteed to take: the hashtables keep their head and tail
 * sentinels under them and refuse to insert them.
 */
static inline bool lsv_ds_key_is_reserved(sector_t key)
{
	return key == 0 || key == U64_MAX;
}

#endif
