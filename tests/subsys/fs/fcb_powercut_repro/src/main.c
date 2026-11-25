/*
 * Power-loss recovery repros for ZMS and FCB on native_sim.
 *
 * A power cut is simulated with the flash simulator's own thresholds
 * (flash_sim_thresholds: max_write_calls / max_len), the same mechanism
 * tests/subsys/kvss/zms uses in test_zms_corrupted_write: the next
 * flash_write() programs only its first N bytes, and every write after it is
 * dropped. The store is then re-mounted from a zeroed struct, as after a
 * reset.
 *
 * Partition: storage_partition of native_sim (16 KiB, 4 KiB erase sectors,
 * write-block-size 1).
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/stats/stats.h>
#include <zephyr/kvss/zms.h>
#include <zephyr/fs/fcb.h>

#define AREA_ID     PARTITION_ID(storage_partition)
#define AREA_DEV    PARTITION_DEVICE(storage_partition)
#define AREA_OFFSET PARTITION_OFFSET(storage_partition)
#define AREA_SIZE   PARTITION_SIZE(storage_partition)
#define SECTOR_SIZE 4096

/* ---- power-cut helpers (flash simulator thresholds) ---- */

struct stat_find {
	const char *name;
	uint32_t *ptr;
};

static int stat_walk(struct stats_hdr *hdr, void *arg, const char *name, uint16_t off)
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

	zassert_not_null(hdr, "no stats group %s", group);
	(void)stats_walk(hdr, stat_walk, &f);
	zassert_not_null(f.ptr, "no stat %s", name);
	return f.ptr;
}

/* The next flash_write() programs only its first @p bytes; all later writes
 * are dropped (power is gone).
 */
static void power_cut_during_next_write(uint32_t bytes)
{
	uint32_t calls = *stat_ptr("flash_sim_stats", "flash_write_calls");

	*stat_ptr("flash_sim_thresholds", "max_len") = bytes;
	*stat_ptr("flash_sim_thresholds", "max_write_calls") = calls + 1;
}

static void power_restore(void)
{
	*stat_ptr("flash_sim_thresholds", "max_write_calls") = 0;
	*stat_ptr("flash_sim_thresholds", "max_len") = 0;
}

static void erase_area(void)
{
	const struct flash_area *fa;

	zassert_ok(flash_area_open(AREA_ID, &fa));
	zassert_ok(flash_area_flatten(fa, 0, fa->fa_size));
	flash_area_close(fa);
}

static void before(void *f)
{
	ARG_UNUSED(f);
	power_restore();
	erase_area();
}

ZTEST_SUITE(powercut, NULL, NULL, before, NULL, NULL);

/* ---- FCB ---- */

static struct fcb fcb;
static struct flash_sector sectors[AREA_SIZE / SECTOR_SIZE];

static int fcb_reinit(void)
{
	uint32_t cnt = ARRAY_SIZE(sectors);
	int rc;

	memset(&fcb, 0, sizeof(fcb));
	rc = flash_area_get_sectors(AREA_ID, &cnt, sectors);
	if (rc) {
		return rc;
	}
	fcb.f_magic = 0x12345678;
	fcb.f_version = 1;
	fcb.f_sector_cnt = cnt;
	fcb.f_scratch_cnt = 0;
	fcb.f_sectors = sectors;
	return fcb_init(AREA_ID, &fcb);
}

static int fcb_put(size_t len, uint8_t fill)
{
	static uint8_t buf[256];
	struct fcb_entry loc;
	int rc;

	memset(buf, fill, len);
	rc = fcb_append(&fcb, len, &loc);
	if (rc) {
		return rc;
	}
	rc = flash_area_write(fcb.fap, FCB_ENTRY_FA_DATA_OFF(loc), buf, len);
	if (rc) {
		return rc;
	}
	return fcb_append_finish(&fcb, &loc);
}

static int count_cb(struct fcb_entry_ctx *ctx, void *arg)
{
	ARG_UNUSED(ctx);
	(*(int *)arg)++;
	return 0;
}

static int fcb_count(void)
{
	int n = 0;

	zassert_ok(fcb_walk(&fcb, NULL, count_cb, &n));
	return n;
}

/*
 * Fill the first sector until an append opens the next one, which writes that
 * sector's header first. Power is lost two bytes into the header.
 */
ZTEST(powercut, test_fcb_init_after_torn_sector_header)
{
	struct flash_sector *first;
	int appends = 0;
	int rc;

	/* Pass 1: find which append opens the second sector. */
	zassert_ok(fcb_reinit());
	first = fcb.f_active.fe_sector;
	while (fcb.f_active.fe_sector == first) {
		zassert_ok(fcb_put(100, 0x44));
		appends++;
	}
	TC_PRINT("append #%d opens the second sector\n", appends);

	/* Pass 2: same sequence, power lost during that append's header write. */
	erase_area();
	zassert_ok(fcb_reinit());
	for (int i = 0; i < appends - 1; i++) {
		zassert_ok(fcb_put(100, 0x44));
	}
	power_cut_during_next_write(2);
	(void)fcb_put(100, 0x44);
	power_restore();

	/* Reset. */
	rc = fcb_reinit();
	TC_PRINT("fcb_init after torn sector header = %d\n", rc);
	zassert_ok(rc, "fcb_init fails after a torn sector header: %d", rc);
	zassert_equal(fcb_count(), appends - 1, "committed entries lost");
	zassert_ok(fcb_put(100, 0x55), "cannot append after recovery");
}
