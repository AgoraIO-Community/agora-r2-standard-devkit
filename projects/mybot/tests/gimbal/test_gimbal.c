/* SPDX-License-Identifier: Apache-2.0 */
/* Exercise the production parser and UART worker against an EB521 V1.3 RUN/GET_POS model. */
#include <assert.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "../../../../components/mybot/mybot_sdk/platforms/bk7259/bk7259_gimbal.c"

#define HOST_CLOCK_SCALE 10U
#define ARRAY_COUNT(array) (sizeof(array) / sizeof((array)[0]))
#define EXPECTED_CHARGE_PERIOD_MS 2000U
#define MODEL_CHARGE_EXPIRY_MS 3000U

struct host_semaphore { pthread_mutex_t mutex; int count, maximum; };
struct host_thread { pthread_t id; void (*function)(void *); void *argument; };


typedef struct {
    uint8_t bytes[14];
    uint32_t at;
} wire_record_t;

typedef struct {
    uint32_t at;
    uint8_t command;
    uint8_t control;
    unsigned size;
    bool test_running;
} tx_event_t;

static const uint8_t charge_on_frame[] = {3, 0x66, 0, 1, 1, 0xbe, 0xd8};
static const uint8_t charge_off_frame[] = {3, 0x66, 0, 1, 0, 0x7f, 0x18};
static const uint8_t charge_ack_frame[] = {3, 0xe6, 0, 1, 0, 0x56, 0xd8};
static const uint8_t charge_invalid_frame[] = {3, 0xe6, 0, 1, 2, 0xd7, 0x19};
static const uint8_t get_pos_frame[] = {3, 0x6b, 0, 0xae, 0xf0};

/* Decode the December 3 table directly from the wire, independently of the encoder. */
typedef struct {
    uint8_t mask;
    int16_t pan, pitch;
    uint16_t move, hold;
} model_step_t;

typedef struct {
    uint32_t at;
    uint8_t id, cycles, count;
    model_step_t steps[20];
} run_record_t;

typedef struct {
    pthread_mutex_t mutex;
    bool uart_open, tx_mapped, rx_mapped;
    bool rx_irq_enabled, sw_fifo_enabled;
    uint8_t fifo[4096];
    size_t fifo_size;
    unsigned rx_reads, rx_bytes;
    wire_record_t charge[128];
    tx_event_t tx_events[1700];
    run_record_t runs[128];
    unsigned run_count;
    unsigned active_run, run_step, run_cycle;
    uint32_t step_started_at;
    int16_t step_start_pan, step_start_pitch;
    bool drop_run_start, drop_run_done, reject_run, ignore_run;
    unsigned charge_count, tx_event_count;
    unsigned stop_attempts;
    unsigned pos_queries;
    enum { POS_SILENT, POS_VALID, POS_UNKNOWN, POS_BAD_CRC } position_response;
    int16_t pan, pitch;
    bool online, tx_paused;
    bool fail_next_move_write;
    uint32_t next_move_write_delay_ms;
    bool charging, drop_charge_on_ack, drop_charge_stop;
    unsigned charge_expirations;
    uint32_t charge_expires, next_charge_write_delay_ms;
    bool saved_motion_enabled, saved_charge_enabled;
    bool prefs_load_fails, prefs_save_fails, hold_prefs_save;
    unsigned prefs_save_calls;
} controller_model_t;

static controller_model_t controller = {.mutex = PTHREAD_MUTEX_INITIALIZER};

static uint64_t clock_origin;
static uint32_t fixed_test_time;
static bool deny_done_wait, deny_thread_create;
static unsigned aosl_references, aosl_constructors, aosl_destructors;
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned log_calls;

void aosl_ctor(void) { ++aosl_references; ++aosl_constructors; }
void aosl_dtor(void)
{
    assert(aosl_references > 0);
    --aosl_references; ++aosl_destructors;
}

static uint64_t monotonic_ns(void)
{
    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
}

static void host_sleep_us(unsigned microseconds)
{
    struct timespec duration = {microseconds / 1000000U, (microseconds % 1000000U) * 1000U};
    nanosleep(&duration, NULL);
}

int bk7259_gimbal_prefs_load(bool *motion, bool *charge)
{
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    bool fail = controller.prefs_load_fails;
    *motion = !fail && controller.saved_motion_enabled;
    *charge = !fail && controller.saved_charge_enabled;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    return fail ? -1 : 0;
}

int bk7259_gimbal_prefs_save(bool motion, bool charge)
{
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    ++controller.prefs_save_calls;
    while (controller.hold_prefs_save) {
        assert(pthread_mutex_unlock(&controller.mutex) == 0);
        host_sleep_us(100);
        assert(pthread_mutex_lock(&controller.mutex) == 0);
    }
    bool fail = controller.prefs_save_fails;
    if (!fail) {
        controller.saved_motion_enabled = motion;
        controller.saved_charge_enabled = charge;
    }
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    return fail ? -1 : 0;
}

uint32_t rtos_get_time(void)
{
    if (fixed_test_time)
        return fixed_test_time;
    return (uint32_t)((monotonic_ns() - clock_origin) / (1000000U / HOST_CLOCK_SCALE));
}

static uint16_t wire_crc(const uint8_t *data, size_t size)
{
    uint16_t value = 0xffff;
    for (size_t i = 0; i < size; ++i) {
        value ^= data[i];
        for (int bit = 0; bit < 8; ++bit) {
            unsigned carry = value & 1;
            value >>= 1;
            if (carry) value ^= 0xa001;
        }
    }
    return value;
}

static void deliver_reply_locked(const uint8_t *frame, size_t bytes)
{
    assert(controller.fifo_size + bytes <= sizeof(controller.fifo));
    memcpy(controller.fifo + controller.fifo_size, frame, bytes);
    controller.fifo_size += bytes;
}


static size_t make_run_event(uint8_t *frame, uint8_t id, uint8_t state, uint8_t reason,
                             uint8_t step, uint8_t cycle, int16_t pan, int16_t pitch)
{
    uint8_t event[] = {3, 0xea, 9, id, state, reason, step, cycle,
                       (uint8_t)pan, (uint8_t)((uint16_t)pan >> 8),
                       (uint8_t)pitch, (uint8_t)((uint16_t)pitch >> 8), 0, 0};
    uint16_t checksum = wire_crc(event, sizeof(event) - 2);
    event[12] = (uint8_t)checksum;
    event[13] = (uint8_t)(checksum >> 8);
    memcpy(frame, event, sizeof(event));
    return sizeof(event);
}

static void run_event_locked(uint8_t id, uint8_t state, uint8_t reason,
                             uint8_t step, uint8_t cycle, int16_t pan, int16_t pitch)
{
    uint8_t frame[14];
    size_t count = make_run_event(frame, id, state, reason, step, cycle, pan, pitch);
    deliver_reply_locked(frame, count);
}

static void pos_reply_locked(int16_t pan, int16_t pitch)
{
    uint8_t frame[] = {3, 0xeb, 4, (uint8_t)pan, (uint8_t)((uint16_t)pan >> 8),
                       (uint8_t)pitch, (uint8_t)((uint16_t)pitch >> 8), 0, 0};
    uint16_t checksum = wire_crc(frame, sizeof(frame) - 2);
    frame[7] = (uint8_t)checksum;
    frame[8] = (uint8_t)(checksum >> 8);
    deliver_reply_locked(frame, sizeof(frame));
}

static void run_tick_locked(uint32_t now)
{
    if (!controller.active_run)
        return;
    const run_record_t *run = &controller.runs[controller.active_run - 1];
    for (;;) {
        const model_step_t *step = &run->steps[controller.run_step];
        uint32_t elapsed = now - controller.step_started_at;
        uint32_t t = elapsed < step->move ? elapsed : step->move;
        if (step->mask & 1U)
            controller.pan = controller.step_start_pan +
                (step->pan - controller.step_start_pan) * (int32_t)t / step->move;
        if (step->mask & 2U)
            controller.pitch = controller.step_start_pitch +
                (step->pitch - controller.step_start_pitch) * (int32_t)t / step->move;
        if (elapsed < (uint32_t)step->move + step->hold)
            return;
        controller.step_started_at += (uint32_t)step->move + step->hold;
        controller.step_start_pan = controller.pan;
        controller.step_start_pitch = controller.pitch;
        if (++controller.run_step < run->count)
            continue;
        controller.run_step = 0;
        if (++controller.run_cycle <= run->cycles)
            continue;
        controller.active_run = 0;
        if (!controller.drop_run_done)
            run_event_locked(run->id, 2, 0, run->count, run->cycles, controller.pan, controller.pitch);
        return;
    }
}

static void controller_tick_locked(void)
{
    uint32_t now = rtos_get_time();
    if (controller.charging && (int32_t)(now - controller.charge_expires) >= 0) {
        controller.charging = false;
        ++controller.charge_expirations;
    }
    run_tick_locked(now);

}

static void controller_tick(void)
{
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller_tick_locked();
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
}

bk_err_t rtos_init_mutex(beken_mutex_t *mutex)
{
    *mutex = malloc(sizeof(**mutex));
    assert(*mutex);
    return pthread_mutex_init(*mutex, NULL) == 0 ? BK_OK : -3;
}
bk_err_t rtos_lock_mutex(beken_mutex_t *mutex) { return pthread_mutex_lock(*mutex) == 0 ? BK_OK : -3; }
bk_err_t rtos_unlock_mutex(beken_mutex_t *mutex) { return pthread_mutex_unlock(*mutex) == 0 ? BK_OK : -3; }
bk_err_t rtos_init_semaphore(beken_semaphore_t *semaphore, int maximum)
{
    *semaphore = calloc(1, sizeof(**semaphore));
    assert(*semaphore);
    (*semaphore)->maximum = maximum;
    return pthread_mutex_init(&(*semaphore)->mutex, NULL) == 0 ? BK_OK : -3;
}
bk_err_t rtos_set_semaphore(beken_semaphore_t *semaphore)
{
    assert(*semaphore);
    pthread_mutex_lock(&(*semaphore)->mutex);
    int ret = kTimeoutErr;
    if ((*semaphore)->count < (*semaphore)->maximum) { ++(*semaphore)->count; ret = BK_OK; }
    pthread_mutex_unlock(&(*semaphore)->mutex);
    return ret;
}
bk_err_t rtos_get_semaphore(beken_semaphore_t *semaphore, uint32_t timeout)
{
    if (semaphore == &s_done && timeout && deny_done_wait) {
        deny_done_wait = false;
        return kTimeoutErr;
    }
    uint32_t start = rtos_get_time();
    for (;;) {
        controller_tick();
        pthread_mutex_lock(&(*semaphore)->mutex);
        bool ready = (*semaphore)->count > 0;
        if (ready) --(*semaphore)->count;
        pthread_mutex_unlock(&(*semaphore)->mutex);
        if (ready) return BK_OK;
        if (rtos_get_time() - start >= timeout) return kTimeoutErr;
        host_sleep_us(100);
    }
}
bk_err_t rtos_delay_milliseconds(uint32_t ms)
{
    host_sleep_us((ms * 1000U) / HOST_CLOCK_SCALE);
    controller_tick();
    return BK_OK;
}
static void *thread_entry(void *argument)
{
    struct host_thread *thread = argument;
    thread->function(thread->argument);
    return NULL;
}
bk_err_t rtos_create_psram_thread(beken_thread_t *thread, uint8_t priority,
                                const char *name, void (*function)(void *),
                                uint32_t stack_size, void *argument)
{
    assert(stack_size == 4096 && priority == BEKEN_APPLICATION_PRIORITY);
    if (deny_thread_create) { deny_thread_create = false; return -3; }
    *thread = malloc(sizeof(**thread));
    assert(*thread);
    (*thread)->function = function; (*thread)->argument = argument;
    return pthread_create(&(*thread)->id, NULL, thread_entry, *thread) == 0 ? BK_OK : -3;
}
bk_err_t rtos_delete_thread(beken_thread_t *thread)
{
    assert(!thread);
    pthread_exit(NULL);
}

