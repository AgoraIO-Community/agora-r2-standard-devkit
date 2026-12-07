/* SPDX-License-Identifier: Apache-2.0 */
#include "bk7259_gimbal_stats.h"

#include <assert.h>
#include <stdio.h>

static void test_power_counts_and_latency(void)
{
    bk7259_gimbal_stats_t stats = {0};
    bk7259_gimbal_stats_snapshot_t snapshot;
    bk7259_gimbal_stats_reset(&stats, 100);
    bk7259_gimbal_stats_power_tx(&stats, 100, 1, true);
    bk7259_gimbal_stats_power_reply(&stats, 108, 0);
    bk7259_gimbal_stats_power_tx(&stats, 200, 0, true);
    bk7259_gimbal_stats_power_reply(&stats, 213, 0);
    bk7259_gimbal_stats_snapshot(&stats, 214, &snapshot);
    assert(snapshot.power.latency_median_twice_ms == 21);

    bk7259_gimbal_stats_power_tx(&stats, 300, 1, true);
    bk7259_gimbal_stats_power_reply(&stats, 312, 2);
    bk7259_gimbal_stats_power_tx(&stats, 400, 0, false);
    bk7259_gimbal_stats_power_tx(&stats, 600, 1, true);
    bk7259_gimbal_stats_power_bad_reply(&stats);
    bk7259_gimbal_stats_snapshot(&stats, 850, &snapshot);
    assert(snapshot.power.groups[BK7259_GIMBAL_POWER_REQUEST].pending == 1);
    bk7259_gimbal_stats_power_reply(&stats, 870, 0);
    bk7259_gimbal_stats_snapshot(&stats, 900, &snapshot);

    const bk7259_gimbal_power_stats_t *power = &snapshot.power;
    const bk7259_gimbal_power_counts_t *stop = &power->groups[BK7259_GIMBAL_POWER_STOP];
    const bk7259_gimbal_power_counts_t *request = &power->groups[BK7259_GIMBAL_POWER_REQUEST];
    assert(stop->tx == 1 && stop->tx_failed == 1 && stop->accepted == 1);
    assert(stop->pending == 0 && stop->expired == 0 && stop->rejected == 0);
    assert(request->tx == 3 && request->accepted == 1 && request->rejected == 1);
    assert(request->pending == 0 && request->expired == 1 && request->tx_failed == 0);
    assert(power->e6_00 == 2 && power->e6_02 == 1 && power->bad_reply == 1);
    assert(power->late == 1 && power->unmatched == 0);
    assert(power->latency_samples == 3 && power->latency_min_ms == 8);
    assert(power->latency_max_ms == 13 && power->latency_total_ms == 33);
    assert(power->latency_median_twice_ms == 24 && snapshot.run.start_latency.samples == 0);
}

static void test_power_previous_reply_cannot_settle_new_request(void)
{
    bk7259_gimbal_stats_t stats = {0};
    bk7259_gimbal_stats_snapshot_t snapshot;
    bk7259_gimbal_stats_reset(&stats, 100);
    bk7259_gimbal_stats_power_tx(&stats, 100, 1, true);
    bk7259_gimbal_stats_reset(&stats, 105);
    bk7259_gimbal_stats_power_reply(&stats, 110, 0);
    bk7259_gimbal_stats_power_tx(&stats, 200, 1, true);
    bk7259_gimbal_stats_power_tx(&stats, 451, 0, true);
    bk7259_gimbal_stats_power_reply(&stats, 455, 0);
    bk7259_gimbal_stats_snapshot(&stats, 456, &snapshot);
    const bk7259_gimbal_power_stats_t *power = &snapshot.power;
    assert(power->suppressed == 1 && power->late == 1 && power->e6_00 == 0);
    assert(power->groups[BK7259_GIMBAL_POWER_STOP].pending == 1);
    assert(power->groups[BK7259_GIMBAL_POWER_REQUEST].tx == 1);
    assert(power->groups[BK7259_GIMBAL_POWER_REQUEST].expired == 1);
    bk7259_gimbal_stats_power_reply(&stats, 460, 0);
    bk7259_gimbal_stats_snapshot(&stats, 461, &snapshot);
    assert(power->groups[BK7259_GIMBAL_POWER_STOP].accepted == 1);
    assert(power->latency_samples == 0);
}

