/*
 * FCB sector-header power-loss regression tests.
 *
 * SPDX-License-Identifier: Apache-2.0
 */



#include "fcb_test.h"

#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/stats/stats.h>

/* ---- Test configuration ---- */

#define ENTRY_SIZE 100
#define TEST_SECTOR_COUNT 4
#define MAX_TEST_APPENDS 2000

static struct fcb powercut_fcb;

/* ---- Flash simulator power-cut helpers ---- */

struct stat_find {
	const char *name;
	uint32_t *ptr;
};

static int stat_walk(struct stats_hdr *hdr, void *arg,
		     const char *name, uint16_t off)
{
	struct stat_find *f = arg;

	if (strcmp(name, f->name) == 0) {
		f->ptr = (uint32_t *)((uint8_t *)hdr + off);
	}

	return 0;
}

static uint32_t *stat_ptr(const char *group, const char *name)
{
	struct stats_hdr *hdr = stats_group_find(group);
	struct stat_find f = {.name = name};

	zassert_not_null(hdr, "Missing stats group: %s", group);

	(void)stats_walk(hdr, stat_walk, &f);

	zassert_not_null(f.ptr, "Missing stat: %s", name);

	return f.ptr;
}

/* Interrupt the next flash write after 'bytes' bytes. */
static void power_cut_during_next_write(uint32_t bytes)
{
	uint32_t calls =
		*stat_ptr("flash_sim_stats", "flash_write_calls");

	*stat_ptr("flash_sim_thresholds", "max_len") = bytes;
	*stat_ptr("flash_sim_thresholds", "max_write_calls") =
		calls + 1;
}

/* Restore normal flash simulator behavior. */
static void power_restore(void)
{
	*stat_ptr("flash_sim_thresholds", "max_write_calls") = 0;
	*stat_ptr("flash_sim_thresholds", "max_len") = 0;
}

/* ---- FCB helpers ---- */

/*
 * Initialize FCB from a fresh RAM structure.
 * Do not erase flash here: this also simulates a reboot.
 */
static int fcb_reinit(void)
{
	memset(&powercut_fcb, 0, sizeof(powercut_fcb));

	powercut_fcb.f_magic = 0x12345678;
	powercut_fcb.f_version = 1;
    powercut_fcb.f_sector_cnt = TEST_SECTOR_COUNT;
	powercut_fcb.f_scratch_cnt = 0;
	powercut_fcb.f_sectors = test_fcb_sector;

	return fcb_init(TEST_FCB_FLASH_AREA_ID, &powercut_fcb);
}

/* Append and commit a 100-byte FCB entry. */
static int fcb_put(uint8_t fill)
{
	uint8_t data[ENTRY_SIZE];
	struct fcb_entry loc;
	int rc;

	memset(data, fill, sizeof(data));

	rc = fcb_append(&powercut_fcb, sizeof(data), &loc);
	if (rc != 0) {
		return rc;
	}

	rc = flash_area_write(powercut_fcb.fap,
			      FCB_ENTRY_FA_DATA_OFF(loc),
			      data, sizeof(data));
	if (rc != 0) {
		return rc;
	}

	return fcb_append_finish(&powercut_fcb, &loc);
}

/* Count entries that FCB can read. */
static int count_cb(struct fcb_entry_ctx *ctx, void *arg)
{
	ARG_UNUSED(ctx);

	(*(int *)arg)++;

	return 0;
}

static int fcb_count(void)
{
	int count = 0;

	zassert_ok(fcb_walk(&powercut_fcb, NULL,
			    count_cb, &count));

	return count;
}

/* ---- Ztest setup ---- */

/* Reset flash before each independent experiment. */
static void powercut_before(void *fixture)
{
	ARG_UNUSED(fixture);

	power_restore();
	test_fcb_wipe();
}

ZTEST_SUITE(fcb_powercut, NULL, NULL,
	    powercut_before, NULL, NULL);

/* ---- Regression Test 1 ---- */

ZTEST(fcb_powercut, test_torn_sector_header_recovery)
{
	struct flash_sector *first_sector;
	int appends = 0;
	int rc;

	/* Pass 1: determine which append opens sector 2. */
	zassert_ok(fcb_reinit());

	first_sector = powercut_fcb.f_active.fe_sector;

	while (powercut_fcb.f_active.fe_sector == first_sector) {
		zassert_true(appends < MAX_TEST_APPENDS,
			     "Sector transition not reached");

		zassert_ok(fcb_put(0x44));
		appends++;
	}

	TC_PRINT("Sector transition at append #%d\n", appends);

	/* Pass 2: recreate the same flash state. */
	test_fcb_wipe();
	zassert_ok(fcb_reinit());

	for (int i = 0; i < appends - 1; i++) {
		zassert_ok(fcb_put(0x44));
	}

	/*
	 * Interrupt the next write after two bytes.
	 * This append should begin by writing the next
	 * sector's header.
	 */
	power_cut_during_next_write(2);

	(void)fcb_put(0x44);

	power_restore();

	/* Simulate reboot without erasing flash. */
	rc = fcb_reinit();

	TC_PRINT("fcb_init after torn header = %d\n", rc);

	zassert_ok(rc,
		   "FCB failed to recover torn header: %d", rc);

	/* Verify previously committed entries survived. */
	zassert_equal(fcb_count(), appends - 1,
		      "Committed entries lost");

	/* Verify new data can still be appended. */
	zassert_ok(fcb_put(0x55),
		   "Append failed after recovery");
}
