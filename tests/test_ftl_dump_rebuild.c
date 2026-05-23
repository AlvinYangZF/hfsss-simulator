#include "ftl/ftl_dump.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_flat_l2p_dump_round_trip(void)
{
    struct ftl_dump_l2p_record records[2];
    struct ftl_dump_rebuild_ctx rebuild;
    union ppn ppn;

    memset(records, 0, sizeof(records));
    memset(&rebuild, 0, sizeof(rebuild));
    records[0].lba = 5;
    records[0].ppn_raw = 0x100;
    records[0].sequence = 10;
    records[1].lba = 7;
    records[1].ppn_raw = 0x200;
    records[1].sequence = 11;

    assert(ftl_dump_rebuild_init(&rebuild, 128) == HFSSS_OK);
    assert(ftl_dump_rebuild_apply_l2p_records(&rebuild, records, 2) == HFSSS_OK);
    assert(ftl_dump_rebuild_lookup(&rebuild, 5, &ppn) == HFSSS_OK);
    assert(ppn.raw == 0x100);
    assert(ftl_dump_rebuild_lookup(&rebuild, 7, &ppn) == HFSSS_OK);
    assert(ppn.raw == 0x200);
    ftl_dump_rebuild_cleanup(&rebuild);
}

static void test_flat_l2p_zero_ppn_requires_valid_flag(void)
{
    struct ftl_dump_l2p_record record;
    struct ftl_dump_rebuild_ctx rebuild;
    union ppn ppn;

    memset(&record, 0, sizeof(record));
    memset(&rebuild, 0, sizeof(rebuild));
    record.lba = 3;
    record.sequence = 5;
    record.flags = FTL_DUMP_L2P_FLAG_VALID;

    assert(ftl_dump_rebuild_init(&rebuild, 16) == HFSSS_OK);
    assert(ftl_dump_rebuild_apply_l2p_records(&rebuild, &record, 1) == HFSSS_OK);
    assert(ftl_dump_rebuild_lookup(&rebuild, 3, &ppn) == HFSSS_OK);
    assert(ppn.raw == 0);
    ftl_dump_rebuild_cleanup(&rebuild);
}

static void test_multilevel_map_page_rebuild(void)
{
    struct ftl_dump_map_dir_record dir;
    struct ftl_dump_map_page_record page;
    struct ftl_dump_rebuild_ctx rebuild;
    union ppn ppn;

    memset(&dir, 0, sizeof(dir));
    memset(&page, 0, sizeof(page));
    memset(&rebuild, 0, sizeof(rebuild));
    dir.map_page_id = 2;
    dir.base_lba = 1024;
    dir.entry_count = 512;
    dir.sequence = 50;

    page.map_page_id = 2;
    page.base_lba = 1024;
    page.entry_count = 512;
    page.entries[3].lba_delta = 3;
    page.entries[3].ppn_raw = 0x345;
    page.entries[3].sequence = 51;
    page.entries[3].state = FTL_DUMP_MAP_PRESENT;

    assert(ftl_dump_rebuild_init(&rebuild, 4096) == HFSSS_OK);
    assert(ftl_dump_rebuild_apply_map_pages(&rebuild, &dir, 1, &page, 1) == HFSSS_OK);
    assert(ftl_dump_rebuild_lookup(&rebuild, 1027, &ppn) == HFSSS_OK);
    assert(ppn.raw == 0x345);
    ftl_dump_rebuild_cleanup(&rebuild);
}

static void test_write_trim_log_sequence_ordering(void)
{
    struct ftl_dump_rebuild_ctx rebuild;
    struct ftl_dump_map_log_record log[3];
    union ppn ppn;

    memset(&rebuild, 0, sizeof(rebuild));
    memset(log, 0, sizeof(log));
    log[0].op = FTL_DUMP_LOG_WRITE;
    log[0].lba = 9;
    log[0].new_ppn_raw = 0x900;
    log[0].sequence = 10;
    log[1].op = FTL_DUMP_LOG_TRIM;
    log[1].lba = 9;
    log[1].sequence = 11;
    log[2].op = FTL_DUMP_LOG_WRITE;
    log[2].lba = 9;
    log[2].new_ppn_raw = 0x901;
    log[2].sequence = 12;

    assert(ftl_dump_rebuild_init(&rebuild, 128) == HFSSS_OK);
    assert(ftl_dump_rebuild_apply_map_log(&rebuild, log, 3) == HFSSS_OK);
    assert(ftl_dump_rebuild_lookup(&rebuild, 9, &ppn) == HFSSS_OK);
    assert(ppn.raw == 0x901);
    ftl_dump_rebuild_cleanup(&rebuild);
}