bk_err_t bk_uart_init(uart_id_t id, const uart_config_t *config)
{
    assert(id == UART_ID_2 && config->baud_rate == 115200 &&
           config->data_bits == UART_DATA_8_BITS && config->parity == UART_PARITY_NONE &&
           config->stop_bits == UART_STOP_BITS_1 && config->flow_ctrl == UART_FLOWCTRL_DISABLE &&
           config->rx_dma_en == UART_DMA_DISABLE && config->tx_dma_en == UART_DMA_DISABLE);
    controller.uart_open = true;
    controller.rx_irq_enabled = true;
    controller.sw_fifo_enabled = true;
    return BK_OK;
}
bk_err_t bk_uart_deinit(uart_id_t id)
{
    assert(id == UART_ID_2);
    controller.uart_open = false;
    return BK_OK;
}
bk_err_t bk_uart_disable_rx_interrupt(uart_id_t id)
{
    assert(id == UART_ID_2 && controller.uart_open);
    controller.rx_irq_enabled = false;
    return BK_OK;
}

bk_err_t bk_uart_disable_sw_fifo(uart_id_t id)
{
    assert(id == UART_ID_2 && controller.uart_open && !controller.rx_irq_enabled);
    controller.sw_fifo_enabled = false;
    return BK_OK;
}

bool bk_uart_is_tx_over(uart_id_t id)
{
    assert(id == UART_ID_2);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    bool ready = !controller.tx_paused;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    return ready;
}
bk_err_t gpio_dev_map_by_func(int function)
{
    if (function == GPIO_DEV_UART2_TXD) controller.tx_mapped = true;
    else if (function == GPIO_DEV_UART2_RXD) controller.rx_mapped = true;
    else assert(0);
    return BK_OK;
}
bk_err_t gpio_dev_unmap_by_func(int function)
{
    if (function == GPIO_DEV_UART2_TXD) controller.tx_mapped = false;
    else if (function == GPIO_DEV_UART2_RXD) controller.rx_mapped = false;
    else assert(0);
    return BK_OK;
}
static uint16_t wire_u16(const uint8_t *data)
{
    return (uint16_t)(data[0] | (uint16_t)data[1] << 8);
}

static uint32_t controller_axis_ms(int16_t start, int16_t target, uint16_t speed)
{
    return (uint32_t)abs((int)target - start) * (5000U / speed) / 10U;
}

static void receive_run_locked(const uint8_t *frame, size_t size)
{
    const uint8_t *cursor = frame + 3, *end = frame + size - 2;
    assert(end - cursor >= 3 && controller.run_count < ARRAY_COUNT(controller.runs));
    run_record_t *run = &controller.runs[controller.run_count++];
    run->at = rtos_get_time();
    run->id = *cursor++;
    run->cycles = *cursor++;
    run->count = *cursor++;
    assert(run->id && run->cycles && run->count && run->count <= ARRAY_COUNT(run->steps));
    for (unsigned i = 0; i < run->count; ++i) {
        model_step_t *step = &run->steps[i];
        assert(cursor < end);
        step->mask = *cursor++;
        assert(step->mask >= 1 && step->mask <= 3);
        if (step->mask & 1U) {
            assert(end - cursor >= 2);
            step->pan = (int16_t)wire_u16(cursor);
            assert(abs(step->pan) <= 900);
            cursor += 2;
        }
        if (step->mask & 2U) {
            assert(end - cursor >= 2);
            step->pitch = (int16_t)wire_u16(cursor);
            assert(step->pitch >= -300 && step->pitch <= 150);
            cursor += 2;
        }
        assert(end - cursor >= 4);
        step->move = wire_u16(cursor);
        step->hold = wire_u16(cursor + 2);
        assert(step->move);
        cursor += 4;
    }
    assert(cursor == end);
    if (!controller.online || controller.ignore_run)
        return;
    if (controller.reject_run) {
        run_event_locked(run->id, 1, 6, 0, 0, 0, 0);
        return;
    }
    controller.active_run = controller.run_count;
    controller.run_step = 0;
    controller.run_cycle = 1;
    controller.step_started_at = run->at;
    controller.step_start_pan = controller.pan;
    controller.step_start_pitch = controller.pitch;
    if (!controller.drop_run_start)
        run_event_locked(run->id, 0, 0, 1, 1, controller.pan, controller.pitch);
}

static bk_err_t receive_charge_locked(const uint8_t *frame)
{
    if (frame[4] == 1) {
        assert(!memcmp(frame, charge_on_frame, sizeof(charge_on_frame)));
        if (!controller.online) {
            return BK_OK;
        }
        controller.charging = true;
        controller.charge_expires = rtos_get_time() + MODEL_CHARGE_EXPIRY_MS;
        if (controller.drop_charge_on_ack) {
            return BK_OK;
        }
    } else {
        assert(frame[4] == 0 && !memcmp(frame, charge_off_frame, sizeof(charge_off_frame)));
        ++controller.stop_attempts;
        if (!controller.online) {
            return BK_OK;
        }
        if (controller.drop_charge_stop) {
            return BK_OK;
        }
        controller.charging = false;
    }
    deliver_reply_locked(charge_ack_frame, sizeof(charge_ack_frame));
    return BK_OK;
}

static void record_tx_event_locked(const uint8_t *frame, unsigned size)
{
    assert(controller.tx_event_count < ARRAY_COUNT(controller.tx_events));
    controller.tx_events[controller.tx_event_count++] = (tx_event_t){
        .at = rtos_get_time(),
        .command = frame[1],
        .size = size,
        .control = frame[4],
        .test_running = s_gimbal.test.state == BK7259_GIMBAL_TEST_RUNNING,
    };
}

bk_err_t bk_uart_write_bytes(uart_id_t id, const void *data, uint32_t size)
{
    assert(id == UART_ID_2 && size >= 5 && size <= 200);
    const uint8_t *frame = data;
    bool short_length = frame[1] == 0x6a || frame[1] == 0x6b;
    assert(frame[0] == 3 && size == (short_length ? 5U + frame[2] : 6U + frame[2] * 256U + frame[3]));
    assert(wire_crc(frame, size - 2) == wire_u16(frame + size - 2));
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller_tick_locked();
    if (frame[1] == 0x6b) {
        assert(size == sizeof(get_pos_frame) && !memcmp(frame, get_pos_frame, size));
        ++controller.pos_queries;
        record_tx_event_locked(frame, size);
        if (controller.online && controller.position_response != POS_SILENT) {
            pos_reply_locked(controller.position_response == POS_UNKNOWN ? INT16_MAX : controller.pan,
                             controller.pitch);
            if (controller.position_response == POS_BAD_CRC)
                controller.fifo[controller.fifo_size - 1] ^= 1U;
        }
        assert(pthread_mutex_unlock(&controller.mutex) == 0);
        return BK_OK;
    }
    if (frame[1] == 0x6a) {
        if (controller.fail_next_move_write) {
            controller.fail_next_move_write = false;
            assert(pthread_mutex_unlock(&controller.mutex) == 0);
            return -1;
        }
        receive_run_locked(frame, size);
        record_tx_event_locked(frame, size);
        assert(pthread_mutex_unlock(&controller.mutex) == 0);
        return BK_OK;
    }
    /* Any legacy movement or diagnostic byte is a test failure. */
    assert(frame[1] == 0x66 && size == 7 && frame[4] <= 1);
    assert(controller.charge_count < ARRAY_COUNT(controller.charge));
    if (controller.next_charge_write_delay_ms) {
        host_sleep_us(controller.next_charge_write_delay_ms * 1000U / HOST_CLOCK_SCALE);
        controller.next_charge_write_delay_ms = 0;
        controller_tick_locked();
    }
    wire_record_t *record = &controller.charge[controller.charge_count++];
    memcpy(record->bytes, frame, size);
    record->at = rtos_get_time();
    bk_err_t result = receive_charge_locked(frame);
    if (result == BK_OK)
        record_tx_event_locked(frame, size);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    return result;
}

bk_err_t uart_read_ready(uart_id_t id)
{
    assert(id == UART_ID_2 && controller.uart_open &&
           !controller.rx_irq_enabled && !controller.sw_fifo_enabled);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller_tick_locked();
    bool ready = controller.fifo_size > 0;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    return ready ? BK_OK : kTimeoutErr;
}

int bk_uart_read_bytes(uart_id_t id, void *data, uint32_t size, uint32_t timeout)
{
    assert(id == UART_ID_2 && size > 0 && timeout == 0 && controller.uart_open &&
           !controller.rx_irq_enabled && !controller.sw_fifo_enabled);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.fifo_size > 0);
    ++controller.rx_reads;
    size_t count = controller.fifo_size < size ? controller.fifo_size : size;
    controller.rx_bytes += count;
    memcpy(data, controller.fifo, count);
    controller.fifo_size -= count;
    memmove(controller.fifo, controller.fifo + count, controller.fifo_size);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    return (int)count;
}

void aosl_log(int level, const char *format, ...)
{
    char message[512];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    assert(pthread_mutex_lock(&log_lock) == 0);
    ++log_calls;
    assert(pthread_mutex_unlock(&log_lock) == 0);
    if (getenv("GIMBAL_TEST_LOGS")) {
        fputs(message, stderr);
    }
}

static void reset_controller(void)
{
    assert(aosl_references == 1 && !controller.uart_open);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    memset((uint8_t *)&controller + offsetof(controller_model_t, uart_open), 0,
           sizeof(controller) - offsetof(controller_model_t, uart_open));
    controller.online = true;
    controller.position_response = POS_VALID;
    controller.saved_motion_enabled = true;
    controller.saved_charge_enabled = true;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    log_calls = 0;
}

static void wait_for_count(const unsigned *counter, unsigned wanted)
{
    uint64_t deadline = monotonic_ns() + 5000000000ULL;
    for (;;) {
        assert(pthread_mutex_lock(&controller.mutex) == 0);
        unsigned count = *counter;
        assert(pthread_mutex_unlock(&controller.mutex) == 0);
        if (count >= wanted) {
            return;
        }
        assert(monotonic_ns() < deadline);
        host_sleep_us(1000);
    }
}

static void wait_until_motion_ready(void);

static void start_and_wait_for_home(void)
{
    assert(bk7259_gimbal_prepare() == 0);
    wait_until_motion_ready();
    assert(controller.pos_queries == 1 && controller.run_count == 0);
}

static void shutdown_and_join(void)
{
    beken_thread_t thread = s_gimbal.worker;
    assert(bk7259_gimbal_shutdown() == 0);
    if (thread) {
        assert(pthread_join(thread->id, NULL) == 0);
        free(thread);
    }
    assert(!controller.uart_open && !controller.tx_mapped && !controller.rx_mapped);
    assert(aosl_references == 1);
}

static bk7259_gimbal_stats_snapshot_t gimbal_stats(void)
{
    bk7259_gimbal_stats_snapshot_t result;
    assert(bk7259_gimbal_get_stats(&result) == 0);
    return result;
}

