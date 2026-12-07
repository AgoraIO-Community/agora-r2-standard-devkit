/* SPDX-License-Identifier: Apache-2.0 */
#include "bk7259_gimbal_run.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint16_t read16(const uint8_t *bytes)
{
    return (uint16_t)bytes[0] | (uint16_t)((uint16_t)bytes[1] << 8);
}

static void test_vendor_frames(void)
{
    /* Dec 3 V1.3 vendor PDF, action 42 ("look around"). */
    const uint8_t run[] = {
        0x03,0x6a,0x23,0x2a,0x01,0x04,0x01,0x78,0x00,0x58,0x02,0x00,0x00,
        0x02,0x88,0xff,0x58,0x02,0x00,0x00,0x03,0xc4,0xff,0x50,0x00,0x84,
        0x03,0x00,0x00,0x03,0x00,0x00,0x00,0x00,0x90,0x01,0x00,0x00,0x8f,0x0e,
    };
    const bk7259_run_step_t look[] = {
        {1,120,0,600,0}, {2,0,-120,600,0}, {3,-60,80,900,0}, {3,0,0,400,0},
    };
    uint8_t buffer[195];
    bk7259_run_plan_t plan;
    size_t len = bk7259_run_encode_steps(look, 4, 42, 0, 0, buffer, sizeof(buffer), &plan);
    assert(len == run[2] && !memcmp(buffer, run + 3, len));
    assert(plan.duration_ms == 2500 && plan.steps == 4 && plan.repeats == 1);
    assert(plan.pan == 0 && plan.pitch == 0);
    assert(plan.pan_min == -60 && plan.pan_max == 120 && plan.pitch_min == -120 && plan.pitch_max == 80);
    const uint8_t start[] = {3,0xea,9,42,0,0,1,1,0,0,0,0,0x1d,0x42};
    const uint8_t done[] = {3,0xea,9,42,2,0,4,1,0,0,0,0,0x9c,0xce};
    bk7259_run_event_t event;
    assert(bk7259_run_decode(start + 3, start[2], &event));
    assert(event.id == 42 && event.state == BK7259_RUN_RUNNING && event.step == 1);
    assert(bk7259_run_decode(done + 3, done[2], &event));
    assert(event.state == BK7259_RUN_DONE && event.cycle == 1 && event.step == 4);
    assert(!bk7259_run_decode(done + 3, 8, &event));
    uint8_t error[] = {42,1,6,0,0,0,0,0,0};
    assert(bk7259_run_decode(error, sizeof(error), &event) && event.state == BK7259_RUN_REJECTED);
    error[1] = 3;
    assert(!bk7259_run_decode(error, sizeof(error), &event));
    error[2] = 5;
    assert(bk7259_run_decode(error, sizeof(error), &event) && event.state == BK7259_RUN_FAULT);
}

static void test_encoding_limits(void)
{
    uint8_t buffer[183];
    bk7259_run_step_t steps[20];
    for (unsigned i = 0; i < 20; ++i)
        steps[i] = (bk7259_run_step_t){3, -900, 150, 65535, 65535};
    bk7259_run_plan_t plan;
    assert(bk7259_run_encode_steps(steps, 20, 255, 0, 0, buffer, sizeof(buffer), &plan) == 183);
    assert(plan.duration_ms == 20U * (65535U + 65535U));
    assert(!bk7259_run_encode_steps(steps, 20, 255, 0, 0, buffer, 182, &plan));
    assert(!bk7259_run_encode_steps(steps, 21, 255, 0, 0, buffer, sizeof(buffer), &plan));
    assert(!bk7259_run_encode_steps(steps, 1, 0, 0, 0, buffer, sizeof(buffer), &plan));
    steps[0].pitch = -301;
    assert(!bk7259_run_encode_steps(steps, 1, 1, 0, 0, buffer, sizeof(buffer), &plan));
    steps[0] = (bk7259_run_step_t){1,901,0,1,0};
    assert(!bk7259_run_encode_steps(steps, 1, 1, 0, 0, buffer, sizeof(buffer), &plan));
    steps[0] = (bk7259_run_step_t){0,0,0,1,0};
    assert(!bk7259_run_encode_steps(steps, 1, 1, 0, 0, buffer, sizeof(buffer), &plan));
    steps[0] = (bk7259_run_step_t){2,0,0,0,0};
    assert(!bk7259_run_encode_steps(steps, 1, 1, 0, 0, buffer, sizeof(buffer), &plan));
}

static void test_product_actions(void)
{
    const uint16_t durations[] = {
        [BK7259_RUN_OPENING] = 500, [BK7259_RUN_LISTENING] = 1120, [BK7259_RUN_SPEAKING] = 4063,
        [BK7259_RUN_HAPPY] = 2000, [BK7259_RUN_SAD] = 3280, [BK7259_RUN_ANGRY] = 1210,
        [BK7259_RUN_SURPRISED] = 1750, [BK7259_RUN_LIMIT] = 16600,
    };
    uint8_t buffer[195];
    bk7259_run_plan_t plan;
    for (unsigned i = 0; i < sizeof(durations) / sizeof(durations[0]); ++i) {
        size_t size = bk7259_run_encode((bk7259_run_kind_t)i, 1, 0, 0, buffer, sizeof(buffer), &plan);
        assert(size);
        assert(plan.duration_ms == durations[i] && plan.repeats == 1);
        assert(plan.pan == (i == BK7259_RUN_SPEAKING ? 60 : 0));
        assert(buffer[3] == 3);
        if (i == BK7259_RUN_SAD) {
            assert(size == 96 && plan.steps == 13);
            assert((int16_t)read16(buffer + 6) == -80 && read16(buffer + 8) == 280);
            assert(plan.pitch >= 90 && plan.pitch <= 150 && plan.pitch_min == -80);
        } else {
            assert(plan.pitch == 0);
        }
        if (i == BK7259_RUN_SURPRISED)
            assert(read16(buffer + 10) == 300);
    }
    assert(bk7259_run_encode(BK7259_RUN_SPEAKING, 2, 60, 0, buffer, sizeof(buffer), &plan));
    assert(plan.duration_ms == 4375 && plan.pan == -60 && (int16_t)read16(buffer + 4) == -60);
    assert(bk7259_run_encode(BK7259_RUN_LIMIT, 3, 0, 0, buffer, sizeof(buffer), &plan) == 156);
    bk7259_gimbal_limit_step_t reference[BK7259_GIMBAL_LIMIT_STEP_COUNT] = {{0}};
    bk7259_run_limit_targets(reference);
    assert(plan.steps == 17 && plan.repeats == 1);
    assert(plan.pan_min == -900 && plan.pan_max == 900 && plan.pitch_min == -300 && plan.pitch_max == 150);
    for (unsigned i = 0; i < 17; ++i) {
        const uint8_t *step = buffer + 3 + 9U * i;
        assert(step[0] == 3);
        assert((int16_t)read16(step + 1) == reference[i].pan);
        assert((int16_t)read16(step + 3) == reference[i].pitch);
        assert(read16(step + 7) == 500);
        if (i == 9 || i == 11 || i == 13 || i == 15)
            assert(read16(step + 5) == 900 && reference[i].pitch_pps == 250);
    }
    assert(!bk7259_run_encode(BK7259_RUN_LIMIT, 3, 10, 0, buffer, sizeof(buffer), &plan));
}

int main(void)
{
    test_vendor_frames();
    test_encoding_limits();
    test_product_actions();
    puts("PASS: EB521 Dec 3 RUN payloads, events, product trajectories and limit table");
    return 0;
}
