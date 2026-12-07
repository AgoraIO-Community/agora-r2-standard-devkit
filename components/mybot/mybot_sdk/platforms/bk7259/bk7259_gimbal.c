/* SPDX-License-Identifier: Apache-2.0 */
#include "bk7259_gimbal.h"
#include "bk7259_gimbal_prefs.h"
#include "bk7259_gimbal_run.h"
#include "bk7259_gimbal_stats.h"
#include "bk7259_platform_log.h"

#include <api/aosl.h>
#include <bk_private/bk_uart.h>
#include <common/bk_err.h>
#include <driver/gpio.h>
#include <driver/uart.h>
#include "gpio_driver.h"
#include <os/os.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define TAG "bk7259_gimbal"
#define GIMBAL_UART UART_ID_2
#define GIMBAL_BAUD 115200U
#define FRAME_BYTES 200U
#define STACK_BYTES 4096U
#define RX_POLL_MS 5U
#define IDLE_WAIT_MS 20U
#define STOP_TIMEOUT_MS 3000U
#define TEST_START_DELAY_MS 10000U
#define TEST_HOME_TIMEOUT_MS 5000U
#define LIMIT_DWELL_MS 500U
#define HOME_PERIOD_MS 1000U
#define BOOT_HOME_TICKET 1U
#define POSITION_RESPONSE_MS 250U
#define HOME_RESPONSE_MS 900U
#define RUN_HOME_MOVE_MS 450U  /* 90 degrees at the legacy 1000 PPS rate. */
#define CHARGE_PERIOD_MS 2000U
#define CHARGE_ACK_TIMEOUT_MS BK7259_GIMBAL_STATS_POWER_WINDOW_MS
#define CHARGE_EXPIRY_MS 3000U
#define LINK_LOSS_MS (CHARGE_EXPIRY_MS + CHARGE_ACK_TIMEOUT_MS)
#define CONTROL_PERIOD_MS BK7259_GIMBAL_MOTION_PERIOD_MS
#define MIN_STEP_WINDOW_MS 250U
#define ARRIVAL_MARGIN_MS 100U
#define RUN_TIMEOUT_MARGIN_MS 1000U
#define DIALOGUE_MAX_STEP 40
#define MOTION_BLEND_MS 240U
#define MOTION_LIMIT_TENTHS_PER_S 1600U
#define LISTENING_INTERVAL_MS 3500U
#define LISTENING_LEG_MS 560U
#define THINKING_TURN_MS 700U
#define EB521_RUN 0x6a
#define EB521_RUN_REPLY 0xea
#define EB521_GET_POS 0x6b
#define EB521_POS_REPLY 0xeb
#define EB521_CHARGE 0x66
#define EB521_CHARGE_REPLY 0xe6

typedef enum {
    MOTION_NONE,
    MOTION_DIALOGUE,
    MOTION_SCENE,
    MOTION_TARGET,
} motion_kind_t;

typedef struct {
    motion_kind_t kind;
    uint32_t revision;
    union {
        bk7259_gimbal_scene_t scene;
        struct {
            int16_t pan;
            int16_t pitch;
        } target;
    };
} motion_request_t;

typedef struct {
    bool prepared;
    bool accepting;
    bool stopping;
    bool ready;
    bool conversation;
    bool opening_pending;
    bool disable_home_pending;
    bk7259_gimbal_settings_t settings;
    bk7259_gimbal_stats_t stats;
    bool stats_has_tx;
    struct {
        uint8_t id;
        uint8_t replacing_id;
        bool started;
        uint32_t revision;
        uint32_t sent_at;
        bk7259_run_kind_t kind;
        bk7259_run_plan_t plan;
    } run;
    struct {
        bk7259_gimbal_test_state_t state;
        bk7259_gimbal_test_stage_t stage;
        uint32_t due_at;
        uint32_t expected_home;
        unsigned limit_index;
        bk7259_gimbal_stats_snapshot_t result;
    } test;
    uint32_t settings_revision;
    bool charge_changed;
    bool charge_locked;
    bool charge_off_pending;
    bool pending_probe;
    bool probe_running;
    bool uart_owned;
    bool tx_mapped;
    bool rx_mapped;
    bool aosl_owned;
    size_t next_command;
    uint32_t home_ticket;
    uint32_t centered_ticket;
    uint32_t charge_off_ticket;
    uint32_t charge_off_completed;
    int charge_off_result;
    bk7259_gimbal_phase_t phase;
    uint32_t phase_at;
    motion_request_t motion;
    beken_thread_t worker;
} gimbal_context_t;

typedef enum {
    POSITION_IDLE,
    POSITION_WAIT,
    POSITION_CENTERED,
    POSITION_OFF_CENTER,
} position_state_t;

/* UART, parser and trajectory timing belong to the worker. */
typedef struct {
    uint8_t rx[FRAME_BYTES];
    size_t used;
    position_state_t position;
    uint32_t position_sent_at;
    uint32_t position_ticket, position_revision;
    int16_t position_pan, position_pitch;
    bool has_position_query;
    uint32_t home_ticket;
    uint32_t home_due;
    bool confirmed_at_center;

    uint32_t charge_due;
    uint32_t last_tx_return_at;
    uint8_t last_tx_command;
    uint8_t last_tx_bytes;
    uint32_t charge_sent_at;
    uint32_t last_link_rx_at;
    uint32_t last_on_at;
    uint32_t stats_tick_at;
    uint32_t charge_wire_ticket;
    uint8_t charge_wire_control;
    bool charge_waiting;
    bool on_reply_uncertain;
    bool off_reply_uncertain;
    bool charge_confirmed;

    uint32_t motion_revision;
    uint32_t motion_due;
    bool opening;
    bool target_attempted;
    bool has_motion_attempt;
    uint32_t motion_attempt_at;
    int16_t pose_pan, pose_pitch;
} gimbal_io_t;

static gimbal_context_t s_gimbal;
static uint8_t s_last_run_id; /* Retained across worker reinitialization. */
/* The worker owns UART until exit is observed. These notifications remain
 * available across shutdown retries and another platform preparation. */
static beken_mutex_t s_lock;
static beken_semaphore_t s_wake;
static beken_semaphore_t s_done;
static beken_semaphore_t s_centered;

static const uart_config_t k_uart_config = {
    .baud_rate = GIMBAL_BAUD,
    .data_bits = UART_DATA_8_BITS,
    .parity = UART_PARITY_NONE,
    .stop_bits = UART_STOP_BITS_1,
    .flow_ctrl = UART_FLOWCTRL_DISABLE,
    .src_clk = UART_SCLK_XTAL_26M,
    .rx_dma_en = UART_DMA_DISABLE,
    .tx_dma_en = UART_DMA_DISABLE,
};

static void unlock(void)
{
    if (rtos_unlock_mutex(&s_lock) != BK_OK)
        MYBOT_LOGE(TAG, "mailbox unlock failed");
}

static void notify(beken_semaphore_t *event)
{
    /* These live binary semaphores already represent a wake when full. */
    (void)rtos_set_semaphore(event);
}

static bool due(uint32_t now, uint32_t deadline)
{
    return (int32_t)(now - deadline) >= 0;
}

static bool mailbox_initialized(void)
{
    return __atomic_load_n(&s_lock, __ATOMIC_ACQUIRE) != NULL;
}

static uint16_t crc16(const uint8_t *bytes, size_t count)
{
    uint16_t crc = 0xffff;
    for (size_t i = 0; i < count; ++i) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc & 1U) ? (crc >> 1) ^ 0xa001U : crc >> 1;
    }
    return crc;
}

static int16_t read_i16(const uint8_t *bytes)
{
    return (int16_t)((uint16_t)bytes[0] | (uint16_t)bytes[1] << 8);
}

static void write_u16(uint8_t *bytes, uint16_t value)
{
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
}

/* At FIFO-empty, one byte can still be shifting out. Budget that byte plus
 * the new frame at 8N1, rounded up, with one extra tick for clock phase. */
static unsigned tx_tail_ms(size_t bytes)
{
    return ((bytes + 1U) * 10U * 1000U + GIMBAL_BAUD - 1U) / GIMBAL_BAUD + 1U;
}

static uint32_t bus_idle_ms(const gimbal_io_t *io, uint32_t now)
{
    uint32_t elapsed = now - io->last_tx_return_at;
    unsigned tail = tx_tail_ms(io->last_tx_bytes);
    return elapsed > tail ? elapsed - tail : 0;
}

static bool heartbeat_enabled(void)
{
    return !s_gimbal.charge_locked ||
           (s_gimbal.settings.motion_enabled && !s_gimbal.ready && !s_gimbal.stopping);
}

/* Check before consuming any queued work or advancing a motion deadline. */
static bool tx_ready_for(const gimbal_io_t *io, uint8_t command, size_t bytes)
{
    uint32_t now = rtos_get_time();
    if (io->last_tx_command && (command == EB521_CHARGE) != (io->last_tx_command == EB521_CHARGE) &&
        bus_idle_ms(io, now) < BK7259_GIMBAL_TX_GUARD_MS)
        return false;
    if (command != EB521_CHARGE && !io->charge_waiting) {
        uint32_t reserved_until = now + tx_tail_ms(bytes) + BK7259_GIMBAL_TX_GUARD_MS;
        if (s_gimbal.charge_off_pending ||
            (heartbeat_enabled() && (s_gimbal.charge_changed || due(reserved_until, io->charge_due))))
            return false;
    }
    return bk_uart_is_tx_over(GIMBAL_UART);
}