static void assert_trace_tx_gaps(const bk7259_gimbal_stats_snapshot_t *stats, bool test_only)
{
    uint32_t counts[2] = {0};
    uint32_t minimum[2] = {UINT32_MAX, UINT32_MAX};
    const tx_event_t *previous = NULL;
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    for (unsigned i = 0; i < controller.tx_event_count; ++i) {
        const tx_event_t *event = &controller.tx_events[i];
        if (test_only && !event->test_running) {
            continue;
        }
        if (previous && (previous->command == 0x66) != (event->command == 0x66)) {
            /* At least 3 ms for a motion write or 2 ms for a 0x66 write,
             * accounting for the serializer, resolution, and a FIFO byte. */
            unsigned direction = previous->command == 0x66 ? 1 : 0;
            uint32_t elapsed = event->at - previous->at;
            uint32_t wire_time = ((previous->size + 1U) * 10000U + 115199U) / 115200U + 1U;
            assert(elapsed >= wire_time + BK7259_GIMBAL_TX_GUARD_MS);
            if (previous->command == 0x6b || event->command == 0x6b) {
                previous = event;
                continue;
            }
            uint32_t idle = elapsed - wire_time;
            ++counts[direction];
            if (idle < minimum[direction])
                minimum[direction] = idle;
        }
        previous = event;
    }
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(stats->move_to_charge_pairs == counts[0] && stats->charge_to_move_pairs == counts[1]);
    assert((counts[0] && stats->min_move_to_charge_idle_ms >= BK7259_GIMBAL_TX_GUARD_MS &&
            stats->min_move_to_charge_idle_ms <= minimum[0] + 2) ||
           (!counts[0] && stats->min_move_to_charge_idle_ms == 0));
    assert((counts[1] && stats->min_charge_to_move_idle_ms >= BK7259_GIMBAL_TX_GUARD_MS &&
            stats->min_charge_to_move_idle_ms <= minimum[1] + 2) ||
           (!counts[1] && stats->min_charge_to_move_idle_ms == 0));
}

static void assert_charge_periods_locked(unsigned first, unsigned end, bool enabled)
{
    assert(first < end && end <= controller.charge_count);
    const uint8_t *expected = enabled ? charge_on_frame : charge_off_frame;
    for (unsigned i = first; i < end; ++i) {
        assert(!memcmp(controller.charge[i].bytes, expected, sizeof(charge_on_frame)));
        if (i > first) {
            uint32_t gap = controller.charge[i].at - controller.charge[i - 1U].at;
            assert(gap >= EXPECTED_CHARGE_PERIOD_MS && gap < MODEL_CHARGE_EXPIRY_MS);
        }
    }
}

static void test_periodic_charge_spacing(void)
{
    reset_controller();
    uint32_t prepared_at = rtos_get_time();
    start_and_wait_for_home();
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.charge_count == 1 && controller.charge[0].at - prepared_at < 1000U);
    controller.next_charge_write_delay_ms = 350U;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);

    wait_for_count(&controller.charge_count, 3);
    uint32_t shutdown_at = rtos_get_time();
    shutdown_and_join();
    assert_charge_periods_locked(0, 3, true);
    uint32_t delayed_gap = controller.charge[1].at - controller.charge[0].at;
    uint32_t following_gap = controller.charge[2].at - controller.charge[1].at;
    assert(delayed_gap >= EXPECTED_CHARGE_PERIOD_MS + 350U);
    assert(controller.charge_count == 4 && controller.charge_expirations == 0 && !controller.charging);
    assert(!memcmp(controller.charge[3].bytes, charge_off_frame, sizeof(charge_off_frame)));
    assert(controller.charge[3].at - shutdown_at < 1000U);
    printf("EB521 charging heartbeat gaps %u and %u ms around a 350 ms delayed UART write\n",
           delayed_gap, following_gap);
}

static void poll_fixed_uart(gimbal_io_t *io, uint32_t now)
{
    fixed_test_time = now;
    sync_home(io, now);
    drain_frames(io, now);
    expire_run_if_due(now);
    service_charge(io, now);
    sync_home(io, now);
    if (s_gimbal.ready)
        service_motion(io, now);
    else
        service_home(io, now);
}

static void test_uart_fixed_guard_for_charge_and_one_shot_home(void)
{
    reset_controller();
    start_and_wait_for_home();
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.tx_event_count == 2 && controller.tx_events[0].command == EB521_CHARGE);
    assert(controller.tx_events[1].command == EB521_GET_POS);
    controller.tx_paused = true;
    controller.pan = 100;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_request_motion_enabled(false) == 0);
    assert(bk7259_gimbal_set_charging(false) == 0);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.tx_paused = false;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    wait_for_count(&controller.run_count, 1);
    rtos_delay_milliseconds(600);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.tx_events[2].command == EB521_CHARGE);
    assert(controller.tx_events[3].command == EB521_GET_POS);
    assert(controller.tx_events[4].command == EB521_RUN);
    assert(controller.run_count == 1);
    assert(controller.runs[0].steps[0].pan == 0 && controller.runs[0].steps[0].pitch == 0);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    bk7259_gimbal_stats_snapshot_t stats = gimbal_stats();
    assert_trace_tx_gaps(&stats, false);
    shutdown_and_join();
}

static void test_uart_power_stats_and_diagnostic_exclusion(void)
{
    reset_controller();
    controller.saved_motion_enabled = false;
    assert(bk7259_gimbal_prepare() == 0);
    wait_for_count(&controller.charge_count, 1);
    rtos_delay_milliseconds(80);
    bk7259_gimbal_stats_snapshot_t stats = gimbal_stats();
    assert(stats.power.groups[BK7259_GIMBAL_POWER_REQUEST].tx == 1);
    assert(stats.power.groups[BK7259_GIMBAL_POWER_REQUEST].accepted == 1);
    assert(stats.power.groups[BK7259_GIMBAL_POWER_REQUEST].pending == 0);
    assert(stats.power.e6_00 == 1 && stats.power.latency_samples == 1);
    assert(stats.power.latency_max_ms <= 250U);
    assert_trace_tx_gaps(&stats, false);
    assert(stats.move_to_charge_pairs == 0 && stats.charge_to_move_pairs == 0);

    bk7259_gimbal_power_stats_t before_probe = stats.power;
    assert(bk7259_gimbal_request_probe() == 0);
    wait_for_count(&controller.pos_queries, 1);
    rtos_delay_milliseconds(80);
    stats = gimbal_stats();
    assert(!memcmp(&stats.power, &before_probe, sizeof(before_probe)));

    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.next_charge_write_delay_ms = 350U;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    uint32_t stop_requested_at = rtos_get_time();
    assert(bk7259_gimbal_set_charging(false) == 0);
    wait_for_count(&controller.charge_count, 2);
    rtos_delay_milliseconds(80);
    stats = gimbal_stats();
    assert(stats.power.groups[BK7259_GIMBAL_POWER_STOP].tx == 1);
    assert(stats.power.groups[BK7259_GIMBAL_POWER_STOP].accepted == 1);
    assert(stats.power.e6_00 == 2 && stats.power.latency_samples == 2);
    assert(stats.power.groups[BK7259_GIMBAL_POWER_STOP].tx_failed == 0);

    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.drop_charge_stop = true;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    wait_for_count(&controller.charge_count, 3);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert_charge_periods_locked(1, 3, false);
    assert(controller.charge[1].at - stop_requested_at < 1000U);
    printf("EB521 stop heartbeat gap %u ms after a 350 ms delayed UART write\n",
           controller.charge[2].at - controller.charge[1].at);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    rtos_delay_milliseconds(320);
    stats = gimbal_stats();
    assert(stats.power.groups[BK7259_GIMBAL_POWER_STOP].tx == 2);
    assert(stats.power.groups[BK7259_GIMBAL_POWER_STOP].accepted == 1);
    assert(stats.power.groups[BK7259_GIMBAL_POWER_STOP].expired == 1);
    assert(stats.power.groups[BK7259_GIMBAL_POWER_STOP].pending == 0);
    assert(stats.power.e6_00 == 2 && stats.power.latency_samples == 2);
    assert_trace_tx_gaps(&stats, false);

    assert(bk7259_gimbal_reset_stats() == 0);
    stats = gimbal_stats();
    assert(stats.power.groups[BK7259_GIMBAL_POWER_REQUEST].tx == 0);
    assert(stats.power.groups[BK7259_GIMBAL_POWER_STOP].tx == 0);
    assert(stats.power.e6_00 == 0 && stats.power.latency_samples == 0);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.drop_charge_stop = false;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    shutdown_and_join();
}

static bk7259_gimbal_stats_snapshot_t wait_for_test_state(bk7259_gimbal_test_state_t state,
                                                         bk7259_gimbal_test_stage_t stage)
{
    uint64_t deadline = monotonic_ns() + 8000000000ULL;
    for (;;) {
        bk7259_gimbal_stats_snapshot_t stats = gimbal_stats();
        if (stats.test_state == state &&
            (stage == BK7259_GIMBAL_TEST_NONE || stats.test_stage == stage))
            return stats;
        assert(monotonic_ns() < deadline);
        host_sleep_us(500);
    }
}

/* An off-center sample requests a home. E6, RUNNING and unrelated DONE
 * cannot confirm it. Exercise the receive deadlines on a virtual clock. */
static void test_run_home_confirmation(void)
{
    reset_controller();
    controller.drop_run_done = true;
    controller.uart_open = true;
    controller.pan = 100;
    fixed_test_time = 1000;
    gimbal_io_t io = {.charge_due = fixed_test_time};
    s_gimbal = (gimbal_context_t){
        .home_ticket = 1, .settings = {.motion_enabled = true, .charge_enabled = true},
    };
    bk7259_gimbal_stats_reset(&s_gimbal.stats, fixed_test_time);
    while (!controller.run_count && fixed_test_time < 6000U)
        poll_fixed_uart(&io, fixed_test_time + 5);
    assert(controller.pos_queries == 1 && controller.charge_count >= 1 && controller.run_count == 1);
    const run_record_t *home = &controller.runs[0];
    assert(home->count == 1 && home->cycles == 1 && home->steps[0].mask == 3);
    assert(home->steps[0].pan == 0 && home->steps[0].pitch == 0);
    poll_fixed_uart(&io, fixed_test_time + 5);
    assert(s_gimbal.stats.snapshot.power.e6_00 > 0 && !s_gimbal.ready);

    run_event_locked((uint8_t)(home->id % 255 + 1), 2, 0, 1, 1, 0, 0);
    run_event_locked(home->id, 2, 0, 1, 1, 0, 1);
    poll_fixed_uart(&io, fixed_test_time + 5);
    assert(!s_gimbal.ready && !s_gimbal.stats.snapshot.center_confirmed);
    bk7259_gimbal_stats_reset(&s_gimbal.stats, fixed_test_time);
    run_event_locked(home->id, 2, 0, 1, 1, 0, 0);
    poll_fixed_uart(&io, fixed_test_time + 5);
    assert(s_gimbal.ready && io.confirmed_at_center && s_gimbal.stats.snapshot.center_confirmed == 1);
    controller.uart_open = false;
    fixed_test_time = 0;
    s_gimbal = (gimbal_context_t){0};
}

static void wait_until_motion_ready(void)
{
    uint64_t deadline = monotonic_ns() + 3000000000ULL;
    while (!gimbal_stats().motion_ready) {
        assert(monotonic_ns() < deadline);
        host_sleep_us(500);
    }
}

