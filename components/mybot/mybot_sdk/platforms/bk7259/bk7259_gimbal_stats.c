/* SPDX-License-Identifier: Apache-2.0 */
#include "bk7259_gimbal_stats.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

static bk7259_gimbal_test_counts_t *test_counts_for(bk7259_gimbal_stats_t *stats,
                                                   bk7259_gimbal_test_stage_t stage)
{
    if (stage == BK7259_GIMBAL_TEST_NONE || (unsigned int)stage >= BK7259_GIMBAL_TEST_STAGE_COUNT)
        return NULL;
    return &stats->snapshot.test_counts[stage];
}

static void record_run_time(bk7259_gimbal_run_latency_t *latency, uint32_t *recent, uint32_t elapsed)
{
    if (!latency->samples || elapsed < latency->minimum_ms)
        latency->minimum_ms = elapsed;
    if (elapsed > latency->maximum_ms)
        latency->maximum_ms = elapsed;
    recent[latency->samples % BK7259_GIMBAL_RUN_MEDIAN_WINDOW] = elapsed;
    ++latency->samples;
    latency->total_ms += elapsed;
}

static void count_run_event(bk7259_gimbal_run_counts_t *counts, bk7259_run_stat_event_t event)
{
    switch (event) {
    case BK7259_RUN_STAT_STARTED: ++counts->started; return;
    case BK7259_RUN_STAT_DONE: ++counts->done; break;
    case BK7259_RUN_STAT_REJECTED: ++counts->rejected; break;
    case BK7259_RUN_STAT_FAULT: ++counts->fault; break;
    case BK7259_RUN_STAT_TIMEOUT: ++counts->timeout; break;
    case BK7259_RUN_STAT_SUPERSEDED: ++counts->superseded; break;
    default: return;
    }
    --counts->pending;
}

void bk7259_gimbal_stats_run_event(bk7259_gimbal_stats_t *stats, bk7259_run_stat_event_t event,
                                  uint32_t now)
{
    bk7259_gimbal_run_stats_t *run = &stats->snapshot.run;
    if (event == BK7259_RUN_STAT_STALE || event == BK7259_RUN_STAT_BAD) {
        if (event == BK7259_RUN_STAT_STALE)
            ++run->stale;
        else
            ++run->bad;
        return;
    }
    if (!stats->run_id || (event == BK7259_RUN_STAT_STARTED && stats->run_started))
        return;
    uint32_t elapsed = now - stats->run_sent_at;
    if (event == BK7259_RUN_STAT_STARTED) {
        record_run_time(&run->start_latency, stats->run_start_times, elapsed);
        stats->run_started = true;
    } else {
        if (event == BK7259_RUN_STAT_DONE)
            record_run_time(&run->done_latency, stats->run_done_times, elapsed);
        stats->run_id = 0;
    }
    count_run_event(&run->counts, event);
    bk7259_gimbal_test_counts_t *stage = test_counts_for(stats, stats->run_stage);
    if (stage)
        count_run_event(&stage->run, event);
}

void bk7259_gimbal_stats_run_tx(bk7259_gimbal_stats_t *stats, uint8_t id, uint32_t now, bool sent)
{
    bk7259_gimbal_run_counts_t *counts = &stats->snapshot.run.counts;
    bk7259_gimbal_test_counts_t *stage = test_counts_for(stats, stats->test_stage);
    if (!sent) {
        ++counts->tx_failed;
        if (stage)
            ++stage->run.tx_failed;
        return;
    }
    bk7259_gimbal_stats_run_event(stats, BK7259_RUN_STAT_SUPERSEDED, now);
    stats->run_id = id;
    stats->run_sent_at = now;
    stats->run_stage = stats->test_stage;
    stats->run_started = false;
    ++counts->tx;
    ++counts->pending;
    if (stage) {
        ++stage->run.tx;
        ++stage->run.pending;
        if (stats->has_test_motion_tx) {
            uint32_t gap = now - stats->last_test_motion_tx_at;
            if (!stage->motion_pairs || gap < stage->min_motion_gap_ms)
                stage->min_motion_gap_ms = gap;
            ++stage->motion_pairs;
        }
        stats->last_test_motion_tx_at = now;
        stats->has_test_motion_tx = true;
    }
}

static void expire_power_request(bk7259_gimbal_stats_t *stats)
{
    bk7259_gimbal_stats_power_request_t *request = &stats->power_request;
    if (!request->previous_run) {
        bk7259_gimbal_power_counts_t *counts = &stats->snapshot.power.groups[request->control];
        --counts->pending;
        ++counts->expired;
    }
    stats->expired_power_request = *request;
    request->pending = false;
}

static void advance_power(bk7259_gimbal_stats_t *stats, uint32_t now)
{
    if (stats->power_request.pending &&
        now - stats->power_request.sent_at > BK7259_GIMBAL_STATS_POWER_WINDOW_MS)
        expire_power_request(stats);
    /* Leave an additional reply window for recognizing a possible late E6
     * when another command was already sent. */
    if (stats->expired_power_request.pending &&
        now - stats->expired_power_request.sent_at > 2U * BK7259_GIMBAL_STATS_POWER_WINDOW_MS)
        stats->expired_power_request.pending = false;
}

void bk7259_gimbal_stats_tick(bk7259_gimbal_stats_t *stats, uint32_t now)
{
    stats->snapshot.window_ms = now - stats->started_at;
    advance_power(stats, now);

}