/* The single worker has secured the UART for this write. */
static bool send_frame(gimbal_io_t *io, uint8_t command, const uint8_t *payload, size_t length)
{
    uint8_t frame[FRAME_BYTES] = {0x03, command};
    size_t header = command == EB521_RUN || command == EB521_GET_POS ? 3U : 4U;
    size_t size = header + length + 2U;
    if (size > sizeof(frame))
        return false;
    frame[header - 1U] = (uint8_t)length;
    if (length)
        memcpy(frame + header, payload, length);
    write_u16(frame + size - 2U, crc16(frame, size - 2U));
    uint32_t started_at = rtos_get_time();
    if (bk_uart_write_bytes(GIMBAL_UART, frame, (uint32_t)size) != BK_OK) {
        MYBOT_LOGW(TAG, "UART write failed: command=0x%02x", (unsigned)command);
        return false;
    }
    uint32_t returned_at = rtos_get_time();
    if (s_gimbal.stats_has_tx && io->last_tx_command != EB521_GET_POS && command != EB521_GET_POS &&
        (io->last_tx_command == EB521_CHARGE) != (command == EB521_CHARGE)) {
        bk7259_gimbal_stats_snapshot_t *stats = &s_gimbal.stats.snapshot;
        uint32_t idle = bus_idle_ms(io, started_at);
        uint32_t *pairs = command != EB521_CHARGE ? &stats->charge_to_move_pairs : &stats->move_to_charge_pairs;
        uint32_t *minimum = command != EB521_CHARGE ? &stats->min_charge_to_move_idle_ms : &stats->min_move_to_charge_idle_ms;
        if (*pairs == 0 || idle < *minimum)
            *minimum = idle;
        ++*pairs;
    }
    io->last_tx_return_at = returned_at;
    io->last_tx_command = command;
    io->last_tx_bytes = (uint8_t)size;
    s_gimbal.stats_has_tx = true;
    return true;
}

static void supersede_run(uint32_t now)
{
    if (s_gimbal.run.id) {
        MYBOT_LOGI(TAG, "RUN superseded id=%u elapsed=%lu ms", s_gimbal.run.id,
                   (unsigned long)(now - s_gimbal.run.sent_at));
        bk7259_gimbal_stats_run_event(&s_gimbal.stats, BK7259_RUN_STAT_SUPERSEDED, now);
        s_gimbal.run.replacing_id = s_gimbal.run.id;
        s_gimbal.run.id = 0;
    }
}

/* Drop expired explicit actions at every gate transition. The phase remains
 * available as the latest live intent, without replaying its opening. */
static void start_home(void)
{
    s_gimbal.ready = false;
    s_gimbal.opening_pending = false;
    s_gimbal.motion.kind = s_gimbal.conversation ? MOTION_DIALOGUE : MOTION_NONE;
    ++s_gimbal.motion.revision;
    ++s_gimbal.home_ticket;
}

/* All test and motion state is serialized by the UART mailbox lock. */
static bool test_active(void)
{
    return s_gimbal.test.state == BK7259_GIMBAL_TEST_SCHEDULED ||
           s_gimbal.test.state == BK7259_GIMBAL_TEST_RUNNING;
}

static bool limit_running(void)
{
    return s_gimbal.test.result.limit_test && s_gimbal.test.state == BK7259_GIMBAL_TEST_RUNNING;
}

static bk7259_gimbal_limit_step_t *limit_step(void)
{
    return &s_gimbal.stats.snapshot.limit_steps[s_gimbal.test.limit_index];
}

static void finish_test(bk7259_gimbal_test_state_t state, uint32_t now)
{
    if (!test_active())
        return;
    if (s_gimbal.test.state == BK7259_GIMBAL_TEST_RUNNING) {
        if (state == BK7259_GIMBAL_TEST_INTERRUPTED) {
            supersede_run(now);
            if (limit_running() && limit_step()->result == BK7259_GIMBAL_LIMIT_PENDING) {
                bool expired = (int32_t)(now - s_gimbal.test.due_at) > 0;
                limit_step()->result = expired ? BK7259_GIMBAL_LIMIT_TIMEOUT : BK7259_GIMBAL_LIMIT_CANCELLED;
            }
        }
        bk7259_gimbal_stats_snapshot(&s_gimbal.stats, now, &s_gimbal.test.result);
        bk7259_gimbal_stats_stage(&s_gimbal.stats, BK7259_GIMBAL_TEST_NONE);
        s_gimbal.conversation = false;
        s_gimbal.opening_pending = false;
        s_gimbal.motion.kind = MOTION_NONE;
        ++s_gimbal.motion.revision;
    }
    s_gimbal.test.state = state;
    s_gimbal.test.result.test_state = state;
    s_gimbal.test.result.test_stage = s_gimbal.test.stage;
}

static void recover_home(uint32_t now)
{
    finish_test(BK7259_GIMBAL_TEST_INTERRUPTED, now);
    start_home();
}

static int update_dialogue(bool active, bk7259_gimbal_phase_t phase, uint32_t now)
{
    bool started = active && !s_gimbal.conversation;
    bool ended = !active && (s_gimbal.conversation || s_gimbal.ready);
    bool changed = active && (phase != s_gimbal.phase || s_gimbal.motion.kind != MOTION_DIALOGUE);
    if (started || ended || changed) {
        s_gimbal.conversation = active;
        s_gimbal.phase = phase;
        s_gimbal.phase_at = now;
        if (ended) {
            if (s_gimbal.ready || s_gimbal.home_ticket == BOOT_HOME_TICKET) {
                start_home();
            } else {
                s_gimbal.motion.kind = MOTION_NONE;
                s_gimbal.opening_pending = false;
            }
        } else {
            s_gimbal.motion.kind = MOTION_DIALOGUE;
            ++s_gimbal.motion.revision;
            /* A real phase supersedes any unsent opening samples. */
            s_gimbal.opening_pending = started && s_gimbal.ready && phase == BK7259_GIMBAL_PHASE_NEUTRAL;
        }
        notify(&s_wake);
    }
    int result = 0;
    if (!s_gimbal.settings.motion_enabled)
        result = BK7259_GIMBAL_MOTION_DISABLED;
    else if (active && !s_gimbal.ready)
        result = BK7259_GIMBAL_NOT_READY;
    return result;
}

static void queue_scene(bk7259_gimbal_scene_t scene)
{
    s_gimbal.opening_pending = false;
    s_gimbal.motion.kind = MOTION_SCENE;
    s_gimbal.motion.scene = scene;
    ++s_gimbal.motion.revision;
}

static void sync_home(gimbal_io_t *io, uint32_t now)
{
    if (io->position_ticket != s_gimbal.home_ticket ||
        (s_gimbal.ready && io->position_revision != s_gimbal.motion.revision))
        io->position = POSITION_IDLE;
    if (s_gimbal.run.id && s_gimbal.run.revision != (s_gimbal.run.kind == BK7259_RUN_HOME ?
            s_gimbal.home_ticket : s_gimbal.motion.revision))
        supersede_run(now);
    if (io->home_ticket == s_gimbal.home_ticket)
        return;
    io->home_ticket = s_gimbal.home_ticket;
    io->home_due = now;
}

static uint32_t arrival_window(unsigned pan_distance, unsigned pitch_distance,
                               uint16_t pan_pps, uint16_t pitch_pps)
{
    uint32_t pan_ms = (pan_distance * (5000U / pan_pps) + 9U) / 10U;
    uint32_t pitch_ms = (pitch_distance * (5000U / pitch_pps) + 9U) / 10U;
    uint32_t window = (pan_ms > pitch_ms ? pan_ms : pitch_ms) + ARRIVAL_MARGIN_MS;
    if (window < MIN_STEP_WINDOW_MS)
        return MIN_STEP_WINDOW_MS;
    return window < BK7259_GIMBAL_ARRIVAL_MAX_MS ? window : BK7259_GIMBAL_ARRIVAL_MAX_MS;
}

static void confirm_home(gimbal_io_t *io)
{
    ++s_gimbal.stats.snapshot.center_confirmed;
    s_gimbal.ready = true;
    s_gimbal.centered_ticket = s_gimbal.home_ticket;
    s_gimbal.run.replacing_id = 0;
    io->confirmed_at_center = true;
    io->pose_pan = 0;
    io->pose_pitch = 0;
    io->has_motion_attempt = false;
    /* Timing starts here after returning from an offline interval. */
    s_gimbal.phase_at = rtos_get_time();
    notify(&s_centered);
    MYBOT_LOGI(TAG, "gimbal center confirmed");
}

/* Position replies have no transaction ID. Only the current home ticket or
 * dialogue revision can consume a fresh sample. Space queries so a revoked
 * request drains before another untagged reply can be accepted. */
static void on_position_reply(gimbal_io_t *io, const uint8_t *payload, uint32_t now)
{
    if ((!s_gimbal.probe_running && io->position != POSITION_WAIT) ||
        now - io->position_sent_at > POSITION_RESPONSE_MS)
        return;
    int16_t pan = read_i16(payload);
    int16_t pitch = read_i16(payload + 2);
    if (pan < -900 || pan > 900 || pitch < -300 || pitch > 150) {
        MYBOT_LOGW(TAG, "GET_POS invalid pan=%d pitch=%d (0.1 deg)", pan, pitch);
        return;
    }
    io->last_link_rx_at = now;
    if (s_gimbal.probe_running || s_gimbal.pending_probe) {
        MYBOT_LOGI(TAG, "UART probe GET_POS pan=%d pitch=%d (0.1 deg)", pan, pitch);
        s_gimbal.pending_probe = false;
        if (s_gimbal.probe_running) {
            s_gimbal.probe_running = false;
            return; /* This reply belongs exclusively to the diagnostic. */
        }
    }
    io->position_pan = pan;
    io->position_pitch = pitch;
    io->position = pan || pitch ? POSITION_OFF_CENTER : POSITION_CENTERED;
    MYBOT_LOGI(TAG, "GET_POS pan=%d pitch=%d (0.1 deg)", pan, pitch);
}

static bool can_still_leave_center(uint32_t now)
{
    bool ends_at_center = s_gimbal.run.kind == BK7259_RUN_HOME ||
        (s_gimbal.run.plan.steps == 1 && !s_gimbal.run.plan.pan && !s_gimbal.run.plan.pitch);
    return s_gimbal.run.replacing_id && !ends_at_center &&
           now - s_gimbal.run.sent_at < s_gimbal.run.plan.duration_ms + RUN_TIMEOUT_MARGIN_MS;
}