static void test_vendor_position_frame(void)
{
    /* Vendor V1.3 example: +12 degrees horizontally, -6 degrees vertically. */
    static const uint8_t frame[] = {3, 0xeb, 4, 0x78, 0, 0xc4, 0xff, 0xc4, 0xfb};
    for (size_t split = 1; split < sizeof(frame); ++split) {
        reset_controller();
        controller.uart_open = true;
        s_gimbal = (gimbal_context_t){.home_ticket = 1, .settings = {.motion_enabled = true}};
        gimbal_io_t io = {.home_ticket = 1, .position = POSITION_WAIT, .position_ticket = 1, .position_sent_at = 1000};
        deliver_reply_locked(frame, split);
        drain_frames(&io, 1005);
        assert(!s_gimbal.ready && io.position == POSITION_WAIT);
        deliver_reply_locked(frame + split, sizeof(frame) - split);
        drain_frames(&io, 1010);
        assert(!s_gimbal.ready);
        assert(io.position == POSITION_OFF_CENTER && io.position_pan == 120 && io.position_pitch == -60);
        controller.uart_open = false;
    }
    s_gimbal = (gimbal_context_t){0};
}

static void test_explicit_center_supersedes_boot_query(void)
{
    reset_controller();
    controller.uart_open = true;
    controller.position_response = POS_SILENT;
    fixed_test_time = 1000;
    for (int hangup = 0; hangup <= 1; ++hangup) {
        s_gimbal = (gimbal_context_t){.home_ticket = BOOT_HOME_TICKET, .conversation = true,
                                     .settings = {.motion_enabled = true}};
        gimbal_io_t io = {.home_ticket = BOOT_HOME_TICKET, .position = POSITION_WAIT,
                          .position_ticket = BOOT_HOME_TICKET, .position_sent_at = fixed_test_time,
                          .has_position_query = true, .charge_due = 10000};
        if (hangup)
            assert(update_dialogue(false, BK7259_GIMBAL_PHASE_NEUTRAL, fixed_test_time) == 0);
        else
            (void)request_center();
        assert(s_gimbal.home_ticket != BOOT_HOME_TICKET);
        pos_reply_locked(0, 0);
        poll_fixed_uart(&io, fixed_test_time + 5);
        assert(!s_gimbal.ready && !controller.run_count);
        fixed_test_time += 2000;
    }
    controller.uart_open = false;
    fixed_test_time = 0;
    s_gimbal = (gimbal_context_t){0};
}

static void test_boot_position_at_center(void)
{
    reset_controller();
    controller.drop_run_done = true;
    start_and_wait_for_home();
    unsigned queries = controller.pos_queries;
    assert(bk7259_gimbal_update_dialogue(false, BK7259_GIMBAL_PHASE_NEUTRAL) == 0);
    wait_for_count(&controller.pos_queries, queries + 1);
    wait_until_motion_ready();
    bk7259_gimbal_stats_snapshot_t stats = gimbal_stats();
    assert(stats.center_confirmed == 2);
    assert(!stats.run.counts.tx);
    shutdown_and_join();
}

static void test_boot_position_requires_home(bool answer_query)
{
    reset_controller();
    controller.position_response = answer_query ? POS_VALID : POS_SILENT;
    controller.pan = -1;
    controller.drop_run_done = true;
    assert(bk7259_gimbal_prepare() == 0);
    wait_for_count(&controller.pos_queries, 1);
    if (!answer_query) {
        wait_for_count(&controller.pos_queries, 3);
        assert(!gimbal_stats().motion_ready);
        assert(pthread_mutex_lock(&controller.mutex) == 0);
        assert(controller.run_count == 0);
        controller.position_response = POS_VALID;
        assert(pthread_mutex_unlock(&controller.mutex) == 0);
    }
    wait_for_count(&controller.run_count, 1);
    assert(!gimbal_stats().motion_ready);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.runs[0].steps[0].mask == 3);
    assert(controller.runs[0].steps[0].pan == 0 && controller.runs[0].steps[0].pitch == 0);
    pos_reply_locked(0, 0);  /* Unsolicited while moving. */
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    rtos_delay_milliseconds(80);
    assert(!gimbal_stats().motion_ready);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.drop_run_done = false;
    run_event_locked(controller.runs[0].id, 2, 0, 1, 1, 0, 0);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    wait_until_motion_ready();
    shutdown_and_join();
}

/* The first EB can catch a just-superseded speaking sweep at (0,0) before
 * it leaves center. A later nonzero sample authorizes the actual home. */
static void test_transient_center_and_lost_home_done(void)
{
    reset_controller();
    controller.uart_open = true;
    fixed_test_time = 1000;
    gimbal_io_t io = {.charge_due = 10000, .confirmed_at_center = true};
    s_gimbal = (gimbal_context_t){.ready = true, .settings = {.motion_enabled = true}};
    assert(update_dialogue(true, BK7259_GIMBAL_PHASE_SPEAKING, fixed_test_time) == 0);
    poll_fixed_uart(&io, fixed_test_time);
    assert(controller.run_count == 1 && controller.active_run);
    assert(update_dialogue(false, BK7259_GIMBAL_PHASE_NEUTRAL, fixed_test_time) == 0);
    poll_fixed_uart(&io, fixed_test_time);
    poll_fixed_uart(&io, fixed_test_time + 5);
    assert(controller.pos_queries == 1 && !s_gimbal.ready && controller.run_count == 1);
    controller.drop_run_done = true;
    for (unsigned i = 0; i < 300 && controller.run_count == 1; ++i)
        poll_fixed_uart(&io, fixed_test_time + 5);
    assert(controller.pos_queries == 2 && controller.run_count == 2);
    assert(controller.runs[1].count == 1 && controller.runs[1].steps[0].pan == 0 &&
           controller.runs[1].steps[0].pitch == 0);
    /* No DONE: the next retry queries and observes the completed move at
     * center. Another zero-distance RUN would reproduce the field failure. */
    for (unsigned i = 0; i < 350 && !s_gimbal.ready; ++i)
        poll_fixed_uart(&io, fixed_test_time + 5);
    assert(s_gimbal.ready && controller.pos_queries == 3 && controller.run_count == 2);
    controller.uart_open = false;
    s_gimbal = (gimbal_context_t){0};
    fixed_test_time = 0;
}

static void test_boot_position_invalid(bool bad_crc)
{
    reset_controller();
    controller.position_response = bad_crc ? POS_BAD_CRC : POS_UNKNOWN;
    assert(bk7259_gimbal_prepare() == 0);
    wait_for_count(&controller.pos_queries, 3);
    assert(!gimbal_stats().motion_ready);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.run_count == 0);
    controller.position_response = POS_VALID;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    wait_until_motion_ready();
    shutdown_and_join();
}

static void test_run_only_controller_selftest(void)
{
    reset_controller();
    controller.pan = -300;
    assert(bk7259_gimbal_prepare() == 0);
    assert(bk7259_gimbal_schedule_test() == BK7259_GIMBAL_NOT_READY);
    wait_until_motion_ready();
    assert(controller.run_count == 1 && controller.pos_queries == 1);
    unsigned before = controller.run_count;
    assert(bk7259_gimbal_schedule_test() == 0);
    bk7259_gimbal_stats_snapshot_t complete = wait_for_test_state(BK7259_GIMBAL_TEST_COMPLETED,
                                                                   BK7259_GIMBAL_TEST_NONE);
    assert(complete.center_confirmed == 5);
    assert(complete.test_counts[BK7259_GIMBAL_TEST_THINKING].run.done == 1);
    assert(complete.test_counts[BK7259_GIMBAL_TEST_NEUTRAL].run.done == 1);
    assert(complete.test_counts[BK7259_GIMBAL_TEST_HANGUP].run.tx == 0);
    assert(!complete.run.counts.timeout && !complete.run.counts.rejected);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    unsigned sad_returns = 0;
    for (unsigned i = before; i < controller.run_count; ++i) {
        const run_record_t *r = &controller.runs[i];
        if (r->count == 1 && r->steps[0].move == 450 &&
            r->steps[0].pan == 0 && r->steps[0].pitch == 0) {
            assert(i > before && controller.runs[i - 1U].count == 13);
            ++sad_returns;
        }
    }
    assert(sad_returns == 1);
    assert(controller.pos_queries >= 6);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    shutdown_and_join();
}

static void assert_test_runs(const bk7259_gimbal_stats_snapshot_t *stats)
{
    const bk7259_gimbal_test_stage_t batch_stages[] = {
        BK7259_GIMBAL_TEST_OPENING, BK7259_GIMBAL_TEST_LISTENING, BK7259_GIMBAL_TEST_SPEAKING,
        BK7259_GIMBAL_TEST_HAPPY, BK7259_GIMBAL_TEST_ANGRY,
        BK7259_GIMBAL_TEST_SURPRISED,
    };
    assert(stats->center_confirmed == 5);
    assert(stats->test_counts[BK7259_GIMBAL_TEST_THINKING].run.done == 1);
    assert(stats->test_counts[BK7259_GIMBAL_TEST_HANGUP].run.tx == 0);
    for (unsigned i = 0; i < ARRAY_COUNT(batch_stages); ++i) {
        const bk7259_gimbal_test_counts_t *stage = &stats->test_counts[batch_stages[i]];
        assert(stage->run.tx == 1 && stage->run.started == 1);
        assert(stage->run.done + stage->run.superseded == 1);
    }
    const bk7259_gimbal_run_counts_t *sad = &stats->test_counts[BK7259_GIMBAL_TEST_SAD].run;
    assert(sad->tx == 2 && sad->started == 2 && sad->done == 2);
    assert(stats->run.counts.rejected == 0 && stats->run.counts.timeout == 0);
}


static void test_scheduled_uart_motion_sequence(void)
{
    reset_controller();
    start_and_wait_for_home();
    unsigned initial_moves = controller.run_count;
    uint32_t scheduled_at = rtos_get_time();
    assert(bk7259_gimbal_schedule_test() == 0);
    assert(gimbal_stats().test_state == BK7259_GIMBAL_TEST_SCHEDULED);
    assert(bk7259_gimbal_schedule_test() == BK7259_GIMBAL_BUSY);
    assert(bk7259_gimbal_reset_stats() == BK7259_GIMBAL_BUSY);
    assert(bk7259_gimbal_send_next_command() == BK7259_GIMBAL_BUSY);
    assert(bk7259_gimbal_request(BK7259_GIMBAL_SCENE_HAPPY) == BK7259_GIMBAL_BUSY);

    rtos_delay_milliseconds(9000);
    assert(controller.run_count == initial_moves);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.charge_count >= 4 && controller.charging);
    assert_charge_periods_locked(0, controller.charge_count, true);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);

    (void)wait_for_test_state(BK7259_GIMBAL_TEST_RUNNING, BK7259_GIMBAL_TEST_OPENING);
    wait_for_count(&controller.run_count, 1);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.runs[0].at - scheduled_at >= 10000);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_reset_stats() == BK7259_GIMBAL_BUSY);

    (void)wait_for_test_state(BK7259_GIMBAL_TEST_RUNNING, BK7259_GIMBAL_TEST_LISTENING);
    bk7259_gimbal_stats_snapshot_t complete = wait_for_test_state(BK7259_GIMBAL_TEST_COMPLETED,
                                                                  BK7259_GIMBAL_TEST_NONE);
    assert_test_runs(&complete);
    assert(complete.move_to_charge_pairs > 0 && complete.charge_to_move_pairs > 0);
    assert_trace_tx_gaps(&complete, true);
    printf("EB521 self-test UART idle minimum %u ms motion-to-charge and %u ms charge-to-motion\n",
           complete.min_move_to_charge_idle_ms, complete.min_charge_to_move_idle_ms);
    assert(complete.power.groups[BK7259_GIMBAL_POWER_REQUEST].accepted >= 8);
    assert(complete.power.latency_samples >= 8);

    unsigned after_test = controller.run_count;
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    unsigned after_test_charge = controller.charge_count;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_send_next_command() == 0);
    wait_for_count(&controller.run_count, after_test + 1U);
    wait_for_count(&controller.charge_count, after_test_charge + 1U);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert_charge_periods_locked(0, controller.charge_count, true);
    assert(controller.charge_expirations == 0);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    rtos_delay_milliseconds(80);
    bk7259_gimbal_stats_snapshot_t later = gimbal_stats();
    assert(later.test_state == BK7259_GIMBAL_TEST_COMPLETED && later.window_ms == complete.window_ms);
    assert(later.center_confirmed == complete.center_confirmed);
    assert(!memcmp(&later.run, &complete.run, sizeof(later.run)));
    assert(!memcmp(later.test_counts, complete.test_counts, sizeof(later.test_counts)));
    assert(!memcmp(&later.power, &complete.power, sizeof(later.power)));
    assert(later.move_to_charge_pairs == complete.move_to_charge_pairs &&
           later.charge_to_move_pairs == complete.charge_to_move_pairs &&
           later.min_move_to_charge_idle_ms == complete.min_move_to_charge_idle_ms &&
           later.min_charge_to_move_idle_ms == complete.min_charge_to_move_idle_ms);
    assert(bk7259_gimbal_reset_stats() == 0);
    later = gimbal_stats();
    assert(later.test_state == BK7259_GIMBAL_TEST_IDLE);
    assert(later.move_to_charge_pairs == 0 && later.charge_to_move_pairs == 0);
    assert(later.min_move_to_charge_idle_ms == 0 && later.min_charge_to_move_idle_ms == 0);
    assert(later.power.e6_00 == 0 && later.power.latency_samples == 0);
    shutdown_and_join();
}