void bk7259_gimbal_stats_reset(bk7259_gimbal_stats_t *stats, uint32_t now)
{
    bk7259_gimbal_stats_tick(stats, now);
    memset(&stats->snapshot, 0, sizeof(stats->snapshot));
    stats->run_id = 0;
    memset(stats->power_latency_histogram, 0, sizeof(stats->power_latency_histogram));
    stats->power_request.previous_run = true;
    stats->expired_power_request.previous_run = true;
    stats->test_stage = BK7259_GIMBAL_TEST_NONE;
    stats->has_test_motion_tx = false;
    stats->started_at = now;
}

void bk7259_gimbal_stats_stage(bk7259_gimbal_stats_t *stats, bk7259_gimbal_test_stage_t stage)
{
    if (stats->test_stage != stage)
        stats->has_test_motion_tx = false;
    stats->test_stage = stage;
}

void bk7259_gimbal_stats_power_tx(bk7259_gimbal_stats_t *stats, uint32_t now,
                                 uint8_t control, bool sent)
{
    if (control >= BK7259_GIMBAL_POWER_GROUP_COUNT)
        return;
    advance_power(stats, now);
    bk7259_gimbal_power_counts_t *counts = &stats->snapshot.power.groups[control];
    if (!sent) {
        ++counts->tx_failed;
        return;
    }
    ++counts->tx;
    ++counts->pending;
    if (stats->power_request.pending)
        expire_power_request(stats);
    stats->power_request = (bk7259_gimbal_stats_power_request_t){
        .sent_at = now,
        .control = control,
        .pending = true,
    };
}

void bk7259_gimbal_stats_power_bad_reply(bk7259_gimbal_stats_t *stats)
{
    ++stats->snapshot.power.bad_reply;
}

static void record_power_latency(bk7259_gimbal_stats_t *stats, uint32_t elapsed)
{
    bk7259_gimbal_power_stats_t *power = &stats->snapshot.power;
    if (!power->latency_samples || elapsed < power->latency_min_ms)
        power->latency_min_ms = elapsed;
    if (elapsed > power->latency_max_ms)
        power->latency_max_ms = elapsed;
    ++power->latency_samples;
    power->latency_total_ms += elapsed;
    ++stats->power_latency_histogram[elapsed];
}

void bk7259_gimbal_stats_power_reply(bk7259_gimbal_stats_t *stats, uint32_t now, uint8_t code)
{
    advance_power(stats, now);
    if (code != 0 && code != 2) {
        bk7259_gimbal_stats_power_bad_reply(stats);
        return;
    }

    bk7259_gimbal_power_stats_t *power = &stats->snapshot.power;
    bk7259_gimbal_stats_power_request_t *previous = &stats->expired_power_request;
    bk7259_gimbal_stats_power_request_t *request = &stats->power_request;
    if (previous->pending) {
        previous->pending = false;
        if (previous->previous_run)
            ++power->suppressed;
        else
            ++power->late;
        /* An old E6 has no identifier. Keep the current request open without
         * treating a subsequent reply as a latency sample for it. */
        request->latency_uncertain = request->pending;
        return;
    }
    if (!request->pending) {
        ++power->unmatched;
        return;
    }
    request->pending = false;
    if (request->previous_run) {
        ++power->suppressed;
        return;
    }

    bk7259_gimbal_power_counts_t *counts = &power->groups[request->control];
    --counts->pending;
    if (code == 0) {
        ++counts->accepted;
        ++power->e6_00;
    } else {
        ++counts->rejected;
        ++power->e6_02;
    }
    if (!request->latency_uncertain)
        record_power_latency(stats, now - request->sent_at);
}

static uint32_t latency_median_twice(const uint32_t *histogram, uint32_t samples,
                                     uint32_t min_ms, uint32_t max_ms)
{
    if (!samples)
        return 0;
    uint32_t lower_rank = (samples - 1U) / 2U;
    uint32_t upper_rank = samples / 2U;
    uint32_t median = 0;
    uint64_t seen = 0;
    for (uint32_t ms = min_ms; ms <= max_ms; ++ms) {
        uint64_t next = seen + histogram[ms];
        if (seen <= lower_rank && lower_rank < next)
            median = ms;
        if (upper_rank < next)
            return median + ms;
        seen = next;
    }
    return median;
}

static int compare_ms(const void *left, const void *right)
{
    uint32_t a = *(const uint32_t *)left, b = *(const uint32_t *)right;
    return (a > b) - (a < b);
}

static uint32_t run_median_twice(const uint32_t *recent, uint32_t samples)
{
    if (!samples)
        return 0;
    uint32_t sorted[BK7259_GIMBAL_RUN_MEDIAN_WINDOW];
    size_t n = samples < BK7259_GIMBAL_RUN_MEDIAN_WINDOW ? samples : BK7259_GIMBAL_RUN_MEDIAN_WINDOW;
    memcpy(sorted, recent, n * sizeof(sorted[0]));
    qsort(sorted, n, sizeof(sorted[0]), compare_ms);
    return sorted[(n - 1) / 2] + sorted[n / 2];
}

void bk7259_gimbal_stats_snapshot(bk7259_gimbal_stats_t *stats, uint32_t now,
                                 bk7259_gimbal_stats_snapshot_t *output)
{
    bk7259_gimbal_stats_tick(stats, now);
    *output = stats->snapshot;
    output->run.start_latency.median_twice_ms = run_median_twice(stats->run_start_times,
                                                                 output->run.start_latency.samples);
    output->run.done_latency.median_twice_ms = run_median_twice(stats->run_done_times,
                                                                output->run.done_latency.samples);
    bk7259_gimbal_power_stats_t *power = &output->power;
    power->latency_median_twice_ms = latency_median_twice(stats->power_latency_histogram,
        power->latency_samples, power->latency_min_ms, power->latency_max_ms);
}