static position_state_t check_center_position(gimbal_io_t *io, uint32_t now)
{
    /* A sample delayed behind another bus operation must also be refreshed. */
    if (io->position != POSITION_IDLE && now - io->position_sent_at > POSITION_RESPONSE_MS) {
        if (io->position == POSITION_WAIT)
            MYBOT_LOGW(TAG, "GET_POS timeout; center move deferred");
        io->position = POSITION_IDLE;
        return POSITION_IDLE;
    }
    if (io->position == POSITION_CENTERED && can_still_leave_center(now)) {
        /* The snapshot may be an old trajectory passing through (0,0). */
        io->position = POSITION_IDLE;
        return POSITION_IDLE;
    }
    if (io->position == POSITION_IDLE) {
        if (s_gimbal.probe_running || (io->has_position_query && now - io->position_sent_at < HOME_PERIOD_MS) ||
            !tx_ready_for(io, EB521_GET_POS, 5U))
            return POSITION_IDLE;
        bool sent = send_frame(io, EB521_GET_POS, NULL, 0);
        io->position_sent_at = sent ? io->last_tx_return_at : rtos_get_time();
        io->has_position_query = true;
        io->position_ticket = s_gimbal.home_ticket;
        io->position_revision = s_gimbal.motion.revision;
        if (sent) {
            io->position = POSITION_WAIT;
            MYBOT_LOGI(TAG, "GET_POS sent before center");
        }
    }
    return io->position;
}

static void service_position_probe(gimbal_io_t *io, uint32_t now)
{
    if (s_gimbal.probe_running && now - io->position_sent_at > POSITION_RESPONSE_MS) {
        s_gimbal.probe_running = false;
        MYBOT_LOGW(TAG, "UART probe GET_POS timeout");
    }
    if (!s_gimbal.pending_probe || io->position != POSITION_IDLE ||
        (io->has_position_query && now - io->position_sent_at < HOME_PERIOD_MS) ||
        !tx_ready_for(io, EB521_GET_POS, 5U))
        return;
    s_gimbal.pending_probe = false;
    s_gimbal.probe_running = send_frame(io, EB521_GET_POS, NULL, 0);
    io->has_position_query = true;
    io->position_sent_at = rtos_get_time();
}

/* Consume exactly one sample once its corresponding decision reaches the
 * wire, or immediately when it confirms the head is already at center. */
static void consume_position(gimbal_io_t *io)
{
    io->position = POSITION_IDLE;
    io->has_position_query = false;
}

static void finish_charge_off(uint32_t ticket, int result)
{
    s_gimbal.charge_off_pending = false;
    s_gimbal.charge_off_completed = ticket;
    s_gimbal.charge_off_result = result;
    notify(&s_wake);
}

static void on_charge_reply(gimbal_io_t *io, uint8_t code, uint32_t now)
{
    bk7259_gimbal_stats_power_reply(&s_gimbal.stats, now, code);
    if (!io->charge_waiting || now - io->charge_sent_at > CHARGE_ACK_TIMEOUT_MS)
        return;
    uint8_t control = io->charge_wire_control;
    if (code != 0)
        return;

    io->charge_waiting = false;
    io->last_link_rx_at = now;
    if (control == 1) {
        if (!io->charge_confirmed && !io->off_reply_uncertain) {
            io->charge_confirmed = true;
            MYBOT_LOGI(TAG, "charging enabled");
        }
    } else {
        bool on_expired = now - io->last_on_at >= CHARGE_EXPIRY_MS;
        int result = io->on_reply_uncertain && !on_expired ? -1 : 0;
        if (on_expired)
            io->on_reply_uncertain = false;
        if (io->charge_wire_ticket && s_gimbal.charge_off_pending &&
            io->charge_wire_ticket == s_gimbal.charge_off_ticket)
            finish_charge_off(io->charge_wire_ticket, result);
        if (result == 0 && io->charge_confirmed)
            MYBOT_LOGI(TAG, "charging stopped");
        io->charge_confirmed = false;
    }
}

static const char *run_name(bk7259_run_kind_t kind)
{
    static const char *const names[] = {
        [BK7259_RUN_OPENING] = "opening", [BK7259_RUN_LISTENING] = "listening",
        [BK7259_RUN_SPEAKING] = "speaking", [BK7259_RUN_HAPPY] = "happy",
        [BK7259_RUN_SAD] = "sad", [BK7259_RUN_ANGRY] = "angry",
        [BK7259_RUN_SURPRISED] = "surprised", [BK7259_RUN_LIMIT] = "limit",
        [BK7259_RUN_HOME] = "home", [BK7259_RUN_TARGET] = "target",
        [BK7259_RUN_LIMIT_STEP] = "limit-step",
    };
    return names[kind];
}

static void fail_run(uint32_t now, bk7259_run_stat_event_t result, bool booting)
{
    bk7259_gimbal_stats_run_event(&s_gimbal.stats, result, now);
    s_gimbal.run.replacing_id = s_gimbal.run.id;
    s_gimbal.run.id = 0;
    if (s_gimbal.run.kind == BK7259_RUN_HOME)
        return; /* The pending home ticket owns the next 1 Hz attempt. */
    if (s_gimbal.run.kind == BK7259_RUN_LIMIT_STEP && limit_running()) {
        limit_step()->result = result == BK7259_RUN_STAT_TIMEOUT ? BK7259_GIMBAL_LIMIT_TIMEOUT :
                                                                  BK7259_GIMBAL_LIMIT_REJECTED;
    }
    recover_home(now);
    /* During boot, keep the current dialogue phase through a fresh home;
     * an explicitly rejected RUN never started. Silence/fault is uncertain. */
    if (!booting)
        s_gimbal.motion.kind = MOTION_NONE;
}

static uint32_t run_response_window(void)
{
    if (s_gimbal.run.kind == BK7259_RUN_HOME)
        return HOME_RESPONSE_MS;
    if (s_gimbal.run.kind == BK7259_RUN_LIMIT_STEP && limit_running())
        return s_gimbal.test.due_at - s_gimbal.run.sent_at;
    return s_gimbal.run.plan.duration_ms + RUN_TIMEOUT_MARGIN_MS;
}

static void expire_run_if_due(uint32_t now)
{
    if (s_gimbal.run.id && now - s_gimbal.run.sent_at > run_response_window()) {
        MYBOT_LOGW(TAG, "RUN timeout id=%u kind=%s started=%d elapsed=%lu ms; centering",
                   s_gimbal.run.id, run_name(s_gimbal.run.kind), (int)s_gimbal.run.started,
                   (unsigned long)(now - s_gimbal.run.sent_at));
        fail_run(now, BK7259_RUN_STAT_TIMEOUT, false);
    }
}

static void include_run_pose(bk7259_run_plan_t *plan, int16_t pan, int16_t pitch)
{
    if (pan < plan->pan_min) plan->pan_min = pan;
    if (pan > plan->pan_max) plan->pan_max = pan;
    if (pitch < plan->pitch_min) plan->pitch_min = pitch;
    if (pitch > plan->pitch_max) plan->pitch_max = pitch;
}