static void test_limit_sequence(void)
{
    static const int16_t targets[][2] = {
        {0, -300}, {0, 0}, {0, 150}, {0, 0},
        {-900, 0}, {0, 0}, {900, 0}, {0, 0},
        {-900, -300}, {900, 150}, {900, -300}, {-900, 150},
        {900, 150}, {-900, -300}, {-900, 150}, {900, -300}, {0, 0},
    };
    reset_controller();
    start_and_wait_for_home();
    unsigned first = controller.run_count;
    uint32_t scheduled = rtos_get_time();
    assert(bk7259_gimbal_schedule_limit_test() == 0);
    assert(bk7259_gimbal_schedule_test() == BK7259_GIMBAL_BUSY);
    assert(bk7259_gimbal_reset_stats() == BK7259_GIMBAL_BUSY);
    assert(gimbal_stats().limit_test);
    bk7259_gimbal_stats_snapshot_t stats =
        wait_for_test_state(BK7259_GIMBAL_TEST_COMPLETED, BK7259_GIMBAL_TEST_NONE);
    const bk7259_gimbal_run_counts_t *normal = &stats.run.counts;
    assert(stats.limit_test && ARRAY_COUNT(targets) == BK7259_GIMBAL_LIMIT_STEP_COUNT);
    assert(normal->tx == ARRAY_COUNT(targets) && normal->done == ARRAY_COUNT(targets));
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.run_count == first + ARRAY_COUNT(targets));
    unsigned queries = 0;
    for (unsigned i = 0; i < ARRAY_COUNT(targets); ++i)
        if (targets[i][0] == 0 && targets[i][1] == 0)
            ++queries;
    assert(controller.pos_queries == 1 + queries);
    assert(controller.runs[first].at - scheduled >= 10000U);
    int16_t from_pan = 0, from_pitch = 0;
    for (unsigned i = 0; i < ARRAY_COUNT(targets); ++i) {
        const run_record_t *frame = &controller.runs[first + i];
        const bk7259_gimbal_limit_step_t *step = &stats.limit_steps[i];
        int16_t pan = targets[i][0], pitch = targets[i][1];
        unsigned step_number = i + 1;
        bool diagonal = step_number == 10 || step_number == 12 || step_number == 14 || step_number == 16;
        uint16_t pan_pps = step->pan_pps;
        uint16_t pitch_pps = step->pitch_pps;
        assert(frame->count == 1 && frame->steps[0].pan == pan && frame->steps[0].pitch == pitch);
        assert(pan_pps == 1000 && pitch_pps == (diagonal ? 250 : 1000));
        assert(step->tx == 1 && step->result == BK7259_GIMBAL_LIMIT_REACHED);
        assert(step->pan == pan && step->pitch == pitch && step->has_ack && step->has_arrival);
        uint32_t pan_ms = controller_axis_ms(from_pan, pan, pan_pps);
        uint32_t pitch_ms = controller_axis_ms(from_pitch, pitch, pitch_pps);
        if (diagonal)
            assert(pan_ms == 900 && pitch_ms == 900);
        uint32_t travel = pan_ms > pitch_ms ? pan_ms : pitch_ms;
        assert(frame->steps[0].move == travel);
        assert(step->ack_ms <= step->arrival_ms && step->arrival_ms > 0);
        if (i + 1 < ARRAY_COUNT(targets)) {
            uint32_t gap = controller.runs[first + i + 1].at - frame->at;
            assert(gap >= travel + 500U && gap >= step->arrival_ms + 500U);
        }
        from_pan = pan;
        from_pitch = pitch;
    }
    assert(controller.pan == 0 && controller.pitch == 0 && controller.charge_expirations == 0);
    assert_charge_periods_locked(0, controller.charge_count, true);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    rtos_delay_milliseconds(100);
    bk7259_gimbal_stats_snapshot_t frozen = gimbal_stats();
    assert(frozen.window_ms == stats.window_ms);
    assert(!memcmp(frozen.limit_steps, stats.limit_steps, sizeof(stats.limit_steps)));
    assert(bk7259_gimbal_reset_stats() == 0 && !gimbal_stats().limit_test);
    shutdown_and_join();
}

static void test_limit_batch(void)
{
    static const int16_t targets[][2] = {
        {0,-300},{0,0},{0,150},{0,0},{-900,0},{0,0},{900,0},{0,0},
        {-900,-300},{900,150},{900,-300},{-900,150},{900,150},
        {-900,-300},{-900,150},{900,-300},{0,0},
    };
    reset_controller();
    start_and_wait_for_home();
    uint32_t scheduled = rtos_get_time();
    assert(bk7259_gimbal_schedule_limit_run() == 0);
    assert(bk7259_gimbal_schedule_test() == BK7259_GIMBAL_BUSY);
    bk7259_gimbal_stats_snapshot_t stats =
        wait_for_test_state(BK7259_GIMBAL_TEST_COMPLETED, BK7259_GIMBAL_TEST_NONE);
    assert(stats.run.counts.tx == 1 && stats.run.counts.done == 1 && stats.run.counts.pending == 0);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    const run_record_t *r = &controller.runs[0];
    assert(controller.run_count == 1 && r->at - scheduled >= 10000);
    assert(r->count == ARRAY_COUNT(targets) && r->cycles == 1);
    int pan = 0, pitch = 0;
    for (unsigned i = 0; i < ARRAY_COUNT(targets); ++i) {
        const model_step_t *step = &r->steps[i];
        if (step->mask & 1U) pan = step->pan;
        if (step->mask & 2U) pitch = step->pitch;
        assert(pan == targets[i][0] && pitch == targets[i][1] && step->hold == 500);
        if (i == 9 || i == 11 || i == 13 || i == 15) assert(step->move == 900);
    }
    assert(controller.pan == 0 && controller.pitch == 0 && !controller.active_run);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    shutdown_and_join();
}

static void test_limit_interruption(bool live_dialogue)
{
    reset_controller();
    start_and_wait_for_home();
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.drop_run_done = true;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_schedule_limit_test() == 0);
    wait_for_count(&controller.run_count, 1);
    if (live_dialogue) {
        rtos_delay_milliseconds(50);
        int result = bk7259_gimbal_update_dialogue(true, BK7259_GIMBAL_PHASE_THINKING);
        assert(result == 0 || result == BK7259_GIMBAL_NOT_READY);
    }
    bk7259_gimbal_stats_snapshot_t stats = wait_for_test_state(BK7259_GIMBAL_TEST_INTERRUPTED,
                                                              BK7259_GIMBAL_TEST_NONE);
    const bk7259_gimbal_limit_step_t *step = &stats.limit_steps[0];
    assert(stats.limit_test && step->tx == 1 && !step->has_arrival);
    assert(step->result == (live_dialogue ? BK7259_GIMBAL_LIMIT_CANCELLED : BK7259_GIMBAL_LIMIT_TIMEOUT));
    wait_for_count(&controller.pos_queries, 2);
    wait_for_count(&controller.run_count, 2);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.runs[1].steps[0].pan == 0 && controller.runs[1].steps[0].pitch == 0);
    run_event_locked(controller.runs[0].id, 2, 0, 1, 1, 0, -300);
    controller.drop_run_done = false;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_center_wait(3500) == 0);
    shutdown_and_join();
}

static void test_scheduled_uart_motion_interruption(void)
{
    reset_controller();
    start_and_wait_for_home();
    assert(bk7259_gimbal_schedule_test() == 0);
    assert(bk7259_gimbal_update_dialogue(true, BK7259_GIMBAL_PHASE_LISTENING) == 0);
    bk7259_gimbal_stats_snapshot_t stats = wait_for_test_state(BK7259_GIMBAL_TEST_INTERRUPTED,
                                                             BK7259_GIMBAL_TEST_NONE);
    assert(stats.test_counts[BK7259_GIMBAL_TEST_OPENING].run.tx == 0);
    assert(bk7259_gimbal_update_dialogue(false, BK7259_GIMBAL_PHASE_NEUTRAL) == 0);
    assert(bk7259_gimbal_center_wait(3000) == 0);
    shutdown_and_join();

    reset_controller();
    controller.online = false;
    assert(bk7259_gimbal_prepare() == 0);
    assert(bk7259_gimbal_schedule_test() == BK7259_GIMBAL_NOT_READY);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.online = true;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_center_wait(3000) == 0);
    assert(bk7259_gimbal_schedule_test() == 0);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.online = false;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    stats = wait_for_test_state(BK7259_GIMBAL_TEST_INTERRUPTED, BK7259_GIMBAL_TEST_NONE);
    assert(stats.test_counts[BK7259_GIMBAL_TEST_OPENING].run.tx == 0);
    assert(bk7259_gimbal_schedule_test() == BK7259_GIMBAL_NOT_READY);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.online = true;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_center_wait(3000) == 0);
    shutdown_and_join();
}

static void test_scheduled_uart_motion_requires_home_ack(void)
{
    reset_controller();
    start_and_wait_for_home();
    assert(bk7259_gimbal_schedule_test() == 0);
    (void)wait_for_test_state(BK7259_GIMBAL_TEST_RUNNING, BK7259_GIMBAL_TEST_NEUTRAL);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.position_response = POS_SILENT;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    (void)wait_for_test_state(BK7259_GIMBAL_TEST_RUNNING, BK7259_GIMBAL_TEST_HANGUP);
    bk7259_gimbal_stats_snapshot_t stats = wait_for_test_state(BK7259_GIMBAL_TEST_INTERRUPTED,
                                                              BK7259_GIMBAL_TEST_NONE);
    assert(stats.test_counts[BK7259_GIMBAL_TEST_HANGUP].run.tx == 0);
    assert(stats.test_counts[BK7259_GIMBAL_TEST_HAPPY].run.tx == 0);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.charging && controller.pos_queries >= 3);
    controller.position_response = POS_VALID;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_center_wait(3000) == 0);
    shutdown_and_join();
}

