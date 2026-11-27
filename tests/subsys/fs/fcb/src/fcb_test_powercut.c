/*
 * FCB sector-header power-loss regression tests.
 *
 * SPDX-License-Identifier: Apache-2.0
 */



#include "fcb_test.h"
#include "fcb_priv.h"
#include <errno.h>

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


struct verify_context {
	int index;
	int expected_count;
};

static int verify_entry_cb(struct fcb_entry_ctx *ctx, void *arg)
{
	struct verify_context *state = arg;
	uint8_t data[ENTRY_SIZE];
	uint8_t expected;
	int rc;

	if (state->index >= state->expected_count) {
		return -EOVERFLOW;
	}

	if (ctx->loc.fe_data_len != ENTRY_SIZE) {
		return -EMSGSIZE;
	}

	rc = flash_area_read(ctx->fap,
			     FCB_ENTRY_FA_DATA_OFF(ctx->loc),
			     data, sizeof(data));
	if (rc != 0) {
		return rc;
	}

	/* Every byte in entry N should contain N's pattern. */
	expected = (uint8_t)state->index;

	for (size_t i = 0; i < sizeof(data); i++) {
		if (data[i] != expected) {
			TC_PRINT("Entry %d: byte %zu is 0x%02x, expected 0x%02x\n",
				 state->index, i, data[i], expected);

			return -EILSEQ;
		}
	}

	state->index++;

	return 0;
}