static void test_sb_journal_mirror_replay(void)
{
    struct ftl_dump_rebuild_ctx rebuild;
    struct ftl_dump_sb_journal_record jrnl[2];
    union ppn ppn;

    memset(&rebuild, 0, sizeof(rebuild));
    memset(jrnl, 0, sizeof(jrnl));
    jrnl[0].sequence = 20;
    jrnl[0].op = FTL_DUMP_JOURNAL_WRITE;
    jrnl[0].lba = 33;
    jrnl[0].ppn_raw = 0x3300;
    jrnl[0].length = 1;

    jrnl[1].sequence = 21;
    jrnl[1].op = FTL_DUMP_JOURNAL_TRIM_RANGE;
    jrnl[1].lba = 33;
    jrnl[1].length = 1;

    assert(ftl_dump_rebuild_init(&rebuild, 128) == HFSSS_OK);
    assert(ftl_dump_rebuild_apply_sb_journal(&rebuild, jrnl, 2) == HFSSS_OK);
    assert(ftl_dump_rebuild_lookup(&rebuild, 33, &ppn) == HFSSS_ERR_NOENT);
    ftl_dump_rebuild_cleanup(&rebuild);
}

static void test_p2l_rebuild_from_final_l2p(void)
{
    struct ftl_dump_rebuild_ctx rebuild;
    u64 lba;

    memset(&rebuild, 0, sizeof(rebuild));
    assert(ftl_dump_rebuild_init(&rebuild, 128) == HFSSS_OK);
    assert(ftl_dump_rebuild_force_set(&rebuild, 40, 0x4000, 10) == HFSSS_OK);
    assert(ftl_dump_rebuild_force_set(&rebuild, 41, 0x4001, 11) == HFSSS_OK);
    assert(ftl_dump_rebuild_p2l(&rebuild) == HFSSS_OK);
    assert(ftl_dump_rebuild_p2l_lookup(&rebuild, 0x4000, &lba) == HFSSS_OK);
    assert(lba == 40);
    assert(ftl_dump_rebuild_p2l_lookup(&rebuild, 0x4001, &lba) == HFSSS_OK);
    assert(lba == 41);
    ftl_dump_rebuild_cleanup(&rebuild);
}

static void test_p2l_debug_mismatch_is_reported_not_applied(void)
{
    struct ftl_dump_rebuild_ctx rebuild;
    struct ftl_dump_p2l_debug_record dbg;
    struct ftl_dump_rebuild_report report;
    u64 lba;

    memset(&rebuild, 0, sizeof(rebuild));
    memset(&dbg, 0, sizeof(dbg));
    memset(&report, 0, sizeof(report));
    dbg.ppn_raw = 0x5000;
    dbg.lba = 99;

    assert(ftl_dump_rebuild_init(&rebuild, 128) == HFSSS_OK);
    assert(ftl_dump_rebuild_force_set(&rebuild, 50, 0x5000, 10) == HFSSS_OK);
    assert(ftl_dump_rebuild_p2l(&rebuild) == HFSSS_OK);
    assert(ftl_dump_rebuild_compare_p2l_debug(&rebuild, &dbg, 1, &report) == HFSSS_OK);
    assert(report.p2l_debug_mismatches == 1);
    assert(ftl_dump_rebuild_p2l_lookup(&rebuild, 0x5000, &lba) == HFSSS_OK);
    assert(lba == 50);
    ftl_dump_rebuild_cleanup(&rebuild);
}

static void test_rebuild_report_json_contains_keys(void)
{
    struct ftl_dump_rebuild_report report;
    char json[512];

    memset(&report, 0, sizeof(report));
    memset(json, 0, sizeof(json));
    report.l2p_valid = 3;
    report.p2l_debug_mismatches = 1;

    assert(ftl_dump_rebuild_report_json(&report, json, sizeof(json)) == HFSSS_OK);
    assert(strstr(json, "\"l2p_valid\"") != NULL);
    assert(strstr(json, "\"p2l_debug_mismatches\"") != NULL);
    assert(strstr(json, "\"crc_failures\"") != NULL);
}

int main(void)
{
    test_flat_l2p_dump_round_trip();
    test_flat_l2p_zero_ppn_requires_valid_flag();
    test_multilevel_map_page_rebuild();
    test_write_trim_log_sequence_ordering();
    test_sb_journal_mirror_replay();
    test_p2l_rebuild_from_final_l2p();
    test_p2l_debug_mismatch_is_reported_not_applied();
    test_rebuild_report_json_contains_keys();
    return 0;
}