static void test_uart_stats_disable_home_and_tx_error(void)
{
    reset_controller();
    start_and_wait_for_home();
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.fail_next_move_write = true;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_request(BK7259_GIMBAL_SCENE_HAPPY) == 0);
    rtos_delay_milliseconds(200);
    assert(gimbal_stats().run.counts.tx_failed == 1);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.pitch = 25;
    controller.drop_run_done = true;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    unsigned before = controller.pos_queries;
    assert(bk7259_gimbal_request_motion_enabled(false) == 0);
    wait_for_count(&controller.pos_queries, before+1);
    wait_for_count(&controller.run_count, 1);
    rtos_delay_milliseconds(1200);
    assert(!gimbal_stats().motion_ready && controller.run_count == 1);
    shutdown_and_join();
}

static void test_crc_vectors(void)
{
    const struct { const uint8_t *frame; size_t size; } samples[] = {
        {charge_on_frame, sizeof(charge_on_frame)}, {charge_off_frame, sizeof(charge_off_frame)},
        {charge_ack_frame, sizeof(charge_ack_frame)}, {charge_invalid_frame, sizeof(charge_invalid_frame)},
        {get_pos_frame, sizeof(get_pos_frame)},
    };
    for (size_t i = 0; i < ARRAY_COUNT(samples); ++i) {
        const uint8_t *frame = samples[i].frame;
        size_t covered = samples[i].size - 2;
        assert(wire_crc(frame, covered) == wire_u16(frame + covered));
    }
}

static run_record_t wait_for_single_run(unsigned count, int16_t pan, int16_t pitch)
{
    wait_for_count(&controller.run_count, count);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    run_record_t run = controller.runs[count - 1U];
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(run.count == 1 && run.cycles == 1 && run.steps[0].mask == 3);
    assert(run.steps[0].pan == pan && run.steps[0].pitch == pitch);
    return run;
}

static void wait_for_center_count(unsigned expected)
{
    uint64_t deadline = monotonic_ns() + 3000000000ULL;
    while (gimbal_stats().center_confirmed < expected) {
        assert(monotonic_ns() < deadline);
        host_sleep_us(500);
    }
}

static void test_listening_runs(uint32_t phase_offset_ms)
{
    reset_controller();
    start_and_wait_for_home();
    if (phase_offset_ms)
        rtos_delay_milliseconds(phase_offset_ms);
    uint32_t started = rtos_get_time();
    assert(bk7259_gimbal_update_dialogue(true, BK7259_GIMBAL_PHASE_LISTENING) == 0);
    rtos_delay_milliseconds(2650);
    assert(bk7259_gimbal_update_dialogue(true, BK7259_GIMBAL_PHASE_LISTENING) == 0);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.run_count == 0);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    wait_for_count(&controller.run_count, 2);
    rtos_delay_milliseconds(1250);
    assert(gimbal_stats().run.counts.done == 2);
    assert(bk7259_gimbal_update_dialogue(false, BK7259_GIMBAL_PHASE_NEUTRAL) == 0);
    assert(bk7259_gimbal_center_wait(3000) == 0);
    shutdown_and_join();
    assert(controller.runs[0].at - started >= 3450 && controller.runs[0].at - started < 3900);
    uint32_t gap = controller.runs[1].at - controller.runs[0].at;
    assert(gap >= 3300 && gap <= 3700);
    for (unsigned i = 0; i < 2; ++i) {
        const run_record_t *run = &controller.runs[i];
        assert(run->count == 2 && run->cycles == 1);
        assert(run->steps[0].pitch == 30 && run->steps[1].pitch == 0);
        assert(run->steps[0].move >= 550 && run->steps[0].move <= 560);
    }
}

static void test_live_phase_replaces_opening(void)
{
    reset_controller();
    start_and_wait_for_home();
    assert(bk7259_gimbal_schedule_test() == 0);
    wait_for_count(&controller.run_count, 1);
    assert(bk7259_gimbal_update_dialogue(true, BK7259_GIMBAL_PHASE_THINKING) == 0);
    (void)wait_for_single_run(2, 120, 0);
    assert(gimbal_stats().test_state == BK7259_GIMBAL_TEST_INTERRUPTED);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.active_run != 1);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    shutdown_and_join();
}

static void test_thinking_endpoint_and_speaking_swing(void)
{
    reset_controller();
    start_and_wait_for_home();
    assert(bk7259_gimbal_update_dialogue(true, BK7259_GIMBAL_PHASE_THINKING) == 0);
    run_record_t turn = wait_for_single_run(1, 120, 0);
    assert(turn.steps[0].move == THINKING_TURN_MS);
    rtos_delay_milliseconds(4000);
    assert(gimbal_stats().run.counts.tx == 1);
    assert(bk7259_gimbal_update_dialogue(true, BK7259_GIMBAL_PHASE_SPEAKING) == 0);
    wait_for_count(&controller.run_count, 3);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.runs[1].id != controller.runs[2].id);
    assert(controller.runs[1].count >= 2 && controller.runs[2].count >= 2);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_update_dialogue(false, BK7259_GIMBAL_PHASE_NEUTRAL) == 0);
    assert(bk7259_gimbal_center_wait(3000) == 0);
    rtos_delay_milliseconds(1400);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(!controller.active_run && controller.pan == 0 && controller.pitch == 0);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    shutdown_and_join();
}


static void test_boot_wait_and_latest_dialogue(void)
{
    reset_controller();
    controller.online = false;
    controller.position_response = POS_VALID;
    assert(bk7259_gimbal_prepare() == 0);
    assert(bk7259_gimbal_update_dialogue(true, BK7259_GIMBAL_PHASE_LISTENING) == BK7259_GIMBAL_NOT_READY);
    rtos_delay_milliseconds(34000);
    assert(bk7259_gimbal_send_next_command() == BK7259_GIMBAL_NOT_READY);
    assert(bk7259_gimbal_update_dialogue(true, BK7259_GIMBAL_PHASE_THINKING) == BK7259_GIMBAL_NOT_READY);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.pos_queries > 20 && controller.rx_bytes == 0);
    assert(controller.run_count == 0);
    assert_charge_periods_locked(0, controller.charge_count, true);
    controller.pan = 100;
    controller.drop_run_done = true;
    controller.online = true;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    run_record_t home = wait_for_single_run(1, 0, 0);
    assert(bk7259_gimbal_request(BK7259_GIMBAL_SCENE_HAPPY) == BK7259_GIMBAL_NOT_READY);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    run_event_locked(home.id, 2, 0, 1, 1, 100, 0);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    rtos_delay_milliseconds(30);
    assert(!gimbal_stats().motion_ready);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.drop_run_done = false;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    (void)wait_for_single_run(2, 120, 0);
    shutdown_and_join();
}

static void test_boot_demo_and_stream_recovery(void)
{
    reset_controller();
    controller.position_response = POS_VALID;
    controller.pan = 100;
    controller.drop_run_done = true;
    assert(bk7259_gimbal_prepare() == 0);
    run_record_t pending = wait_for_single_run(1, 0, 0);
    uint8_t ack[14];
    size_t bytes = make_run_event(ack, pending.id, 2, 0, 1, 1, 0, 0);
    static const uint8_t zeros[600];
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    deliver_reply_locked(zeros, sizeof(zeros));
    ack[bytes - 1] ^= 1;
    deliver_reply_locked(ack, bytes);
    ack[bytes - 1] ^= 1;
    run_event_locked((uint8_t)(pending.id % 255 + 1), 2, 0, 1, 1, 0, 0);
    deliver_reply_locked(charge_ack_frame, sizeof(charge_ack_frame));
    deliver_reply_locked(ack, 3);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    rtos_delay_milliseconds(100);
    assert(bk7259_gimbal_send_next_command() == BK7259_GIMBAL_NOT_READY);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.drop_run_done = false;
    deliver_reply_locked(ack + 3, bytes - 3);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    wait_for_center_count(1);
    assert(bk7259_gimbal_send_next_command() == 0);
    (void)wait_for_single_run(2, -300, 0);
    shutdown_and_join();
    assert(controller.rx_bytes > 600 && controller.rx_reads > 3);
}

static void test_run_outcomes(void)
{
    enum { DONE_ONLY, NO_DONE, REJECTED, FAULTED, SUPERSEDED, WRITE_FAILED };
    for (int mode = DONE_ONLY; mode <= WRITE_FAILED; ++mode) {
        reset_controller();
        controller.uart_open = true;
        controller.position_response = POS_VALID;
        controller.drop_run_start = mode == DONE_ONLY;
        controller.drop_run_done = true;
        controller.reject_run = mode == REJECTED;
        controller.fail_next_move_write = mode == WRITE_FAILED;
        fixed_test_time = 1000U;
        gimbal_io_t io = {.charge_due = 1100U};
        s_gimbal = (gimbal_context_t){.prepared=true, .accepting=true, .ready = true,
            .settings = {.motion_enabled = true, .charge_enabled = true}};
        bk7259_gimbal_stats_reset(&s_gimbal.stats, fixed_test_time);
        queue_scene(BK7259_GIMBAL_SCENE_ANGRY);
        poll_fixed_uart(&io, fixed_test_time);
        assert(controller.run_count == (mode == WRITE_FAILED ? 0U : 1U));
        const run_record_t *r = &controller.runs[0];
        poll_fixed_uart(&io, 1005U);
        if (mode == DONE_ONLY) {
            uint8_t frame[14];
            make_run_event(frame, r->id, 2, 0, r->count, r->cycles, 0, 0);
            frame[13] ^= 1U;
            deliver_reply_locked(frame, sizeof(frame));
            run_event_locked((uint8_t)(r->id % 255 + 1), 2, 0, r->count, r->cycles, 0, 0);
            run_event_locked(r->id, 2, 0, r->count, r->cycles, 10, 0);
            poll_fixed_uart(&io, 1010U);
            assert(s_gimbal.stats.snapshot.run.counts.pending == 1);
            /* A valid DONE survives fragmentation, even without RUNNING. */
            frame[13] ^= 1U;
            deliver_reply_locked(frame, 2);
            poll_fixed_uart(&io, 1015U);
            assert(s_gimbal.stats.snapshot.run.counts.done == 0);
            deliver_reply_locked(frame+2, sizeof(frame)-2);
            poll_fixed_uart(&io, 1020U);
            assert(s_gimbal.stats.snapshot.run.counts.done == 1);
            assert(s_gimbal.stats.snapshot.run.stale >= 1 && s_gimbal.stats.snapshot.run.bad >= 1);
        } else if (mode == FAULTED) {
            controller.active_run = 0;
            run_event_locked(r->id, 3, 5, 1, 1, 4, 0);
            poll_fixed_uart(&io, 1010U);
            assert(s_gimbal.stats.snapshot.run.counts.fault == 1);
        } else if (mode == SUPERSEDED) {
            /* Preempt a real active batch mid-leg with a second batch, then
             * duplicate DONE from the predecessor and finally hang up. */
            poll_fixed_uart(&io, 1060U);
            queue_scene(BK7259_GIMBAL_SCENE_SURPRISED);
            for (uint32_t t = 1065U; t <= 1300U && controller.run_count == 1; t += 5U)
                poll_fixed_uart(&io, t);
            assert(controller.run_count == 2 && controller.runs[1].id != r->id);
            assert(controller.active_run == 2);
            run_event_locked(r->id, 2, 0, r->count, r->cycles, 0, 0);
            poll_fixed_uart(&io, fixed_test_time+5U);
            assert(s_gimbal.stats.snapshot.run.counts.done == 0);
            assert(s_gimbal.stats.snapshot.run.stale >= 1);
            assert(bk7259_gimbal_update_dialogue(false, BK7259_GIMBAL_PHASE_NEUTRAL) == 0);
        }
        for (uint32_t t = fixed_test_time+5U; t <= 6500U; t += 5U)
            poll_fixed_uart(&io, t);
        const bk7259_gimbal_run_counts_t *c = &s_gimbal.stats.snapshot.run.counts;
        if (mode == NO_DONE) assert(c->timeout == 1);
        if (mode == REJECTED) assert(c->rejected == 1);
        if (mode == SUPERSEDED) assert(c->superseded == 2);
        if (mode == WRITE_FAILED) assert(c->tx_failed == 1);
        assert(c->pending == 0 && controller.charge_count >= 2);
        assert(controller.pos_queries > 0);
        assert(controller.active_run == 0 && controller.pan == 0 && controller.pitch == 0);
        controller.uart_open = false;
        s_gimbal = (gimbal_context_t){0};
        fixed_test_time = 0;
    }
}

