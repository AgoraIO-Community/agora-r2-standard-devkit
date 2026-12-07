/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BK7259_GIMBAL_RUN_H_
#define BK7259_GIMBAL_RUN_H_

#include "bk7259_gimbal.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    BK7259_RUN_OPENING,
    BK7259_RUN_LISTENING,
    BK7259_RUN_SPEAKING,
    BK7259_RUN_HAPPY,
    BK7259_RUN_SAD,
    BK7259_RUN_ANGRY,
    BK7259_RUN_SURPRISED,
    BK7259_RUN_LIMIT,
    BK7259_RUN_HOME,
    BK7259_RUN_TARGET,
    BK7259_RUN_LIMIT_STEP,
} bk7259_run_kind_t;

typedef enum {
    BK7259_RUN_RUNNING = 0,
    BK7259_RUN_REJECTED = 1,
    BK7259_RUN_DONE = 2,
    BK7259_RUN_FAULT = 3,
} bk7259_run_state_t;

typedef struct {
    uint32_t duration_ms;
    uint8_t steps, repeats;
    int16_t pan, pitch;
    int16_t pan_min, pan_max, pitch_min, pitch_max;
} bk7259_run_plan_t;

typedef struct {
    uint8_t id, state, reason, step, cycle;
    int16_t pan, pitch;
} bk7259_run_event_t;

typedef struct {
    uint8_t axes; /* 1 = pan, 2 = pitch, 3 = both. */
    int16_t pan, pitch;
    uint16_t move_ms, hold_ms;
} bk7259_run_step_t;

/* RUN and EA payloads exclude the frame header, one-byte LEN and CRC.
 * Angles throughout are signed tenths of a degree. Zero length means failure. */
uint8_t bk7259_run_encode_steps(const bk7259_run_step_t *steps, size_t count, uint8_t id,
                                int16_t from_pan, int16_t from_pitch, uint8_t *payload,
                                size_t capacity, bk7259_run_plan_t *plan);
uint8_t bk7259_run_encode(bk7259_run_kind_t kind, uint8_t id, int16_t from_pan, int16_t from_pitch,
                          uint8_t *payload, size_t capacity, bk7259_run_plan_t *plan);
void bk7259_run_limit_targets(bk7259_gimbal_limit_step_t steps[BK7259_GIMBAL_LIMIT_STEP_COUNT]);
bool bk7259_run_decode(const uint8_t *payload, size_t length, bk7259_run_event_t *event);

#endif /* BK7259_GIMBAL_RUN_H_ */
