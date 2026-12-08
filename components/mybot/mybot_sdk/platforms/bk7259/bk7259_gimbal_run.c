/* SPDX-License-Identifier: Apache-2.0 */
#include "bk7259_gimbal_run.h"

#include <stdlib.h>
#include <string.h>

enum { PAN = 1, PITCH = 2, BOTH = 3 };

/* Include both axes in the entry step: taking over a running action must
 * bring the other axis to neutral as well. Subsequent sparse steps hold it. */
static const bk7259_run_step_t opening[] = {
    {BOTH, 35, 0, 250, 0}, {PAN, 0, 0, 250, 0},
};
static const bk7259_run_step_t listening[] = {
    {BOTH, 0, 30, 560, 0}, {PITCH, 0, 0, 560, 0},
};
static const bk7259_run_step_t happy[] = {
    {BOTH, 60, 0, 313, 0}, {PAN, -60, 0, 625, 0},
    {PAN, 60, 0, 625, 0}, {PAN, 0, 0, 437, 0},
};
static const bk7259_run_step_t angry[] = {
    {BOTH, 80, 0, 300, 0}, {PAN, -80, 0, 500, 0}, {PAN, 0, 0, 410, 0},
};
static const bk7259_run_step_t surprised[] = {
    {BOTH, 300, 0, 800, 300}, {PAN, 0, 0, 650, 0},
};

typedef struct {
    const bk7259_run_step_t *steps;
    uint8_t count;
} run_table_t;

#define RUN_TABLE(array) {array, sizeof(array) / sizeof((array)[0])}
static const run_table_t tables[BK7259_RUN_LIMIT + 1] = {
    [BK7259_RUN_OPENING] = RUN_TABLE(opening),
    [BK7259_RUN_LISTENING] = RUN_TABLE(listening),
    [BK7259_RUN_HAPPY] = RUN_TABLE(happy),
    [BK7259_RUN_ANGRY] = RUN_TABLE(angry),
    [BK7259_RUN_SURPRISED] = RUN_TABLE(surprised),
};

/* Shared with the single-command limit diagnostic. Each crossing covers
 * 180 degrees of pan and 45 degrees of pitch in 900 ms. */
static const struct {
    int16_t pan, pitch;
    uint16_t pitch_pps;
} limit_targets[BK7259_GIMBAL_LIMIT_STEP_COUNT] = {
    {0, -300, 1000}, {0, 0, 1000}, {0, 150, 1000}, {0, 0, 1000},
    {-900, 0, 1000}, {0, 0, 1000}, {900, 0, 1000}, {0, 0, 1000},
    {-900, -300, 1000}, {900, 150, 250}, {900, -300, 1000}, {-900, 150, 250},
    {900, 150, 1000}, {-900, -300, 250}, {-900, 150, 1000}, {900, -300, 250},
    {0, 0, 1000},
};

void bk7259_run_limit_targets(bk7259_gimbal_limit_step_t steps[BK7259_GIMBAL_LIMIT_STEP_COUNT])
{
    for (size_t i = 0; i < BK7259_GIMBAL_LIMIT_STEP_COUNT; ++i) {
        steps[i].pan = limit_targets[i].pan;
        steps[i].pitch = limit_targets[i].pitch;
        steps[i].pan_pps = 1000;
        steps[i].pitch_pps = limit_targets[i].pitch_pps;
    }
}

static void put_le16(uint8_t *out, uint16_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
}

static int16_t get_le16(const uint8_t *in)
{
    return (int16_t)((uint16_t)in[0] | ((uint16_t)in[1] << 8));
}

uint8_t bk7259_run_encode_steps(const bk7259_run_step_t *steps, size_t count, uint8_t id,
                                int16_t from_pan, int16_t from_pitch, uint8_t *payload,
                                size_t capacity, bk7259_run_plan_t *plan)
{
    if (!id || !steps || !count || count > 20 || !payload || capacity < 3 || !plan)
        return 0;
    bk7259_run_plan_t result = {
        .steps = (uint8_t)count, .repeats = 1, .pan = from_pan, .pitch = from_pitch,
        .pan_min = from_pan, .pan_max = from_pan, .pitch_min = from_pitch, .pitch_max = from_pitch,
    };
    size_t pos = 0;
    payload[pos++] = id;
    payload[pos++] = result.repeats;
    payload[pos++] = result.steps;
    for (size_t i = 0; i < count; ++i) {
        const bk7259_run_step_t *step = &steps[i];
        size_t step_bytes = step->axes == BOTH ? 9U : 7U;
        if (step->axes < PAN || step->axes > BOTH || !step->move_ms || capacity - pos < step_bytes)
            return 0;
        payload[pos++] = step->axes;
        if (step->axes & PAN) {
            if (step->pan < -900 || step->pan > 900)
                return 0;
            put_le16(payload + pos, (uint16_t)step->pan);
            pos += 2;
            result.pan = step->pan;
            if (step->pan < result.pan_min) result.pan_min = step->pan;
            if (step->pan > result.pan_max) result.pan_max = step->pan;
        }
        if (step->axes & PITCH) {
            if (step->pitch < -300 || step->pitch > 150)
                return 0;
            put_le16(payload + pos, (uint16_t)step->pitch);
            pos += 2;
            result.pitch = step->pitch;
            if (step->pitch < result.pitch_min) result.pitch_min = step->pitch;
            if (step->pitch > result.pitch_max) result.pitch_max = step->pitch;
        }
        put_le16(payload + pos, step->move_ms);
        put_le16(payload + pos + 2, step->hold_ms);
        pos += 4;
        result.duration_ms += (uint32_t)step->move_ms + step->hold_ms;
    }
    *plan = result;
    return (uint8_t)pos;
}

