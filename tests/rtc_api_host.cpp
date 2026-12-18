/* The PRODUCTION RTC API (components/pcf2131tfy_rtc/pcf2131tfy_rtc_api.cpp) and
 * PCF2131 driver against fake registers, a fake recursive lock that can play a
 * second task, and a fake esp_timer. Covers the locking findings of the PR #118
 * review: a concurrent driver read erasing a failed write's error, a write
 * that reads back a different time, a lock that cannot be taken, a readback
 * callback dispatched before a stop, and readback that a boot never started. */
#include <stdio.h>
#include <string.h>
#include <sys/time.h>

#include "RTC_NXP.h"
#include "esp_timer.h"
#include "freertos/semphr.h"
#include "pcf2131tfy_rtc_api.h"

static int g_checks, g_failures;
#define CHECK(cond)                                                       \
    do {                                                                  \
        ++g_checks;                                                       \
        if (!(cond)) {                                                    \
            ++g_failures;                                                 \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
        }                                                                 \
    } while (0)

extern "C" const char *esp_err_to_name(esp_err_t err)
{
    (void)err;
    return "err";
}

/* ── lock: the running "task" is g_task ─────────────────────────────── */
static int g_task = 1;
static bool g_alloc_fail;
static struct fake_mutex g_mutex;

extern "C" SemaphoreHandle_t xSemaphoreCreateRecursiveMutex(void)
{
    if (g_alloc_fail) return nullptr;
    g_mutex = {0, 0};
    return &g_mutex;
}

extern "C" BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t m, TickType_t wait)
{
    (void)wait;
    if (m->owner != 0 && m->owner != g_task) return pdFALSE;
    m->owner = g_task;
    ++m->depth;
    return pdTRUE;
}

extern "C" BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t m)
{
    if (m->owner != g_task || m->depth == 0) return pdFALSE;
    if (--m->depth == 0) m->owner = 0;
    return pdTRUE;
}

/* ── timer ─────────────────────────────────────────────────────────── */
struct fake_timer { esp_timer_cb_t cb; bool active; uint64_t period_us; };
static struct fake_timer g_timer;
static int g_timers_created;
static bool g_timer_start_fail;

extern "C" esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out)
{
    g_timer = {args->callback, false, 0};
    ++g_timers_created;
    *out = &g_timer;
    return ESP_OK;
}
extern "C" esp_err_t esp_timer_start_periodic(esp_timer_handle_t t, uint64_t period_us)
{
    if (t->active) return ESP_ERR_INVALID_STATE;
    if (g_timer_start_fail) return ESP_ERR_NO_MEM;
    t->active = true;
    t->period_us = period_us;
    return ESP_OK;
}
extern "C" esp_err_t esp_timer_stop(esp_timer_handle_t t)
{
    if (!t->active) return ESP_ERR_INVALID_STATE;
    t->active = false;
    return ESP_OK;
}
extern "C" esp_err_t esp_timer_delete(esp_timer_handle_t t) { (void)t; return ESP_OK; }
extern "C" bool esp_timer_is_active(esp_timer_handle_t t) { return t->active; }

/* ── system clock ──────────────────────────────────────────────────── */
static int g_settimeofday_calls;
static time_t g_system_s;

extern "C" int fake_settimeofday(const struct timeval *tv, const struct timezone *tz)
{
    (void)tz;
    ++g_settimeofday_calls;
    g_system_s = tv->tv_sec;
    return 0;
}

/* ── PCF2131 registers ─────────────────────────────────────────────── */
static uint8_t g_regs[0x40];
static int g_calendar_writes;
static bool g_fail_calendar_write;     /* the 8-byte burst at _100th_Seconds */
static bool g_drop_calendar_write;     /* write "succeeds", registers unchanged */
static uint8_t g_tick_after_write;     /* seconds the chip ticks before read-back */
static bool g_fail_calendar_read;      /* the read-back times out on the bus */
static bool g_osf_after_write;         /* oscillator-stop flag set on read-back */
static void (*g_after_calendar_write)(void);