static void on_run_reply(gimbal_io_t *io, const uint8_t *payload, uint32_t now)
{
    bk7259_run_event_t ev;
    if (!bk7259_run_decode(payload, 9U, &ev)) {
        bk7259_gimbal_stats_run_event(&s_gimbal.stats, BK7259_RUN_STAT_BAD, now);
        MYBOT_LOGW(TAG, "invalid EA id=%u state=%u reason=%u", payload[0], payload[1], payload[2]);
        return;
    }
    bool home = s_gimbal.run.kind == BK7259_RUN_HOME;
    if (!s_gimbal.run.id || ev.id != s_gimbal.run.id ||
        s_gimbal.run.revision != (home ? s_gimbal.home_ticket : s_gimbal.motion.revision)) {
        bk7259_gimbal_stats_run_event(&s_gimbal.stats, BK7259_RUN_STAT_STALE, now);
        MYBOT_LOGW(TAG, "late EA ignored id=%u state=%u active_id=%u pan=%d pitch=%d",
                   ev.id, ev.state, s_gimbal.run.id, ev.pan, ev.pitch);
        return;
    }
    const bk7259_run_plan_t *plan = &s_gimbal.run.plan;
    uint32_t elapsed = now - s_gimbal.run.sent_at;
    if (elapsed > run_response_window()) {
        MYBOT_LOGW(TAG, "RUN timeout before EA id=%u state=%u elapsed=%lu ms", ev.id, ev.state,
                   (unsigned long)elapsed);
        fail_run(now, BK7259_RUN_STAT_TIMEOUT, false);
        return;
    }
    if ((ev.state == BK7259_RUN_DONE && (ev.step != plan->steps || ev.cycle != plan->repeats ||
                                         ev.pan != plan->pan || ev.pitch != plan->pitch)) ||
        ev.step > plan->steps || ev.cycle > plan->repeats) {
        bk7259_gimbal_stats_run_event(&s_gimbal.stats, BK7259_RUN_STAT_BAD, now);
        MYBOT_LOGW(TAG, "EA mismatch id=%u state=%u step=%u cycle=%u pan=%d pitch=%d",
                   ev.id, ev.state, ev.step, ev.cycle, ev.pan, ev.pitch);
        return;
    }

    io->last_link_rx_at = now;
    bk7259_gimbal_limit_step_t *step = s_gimbal.run.kind == BK7259_RUN_LIMIT_STEP && limit_running() ?
                                       limit_step() : NULL;
    if (ev.state == BK7259_RUN_REJECTED || ev.state == BK7259_RUN_FAULT) {
        MYBOT_LOGW(TAG, "EA %s id=%u reason=%u step=%u cycle=%u pan=%d pitch=%d elapsed=%lu ms",
                   ev.state == BK7259_RUN_REJECTED ? "REJECTED" : "FAULT", ev.id, ev.reason,
                   ev.step, ev.cycle, ev.pan, ev.pitch, (unsigned long)elapsed);
        fail_run(now, ev.state == BK7259_RUN_REJECTED ? BK7259_RUN_STAT_REJECTED : BK7259_RUN_STAT_FAULT,
                 ev.state == BK7259_RUN_REJECTED && ev.reason == 1);
        return;
    }
    if (ev.state == BK7259_RUN_RUNNING) {
        if (s_gimbal.run.started)
            return;
        s_gimbal.run.started = true;
        if (step) {
            step->has_ack = true;
            step->ack_ms = (uint16_t)elapsed;
        }
        include_run_pose(&s_gimbal.run.plan, ev.pan, ev.pitch);
        bk7259_gimbal_stats_run_event(&s_gimbal.stats, BK7259_RUN_STAT_STARTED, now);
    } else {
        bk7259_gimbal_stats_run_event(&s_gimbal.stats, BK7259_RUN_STAT_DONE, now);
        s_gimbal.run.id = 0;
        io->confirmed_at_center = ev.pan == 0 && ev.pitch == 0;
    }
    MYBOT_LOGI(TAG, "EA %s id=%u step=%u cycle=%u pan=%d pitch=%d elapsed=%lu ms",
               ev.state == BK7259_RUN_RUNNING ? "RUNNING" : "DONE", ev.id, ev.step, ev.cycle,
               ev.pan, ev.pitch, (unsigned long)elapsed);
    io->pose_pan = ev.pan;
    io->pose_pitch = ev.pitch;
    if (ev.state != BK7259_RUN_DONE)
        return;

    if (home) {
        if (s_gimbal.settings.motion_enabled && !s_gimbal.ready)
            confirm_home(io);
    } else if (step) {
        step->result = BK7259_GIMBAL_LIMIT_REACHED;
        step->has_arrival = true;
        step->arrival_ms = (uint16_t)elapsed;
        s_gimbal.test.due_at = now + LIMIT_DWELL_MS;
    } else if (s_gimbal.run.kind == BK7259_RUN_LIMIT) {
        finish_test(BK7259_GIMBAL_TEST_COMPLETED, now);
    } else if (s_gimbal.motion.kind == MOTION_SCENE) {
        /* The simulator holds the last SAD pose. The self-test still
         * checks center before starting the next scene. */
        if (s_gimbal.run.kind == BK7259_RUN_SAD && !test_active())
            s_gimbal.motion.kind = MOTION_NONE;
        else
            start_home();
    } else if (s_gimbal.run.kind == BK7259_RUN_OPENING) {
        s_gimbal.opening_pending = false;
        io->opening = false;
        io->target_attempted = true;
    } else if (s_gimbal.run.kind == BK7259_RUN_LISTENING) {
        io->motion_due = now + LISTENING_INTERVAL_MS - ((now - s_gimbal.phase_at) % LISTENING_INTERVAL_MS);
    }
}

static void log_rx_bytes(const char *kind, const uint8_t *bytes, size_t length)
{
    static const char digits[] = "0123456789ABCDEF";
    enum { CHUNK_BYTES = 40 };
    char hex[3 * CHUNK_BYTES];
    for (size_t offset = 0; offset < length; offset += CHUNK_BYTES) {
        size_t count = length - offset;
        if (count > CHUNK_BYTES)
            count = CHUNK_BYTES;
        for (size_t i = 0; i < count; ++i) {
            uint8_t value = bytes[offset + i];
            hex[3 * i] = digits[value >> 4];
            hex[3 * i + 1] = digits[value & 15U];
            hex[3 * i + 2] = i + 1 == count ? '\0' : ' ';
        }
        MYBOT_LOGI(TAG, "UART RX %s len=%u offset=%u hex=%s", kind,
                   (unsigned)length, (unsigned)offset, hex);
    }
}

/* Retain partial frames between polls. Dump discarded spans only when the
 * parser consumes them, so a fragment kept in io->rx is never logged twice. */
static void drain_frames(gimbal_io_t *io, uint32_t now)
{
    size_t previous_bytes = io->used;
    if (uart_read_ready(GIMBAL_UART) == BK_OK) {
        size_t capacity = sizeof(io->rx) - io->used;
        int count = bk_uart_read_bytes(GIMBAL_UART, io->rx + io->used, (uint32_t)capacity, 0);
        if (count < 0 || (size_t)count > capacity) {
            MYBOT_LOGW(TAG, "UART receive failed");
            return;
        }
        io->used += (size_t)count;
    }

    size_t keep = io->used;
    size_t pos = 0;
    size_t unlogged = 0;
    const char *discard_kind = "discard";
    while (pos < io->used) {
        const uint8_t *frame = io->rx + pos;
        size_t remaining = io->used - pos;
        if (frame[0] != 3) {
            ++pos;
            continue;
        }
        if (remaining == 1) {
            if (keep == io->used)
                keep = pos;
            break;
        }
        bool charge = frame[1] == EB521_CHARGE_REPLY;
        bool run = frame[1] == EB521_RUN_REPLY;
        bool position = frame[1] == EB521_POS_REPLY;
        if (!charge && !run && !position) {
            ++pos;
            continue;
        }
        size_t header = run || position ? 3U : 4U;
        size_t length = 0;
        if (remaining >= header)
            length = run || position ? frame[2] + 5U : (size_t)frame[2] * 256U + frame[3] + 6U;
        bool valid_size = run ? length == 14U : position ? length == 9U :
                          length == 7U;
        if (length && !valid_size) {
            discard_kind = "bad-length";
            if (run && pos + header > previous_bytes)
                bk7259_gimbal_stats_run_event(&s_gimbal.stats, BK7259_RUN_STAT_BAD, now);
            if (charge && pos + 4 > previous_bytes)
                bk7259_gimbal_stats_power_bad_reply(&s_gimbal.stats);
            ++pos;
            continue;
        }
        if (!length || remaining < length) {
            if (keep == io->used)
                keep = pos;
            ++pos;
            continue;
        }
        uint16_t crc = (uint16_t)frame[length - 2] | (uint16_t)frame[length - 1] << 8;
        if (crc16(frame, length - 2) != crc) {
            discard_kind = "bad-crc";
            if (run && pos + length > previous_bytes)
                bk7259_gimbal_stats_run_event(&s_gimbal.stats, BK7259_RUN_STAT_BAD, now);
            if (charge && pos + length > previous_bytes)
                bk7259_gimbal_stats_power_bad_reply(&s_gimbal.stats);
            ++pos;
            continue;
        }
        log_rx_bytes(discard_kind, io->rx + unlogged, pos - unlogged);
        if (!charge)
            log_rx_bytes("frame", frame, length);
        if (position)
            on_position_reply(io, frame + header, now);
        else if (run)
            on_run_reply(io, frame + 3, now);
        else if (charge) {
            uint32_t accepted = s_gimbal.stats.snapshot.power.e6_00;
            on_charge_reply(io, frame[4], now);
            /* Only a matched successful power acknowledgement is routine. */
            if (s_gimbal.stats.snapshot.power.e6_00 == accepted)
                log_rx_bytes("frame", frame, length);
        }
        pos += length;
        unlogged = pos;
        discard_kind = "discard";
        keep = io->used;
    }
    log_rx_bytes(discard_kind, io->rx + unlogged, keep - unlogged);
    io->used -= keep;
    memmove(io->rx, io->rx + keep, io->used);
}

static void service_charge(gimbal_io_t *io, uint32_t now)
{
    if (io->charge_waiting) {
        if (now - io->charge_sent_at < CHARGE_ACK_TIMEOUT_MS)
            return;
        io->charge_waiting = false;
        if (io->charge_wire_control == 1)
            io->on_reply_uncertain = true;
        else
            io->off_reply_uncertain = true;
        if (io->charge_wire_ticket && s_gimbal.charge_off_pending &&
            io->charge_wire_ticket == s_gimbal.charge_off_ticket)
            finish_charge_off(io->charge_wire_ticket, -1);
    }

    bool stop = s_gimbal.charge_off_pending;
    bool heartbeat = heartbeat_enabled() && (s_gimbal.charge_changed || due(now, io->charge_due));
    if (!heartbeat && !stop)
        return;
    if (!tx_ready_for(io, EB521_CHARGE, 7U))
        return;

    bool charge_enabled = s_gimbal.settings.charge_enabled && !s_gimbal.charge_locked;
    uint8_t control = stop ? 0 : (uint8_t)charge_enabled;
    uint32_t ticket = stop ? s_gimbal.charge_off_ticket : 0;
    s_gimbal.charge_changed = control != (uint8_t)charge_enabled;
    io->charge_wire_control = control;
    io->charge_wire_ticket = ticket;
    io->charge_waiting = send_frame(io, EB521_CHARGE, &control, 1);
    io->charge_sent_at = io->charge_waiting ? io->last_tx_return_at : rtos_get_time();
    /* Start the heartbeat interval at the actual write. */
    io->charge_due = io->charge_sent_at + CHARGE_PERIOD_MS;
    bk7259_gimbal_stats_power_tx(&s_gimbal.stats, io->charge_sent_at, control, io->charge_waiting);
    if (!io->charge_waiting) {
        if (stop)
            finish_charge_off(ticket, -1);
    } else if (control == 1) {
        io->last_on_at = io->charge_sent_at;
    }
}

typedef enum { RUN_DEFERRED, RUN_SENT, RUN_TX_FAILED } run_submission_t;
static run_submission_t submit_one_step(gimbal_io_t *io, bk7259_run_kind_t kind,
                                        int16_t pan, int16_t pitch, uint16_t duration);