uint8_t bk7259_run_encode(bk7259_run_kind_t kind, uint8_t id, int16_t from_pan, int16_t from_pitch,
                          uint8_t *payload, size_t capacity, bk7259_run_plan_t *plan)
{
    if ((unsigned)kind >= sizeof(tables) / sizeof(tables[0]))
        return 0;
    /* Seven consecutive turns span about four seconds. End at one side
     * so the next batch, if speaking is still active, starts across from it. */
    bk7259_run_step_t steps[BK7259_GIMBAL_LIMIT_STEP_COUNT];
    size_t step_count = tables[kind].count;
    if (kind == BK7259_RUN_LIMIT) {
        if (from_pan || from_pitch)
            return 0;
        int16_t pan = 0, pitch = 0;
        for (size_t i = 0; i < BK7259_GIMBAL_LIMIT_STEP_COUNT; ++i) {
            int16_t next_pan = limit_targets[i].pan;
            int16_t next_pitch = limit_targets[i].pitch;
            unsigned pan_ms = (unsigned)abs(next_pan - pan) * 5U / 10U;
            unsigned pitch_ms = (unsigned)abs(next_pitch - pitch) * (5000U / limit_targets[i].pitch_pps) / 10U;
            uint16_t move_ms = (uint16_t)(pan_ms > pitch_ms ? pan_ms : pitch_ms);
            steps[i] = (bk7259_run_step_t){BOTH, next_pan, next_pitch, move_ms, 500};
            pan = next_pan;
            pitch = next_pitch;
        }
        return bk7259_run_encode_steps(steps, BK7259_GIMBAL_LIMIT_STEP_COUNT, id, 0, 0,
                                       payload, capacity, plan);
    } else if (kind == BK7259_RUN_SAD) {
        enum { SAD_SAMPLES = 12, SAD_BASE_PITCH = -80 };
        /* The R2 simulator starts eight degrees up and eases down by
         * 20 degrees times a per-play variation between 0.85 and 1.15. */
        float travel = 170.0f + 60.0f * ((float)rand() / RAND_MAX);
        steps[0] = (bk7259_run_step_t){BOTH, 0, SAD_BASE_PITCH, 280, 0};
        step_count = 1 + SAD_SAMPLES;
        for (unsigned i = 1; i <= SAD_SAMPLES; ++i) {
            float t = (float)i / SAD_SAMPLES;
            float eased = t * t * t * (t * (6.0f * t - 15.0f) + 10.0f);
            int16_t pitch = SAD_BASE_PITCH + (int16_t)(travel * eased + 0.5f);
            steps[i] = (bk7259_run_step_t){PITCH, 0, pitch, 250, 0};
        }
    } else if (kind == BK7259_RUN_SPEAKING) {
        int16_t pan = from_pan >= 60 ? -60 : 60;
        step_count = 7;
        for (size_t i = 0; i < step_count; ++i) {
            steps[i] = (bk7259_run_step_t){i == 0 ? BOTH : PAN, pan, 0, 625, 0};
            pan = -pan;
        }
        /* At the selected rate twelve degrees take half of the 1.25 s cycle. */
        steps[0].move_ms = (uint16_t)((abs(steps[0].pan - from_pan) * 625U + 60U) / 120U);
    } else {
        if (!step_count || step_count > sizeof(steps) / sizeof(steps[0]))
            return 0;
        memcpy(steps, tables[kind].steps, step_count * sizeof(steps[0]));
    }
    unsigned pan_distance = (unsigned)abs(steps[0].pan - from_pan);
    unsigned pitch_distance = (unsigned)abs(steps[0].pitch - from_pitch);
    unsigned distance = pan_distance > pitch_distance ? pan_distance : pitch_distance;
    /* Preserve an eased hand-off from a distant preceding command. */
    unsigned min_ms_per_degree = kind == BK7259_RUN_LISTENING || kind == BK7259_RUN_SPEAKING ? 25U : 18U;
    unsigned min_entry = (distance * min_ms_per_degree + 9U) / 10U;
    if (min_entry > steps[0].move_ms)
        steps[0].move_ms = (uint16_t)min_entry;
    return bk7259_run_encode_steps(steps, step_count, id, from_pan, from_pitch, payload, capacity, plan);
}

bool bk7259_run_decode(const uint8_t *payload, size_t length, bk7259_run_event_t *event)
{
    if (!payload || length != 9 || !event)
        return false;
    bk7259_run_event_t result = {
        .id = payload[0], .state = payload[1], .reason = payload[2],
        .step = payload[3], .cycle = payload[4],
        .pan = get_le16(payload + 5), .pitch = get_le16(payload + 7),
    };
    if (result.step > 20)
        return false;
    switch (result.state) {
    case BK7259_RUN_RUNNING:
        if (result.step != 1 || result.cycle != 1)
            return false;
        /* fall through */
    case BK7259_RUN_DONE:
        if (!result.id || result.reason || !result.step || !result.cycle ||
            result.pan < -900 || result.pan > 900 || result.pitch < -300 || result.pitch > 150)
            return false;
        break;
    case BK7259_RUN_REJECTED:
        if (!result.reason || result.reason > 6 || result.reason == 5 ||
            ((result.id == 0) != (result.reason == 4)))
            return false;
        break;
    case BK7259_RUN_FAULT:
        if (!result.id || result.reason != 5)
            return false;
        break;
    default:
        return false;
    }
    *event = result;
    return true;
}
