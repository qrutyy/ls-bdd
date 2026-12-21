/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _LSV_HT_IMPL_TEST_H
#define _LSV_HT_IMPL_TEST_H

#include "utils/lock-free/ht_ibr/ibr.h"
#include "utils/lock-free/ht_ibr/tests/include_static/__static_kunit_lsv_ht.h"

#define LSV_HT_IMPL_NAME			"ibr"
#define LSV_HT_HAS_RECOVERY		0
#define LSV_HT_OPS_NONPREEMPTIBLE	0
#define lsv_ht_test_stall_hook		ht_kunit_cell_reached
#define LSV_HT_TEST_QUIET_RECLAIM_OPS	LSV_IBR_SCAN_OPS
#define LSV_HT_TEST_STRESS_RESERVE	0
#define LSV_HT_TEST_TIGHT_RESERVE	0

#endif