static uint8_t bcd(unsigned v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

PCF2131_I2C::PCF2131_I2C(uint8_t i2c_address) : i2c_address_(i2c_address) { (void)i2c_address_; }
PCF2131_I2C::~PCF2131_I2C() {}

void PCF2131_I2C::_reg_w(uint8_t reg, const uint8_t *vp, int len)
{
    const bool calendar = reg == _100th_Seconds && len == 8;
    if (calendar) ++g_calendar_writes;
    if (calendar && g_fail_calendar_write) {
        set_error(ESP_FAIL);
    } else if (!(calendar && g_drop_calendar_write)) {
        memcpy(&g_regs[reg], vp, (size_t)len);
        if (calendar && g_tick_after_write != 0) {
            g_regs[Seconds] = bcd((unsigned)(((g_regs[Seconds] >> 4) * 10 + (g_regs[Seconds] & 0xF))
                                             + g_tick_after_write));
        }
    }
    if (calendar && g_osf_after_write) g_regs[Seconds] |= 0x80;
    if (calendar && g_after_calendar_write != nullptr) g_after_calendar_write();
}
void PCF2131_I2C::_reg_r(uint8_t reg, uint8_t *vp, int len)
{
    if (reg == _100th_Seconds && len == 8 && g_fail_calendar_read) {
        memset(vp, 0, (size_t)len);
        set_error(ESP_ERR_TIMEOUT);
        return;
    }
    memcpy(vp, &g_regs[reg], (size_t)len);
}
void PCF2131_I2C::_reg_w(uint8_t reg, uint8_t val) { _reg_w(reg, &val, 1); }
uint8_t PCF2131_I2C::_reg_r(uint8_t reg)
{
    uint8_t v = 0;
    _reg_r(reg, &v, 1);
    return v;
}
/* As in production: a pending error skips the write. */
void PCF2131_I2C::_bit_op8(uint8_t reg, uint8_t mask, uint8_t val)
{
    const uint8_t cur = _reg_r(reg);
    if (last_error() != ESP_OK) return;
    _reg_w(reg, (uint8_t)((cur & mask) | val));
}

static void reset_faults(void)
{
    g_fail_calendar_write = false;
    g_drop_calendar_write = false;
    g_tick_after_write = 0;
    g_after_calendar_write = nullptr;
    g_fail_calendar_read = false;
    g_osf_after_write = false;
    g_timer_start_fail = false;
    g_task = 1;
}

/* ── tests ─────────────────────────────────────────────────────────── */
static const time_t T0 = 1796000000; /* 2026-11-30T00:53:20Z */

/* Lock allocation failed: the RTC stays unused rather than unlocked. */
static void test_no_lock_means_no_rtc(void)
{
    g_alloc_fail = true;
    CHECK(pcf2131tfy_rtc_init() == ESP_ERR_NO_MEM);
    CHECK(!pcf2131tfy_rtc_is_ready());
    const int writes = g_calendar_writes;
    CHECK(pcf2131tfy_rtc_set_epoch(T0) == ESP_ERR_INVALID_STATE);
    CHECK(g_calendar_writes == writes);
    CHECK(pcf2131tfy_rtc_sync_system_clock() == ESP_ERR_INVALID_STATE);
    g_alloc_fail = false;
}

/* Boot after a reset between set()'s STOP and its restart: a valid-looking
 * calendar (2026-11-29 22:00:00, OSF clear) with the clock paused. */
static void test_init_after_paused_rtc(void)
{
    g_regs[PCF2131_base::Control_1] = 0x20;
    g_regs[PCF2131_base::Control_3] = 0xE0;
    const uint8_t calendar[8] = {0x00, 0x00, 0x00, 0x22, 0x29, 0x00, 0x11, 0x26};
    memcpy(&g_regs[PCF2131_base::_100th_Seconds], calendar, sizeof calendar);
    CHECK(pcf2131tfy_rtc_init() == ESP_OK);
    CHECK(pcf2131tfy_rtc_is_ready());
    CHECK((g_regs[PCF2131_base::Control_3] & 0xE0) == 0);
    /* Left paused: the evidence must survive until the boot latches it. */
    CHECK((g_regs[PCF2131_base::Control_1] & 0x20) != 0);

    time_t now = 0;
    CHECK(pcf2131tfy_rtc_get_time(&now) == ESP_ERR_INVALID_STATE);
    bool osf = false;
    CHECK(pcf2131tfy_rtc_get_oscillator_stopped(&osf) == ESP_OK);
    CHECK(osf);
    const int calls = g_settimeofday_calls;
    CHECK(pcf2131tfy_rtc_sync_system_clock() == ESP_ERR_INVALID_STATE);
    CHECK(g_settimeofday_calls == calls);

    /* Review round 6: a second reset before the boot guard latched it. The
     * next init must still see the pause. */
    CHECK(pcf2131tfy_rtc_init() == ESP_OK);
    CHECK((g_regs[PCF2131_base::Control_1] & 0x20) != 0);
    CHECK(pcf2131tfy_rtc_get_time(&now) == ESP_ERR_INVALID_STATE);
    osf = false;
    CHECK(pcf2131tfy_rtc_get_oscillator_stopped(&osf) == ESP_OK);
    CHECK(osf);
}

static void test_verified_write(void)
{
    reset_faults();
    const int calls = g_settimeofday_calls;
    CHECK(pcf2131tfy_rtc_set_epoch(T0) == ESP_OK);
    CHECK(g_settimeofday_calls == calls + 1);
    CHECK(g_system_s == T0);
    time_t now = 0;
    CHECK(pcf2131tfy_rtc_get_time(&now) == ESP_OK);
    CHECK(now == T0);
}

static void test_tick_between_write_and_read_is_accepted(void)
{
    reset_faults();
    g_tick_after_write = 1;
    CHECK(pcf2131tfy_rtc_set_epoch(T0 + 60) == ESP_OK);
    CHECK(g_system_s == T0 + 61);
}

/* The write returned no error but the calendar still holds the old time. */
static void test_readback_mismatch_is_not_verified(void)
{
    reset_faults();
    CHECK(pcf2131tfy_rtc_set_epoch(T0) == ESP_OK);
    g_drop_calendar_write = true;
    const int calls = g_settimeofday_calls;
    CHECK(pcf2131tfy_rtc_set_epoch(T0 + 86400) == ESP_ERR_INVALID_RESPONSE);
    CHECK(g_settimeofday_calls == calls);
    reset_faults();
    g_tick_after_write = 3;
    CHECK(pcf2131tfy_rtc_set_epoch(T0 + 120) == ESP_ERR_INVALID_RESPONSE);
}

/* Review finding: a CLI Control_3 read between the failed calendar burst and
 * the setter's error check cleared the driver's error, and the stale calendar
 * then passed as verified. The read now waits for the lock. */
static esp_err_t g_concurrent_read_err;
static void concurrent_ctrl3_read(void)
{
    g_task = 2;
    uint8_t c3 = 0;
    g_concurrent_read_err = pcf2131tfy_rtc_get_control3(&c3);
    g_task = 1;
}

static void test_concurrent_read_cannot_erase_write_error(void)
{
    reset_faults();
    CHECK(pcf2131tfy_rtc_set_epoch(T0) == ESP_OK);
    g_fail_calendar_write = true;
    g_after_calendar_write = concurrent_ctrl3_read;
    const int calls = g_settimeofday_calls;
    const esp_err_t err = pcf2131tfy_rtc_set_epoch(T0 + 300);
    CHECK(err == ESP_ERR_INVALID_RESPONSE);
    CHECK(g_concurrent_read_err == ESP_ERR_TIMEOUT);
    CHECK(g_settimeofday_calls == calls);
    reset_faults();
}

/* Another task holds the lock: the setter refuses without touching the chip. */
static void test_busy_lock_refuses_write(void)
{
    reset_faults();
    g_task = 2;
    CHECK(pcf2131tfy_rtc_readback_hold());
    g_task = 1;
    const int writes = g_calendar_writes, calls = g_settimeofday_calls;
    CHECK(pcf2131tfy_rtc_set_epoch(T0) == ESP_ERR_TIMEOUT);
    CHECK(!pcf2131tfy_rtc_readback_hold());
    CHECK(pcf2131tfy_rtc_sync_system_clock() == ESP_ERR_TIMEOUT);
    time_t now = 0;
    CHECK(pcf2131tfy_rtc_get_time(&now) == ESP_ERR_TIMEOUT);
    CHECK(g_calendar_writes == writes);
    CHECK(g_settimeofday_calls == calls);
    g_task = 2;
    pcf2131tfy_rtc_readback_release();
    g_task = 1;
}

/* Review finding: esp_timer_stop does not join a callback already dispatched.
 * SNTP stops readback after a failed write-back and releases the lock; the
 * late callback must then do nothing. */
static void test_late_callback_after_stop_does_nothing(void)
{
    reset_faults();
    CHECK(pcf2131tfy_rtc_start_periodic_sync(3600) == ESP_OK);
    CHECK(g_timer.active);
    esp_timer_cb_t dispatched = g_timer.cb;

    CHECK(pcf2131tfy_rtc_readback_hold());
    g_system_s = T0 + 86400;                  /* SNTP's newer time */
    g_fail_calendar_write = true;
    CHECK(pcf2131tfy_rtc_set_epoch(T0 + 86400) != ESP_OK);
    CHECK(pcf2131tfy_rtc_stop_periodic_sync() == ESP_OK);
    pcf2131tfy_rtc_readback_release();
    CHECK(!g_timer.active);
    CHECK(!pcf2131tfy_rtc_periodic_sync_enabled());

    const int calls = g_settimeofday_calls;
    g_task = 3;
    dispatched(nullptr);
    g_task = 1;
    CHECK(g_settimeofday_calls == calls);
    CHECK(g_system_s == T0 + 86400);
    reset_faults();
}

/* A callback that fires while a writer holds the lock skips the tick. */
static void test_callback_skips_while_locked(void)
{
    reset_faults();
    CHECK(pcf2131tfy_rtc_start_periodic_sync(3600) == ESP_OK);
    CHECK(pcf2131tfy_rtc_readback_hold());
    const int calls = g_settimeofday_calls;
    g_task = 3;
    g_timer.cb(nullptr);
    g_task = 1;
    CHECK(g_settimeofday_calls == calls);
    pcf2131tfy_rtc_readback_release();
    g_task = 3;
    g_timer.cb(nullptr);
    g_task = 1;
    CHECK(g_settimeofday_calls == calls + 1);
}

/* A verified write restarts readback that was stopped. */
static void test_verified_write_resumes_stopped_readback(void)
{
    reset_faults();
    CHECK(pcf2131tfy_rtc_stop_periodic_sync() == ESP_OK);
    CHECK(!g_timer.active);
    CHECK(pcf2131tfy_rtc_set_epoch(T0) == ESP_OK);
    CHECK(g_timer.active);
    CHECK(pcf2131tfy_rtc_periodic_sync_enabled());
}

static void test_failed_write_does_not_resume_readback(void)
{
    reset_faults();
    CHECK(pcf2131tfy_rtc_stop_periodic_sync() == ESP_OK);
    g_fail_calendar_write = true;
    CHECK(pcf2131tfy_rtc_set_epoch(T0) == ESP_ERR_INVALID_RESPONSE);
    CHECK(!g_timer.active);
    CHECK(!pcf2131tfy_rtc_periodic_sync_enabled());
    reset_faults();
}

/* Round 4: every failure after the write started is reported as attempted,
 * never as a preflight code that means "chip untouched". */
static void test_failures_after_the_write_are_attempted(void)
{
    reset_faults();
    int writes = g_calendar_writes;
    g_fail_calendar_read = true;
    CHECK(pcf2131tfy_rtc_set_epoch(T0) == ESP_ERR_INVALID_RESPONSE);
    CHECK(g_calendar_writes == writes + 1);
    reset_faults();
    writes = g_calendar_writes;
    g_osf_after_write = true;
    CHECK(pcf2131tfy_rtc_set_epoch(T0) == ESP_ERR_INVALID_RESPONSE);
    CHECK(g_calendar_writes == writes + 1);
    reset_faults();
    g_fail_calendar_write = true;
    CHECK(pcf2131tfy_rtc_set_epoch(T0) == ESP_ERR_INVALID_RESPONSE);
    reset_faults();
}

static void test_bad_calendar_is_preflight(void)
{
    reset_faults();
    const int writes = g_calendar_writes;
    struct tm feb30 = {};
    feb30.tm_year = 126;
    feb30.tm_mon = 1;
    feb30.tm_mday = 30;
    CHECK(pcf2131tfy_rtc_set_time(&feb30) == ESP_ERR_INVALID_ARG);
    CHECK(g_calendar_writes == writes);
}

/* Round 4: an operator write that does not verify, with hourly readback
 * running, must stop it, or the next tick installs the rejected calendar. */
static void test_unverified_write_stops_running_readback(void)
{
    reset_faults();
    CHECK(pcf2131tfy_rtc_set_epoch(T0) == ESP_OK);
    CHECK(g_timer.active && pcf2131tfy_rtc_periodic_sync_enabled());
    g_system_s = T0;
    g_tick_after_write = 10;
    CHECK(pcf2131tfy_rtc_set_epoch(T0 + 2 * 86400) == ESP_ERR_INVALID_RESPONSE);
    CHECK(!g_timer.active);
    CHECK(!pcf2131tfy_rtc_periodic_sync_enabled());
    const int calls = g_settimeofday_calls;
    g_task = 3;
    g_timer.cb(nullptr);
    g_task = 1;
    CHECK(g_settimeofday_calls == calls);
    CHECK(g_system_s == T0);
    reset_faults();
}

/* Pre-existing: STOP stayed set when the calendar burst failed, freezing the
 * calendar until the next successful set. */
static void test_failed_burst_restarts_the_clock(void)
{
    reset_faults();
    g_fail_calendar_write = true;
    CHECK(pcf2131tfy_rtc_set_epoch(T0) != ESP_OK);
    CHECK((g_regs[PCF2131_base::Control_1] & 0x20) == 0);
    reset_faults();
}

static void test_timer_start_failure_leaves_readback_off(void)
{
    reset_faults();
    CHECK(pcf2131tfy_rtc_stop_periodic_sync() == ESP_OK);
    g_timer_start_fail = true;
    CHECK(pcf2131tfy_rtc_set_epoch(T0) == ESP_OK);
    CHECK(!g_timer.active);
    CHECK(!pcf2131tfy_rtc_periodic_sync_enabled());
    reset_faults();
    CHECK(pcf2131tfy_rtc_set_epoch(T0) == ESP_OK);
    CHECK(g_timer.active && pcf2131tfy_rtc_periodic_sync_enabled());
}

int main(void)
{
    /* Order matters: init can only fail before it first succeeds. */
    test_no_lock_means_no_rtc();
    test_init_after_paused_rtc();

    /* A boot that refused its fallback records the period without a timer;
     * an operator set later starts readback (review finding). */
    CHECK(pcf2131tfy_rtc_set_periodic_sync_period(3600) == ESP_OK);
    CHECK(g_timers_created == 0);
    CHECK(!pcf2131tfy_rtc_periodic_sync_enabled());
    test_verified_write();
    CHECK((g_regs[PCF2131_base::Control_1] & 0x20) == 0);
    bool osf = true;
    CHECK(pcf2131tfy_rtc_get_oscillator_stopped(&osf) == ESP_OK);
    CHECK(!osf);
    CHECK(g_timers_created == 1);
    CHECK(g_timer.active && g_timer.period_us == 3600ULL * 1000000ULL);
    CHECK(pcf2131tfy_rtc_periodic_sync_enabled());

    test_tick_between_write_and_read_is_accepted();
    test_readback_mismatch_is_not_verified();
    test_concurrent_read_cannot_erase_write_error();
    test_busy_lock_refuses_write();
    test_late_callback_after_stop_does_nothing();
    test_callback_skips_while_locked();
    test_verified_write_resumes_stopped_readback();
    test_failed_write_does_not_resume_readback();
    test_failures_after_the_write_are_attempted();
    test_bad_calendar_is_preflight();
    test_unverified_write_stops_running_readback();
    test_failed_burst_restarts_the_clock();
    test_timer_start_failure_leaves_readback_off();
    CHECK(g_mutex.owner == 0 && g_mutex.depth == 0);

    if (g_failures != 0) {
        printf("RTC_API_HOST_FAIL %d of %d checks\n", g_failures, g_checks);
        return 1;
    }
    printf("RTC_API_HOST_OK %d checks\n", g_checks);
    return 0;
}