static void service_home(gimbal_io_t *io, uint32_t now)
{
    if (s_gimbal.run.id || !due(now, io->home_due))
        return;
    bool disabling = s_gimbal.disable_home_pending;
    position_state_t position = check_center_position(io, now);
    if (position == POSITION_CENTERED) {
        consume_position(io);
        /* The settings-off path finishes the check without reopening motion. */
        s_gimbal.disable_home_pending = false;
        if (s_gimbal.settings.motion_enabled)
            confirm_home(io);
        return;
    }
    if (position != POSITION_OFF_CENTER)
        return;
    io->pose_pan = io->position_pan;
    io->pose_pitch = io->position_pitch;
    run_submission_t result = submit_one_step(io, BK7259_RUN_HOME, 0, 0, RUN_HOME_MOVE_MS);
    if (result == RUN_DEFERRED)
        return;
    consume_position(io);
    io->home_due = rtos_get_time() + HOME_PERIOD_MS;
    if (disabling) {
        s_gimbal.disable_home_pending = false;
        MYBOT_LOGI(TAG, "servo control disabled: off-center; home attempted");
    }
}

static run_submission_t submit_planned_move(gimbal_io_t *io, int16_t pan, int16_t pitch,
                                            int16_t estimated_pan, int16_t estimated_pitch,
                                            uint32_t interval, unsigned int rate)
{
    unsigned int pan_distance = (unsigned int)abs(pan - estimated_pan);
    unsigned int pitch_distance = (unsigned int)abs(pitch - estimated_pitch);
    if (s_gimbal.run.replacing_id) {
        /* The last EA reports a start pose, while the bottom board executes
         * later waypoints autonomously. Budget a takeover from its full range. */
        const bk7259_run_plan_t *plan = &s_gimbal.run.plan;
        unsigned pan_low = (unsigned)abs(pan - plan->pan_min);
        unsigned pan_high = (unsigned)abs(pan - plan->pan_max);
        unsigned pitch_low = (unsigned)abs(pitch - plan->pitch_min);
        unsigned pitch_high = (unsigned)abs(pitch - plan->pitch_max);
        pan_distance = pan_low > pan_high ? pan_low : pan_high;
        pitch_distance = pitch_low > pitch_high ? pitch_low : pitch_high;
    }
    unsigned int distance = pan_distance > pitch_distance ? pan_distance : pitch_distance;
    /* EB521 executes an integer number of milliseconds per degree. Round
     * that bound up so a catch-up move also respects the configured rate. */
    uint32_t min_ms_per_degree = (10000U + rate - 1U) / rate;
    uint32_t travel_ms = (distance * min_ms_per_degree + 9U) / 10U;
    if (travel_ms < interval)
        travel_ms = interval;
    return submit_one_step(io, BK7259_RUN_TARGET, pan, pitch, (uint16_t)travel_ms);
}

/* A center preparation for a dialogue phase is an ordinary move, with its
 * own phase timing. It shares the same fresh-position gate as dedicated home. */
static run_submission_t prepare_dialogue_center(gimbal_io_t *io, uint32_t now, uint32_t duration,
                                                 unsigned int rate)
{
    position_state_t position = check_center_position(io, now);
    if (position == POSITION_CENTERED) {
        consume_position(io);
        io->confirmed_at_center = true;
        io->pose_pan = 0;
        io->pose_pitch = 0;
        s_gimbal.run.replacing_id = 0;
        return RUN_SENT;
    }
    if (position != POSITION_OFF_CENTER)
        return RUN_DEFERRED;
    run_submission_t result = submit_planned_move(io, 0, 0, io->position_pan, io->position_pitch,
                                                  duration, rate);
    if (result != RUN_DEFERRED)
        consume_position(io);
    return result;
}

static run_submission_t submit_action(gimbal_io_t *io, bk7259_run_kind_t kind,
                                     int16_t pan, int16_t pitch, const bk7259_run_step_t *single)
{
    uint8_t payload[FRAME_BYTES - 5U];
    uint8_t id = (uint8_t)(s_last_run_id + 1U);
    if (!id)
        id = 1;
    bk7259_run_plan_t plan;
    size_t size = single ? bk7259_run_encode_steps(single, 1, id, pan, pitch, payload, sizeof(payload), &plan) :
                           bk7259_run_encode(kind, id, pan, pitch, payload, sizeof(payload), &plan);
    if (size && !tx_ready_for(io, EB521_RUN, size + 5U))
        return RUN_DEFERRED;

    s_last_run_id = id;
    bool sent = size && send_frame(io, EB521_RUN, payload, size);
    uint32_t at = sent ? io->last_tx_return_at : rtos_get_time();
    bk7259_gimbal_stats_run_tx(&s_gimbal.stats, id, at, sent);
    if (!sent) {
        MYBOT_LOGW(TAG, "RUN TX failed id=%u kind=%s; centering", id, run_name(kind));
        if (kind != BK7259_RUN_HOME) {
            if (kind == BK7259_RUN_LIMIT_STEP && limit_running())
                limit_step()->result = BK7259_GIMBAL_LIMIT_TX_FAILED;
            recover_home(at);
            s_gimbal.motion.kind = MOTION_NONE;
        }
        return RUN_TX_FAILED;
    }
    MYBOT_LOGI(TAG, "RUN TX id=%u kind=%s replaces=%u steps=%u repeats=%u end=%d,%d nominal=%lu ms",
               id, run_name(kind), s_gimbal.run.replacing_id, plan.steps, plan.repeats,
               plan.pan, plan.pitch, (unsigned long)plan.duration_ms);
    if (s_gimbal.run.replacing_id) {
        include_run_pose(&plan, s_gimbal.run.plan.pan_min, s_gimbal.run.plan.pitch_min);
        include_run_pose(&plan, s_gimbal.run.plan.pan_max, s_gimbal.run.plan.pitch_max);
    }
    s_gimbal.run.id = id;
    s_gimbal.run.kind = kind;
    s_gimbal.run.revision = kind == BK7259_RUN_HOME ? s_gimbal.home_ticket : s_gimbal.motion.revision;
    s_gimbal.run.plan = plan;
    s_gimbal.run.started = false;
    s_gimbal.run.sent_at = at;
    s_gimbal.run.replacing_id = 0;
    io->confirmed_at_center = false;
    io->has_motion_attempt = true;
    io->motion_attempt_at = at;
    io->pose_pan = pan;
    io->pose_pitch = pitch;
    return RUN_SENT;
}

static void submit_run(gimbal_io_t *io, bk7259_run_kind_t kind, int16_t pan, int16_t pitch)
{
    (void)submit_action(io, kind, pan, pitch, NULL);
}

static run_submission_t submit_one_step(gimbal_io_t *io, bk7259_run_kind_t kind,
                                        int16_t pan, int16_t pitch, uint16_t duration)
{
    int16_t from_pan = io->pose_pan, from_pitch = io->pose_pitch;
    bk7259_run_step_t step = {3, pan, pitch, duration, 0};
    return submit_action(io, kind, from_pan, from_pitch, &step);
}

static void service_motion(gimbal_io_t *io, uint32_t now)
{
    if (s_gimbal.run.id)
        return;
    const motion_request_t *request = &s_gimbal.motion;
    uint32_t previous_revision = io->motion_revision;
    bool changed = previous_revision != request->revision;
    if (request->kind == MOTION_NONE ||
        (!changed && (io->target_attempted || !due(now, io->motion_due))) ||
        (io->has_motion_attempt && now - io->motion_attempt_at < CONTROL_PERIOD_MS))
        return;

    now = rtos_get_time();
    int16_t estimated_pan = io->pose_pan, estimated_pitch = io->pose_pitch;
    if (changed) {
        io->motion_revision = request->revision;
        /* A longer RUN may yield this slot to an imminently due heartbeat.
         * Retry at the next safe slot, not at the prior phase's due time. */
        io->motion_due = now;
        io->target_attempted = false;
        io->opening = s_gimbal.opening_pending;
    }

    if (request->kind == MOTION_SCENE) {
        static const bk7259_run_kind_t scene_runs[] = {
            [BK7259_GIMBAL_SCENE_HAPPY] = BK7259_RUN_HAPPY,
            [BK7259_GIMBAL_SCENE_SAD] = BK7259_RUN_SAD,
            [BK7259_GIMBAL_SCENE_ANGRY] = BK7259_RUN_ANGRY,
            [BK7259_GIMBAL_SCENE_SURPRISED] = BK7259_RUN_SURPRISED,
        };
        submit_run(io, scene_runs[request->scene], estimated_pan, estimated_pitch);
        return;
    }
    if (request->kind == MOTION_DIALOGUE && (io->opening || s_gimbal.phase == BK7259_GIMBAL_PHASE_SPEAKING)) {
        submit_run(io, io->opening ? BK7259_RUN_OPENING : BK7259_RUN_SPEAKING, estimated_pan, estimated_pitch);
        return;
    }

    unsigned int dialogue_rate = DIALOGUE_MAX_STEP * 1000U / CONTROL_PERIOD_MS;
    if (request->kind == MOTION_DIALOGUE && s_gimbal.phase == BK7259_GIMBAL_PHASE_LISTENING) {
        if (changed) {
            if (estimated_pan || estimated_pitch ||
                s_gimbal.run.replacing_id) {
                run_submission_t sent = prepare_dialogue_center(io, now, LISTENING_LEG_MS, dialogue_rate);
                if (sent == RUN_DEFERRED) {
                    io->motion_revision = previous_revision;
                    return;
                }
                if (sent == RUN_TX_FAILED && s_gimbal.run.replacing_id) {
                    recover_home(now);
                    return;
                }
            }
            io->motion_due = now + LISTENING_INTERVAL_MS - ((now - s_gimbal.phase_at) % LISTENING_INTERVAL_MS);
        } else {
            submit_run(io, BK7259_RUN_LISTENING, estimated_pan, estimated_pitch);
        }
        return;
    }

    bool thinking = request->kind == MOTION_DIALOGUE && s_gimbal.phase == BK7259_GIMBAL_PHASE_THINKING;
    int16_t pan = thinking ? 120 : request->kind == MOTION_TARGET ? request->target.pan : 0;
    int16_t pitch = request->kind == MOTION_TARGET ? request->target.pitch : 0;
    uint32_t duration = thinking ? THINKING_TURN_MS : MOTION_BLEND_MS;
    run_submission_t result = pan || pitch
        ? submit_planned_move(io, pan, pitch, estimated_pan, estimated_pitch, duration, dialogue_rate)
        : prepare_dialogue_center(io, now, duration, dialogue_rate);
    io->target_attempted = result != RUN_DEFERRED;
}