static void test_four_preset_trajectories(void)
{
    for (int scene = 0; scene < BK7259_GIMBAL_SCENE_COUNT; ++scene) {
        if (scene == BK7259_GIMBAL_SCENE_SAD)
            continue; /* SAD ends at its low pose and is covered separately. */
        reset_controller();
        start_and_wait_for_home();
        assert(bk7259_gimbal_request((bk7259_gimbal_scene_t)scene) == 0);
        wait_for_count(&controller.run_count, 1);
        wait_for_center_count(2);
        assert(gimbal_stats().run.counts.done == 1);
        shutdown_and_join();
        const run_record_t *run = &controller.runs[0];
        int min_pan = 0, max_pan = 0;
        unsigned max_hold = 0;
        for (unsigned i = 0; i < run->count; ++i) {
            const model_step_t *point = &run->steps[i];
            if (point->pan < min_pan) min_pan = point->pan;
            if (point->pan > max_pan) max_pan = point->pan;
            if (point->hold > max_hold) max_hold = point->hold;
        }
        switch (scene) {
        case BK7259_GIMBAL_SCENE_HAPPY: assert(min_pan == -60 && max_pan == 60); break;
        case BK7259_GIMBAL_SCENE_ANGRY: assert(min_pan == -80 && max_pan == 80); break;
        case BK7259_GIMBAL_SCENE_SURPRISED: assert(max_pan == 300 && max_hold == 300); break;
        }
        assert(controller.run_count == 1 && controller.pan == 0 && controller.pitch == 0);
    }
}

static void test_sad_holds_until_explicit_end(void)
{
    reset_controller();
    start_and_wait_for_home();
    assert(bk7259_gimbal_request(BK7259_GIMBAL_SCENE_SAD) == 0);
    uint64_t deadline = monotonic_ns() + 3000000000ULL;
    while (!gimbal_stats().run.counts.done) {
        assert(monotonic_ns() < deadline);
        host_sleep_us(500);
    }
    rtos_delay_milliseconds(1000);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.run_count == 1 && controller.pos_queries == 1 && !controller.active_run);
    const run_record_t *run = &controller.runs[0];
    assert(run->count == 13 && run->cycles == 1);
    const model_step_t *first = &run->steps[0];
    assert(first->mask == 3 && first->pan == 0 && first->pitch == -80);
    assert(first->move == 280 && first->hold == 0);
    int16_t final_pitch = run->steps[12].pitch;
    assert(final_pitch >= 90 && final_pitch <= 150);
    for (unsigned i = 1; i <= 12; ++i) {
        const model_step_t *point = &run->steps[i];
        assert(point->mask == 2 && point->move == 250 && point->hold == 0);
        double u = (double)i / 12;
        double eased = u * u * u * (10 - 15 * u + 6 * u * u);
        double expected = -80 + (final_pitch + 80) * eased;
        assert(point->pitch >= expected - 1 && point->pitch <= expected + 1);
    }
    unsigned motion_frames = 0;
    for (unsigned i = 0; i < controller.tx_event_count; ++i) {
        if (controller.tx_events[i].command == 0x6a) {
            assert(controller.tx_events[i].size == 101);
            ++motion_frames;
        }
    }
    assert(motion_frames == 1 && controller.pan == 0 && controller.pitch == final_pitch);
    unsigned before_end = controller.tx_event_count;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(gimbal_stats().motion_ready && gimbal_stats().center_confirmed == 1);

    assert(bk7259_gimbal_update_dialogue(false, BK7259_GIMBAL_PHASE_NEUTRAL) == 0);
    (void)wait_for_single_run(2, 0, 0);
    wait_for_center_count(2);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    bool queried = false, returned = false;
    for (unsigned i = before_end; i < controller.tx_event_count; ++i) {
        if (controller.tx_events[i].command == 0x6b)
            queried = true;
        if (controller.tx_events[i].command == 0x6a) {
            assert(queried);
            returned = true;
        }
    }
    assert(returned && controller.pan == 0 && controller.pitch == 0);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    shutdown_and_join();
}


static void test_peer_loss_discards_cli_and_reloads_dialogue(void)
{
    reset_controller();
    start_and_wait_for_home();
    assert(bk7259_gimbal_request(BK7259_GIMBAL_SCENE_SAD) == 0);
    wait_for_count(&controller.run_count, 1);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.online = false;
    controller.active_run = 0;
    unsigned queries = controller.pos_queries;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    wait_for_count(&controller.pos_queries, queries + 1);
    assert(bk7259_gimbal_send_next_command() == BK7259_GIMBAL_NOT_READY);
    assert(bk7259_gimbal_update_dialogue(true, BK7259_GIMBAL_PHASE_SPEAKING) == BK7259_GIMBAL_NOT_READY);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.run_count == 1);
    controller.online = true;
    controller.pan = 100;
    run_event_locked(controller.runs[0].id, 2, 0, 2, 1, 0, 0);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    (void)wait_for_single_run(2, 0, 0);
    wait_for_count(&controller.run_count, 3);
    assert(bk7259_gimbal_update_dialogue(false, BK7259_GIMBAL_PHASE_NEUTRAL) == 0);
    assert(bk7259_gimbal_center_wait(3000) == 0);
    shutdown_and_join();
    assert(controller.pan == 0 && controller.pitch == 0);
}

static void test_cli_and_dialogue_share_motion(void)
{
    reset_controller();
    start_and_wait_for_home();
    assert(bk7259_gimbal_update_dialogue(true, BK7259_GIMBAL_PHASE_NEUTRAL) == 0);
    /* Let the 500 ms opening settle before checking the scene transition. */
    rtos_delay_milliseconds(900);
    unsigned before_scene = 1;
    assert(bk7259_gimbal_request(BK7259_GIMBAL_SCENE_SAD) == 0);
    wait_for_count(&controller.run_count, before_scene + 1);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.runs[before_scene].steps[0].pitch == -80);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);

    assert(bk7259_gimbal_update_dialogue(true, BK7259_GIMBAL_PHASE_THINKING) == 0);
    (void)wait_for_single_run(3, 120, 0);
    assert(bk7259_gimbal_send_next_command() == 0);
    (void)wait_for_single_run(4, -300, 0);
    /* Repeating this dialogue phase takes over the CLI target. */
    rtos_delay_milliseconds(800);
    assert(bk7259_gimbal_update_dialogue(true, BK7259_GIMBAL_PHASE_THINKING) == 0);
    run_record_t resumed = wait_for_single_run(5, 120, 0);
    assert(resumed.steps[0].move >= THINKING_TURN_MS);
    assert(bk7259_gimbal_update_dialogue(true, BK7259_GIMBAL_PHASE_SPEAKING) == 0);
    wait_for_count(&controller.run_count, 6);
    assert(bk7259_gimbal_update_dialogue(false, BK7259_GIMBAL_PHASE_NEUTRAL) == 0);
    assert(bk7259_gimbal_center_wait(3000) == 0);
    shutdown_and_join();
    assert(controller.pan == 0 && controller.pitch == 0);
}

static void test_explicit_end_interrupts_scene_while_dialogue_inactive(void)
{
    reset_controller();
    start_and_wait_for_home();
    assert(bk7259_gimbal_request(BK7259_GIMBAL_SCENE_SAD) == 0);
    wait_for_count(&controller.run_count, 1);
    rtos_delay_milliseconds(800);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.position_response = POS_SILENT;
    unsigned queries = controller.pos_queries;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_update_dialogue(false, BK7259_GIMBAL_PHASE_NEUTRAL) == 0);
    wait_for_count(&controller.pos_queries, queries + 2);
    assert(bk7259_gimbal_request(BK7259_GIMBAL_SCENE_HAPPY) == BK7259_GIMBAL_NOT_READY);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.run_count == 1);
    controller.position_response = POS_VALID;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_center_wait(3000) == 0);
    shutdown_and_join();
    assert(controller.pan == 0 && controller.pitch == 0);
}

static void test_heartbeat_loss_reestablishes_center(void)
{
    reset_controller();
    start_and_wait_for_home();
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.drop_charge_on_ack = true;
    unsigned prior_queries = controller.pos_queries;
    unsigned prior_charge = controller.charge_count;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    wait_for_count(&controller.pos_queries, prior_queries + 1);
    wait_for_center_count(2);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.charge_count > prior_charge && controller.charging);
    assert(controller.run_count == 0);
    controller.drop_charge_on_ack = false;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    shutdown_and_join();
}

static void test_probe_and_charge_policy(void)
{
    reset_controller();
    start_and_wait_for_home();
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    unsigned queries = controller.pos_queries;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_request_probe() == 0);
    wait_for_count(&controller.pos_queries, queries + 1);
    rtos_delay_milliseconds(1100);
    assert(controller.run_count == 0);
    assert(bk7259_gimbal_set_charging(false) == 0);
    rtos_delay_milliseconds(2450);
    assert(controller.run_count == 0);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.stop_attempts >= 2 && !controller.charging);
    unsigned first_off = 0;
    while (controller.charge[first_off].bytes[4] == 1) {
        ++first_off;
        assert(first_off < controller.charge_count);
    }
    for (unsigned i = first_off; i < controller.charge_count; ++i) {
        assert(!memcmp(controller.charge[i].bytes, charge_off_frame, sizeof(charge_off_frame)));
    }
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_set_charging(true) == 0);
    rtos_delay_milliseconds(1100);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    unsigned last_on = controller.charge_count - 1U;
    assert(controller.charging && controller.charge[last_on].bytes[4] == 1);
    assert(controller.charge[last_on].at - controller.charge[last_on - 1U].at < EXPECTED_CHARGE_PERIOD_MS);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_stop_charging_wait(1800) == 0);
    assert(bk7259_gimbal_set_charging(true) < 0);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    unsigned final_off = controller.charge_count - 1;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    rtos_delay_milliseconds(1300);
    shutdown_and_join();
    assert(!controller.charging);
    for (unsigned i = final_off; i < controller.charge_count; ++i) {
        assert(controller.charge[i].bytes[4] == 0);
    }
}

static void test_shutdown_unconfirmed_off_stops_renewals(void)
{
    reset_controller();
    start_and_wait_for_home();
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.charging);
    controller.drop_charge_stop = true;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_stop_charging_wait(1000) < 0);
    assert(bk7259_gimbal_set_charging(true) < 0);
    shutdown_and_join();
    assert(controller.stop_attempts >= 1);
    assert(controller.charge[controller.charge_count - 1].bytes[4] == 0);
    rtos_delay_milliseconds(3000);
    assert(!controller.charging);
}

static void test_worker_lifecycle(void)
{
    reset_controller();
    assert(bk7259_gimbal_set_charging(true) < 0);
    start_and_wait_for_home();
    assert(bk7259_gimbal_prepare() == 0 && aosl_references == 2);
    deny_done_wait = true;
    assert(bk7259_gimbal_shutdown() < 0);
    assert(controller.uart_open && controller.tx_mapped && controller.rx_mapped);
    shutdown_and_join();

    reset_controller();
    deny_thread_create = true;
    assert(bk7259_gimbal_prepare() < 0);
    assert(aosl_references == 1 && !controller.uart_open);
}