static void test_power_latency_window_and_wrap(void)
{
    bk7259_gimbal_stats_t stats = {0};
    bk7259_gimbal_stats_snapshot_t snapshot;
    const uint32_t start = UINT32_MAX - 100U;
    bk7259_gimbal_stats_reset(&stats, start);
    bk7259_gimbal_stats_power_tx(&stats, start, 1, true);
    bk7259_gimbal_stats_power_reply(&stats, start + BK7259_GIMBAL_STATS_POWER_WINDOW_MS, 0);
    bk7259_gimbal_stats_power_tx(&stats, start + 1000U, 0, true);
    bk7259_gimbal_stats_power_reply(&stats, start + 1000U, 0);
    bk7259_gimbal_stats_snapshot(&stats, start + 1001U, &snapshot);
    const bk7259_gimbal_power_stats_t *power = &snapshot.power;
    assert(power->latency_min_ms == 0 && power->latency_max_ms == 250);
    assert(power->latency_samples == 2 && power->latency_total_ms == 250);
    assert(power->latency_median_twice_ms == 250);

    bk7259_gimbal_stats_reset(&stats, start + 1010U);
    bk7259_gimbal_stats_snapshot(&stats, start + 1011U, &snapshot);
    assert(power->latency_samples == 0 && power->latency_median_twice_ms == 0);
    assert(power->groups[BK7259_GIMBAL_POWER_STOP].accepted == 0);
}

static void test_run_lifecycle(void)
{
    bk7259_gimbal_stats_t stats = {0};
    bk7259_gimbal_stats_snapshot_t snap;
    uint32_t start = UINT32_MAX - 800;
    bk7259_gimbal_stats_reset(&stats, start);
    bk7259_gimbal_stats_stage(&stats, BK7259_GIMBAL_TEST_HAPPY);
    bk7259_gimbal_stats_run_tx(&stats, 254, start, true);
    bk7259_gimbal_stats_run_event(&stats, BK7259_RUN_STAT_STARTED, start + 10);
    bk7259_gimbal_stats_run_event(&stats, BK7259_RUN_STAT_STARTED, start + 30);
    bk7259_gimbal_stats_stage(&stats, BK7259_GIMBAL_TEST_SAD);
    bk7259_gimbal_stats_run_event(&stats, BK7259_RUN_STAT_DONE, start + 2010);
    bk7259_gimbal_stats_run_tx(&stats, 255, start + 2020, true);
    bk7259_gimbal_stats_run_event(&stats, BK7259_RUN_STAT_SUPERSEDED, start + 2200);
    bk7259_gimbal_stats_run_event(&stats, BK7259_RUN_STAT_STALE, start + 2210);
    bk7259_gimbal_stats_run_tx(&stats, 1, start + 2300, true);
    bk7259_gimbal_stats_run_event(&stats, BK7259_RUN_STAT_DONE, start + 5300);
    bk7259_gimbal_stats_snapshot(&stats, start + 5310, &snap);
    assert(snap.run.counts.tx == 3 && snap.run.counts.started == 1 && snap.run.counts.done == 2);
    assert(snap.run.counts.superseded == 1 && snap.run.counts.pending == 0 && snap.run.stale == 1);
    assert(snap.test_counts[BK7259_GIMBAL_TEST_HAPPY].run.done == 1);
    assert(snap.test_counts[BK7259_GIMBAL_TEST_SAD].run.superseded == 1);
    assert(snap.run.start_latency.median_twice_ms == 20 && snap.run.done_latency.median_twice_ms == 5010);
    assert(snap.run.done_latency.samples == 2 && snap.run.done_latency.maximum_ms == 3000);

    bk7259_gimbal_stats_run_tx(&stats, 2, 6000, true);
    bk7259_gimbal_stats_reset(&stats, 6010);
    bk7259_gimbal_stats_run_event(&stats, BK7259_RUN_STAT_DONE, 6500);
    assert(!stats.snapshot.run.counts.done && !stats.snapshot.run.counts.pending);
    for (unsigned i = 0; i <= BK7259_GIMBAL_RUN_MEDIAN_WINDOW; ++i) {
        uint32_t at = 7000 + 100 * i;
        bk7259_gimbal_stats_run_tx(&stats, (uint8_t)(i + 1), at, true);
        bk7259_gimbal_stats_run_event(&stats, BK7259_RUN_STAT_DONE, at + i);
    }
    bk7259_gimbal_stats_snapshot(&stats, 15000, &snap);
    assert(snap.run.done_latency.samples == 65 && snap.run.done_latency.minimum_ms == 0);
    assert(snap.run.done_latency.median_twice_ms == 65);
}

int main(void)
{
    test_run_lifecycle();
    test_power_counts_and_latency();
    test_power_previous_reply_cannot_settle_new_request();
    test_power_latency_window_and_wrap();
    puts("PASS: EB521 response statistics, overlap, expiry, reset, and capacity");
    return 0;
}