/* Timed dialogue stages drive the same mailbox transitions as live dialogue.
 * The hangup and each scene advance on their own center ticket. */
static void enter_test_stage(bk7259_gimbal_test_stage_t stage, uint32_t now)
{
    static const struct {
        bk7259_gimbal_phase_t phase;
        unsigned duration_ms;
    } dialogue[] = {
        [BK7259_GIMBAL_TEST_OPENING]   = {BK7259_GIMBAL_PHASE_NEUTRAL, 900},
        [BK7259_GIMBAL_TEST_LISTENING] = {BK7259_GIMBAL_PHASE_LISTENING, 5000},
        [BK7259_GIMBAL_TEST_THINKING]  = {BK7259_GIMBAL_PHASE_THINKING, 6000},
        [BK7259_GIMBAL_TEST_SPEAKING]  = {BK7259_GIMBAL_PHASE_SPEAKING, 4000},
        [BK7259_GIMBAL_TEST_NEUTRAL]   = {BK7259_GIMBAL_PHASE_NEUTRAL, 1000},
    };
    static const bk7259_gimbal_scene_t scenes[] = {
        BK7259_GIMBAL_SCENE_HAPPY, BK7259_GIMBAL_SCENE_SAD,
        BK7259_GIMBAL_SCENE_ANGRY, BK7259_GIMBAL_SCENE_SURPRISED,
    };
    s_gimbal.test.stage = stage;
    bk7259_gimbal_stats_stage(&s_gimbal.stats, stage);
    if (stage < BK7259_GIMBAL_TEST_HANGUP) {
        update_dialogue(true, dialogue[stage].phase, now);
        s_gimbal.test.due_at = now + dialogue[stage].duration_ms;
        return;
    }
    s_gimbal.test.expected_home = s_gimbal.home_ticket + 1U;
    s_gimbal.test.due_at = now + TEST_HOME_TIMEOUT_MS;
    if (stage == BK7259_GIMBAL_TEST_HANGUP) {
        update_dialogue(false, BK7259_GIMBAL_PHASE_NEUTRAL, now);
    } else {
        bk7259_gimbal_scene_t scene = scenes[stage - BK7259_GIMBAL_TEST_HAPPY];
        queue_scene(scene);
        s_gimbal.test.due_at += 4000U; /* Includes the longest preset trajectory. */
    }
}

/* Preserve the UART guard across a statistics reset. The first new frame
 * starts a fresh pair on the reporting side only. */
static void reset_stats_window(uint32_t now)
{
    bk7259_gimbal_stats_reset(&s_gimbal.stats, now);
    s_gimbal.stats_has_tx = false;
}

static void service_limit_test(gimbal_io_t *io, uint32_t now)
{
    bk7259_gimbal_limit_step_t *step = limit_step();
    if (step->result == BK7259_GIMBAL_LIMIT_PENDING) {
        /* RX has already been drained, including replies at the deadline. */
        if ((int32_t)(now - s_gimbal.test.due_at) <= 0)
            return;
        fail_run(now, BK7259_RUN_STAT_TIMEOUT, false);
        return;
    }
    if (step->result == BK7259_GIMBAL_LIMIT_REACHED) {
        if (!due(now, s_gimbal.test.due_at))
            return;
        if (s_gimbal.test.limit_index + 1U == BK7259_GIMBAL_LIMIT_STEP_COUNT) {
            finish_test(BK7259_GIMBAL_TEST_COMPLETED, now);
            return;
        }
        ++s_gimbal.test.limit_index;
        step = limit_step();
        s_gimbal.test.due_at = now + TEST_HOME_TIMEOUT_MS;
    }
    if (!step->pan && !step->pitch) {
        if (due(now, s_gimbal.test.due_at)) {
            step->result = BK7259_GIMBAL_LIMIT_TIMEOUT;
            recover_home(now);
            return;
        }
        position_state_t position = check_center_position(io, now);
        if (position == POSITION_CENTERED) {
            consume_position(io);
            io->confirmed_at_center = true;
            io->pose_pan = 0;
            io->pose_pitch = 0;
            step->result = BK7259_GIMBAL_LIMIT_REACHED;
            s_gimbal.test.due_at = now + LIMIT_DWELL_MS;
            return;
        }
        if (position != POSITION_OFF_CENTER)
            return;
        io->pose_pan = io->position_pan;
        io->pose_pitch = io->position_pitch;
    }
    unsigned pan_distance = (unsigned)abs(step->pan - io->pose_pan);
    unsigned pitch_distance = (unsigned)abs(step->pitch - io->pose_pitch);
    uint32_t pan_ms = (pan_distance * (5000U / step->pan_pps) + 9U) / 10U;
    uint32_t pitch_ms = (pitch_distance * (5000U / step->pitch_pps) + 9U) / 10U;
    uint16_t duration = (uint16_t)(pan_ms > pitch_ms ? pan_ms : pitch_ms);
    run_submission_t result = submit_one_step(io, BK7259_RUN_LIMIT_STEP, step->pan, step->pitch, duration);
    if (result != RUN_DEFERRED && !step->pan && !step->pitch)
        consume_position(io);
    if (result == RUN_SENT) {
        step->tx = 1;
        step->result = BK7259_GIMBAL_LIMIT_PENDING;
        s_gimbal.test.due_at = s_gimbal.run.sent_at +
            arrival_window(pan_distance, pitch_distance, step->pan_pps, step->pitch_pps);
    }
}

static void service_test(gimbal_io_t *io, uint32_t now)
{
    if (!test_active())
        return;
    if (s_gimbal.test.state == BK7259_GIMBAL_TEST_SCHEDULED) {
        if (s_gimbal.test.expected_home) {
            if (!s_gimbal.ready) {
                if (due(now, s_gimbal.test.due_at))
                    finish_test(BK7259_GIMBAL_TEST_INTERRUPTED, now);
                return;
            }
        } else if (!due(now, s_gimbal.test.due_at)) {
            return;
        }
        if (!s_gimbal.ready || !s_gimbal.accepting) {
            finish_test(BK7259_GIMBAL_TEST_INTERRUPTED, now);
            return;
        }
        if ((s_gimbal.test.result.limit_test || s_gimbal.test.result.limit_run_batch) && !io->confirmed_at_center) {
            start_home();
            s_gimbal.test.expected_home = s_gimbal.home_ticket;
            s_gimbal.test.due_at = now + TEST_HOME_TIMEOUT_MS;
            return;
        }
        reset_stats_window(now);
        s_gimbal.test.state = BK7259_GIMBAL_TEST_RUNNING;
        if (s_gimbal.test.result.limit_run_batch) {
            s_gimbal.stats.snapshot.limit_run_batch = true;
        } else if (s_gimbal.test.result.limit_test) {
            s_gimbal.stats.snapshot.limit_test = true;
            memcpy(s_gimbal.stats.snapshot.limit_steps, s_gimbal.test.result.limit_steps,
                   sizeof(s_gimbal.stats.snapshot.limit_steps));
        } else {
            enter_test_stage(BK7259_GIMBAL_TEST_OPENING, now);
        }
        return;
    }
    if (s_gimbal.test.result.limit_run_batch) {
        if (!s_gimbal.run.id)
            submit_run(io, BK7259_RUN_LIMIT, 0, 0);
        return;
    }
    if (limit_running()) {
        service_limit_test(io, now);
        return;
    }
    bk7259_gimbal_test_stage_t stage = s_gimbal.test.stage;
    if (stage < BK7259_GIMBAL_TEST_HANGUP) {
        if (!due(now, s_gimbal.test.due_at))
            return;
        if (stage == BK7259_GIMBAL_TEST_OPENING && s_gimbal.opening_pending) {
            if (due(now, s_gimbal.test.due_at + TEST_HOME_TIMEOUT_MS))
                recover_home(now);
            return;
        }
    } else if (!s_gimbal.ready || s_gimbal.centered_ticket != s_gimbal.test.expected_home) {
        if (due(now, s_gimbal.test.due_at)) {
            finish_test(BK7259_GIMBAL_TEST_INTERRUPTED, now);
            if (s_gimbal.ready)
                start_home();
        }
        return;
    }
    if (stage == BK7259_GIMBAL_TEST_SURPRISED) {
        bk7259_gimbal_stats_tick(&s_gimbal.stats, now);
        if (!s_gimbal.stats.snapshot.power.groups[BK7259_GIMBAL_POWER_STOP].pending &&
            !s_gimbal.stats.snapshot.power.groups[BK7259_GIMBAL_POWER_REQUEST].pending)
            finish_test(BK7259_GIMBAL_TEST_COMPLETED, now);
        return;
    }
    enter_test_stage((bk7259_gimbal_test_stage_t)(stage + 1), now);
}