static bk7259_gimbal_settings_t wait_for_settings_save(void)
{
    uint64_t deadline = monotonic_ns() + 1000000000ULL;
    for (;;) {
        bk7259_gimbal_settings_t settings;
        assert(bk7259_gimbal_get_settings(&settings) == 0);
        if (!settings.pending)
            return settings;
        assert(monotonic_ns() < deadline);
        host_sleep_us(100);
    }
}

static void test_independent_settings_survive_reprepare(void)
{
    reset_controller();
    controller.position_response = POS_VALID;
    controller.saved_motion_enabled = false;
    assert(bk7259_gimbal_prepare() == 0);
    wait_for_count(&controller.charge_count, 2);
    assert(!controller.pos_queries && !controller.run_count);
    assert(bk7259_gimbal_send_next_command() == BK7259_GIMBAL_MOTION_DISABLED);
    assert(!memcmp(controller.charge[0].bytes, charge_on_frame, sizeof(charge_on_frame)));
    assert(bk7259_gimbal_set_charging(false) == 0);
    bk7259_gimbal_settings_t settings = wait_for_settings_save();
    assert(!settings.motion_enabled && !settings.charge_enabled && !settings.save_failed);
    shutdown_and_join();
    assert(controller.prefs_save_calls == 1);

    unsigned prior_charge = controller.charge_count;
    assert(bk7259_gimbal_prepare() == 0);
    wait_for_count(&controller.charge_count, prior_charge + 2);
    assert(controller.run_count == 0);
    assert(!memcmp(controller.charge[prior_charge].bytes, charge_off_frame, sizeof(charge_off_frame)));
    assert(bk7259_gimbal_request_motion_enabled(true) == 0);
    wait_for_center_count(1);
    settings = wait_for_settings_save();
    assert(settings.motion_enabled && !settings.charge_enabled && !settings.save_failed);
    assert(controller.run_count == 0);
    assert(bk7259_gimbal_set_charging(true) == 0);
    settings = wait_for_settings_save();
    assert(settings.motion_enabled && settings.charge_enabled && !settings.save_failed);
    shutdown_and_join();
    assert(controller.saved_motion_enabled && controller.saved_charge_enabled);
}

static void test_failed_save_keeps_off_and_can_retry(void)
{
    reset_controller();
    controller.prefs_load_fails = true;
    assert(bk7259_gimbal_prepare() == 0);
    wait_for_count(&controller.charge_count, 1);
    bk7259_gimbal_settings_t settings = wait_for_settings_save();
    assert(!settings.motion_enabled && !settings.charge_enabled && settings.save_failed);
    assert(!memcmp(controller.charge[0].bytes, charge_off_frame, sizeof(charge_off_frame)));
    assert(controller.run_count == 0);

    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.prefs_save_fails = true;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_request_motion_enabled(false) == 0);
    settings = wait_for_settings_save();
    assert(!settings.motion_enabled && !settings.charge_enabled && settings.save_failed);
    assert(bk7259_gimbal_center_wait(500) == 0);

    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.prefs_save_fails = false;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_request_motion_enabled(false) == 0);
    settings = wait_for_settings_save();
    assert(!settings.motion_enabled && !settings.charge_enabled && !settings.save_failed);
    shutdown_and_join();
    assert(controller.prefs_save_calls == 2);
}

static void test_policy_change_during_save_retains_latest_selection(void)
{
    reset_controller();
    start_and_wait_for_home();
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.hold_prefs_save = true;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);

    assert(bk7259_gimbal_set_charging(false) == 0);
    wait_for_count(&controller.prefs_save_calls, 1);
    assert(bk7259_gimbal_request_motion_enabled(false) == 0);
    bk7259_gimbal_settings_t settings;
    assert(bk7259_gimbal_get_settings(&settings) == 0);
    assert(!settings.motion_enabled && !settings.charge_enabled && settings.pending);

    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.hold_prefs_save = false;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    settings = wait_for_settings_save();
    assert(!settings.motion_enabled && !settings.charge_enabled && !settings.save_failed);
    shutdown_and_join();
    assert(!controller.saved_motion_enabled && !controller.saved_charge_enabled);
    assert(controller.prefs_save_calls == 2);
}

static void test_motion_enable_keeps_only_live_dialogue_phase(void)
{
    reset_controller();
    start_and_wait_for_home();
    assert(bk7259_gimbal_request(BK7259_GIMBAL_SCENE_HAPPY) == 0);
    wait_for_count(&controller.run_count, 1);
    rtos_delay_milliseconds(200);
    assert(bk7259_gimbal_request_motion_enabled(false) == 0);
    bk7259_gimbal_settings_t settings = wait_for_settings_save();
    assert(!settings.motion_enabled && settings.charge_enabled);
    (void)wait_for_single_run(2, 0, 0);
    assert(bk7259_gimbal_request_motion_enabled(false) == 0);
    assert(bk7259_gimbal_update_dialogue(true, BK7259_GIMBAL_PHASE_LISTENING) == BK7259_GIMBAL_MOTION_DISABLED);
    assert(bk7259_gimbal_update_dialogue(false, BK7259_GIMBAL_PHASE_NEUTRAL) == BK7259_GIMBAL_MOTION_DISABLED);
    assert(bk7259_gimbal_center_wait(500) == 0);
    assert(bk7259_gimbal_update_dialogue(true, BK7259_GIMBAL_PHASE_THINKING) == BK7259_GIMBAL_MOTION_DISABLED);
    assert(bk7259_gimbal_request(BK7259_GIMBAL_SCENE_SAD) == BK7259_GIMBAL_MOTION_DISABLED);
    rtos_delay_milliseconds(1200);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(controller.run_count == 2);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_request_motion_enabled(true) == 0);
    (void)wait_for_single_run(3, 120, 0);
    shutdown_and_join();
}

static void test_motion_disable_before_ready_and_charge_independence(void)
{
    reset_controller();
    controller.online = false;
    assert(bk7259_gimbal_prepare() == 0);
    wait_for_count(&controller.pos_queries, 1);
    assert(bk7259_gimbal_send_next_command() == BK7259_GIMBAL_NOT_READY);
    assert(bk7259_gimbal_request_motion_enabled(false) == 0);
    wait_for_count(&controller.pos_queries, 2);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.online = true;
    unsigned prior_charge = controller.charge_count;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_set_charging(false) == 0);
    wait_for_count(&controller.charge_count, prior_charge + 2);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(!memcmp(controller.charge[prior_charge].bytes, charge_off_frame, sizeof(charge_off_frame)));
    assert(!controller.charging && !controller.run_count);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    shutdown_and_join();
    prior_charge = controller.charge_count;
    assert(bk7259_gimbal_prepare() == 0);
    wait_for_count(&controller.charge_count, prior_charge + 2);
    assert(bk7259_gimbal_request_motion_enabled(false) == 0);
    assert(bk7259_gimbal_update_dialogue(false, BK7259_GIMBAL_PHASE_NEUTRAL) == BK7259_GIMBAL_MOTION_DISABLED);
    assert(bk7259_gimbal_center_wait(500) == 0);
    shutdown_and_join();
    assert(!controller.run_count);
}

static void test_fast_motion_reenable_requires_confirmed_home(void)
{
    reset_controller();
    start_and_wait_for_home();
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.position_response = POS_SILENT;
    unsigned queries = controller.pos_queries;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_request_motion_enabled(false) == 0);
    assert(bk7259_gimbal_request_motion_enabled(true) == 0);
    wait_for_count(&controller.pos_queries, queries + 1);
    assert(bk7259_gimbal_send_next_command() == BK7259_GIMBAL_NOT_READY);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    assert(!controller.run_count);
    controller.position_response = POS_VALID;
    controller.pan = 100;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    (void)wait_for_single_run(1, 0, 0);
    wait_for_center_count(2);
    assert(bk7259_gimbal_send_next_command() == 0);
    shutdown_and_join();
}

static void test_reenable_discards_late_disable_home_completion(void)
{
    reset_controller();
    start_and_wait_for_home();
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.pan = 100;
    controller.drop_run_done = true;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_request_motion_enabled(false) == 0);
    run_record_t old_home = wait_for_single_run(1, 0, 0);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.position_response = POS_SILENT;
    unsigned queries = controller.pos_queries;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    assert(bk7259_gimbal_request_motion_enabled(true) == 0);
    wait_for_count(&controller.pos_queries, queries + 1);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    run_event_locked(old_home.id, 2, 0, 1, 1, 0, 0);
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    rtos_delay_milliseconds(100);
    assert(bk7259_gimbal_send_next_command() == BK7259_GIMBAL_NOT_READY);
    assert(pthread_mutex_lock(&controller.mutex) == 0);
    controller.drop_run_done = false;
    controller.position_response = POS_VALID;
    assert(pthread_mutex_unlock(&controller.mutex) == 0);
    wait_for_center_count(2);
    assert(bk7259_gimbal_send_next_command() == 0);
    shutdown_and_join();
}

int main(void)
{
    clock_origin = monotonic_ns();
    aosl_ctor();
    reset_controller();
    start_and_wait_for_home();
    shutdown_and_join();
    test_crc_vectors();
    test_uart_stats_disable_home_and_tx_error();
    test_uart_fixed_guard_for_charge_and_one_shot_home();
    test_periodic_charge_spacing();
    test_uart_power_stats_and_diagnostic_exclusion();
    test_run_home_confirmation();
    test_vendor_position_frame();
    test_explicit_center_supersedes_boot_query();
    test_boot_position_at_center();
    test_transient_center_and_lost_home_done();
    test_boot_position_requires_home(true);
    test_boot_position_requires_home(false);
    test_boot_position_invalid(false);
    test_boot_position_invalid(true);
    test_run_only_controller_selftest();
    test_scheduled_uart_motion_sequence();
    test_limit_sequence();
    test_limit_batch();
    test_limit_interruption(false);
    test_limit_interruption(true);
    test_scheduled_uart_motion_interruption();
    test_scheduled_uart_motion_requires_home_ack();
    test_listening_runs(0U);
    test_listening_runs(650U);
    test_live_phase_replaces_opening();
    test_thinking_endpoint_and_speaking_swing();
    test_boot_wait_and_latest_dialogue();
    test_boot_demo_and_stream_recovery();
    test_run_outcomes();
    test_four_preset_trajectories();
    test_sad_holds_until_explicit_end();
    test_peer_loss_discards_cli_and_reloads_dialogue();
    test_cli_and_dialogue_share_motion();
    test_explicit_end_interrupts_scene_while_dialogue_inactive();
    test_heartbeat_loss_reestablishes_center();
    test_probe_and_charge_policy();
    test_shutdown_unconfirmed_off_stops_renewals();
    test_worker_lifecycle();
    test_independent_settings_survive_reprepare();
    test_failed_save_keeps_off_and_can_retry();
    test_policy_change_during_save_retains_latest_selection();
    test_motion_enable_keeps_only_live_dialogue_phase();
    test_motion_disable_before_ready_and_charge_independence();
    test_fast_motion_reenable_requires_confirmed_home();
    test_reenable_discards_late_disable_home_completion();
    beken_semaphore_t *events[] = {&s_wake, &s_done, &s_centered};
    for (size_t i = 0; i < ARRAY_COUNT(events); ++i) {
        pthread_mutex_destroy(&(*events[i])->mutex);
        free(*events[i]);
        *events[i] = NULL;
    }
    pthread_mutex_destroy(s_lock);
    free(s_lock);
    aosl_dtor();
    assert(aosl_references == 0 && aosl_constructors == aosl_destructors);
    puts("PASS: EB521 boot and recovery, nonblocking motion, UART noise, and charging policy");
    return 0;
}
