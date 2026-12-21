/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _LSV__STATIC_KUNIT_LSV_HT_IBR_H
#define _LSV__STATIC_KUNIT_LSV_HT_IBR_H

#include <linux/types.h>

#if IS_ENABLED(CONFIG_KUNIT)
struct lsv_lf_list_node;
struct lsv_ht;

void ht_kunit_cell_linking(struct lsv_lf_list_node *cell);
void ht_kunit_cell_reached(struct lsv_lf_list_node *cell);
void ht_ibr_cell_marked(struct lsv_lf_list_node *cell);
extern void (*g_lsv_ht_kunit_cell_check)(struct lsv_lf_list_node *cell);
bool ht_kunit_reclaim_requests_pending(const struct lsv_ht *ht);
u32 ht_ibr_limbo_cnt(const struct lsv_ht *ht, unsigned int tid);
#endif

#endif