static void worker(void *arg)
{
    (void)arg;
    gimbal_io_t io = {0};
    io.charge_due = rtos_get_time();
    io.last_link_rx_at = io.charge_due;
    for (;;) {
        if (rtos_lock_mutex(&s_lock) != BK_OK)
            break;
        uint32_t now = rtos_get_time();
        if (now - io.stats_tick_at >= 1000U) {
            io.stats_tick_at = now;
            bk7259_gimbal_stats_tick(&s_gimbal.stats, now);
        }
        sync_home(&io, now);
        drain_frames(&io, now);
        if (s_gimbal.disable_home_pending)
            service_home(&io, now);
        expire_run_if_due(now);
        service_charge(&io, now);
        service_position_probe(&io, rtos_get_time());
        now = rtos_get_time();
        if (s_gimbal.ready && now - io.last_link_rx_at >= LINK_LOSS_MS) {
            MYBOT_LOGW(TAG, "EB521 replies lost, centering again");
            recover_home(now);
        }
        if (s_gimbal.stopping && !s_gimbal.charge_off_pending && !s_gimbal.settings.pending) {
            unlock();
            break;
        }
        service_test(&io, now);
        sync_home(&io, now);
        if (!s_gimbal.stopping && s_gimbal.settings.motion_enabled) {
            if (s_gimbal.ready && !limit_running()) {
                service_motion(&io, now);
            } else if (!s_gimbal.ready) {
                io.opening = false;
                service_home(&io, now);
            }
        }
        bool motion_work = s_gimbal.disable_home_pending || (s_gimbal.settings.motion_enabled &&
                           (!s_gimbal.ready || s_gimbal.motion.kind != MOTION_NONE || limit_running() || s_gimbal.run.id));
        unsigned wait = io.charge_waiting || motion_work ? RX_POLL_MS : IDLE_WAIT_MS;
        bk7259_gimbal_settings_t settings = s_gimbal.settings;
        uint32_t settings_revision = s_gimbal.settings_revision;
        unlock();
        if (settings.pending) {
            int result = bk7259_gimbal_prefs_save(settings.motion_enabled, settings.charge_enabled);
            if (rtos_lock_mutex(&s_lock) != BK_OK)
                break;
            if (settings_revision == s_gimbal.settings_revision) {
                s_gimbal.settings.pending = false;
                s_gimbal.settings.save_failed = result < 0;
            }
            unlock();
            if (result < 0)
                MYBOT_LOGW(TAG, "gimbal settings save failed");
            continue;
        }
        bk_err_t ret = rtos_get_semaphore(&s_wake, wait);
        if (ret != BK_OK && ret != kTimeoutErr)
            break;
    }
    if (rtos_lock_mutex(&s_lock) == BK_OK) {
        finish_test(BK7259_GIMBAL_TEST_INTERRUPTED, rtos_get_time());
        s_gimbal.accepting = false;
        s_gimbal.stopping = true;
        s_gimbal.pending_probe = false;
        s_gimbal.probe_running = false;
        if (s_gimbal.settings.pending) {
            s_gimbal.settings.pending = false;
            s_gimbal.settings.save_failed = true;
        }
        if (s_gimbal.charge_off_pending)
            finish_charge_off(s_gimbal.charge_off_ticket, -1);
        unlock();
    }
    notify(&s_done);
    rtos_delete_thread(NULL);
}

static int release_uart(void)
{
    if (s_gimbal.uart_owned) {
        if (bk_uart_deinit(GIMBAL_UART) != BK_OK)
            return -1;
        s_gimbal.uart_owned = false;
    }
    if (s_gimbal.tx_mapped) {
        if (gpio_dev_unmap_by_func(GPIO_DEV_UART2_TXD) != BK_OK)
            return -1;
        s_gimbal.tx_mapped = false;
    }
    if (s_gimbal.rx_mapped) {
        if (gpio_dev_unmap_by_func(GPIO_DEV_UART2_RXD) != BK_OK)
            return -1;
        s_gimbal.rx_mapped = false;
    }
    return 0;
}

int bk7259_gimbal_prepare(void)
{
    if (!mailbox_initialized()) {
        beken_mutex_t lock = NULL;
        if (rtos_init_mutex(&lock) != BK_OK)
            return -1;
        /* Settings reads may come from the UI before platform preparation. */
        __atomic_store_n(&s_lock, lock, __ATOMIC_RELEASE);
    }
    if ((!s_wake && rtos_init_semaphore(&s_wake, 1) != BK_OK) ||
        (!s_done && rtos_init_semaphore(&s_done, 1) != BK_OK) ||
        (!s_centered && rtos_init_semaphore(&s_centered, 1) != BK_OK))
        return -1;
    if (rtos_lock_mutex(&s_lock) != BK_OK)
        return -1;
    if (s_gimbal.prepared) {
        bool active = s_gimbal.accepting && !s_gimbal.stopping;
        unlock();
        return active ? 0 : -1;
    }
    unlock();
    /* A previous unsuccessful initialization may still own UART/GPIO. */
    if (release_uart() < 0)
        return -1;
    if (s_gimbal.aosl_owned)
        aosl_dtor();
    if (rtos_lock_mutex(&s_lock) != BK_OK)
        return -1;
    memset(&s_gimbal, 0, sizeof(s_gimbal));
    reset_stats_window(rtos_get_time());
    unlock();
    bk7259_gimbal_settings_t settings = {0};
    settings.save_failed = bk7259_gimbal_prefs_load(&settings.motion_enabled,
                                                   &settings.charge_enabled) < 0;
    while (rtos_get_semaphore(&s_done, 0) == BK_OK) { }
    while (rtos_get_semaphore(&s_wake, 0) == BK_OK) { }
    while (rtos_get_semaphore(&s_centered, 0) == BK_OK) { }
    if (bk_uart_init(GIMBAL_UART, &k_uart_config) != BK_OK)
        return -1;
    s_gimbal.uart_owned = true;
    if (bk_uart_disable_rx_interrupt(GIMBAL_UART) != BK_OK ||
        bk_uart_disable_sw_fifo(GIMBAL_UART) != BK_OK)
        goto failed;
    if (gpio_dev_map_by_func(GPIO_DEV_UART2_TXD) != BK_OK)
        goto failed;
    s_gimbal.tx_mapped = true;
    if (gpio_dev_map_by_func(GPIO_DEV_UART2_RXD) != BK_OK)
        goto failed;
    s_gimbal.rx_mapped = true;
    /* Keep the logging runtime alive even when a failed product shutdown
     * drops its reference while this worker is retained for a later retry. */
    aosl_ctor();
    s_gimbal.aosl_owned = true;
    if (rtos_lock_mutex(&s_lock) != BK_OK)
        goto failed;
    s_gimbal.home_ticket = BOOT_HOME_TICKET;
    s_gimbal.settings = settings;
    bk_err_t created = rtos_create_psram_thread(&s_gimbal.worker, BEKEN_APPLICATION_PRIORITY,
                                                "eb521", worker, STACK_BYTES, NULL);
    s_gimbal.prepared = created == BK_OK;
    s_gimbal.accepting = created == BK_OK;
    unlock();
    if (created != BK_OK)
        goto failed;
    MYBOT_LOGI(TAG, "UART2 ready: GPIO2 TX/GPIO3 RX, 115200 8N1");
    return 0;
failed:
    if (release_uart() < 0) {
        MYBOT_LOGE(TAG, "initialization cleanup failed; retaining UART resources");
    } else if (s_gimbal.aosl_owned) {
        aosl_dtor();
        s_gimbal.aosl_owned = false;
    }
    return -1;
}

int bk7259_gimbal_update_dialogue(bool active, bk7259_gimbal_phase_t phase)
{
    if (phase < BK7259_GIMBAL_PHASE_NEUTRAL || phase > BK7259_GIMBAL_PHASE_SPEAKING)
        return -1;
    if (!mailbox_initialized())
        return active ? -1 : 0;
    if (rtos_lock_mutex(&s_lock) != BK_OK)
        return -1;
    if (!s_gimbal.prepared || !s_gimbal.accepting || s_gimbal.charge_locked) {
        unlock();
        return active ? -1 : 0;
    }
    if (limit_running() || (s_gimbal.test.result.limit_run_batch && test_active()))
        recover_home(rtos_get_time());
    else if (test_active())
        finish_test(BK7259_GIMBAL_TEST_INTERRUPTED, rtos_get_time());
    int result = update_dialogue(active, phase, rtos_get_time());
    unlock();
    return result;
}

/* The caller holds the mailbox lock. */
static int admit_motion(void)
{
    if (!s_gimbal.prepared || !s_gimbal.accepting || s_gimbal.charge_locked || s_gimbal.stopping)
        return -1;
    if (!s_gimbal.settings.motion_enabled)
        return BK7259_GIMBAL_MOTION_DISABLED;
    if (test_active())
        return BK7259_GIMBAL_BUSY;
    return s_gimbal.ready ? 0 : BK7259_GIMBAL_NOT_READY;
}

int bk7259_gimbal_send_next_command(void)
{
    static const int16_t positions[][2] = {{-300, 0}, {0, 100}, {0, -200}, {100, 0}};
    if (!mailbox_initialized() || rtos_lock_mutex(&s_lock) != BK_OK)
        return -1;
    int result = admit_motion();
    if (result == 0) {
        size_t index = s_gimbal.next_command;
        s_gimbal.next_command = (index + 1U) % (sizeof(positions) / sizeof(positions[0]));
        s_gimbal.opening_pending = false;
        s_gimbal.motion.kind = MOTION_TARGET;
        s_gimbal.motion.target.pan = positions[index][0];
        s_gimbal.motion.target.pitch = positions[index][1];
        ++s_gimbal.motion.revision;
        notify(&s_wake);
    }
    unlock();
    return result;
}

int bk7259_gimbal_request(bk7259_gimbal_scene_t scene)
{
    if (scene < BK7259_GIMBAL_SCENE_HAPPY || scene >= BK7259_GIMBAL_SCENE_COUNT ||
        !mailbox_initialized() || rtos_lock_mutex(&s_lock) != BK_OK)
        return -1;
    int result = admit_motion();
    if (result == 0) {
        queue_scene(scene);
        notify(&s_wake);
    }
    unlock();
    return result;
}

int bk7259_gimbal_request_probe(void)
{
    if (!mailbox_initialized() || rtos_lock_mutex(&s_lock) != BK_OK)
        return -1;
    int result = 0;
    if (!s_gimbal.prepared || !s_gimbal.accepting || s_gimbal.stopping || s_gimbal.charge_locked) {
        result = -1;
    } else if (s_gimbal.pending_probe || s_gimbal.probe_running) {
        result = -2;
    } else {
        s_gimbal.pending_probe = true;
        notify(&s_wake);
    }
    unlock();
    return result;
}

