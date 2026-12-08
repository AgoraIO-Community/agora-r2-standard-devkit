/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BK7259_GIMBAL_STATS_H_
#define BK7259_GIMBAL_STATS_H_

#include "bk7259_gimbal.h"

typedef enum {
    BK7259_RUN_STAT_STARTED,
    BK7259_RUN_STAT_DONE,
    BK7259_RUN_STAT_REJECTED,
    BK7259_RUN_STAT_FAULT,
    BK7259_RUN_STAT_TIMEOUT,
    BK7259_RUN_STAT_SUPERSEDED,
    BK7259_RUN_STAT_STALE,
    BK7259_RUN_STAT_BAD,
} bk7259_run_stat_event_t;

typedef struct {
    uint32_t sent_at;
    uint8_t control;
    bool pending;
    bool previous_run;
    bool latency_uncertain;
} bk7259_gimbal_stats_power_request_t;

/* Owned by the UART worker or accessed under its mailbox lock. */
typedef struct {
    bk7259_gimbal_stats_snapshot_t snapshot;
    uint32_t power_latency_histogram[BK7259_GIMBAL_STATS_POWER_WINDOW_MS + 1U];
    uint32_t run_start_times[BK7259_GIMBAL_RUN_MEDIAN_WINDOW];
    uint32_t run_done_times[BK7259_GIMBAL_RUN_MEDIAN_WINDOW];
    uint32_t run_sent_at;
    bk7259_gimbal_test_stage_t run_stage;
    uint8_t run_id;
    bool run_started;
    bk7259_gimbal_stats_power_request_t power_request;
    bk7259_gimbal_stats_power_request_t expired_power_request;
    uint32_t started_at;
    bk7259_gimbal_test_stage_t test_stage;
    uint32_t last_test_motion_tx_at;
    bool has_test_motion_tx;
} bk7259_gimbal_stats_t;

void bk7259_gimbal_stats_reset(bk7259_gimbal_stats_t *stats, uint32_t now);
void bk7259_gimbal_stats_run_tx(bk7259_gimbal_stats_t *stats, uint8_t id, uint32_t now, bool sent);
/* The worker checks the action ID and expected final pose before reporting an event. */
void bk7259_gimbal_stats_run_event(bk7259_gimbal_stats_t *stats, bk7259_run_stat_event_t event,
                                  uint32_t now);
/* Select the test stage for the next send attempt. Outstanding requests keep
 * the stage they were sent in, even after switching or leaving the test. */
void bk7259_gimbal_stats_stage(bk7259_gimbal_stats_t *stats, bk7259_gimbal_test_stage_t stage);
void bk7259_gimbal_stats_tick(bk7259_gimbal_stats_t *stats, uint32_t now);
void bk7259_gimbal_stats_power_tx(bk7259_gimbal_stats_t *stats, uint32_t now,
                                 uint8_t control, bool sent);
void bk7259_gimbal_stats_power_reply(bk7259_gimbal_stats_t *stats, uint32_t now, uint8_t code);
void bk7259_gimbal_stats_power_bad_reply(bk7259_gimbal_stats_t *stats);
void bk7259_gimbal_stats_snapshot(bk7259_gimbal_stats_t *stats, uint32_t now,
                                 bk7259_gimbal_stats_snapshot_t *output);

#endif