static void verify_committed_entries(int expected_count)
{
	struct verify_context state = {
		.index = 0,
		.expected_count = expected_count,
	};
	int rc;

	rc = fcb_walk(&powercut_fcb, NULL,
		      verify_entry_cb, &state);

	zassert_ok(rc, "Entry verification failed: %d", rc);

	zassert_equal(state.index, expected_count,
		      "Expected %d entries, found %d",
		      expected_count, state.index);

	TC_PRINT("Verified %d committed entries\n", state.index);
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

/* ---- Regression Test 2 ---- */
ZTEST(fcb_powercut, test_incomplete_sector_header_metadata)
{
	struct flash_sector *first_sector;
	struct flash_sector *next_sector;
	struct fcb_disk_area header;
	int appends = 0;
	int rc;

	/* Pass 1: find when FCB opens the second sector. */
	zassert_ok(fcb_reinit());

	first_sector = powercut_fcb.f_active.fe_sector;

	while (powercut_fcb.f_active.fe_sector == first_sector) {
		zassert_true(appends < MAX_TEST_APPENDS,
			     "Sector transition not reached");

		zassert_ok(fcb_put(0x44));
		appends++;
	}

	next_sector = powercut_fcb.f_active.fe_sector;

	TC_PRINT("Sector transition at append #%d\n", appends);

	/* Pass 2: restore the state before the sector transition. */
	test_fcb_wipe();
	zassert_ok(fcb_reinit());

	for (int i = 0; i < appends - 1; i++) {
		zassert_ok(fcb_put(0x44));
	}

	/*
	 * Write only four bytes of the next sector header.
	 * This leaves a complete magic field, but the version
	 * and sector ID should remain erased.
	 */
	power_cut_during_next_write(4);

	(void)fcb_put(0x44);

	power_restore();

	/* Read the damaged header directly from flash. */
	zassert_ok(flash_area_read(powercut_fcb.fap,
				  next_sector->fs_off,
				  &header, sizeof(header)));

	/* Verify that the intended partial-write state exists. */
	zassert_equal(header.fd_magic, powercut_fcb.f_magic,
		      "Header magic was not completely written");

	zassert_equal(header.fd_ver, 0xFF,
		      "Header version is not erased");

	zassert_equal(header.fd_id, 0xFFFF,
		      "Header sector ID is not erased");

	/* Simulate a reboot without erasing the flash. */
	rc = fcb_reinit();

	TC_PRINT("fcb_init after incomplete metadata = %d\n", rc);

	zassert_ok(rc, "FCB initialization failed: %d", rc);

	/*
	 * The incomplete second sector must not become
	 * the oldest valid sector.
	 */
	zassert_true(powercut_fcb.f_oldest == first_sector,
		     "Incomplete header corrupted sector ordering");

	/* Previously committed entries must remain accessible. */
	zassert_equal(fcb_count(), appends - 1,
		      "Committed entries lost after recovery");
}

/*******Regression Test 3*************/
ZTEST(fcb_powercut, test_committed_data_preservation)
{
	struct flash_sector *first_sector;
	int appends = 0;
	int rc;

	/*
	 * Pass 1:
	 * Find the append that opens the next sector.
	 */
	zassert_ok(fcb_reinit());

	first_sector = powercut_fcb.f_active.fe_sector;

	while (powercut_fcb.f_active.fe_sector == first_sector) {
		zassert_true(appends < MAX_TEST_APPENDS,
			     "Sector transition not reached");

		zassert_ok(fcb_put(0x44));
		appends++;
	}

	TC_PRINT("Sector transition at append #%d\n", appends);

	/*
	 * Pass 2:
	 * Erase and recreate the state before the transition.
	 */
	test_fcb_wipe();
	zassert_ok(fcb_reinit());

	for (int i = 0; i < appends - 1; i++) {
		zassert_ok(fcb_put((uint8_t)i));
	}

	/* Verify all entries before injecting the power cut. */
	verify_committed_entries(appends - 1);

	/*
	 * Interrupt the next sector-header write
	 * after two bytes, as in Test 1.
	 */
	power_cut_during_next_write(2);

	(void)fcb_put(0xAA);

	power_restore();

	/*
	 * Simulate reboot without erasing flash.
	 */
	rc = fcb_reinit();

	TC_PRINT("fcb_init after torn header = %d\n", rc);

	zassert_ok(rc,
		   "FCB failed to recover before data verification: %d",
		   rc);

	/*
	 * Verify all committed entries survived the restart.
	 * The interrupted append must not be counted.
	 */
	verify_committed_entries(appends - 1);
}

/*
 * Investigation-only sweep:
 * Interrupt a sector-header write after 1 through 8 bytes.
 */
ZTEST(fcb_powercut, test_sector_header_byte_sweep)
{
	struct flash_sector *first_sector;
	struct flash_sector *next_sector;
	uint8_t header[sizeof(struct fcb_disk_area)];
	int transition = 0;
	int rc;

	/*
	 * Pass 1: find the append that opens the next sector.
	 * The test fixture has already erased flash.
	 */
	zassert_ok(fcb_reinit());

	first_sector = powercut_fcb.f_active.fe_sector;

	while (powercut_fcb.f_active.fe_sector == first_sector) {
		zassert_true(transition < MAX_TEST_APPENDS,
			     "Sector transition not reached");

		zassert_ok(fcb_put(0x44));
		transition++;
	}

	next_sector = powercut_fcb.f_active.fe_sector;

	TC_PRINT("SWEEP: sector transition at append #%d\n",
		 transition);

	TC_PRINT("SWEEP: cut,init_rc,oldest_sector,entry_count,header_hex\n");

	/*
	 * Pass 2: repeat the experiment for each cut position.
	 */
	for (uint32_t cut = 1; cut <= sizeof(header); cut++) {
		int oldest_idx = -1;
		int count = -1;

		/* Restore a clean flash state for this run. */
		power_restore();
		test_fcb_wipe();
		zassert_ok(fcb_reinit());

		/* Replay entries before the sector transition. */
		for (int i = 0; i < transition - 1; i++) {
			zassert_ok(fcb_put(0x44));
		}

		/* Interrupt the next header write after cut bytes. */
		power_cut_during_next_write(cut);

		(void)fcb_put(0x44);

		/* The power-cut condition must end before reboot. */
		power_restore();

		/* Inspect what was actually programmed. */
		zassert_ok(flash_area_read(
			powercut_fcb.fap,
			next_sector->fs_off,
			header,
			sizeof(header)));

		/* Rebuild runtime state without wiping flash. */
		rc = fcb_reinit();

		if (rc == 0) {
			if (powercut_fcb.f_oldest != NULL) {
				oldest_idx =
					(int)(powercut_fcb.f_oldest -
					      test_fcb_sector);
			}

			count = fcb_count();
		}

		/* Print one result row per interruption point. */
		TC_PRINT("SWEEP: %u,%d,%d,%d,",
			 cut, rc, oldest_idx, count);

		for (size_t i = 0; i < sizeof(header); i++) {
			TC_PRINT("%02x", header[i]);
		}

		TC_PRINT("\n");
	}

}