static uint32_t request_center(void)
{
    s_gimbal.conversation = false;
    /* An explicit request supersedes even a startup position query in flight. */
    if (s_gimbal.ready || s_gimbal.home_ticket == BOOT_HOME_TICKET) {
        start_home();
    } else {
        s_gimbal.motion.kind = MOTION_NONE;
        s_gimbal.opening_pending = false;
    }
    notify(&s_wake);
    return s_gimbal.home_ticket;
}

static int wait_for_center(uint32_t ticket, uint32_t timeout_ms)
{
    uint32_t start = rtos_get_time();
    for (;;) {
        if (rtos_lock_mutex(&s_lock) != BK_OK)
            return -1;
        bool done = (int32_t)(s_gimbal.centered_ticket - ticket) >= 0;
        bool stopped = s_gimbal.stopping;
        bool disabled = !s_gimbal.settings.motion_enabled;
        unlock();
        if (done || disabled)
            return 0;
        uint32_t elapsed = rtos_get_time() - start;
        if (stopped || elapsed >= timeout_ms)
            return -1;
        bk_err_t ret = rtos_get_semaphore(&s_centered, timeout_ms - elapsed);
        if (ret != BK_OK && ret != kTimeoutErr)
            return -1;
    }
}

int bk7259_gimbal_center_wait(uint32_t timeout_ms)
{
    if (!mailbox_initialized())
        return 0;
    if (rtos_lock_mutex(&s_lock) != BK_OK)
        return -1;
    if (!s_gimbal.prepared || !s_gimbal.settings.motion_enabled) {
        unlock();
        return 0;
    }
    finish_test(BK7259_GIMBAL_TEST_INTERRUPTED, rtos_get_time());
    uint32_t ticket = request_center();
    unlock();
    return wait_for_center(ticket, timeout_ms);
}

static uint32_t request_charge_off(void)
{
    if (!s_gimbal.charge_off_pending) {
        s_gimbal.charge_off_pending = true;
        ++s_gimbal.charge_off_ticket;
    }
    notify(&s_wake);
    return s_gimbal.charge_off_ticket;
}

/* The caller holds the mailbox lock. */
static bool settings_available(void)
{
    return s_gimbal.prepared && s_gimbal.accepting && !s_gimbal.stopping && !s_gimbal.charge_locked;
}

static void schedule_settings_save(void)
{
    s_gimbal.settings.pending = true;
    s_gimbal.settings.save_failed = false;
    ++s_gimbal.settings_revision;
    notify(&s_wake);
}

int bk7259_gimbal_request_motion_enabled(bool enabled)
{
    if (!mailbox_initialized() || rtos_lock_mutex(&s_lock) != BK_OK)
        return -1;
    if (!settings_available()) {
        unlock();
        return -1;
    }
    if (enabled != s_gimbal.settings.motion_enabled) {
        finish_test(BK7259_GIMBAL_TEST_INTERRUPTED, rtos_get_time());
        s_gimbal.settings.motion_enabled = enabled;
        s_gimbal.disable_home_pending = !enabled;
        start_home();
        notify(&s_centered);
        schedule_settings_save();
    } else if (s_gimbal.settings.save_failed) {
        schedule_settings_save();
    }
    unlock();
    return 0;
}

int bk7259_gimbal_set_charging(bool enabled)
{
    if (!mailbox_initialized() || rtos_lock_mutex(&s_lock) != BK_OK)
        return -1;
    if (!settings_available()) {
        unlock();
        return -1;
    }
    if (enabled != s_gimbal.settings.charge_enabled) {
        s_gimbal.settings.charge_enabled = enabled;
        s_gimbal.charge_changed = true;
        if (!enabled)
            (void)request_charge_off();
        schedule_settings_save();
    } else if (s_gimbal.settings.save_failed) {
        schedule_settings_save();
    }
    unlock();
    return 0;
}

int bk7259_gimbal_get_settings(bk7259_gimbal_settings_t *settings)
{
    if (!settings || !mailbox_initialized() || rtos_lock_mutex(&s_lock) != BK_OK)
        return -1;
    bool available = settings_available();
    if (available)
        *settings = s_gimbal.settings;
    unlock();
    return available ? 0 : -1;
}

int bk7259_gimbal_get_stats(bk7259_gimbal_stats_snapshot_t *out)
{
    if (!out || !mailbox_initialized() || rtos_lock_mutex(&s_lock) != BK_OK)
        return -1;
    bool prepared = s_gimbal.prepared;
    if (prepared) {
        if (s_gimbal.test.state == BK7259_GIMBAL_TEST_IDLE || s_gimbal.test.state == BK7259_GIMBAL_TEST_RUNNING)
            bk7259_gimbal_stats_snapshot(&s_gimbal.stats, rtos_get_time(), out);
        else
            *out = s_gimbal.test.result;
        out->test_state = s_gimbal.test.state;
        out->test_stage = s_gimbal.test.stage;
        out->motion_ready = s_gimbal.ready;
    }
    unlock();
    return prepared ? 0 : -1;
}

int bk7259_gimbal_reset_stats(void)
{
    if (!mailbox_initialized() || rtos_lock_mutex(&s_lock) != BK_OK)
        return -1;
    int result = -1;
    if (test_active()) {
        result = BK7259_GIMBAL_BUSY;
    } else if (s_gimbal.prepared) {
        reset_stats_window(rtos_get_time());
        memset(&s_gimbal.test, 0, sizeof(s_gimbal.test));
        result = 0;
    }
    unlock();
    return result;
}

static int schedule_test(bool limits, bool batch)
{
    if (!mailbox_initialized() || rtos_lock_mutex(&s_lock) != BK_OK)
        return -1;
    int result = admit_motion();
    if (result == 0 && (s_gimbal.conversation || s_gimbal.motion.kind != MOTION_NONE))
        result = BK7259_GIMBAL_BUSY;
    if (result == 0) {
        memset(&s_gimbal.test, 0, sizeof(s_gimbal.test));
        s_gimbal.test.result.limit_run_batch = batch;
        if (limits) {
            s_gimbal.test.result.limit_test = true;
            bk7259_run_limit_targets(s_gimbal.test.result.limit_steps);
        }
        s_gimbal.test.state = BK7259_GIMBAL_TEST_SCHEDULED;
        s_gimbal.test.due_at = rtos_get_time() + TEST_START_DELAY_MS;
        notify(&s_wake);
    }
    unlock();
    return result;
}

int bk7259_gimbal_schedule_test(void)
{
    return schedule_test(false, false);
}

int bk7259_gimbal_schedule_limit_test(void)
{
    return schedule_test(true, false);
}

int bk7259_gimbal_schedule_limit_run(void)
{
    return schedule_test(false, true);
}

static int wait_for_charge_off(uint32_t ticket, uint32_t timeout_ms)
{
    uint32_t start = rtos_get_time();
    for (;;) {
        if (rtos_lock_mutex(&s_lock) != BK_OK)
            return -1;
        bool done = (int32_t)(s_gimbal.charge_off_completed - ticket) >= 0 &&
                    !s_gimbal.settings.pending && !s_gimbal.disable_home_pending;
        int result = s_gimbal.charge_off_result;
        unlock();
        if (done)
            return result;
        uint32_t elapsed = rtos_get_time() - start;
        if (elapsed >= timeout_ms)
            return -1;
        uint32_t wait = timeout_ms - elapsed;
        if (rtos_delay_milliseconds(wait > IDLE_WAIT_MS ? IDLE_WAIT_MS : wait) != BK_OK)
            return -1;
    }
}

int bk7259_gimbal_stop_charging_wait(uint32_t timeout_ms)
{
    if (!mailbox_initialized())
        return 0;
    if (rtos_lock_mutex(&s_lock) != BK_OK)
        return -1;
    if (!s_gimbal.prepared) {
        unlock();
        return 0;
    }
    if (s_gimbal.stopping) {
        unlock();
        return -1;
    }
    finish_test(BK7259_GIMBAL_TEST_INTERRUPTED, rtos_get_time());
    s_gimbal.charge_locked = true;
    s_gimbal.pending_probe = false;
    s_gimbal.opening_pending = false;
    s_gimbal.conversation = false;
    s_gimbal.motion.kind = MOTION_NONE;
    ++s_gimbal.motion.revision;
    uint32_t ticket = request_charge_off();
    unlock();
    return wait_for_charge_off(ticket, timeout_ms);
}

int bk7259_gimbal_shutdown(void)
{
    if (!mailbox_initialized())
        return 0;
    if (rtos_lock_mutex(&s_lock) != BK_OK)
        return -1;
    bool prepared = s_gimbal.prepared;
    bool stopping = s_gimbal.stopping;
    s_gimbal.accepting = false;
    unlock();

    if (prepared && !stopping) {
        /* Centering and charging can progress together, but send no new
         * charging heartbeat while waiting for the worker to exit. */
        if (bk7259_gimbal_stop_charging_wait(CHARGE_ACK_TIMEOUT_MS * 3U) < 0)
            MYBOT_LOGW(TAG, "charge stop unconfirmed; EB521 will time out");
        if (bk7259_gimbal_center_wait(STOP_TIMEOUT_MS) < 0)
            MYBOT_LOGW(TAG, "centering unconfirmed before shutdown");
        if (rtos_lock_mutex(&s_lock) != BK_OK)
            return -1;
        s_gimbal.stopping = true;
        notify(&s_wake);
        unlock();
    }
    if (prepared) {
        if (rtos_get_semaphore(&s_done, STOP_TIMEOUT_MS) != BK_OK)
            return -1;
        if (rtos_lock_mutex(&s_lock) != BK_OK)
            return -1;
        s_gimbal.prepared = false;
        s_gimbal.worker = NULL;
        unlock();
    }
    if (release_uart() < 0)
        return -1;
    if (s_gimbal.aosl_owned) {
        aosl_dtor();
        s_gimbal.aosl_owned = false;
    }
    return 0;
}
