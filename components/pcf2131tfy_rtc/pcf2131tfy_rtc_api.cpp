#include <sys/time.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "pcf2131tfy_rtc_api.h"
#include "RTC_NXP.h"

static const char *TAG = "pcf2131tfy_rtc_api";
static PCF2131_I2C s_pcf2131((uint8_t)(0xA6 >> 1));
static bool s_rtc_ready = false;
static esp_timer_handle_t s_sync_timer = nullptr;
static uint32_t s_sync_period_s = 0;
/* One lock for every driver call and every wall-clock write that must not
 * interleave with an RTC readback. The driver keeps one last_error per chip,
 * so an unserialized read could erase a failed write's error. Stopping the
 * timer does not join a callback already dispatched; that callback re-checks
 * s_readback_enabled under this lock. */
static SemaphoreHandle_t s_lock = nullptr;
static bool s_readback_enabled = false;
/* The RTC was paused at boot (Control_1 STOP, left set until a write): its
 * calendar did not advance, so it reads as invalid until a verified write. */
static bool s_calendar_stale = false;

#define RTC_LOCK_WAIT_MS 1000

extern "C" bool pcf2131tfy_rtc_readback_hold(void)
{
    if (s_lock == nullptr) {
        /* No lock means init never ran or failed: the driver is unreachable
         * (not ready) and no readback can touch it. */
        return !s_rtc_ready;
    }
    return xSemaphoreTakeRecursive(s_lock, pdMS_TO_TICKS(RTC_LOCK_WAIT_MS)) == pdTRUE;
}

extern "C" void pcf2131tfy_rtc_readback_release(void)
{
    if (s_lock != nullptr) {
        (void)xSemaphoreGiveRecursive(s_lock);
    }
}

/* Caller holds the lock. */
static esp_err_t arm_timer(void);

static void enable_readback_locked(void)
{
    if (s_sync_period_s == 0) {
        return;
    }
    const esp_err_t err = arm_timer();
    s_readback_enabled = (err == ESP_OK);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "periodic RTC sync not started: %s", esp_err_to_name(err));
    }
}

/* Caller holds the lock. */
static void disable_readback_locked(void)
{
    s_readback_enabled = false;
    if (s_sync_timer != nullptr) {
        (void)esp_timer_stop(s_sync_timer);
    }
}

extern "C" esp_err_t pcf2131tfy_rtc_init(void)
{
    if (s_lock == nullptr) {
        s_lock = xSemaphoreCreateRecursiveMutex();
    }
    if (s_lock == nullptr) {
        s_rtc_ready = false;
        ESP_LOGE(TAG, "RTC lock allocation failed; RTC left unused");
        return ESP_ERR_NO_MEM;
    }
    (void)xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    s_pcf2131.begin();
    const esp_err_t err = s_pcf2131.last_error();
    s_rtc_ready = (err == ESP_OK);
    s_calendar_stale = s_rtc_ready && s_pcf2131.stopped_at_boot();
    (void)xSemaphoreGiveRecursive(s_lock);
    if (s_calendar_stale) {
        ESP_LOGW(TAG, "RTC was paused at boot (STOP set); calendar treated as invalid until set");
    }

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "RTC init backend failed: %s", esp_err_to_name(err));
        return err;
    }

    return ESP_OK;
}

extern "C" bool pcf2131tfy_rtc_is_ready(void)
{
    return s_rtc_ready;
}

/* Runs one driver operation under the lock and reads its error before anyone
 * else can touch the driver. ESP_ERR_TIMEOUT means the driver was not touched. */
#define RTC_LOCKED(expr)                                         \
    do {                                                         \
        if (!s_rtc_ready) return ESP_ERR_INVALID_STATE;          \
        if (!pcf2131tfy_rtc_readback_hold()) return ESP_ERR_TIMEOUT; \
        expr;                                                    \
        err = s_pcf2131.last_error();                            \
        pcf2131tfy_rtc_readback_release();                       \
    } while (0)

extern "C" esp_err_t pcf2131tfy_rtc_get_oscillator_stopped(bool *out_stopped)
{
    if (out_stopped == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ESP_OK;
    /* A calendar paused at boot is reported like a stopped oscillator. */
    RTC_LOCKED(*out_stopped = s_pcf2131.oscillator_stop() || s_calendar_stale);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "RTC oscillator-stop read failed: %s", esp_err_to_name(err));
    }
    return err;
}

extern "C" esp_err_t pcf2131tfy_rtc_get_control3(uint8_t *out_ctrl3)
{
    if (out_ctrl3 == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ESP_OK;
    RTC_LOCKED(*out_ctrl3 = s_pcf2131.control3());
    return err;
}

extern "C" esp_err_t pcf2131tfy_rtc_get_boot_control3(uint8_t *out_ctrl3)
{
    if (out_ctrl3 == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    return s_pcf2131.boot_control3(out_ctrl3) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

/* Caller holds the lock. Reads the chip regardless of s_calendar_stale. */
static esp_err_t read_calendar_locked(time_t *out_time)
{
    const time_t now = s_pcf2131.time(out_time);
    const esp_err_t err = s_pcf2131.last_error();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "RTC read failed: %s", esp_err_to_name(err));
        return err;
    }
    if (now == (time_t)(-1)) {
        ESP_LOGW(TAG, "pcf2131tfy_rtc_get_time returned invalid value");
        return ESP_FAIL;
    }
    return ESP_OK;
}

extern "C" esp_err_t pcf2131tfy_rtc_get_time(time_t *out_time)
{
    if (out_time == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_rtc_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!pcf2131tfy_rtc_readback_hold()) {
        return ESP_ERR_TIMEOUT;
    }
    const esp_err_t err = s_calendar_stale ? ESP_ERR_INVALID_STATE
                                           : read_calendar_locked(out_time);
    pcf2131tfy_rtc_readback_release();
    return err;
}

extern "C" clock_read_fn pcf2131tfy_rtc_get_clock_read_fn(void)
{
    return pcf2131tfy_rtc_get_time;
}

/* A write counts only if the calendar then reads back at the requested second,
 * or up to two seconds later (it kept ticking between write and read). */
#define RTC_READBACK_SLACK_S 2

extern "C" esp_err_t pcf2131tfy_rtc_set_time(const struct tm *utc_tm)
{
    /* Preflight: these three return before anything reaches the chip. */
    time_t want = 0;
    if (utc_tm == nullptr || !PCF2131_base::calendar_to_epoch(utc_tm, &want)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_rtc_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!pcf2131tfy_rtc_readback_hold()) {
        ESP_LOGW(TAG, "RTC set refused: RTC busy");
        return ESP_ERR_TIMEOUT;
    }

    /* The backend validates/converts this calendar with UTC arithmetic; it must
     * never pass through mktime(), whose meaning changes after timezone_apply(). */
    struct tm t = *utc_tm;
    s_pcf2131.set(&t);
    esp_err_t err = s_pcf2131.last_error();
    time_t got = 0;
    if (err == ESP_OK) {
        /* Read back, which also proves the oscillator-stop flag cleared. */
        err = read_calendar_locked(&got);
    }
    if (err == ESP_OK && (got < want || got - want > RTC_READBACK_SLACK_S)) {
        ESP_LOGW(TAG, "RTC read back %lld after writing %lld",
                 (long long)got, (long long)want);
        err = ESP_ERR_INVALID_RESPONSE;
    }
    if (err == ESP_OK) {
        struct timeval tv = { .tv_sec = got, .tv_usec = 0 };
        if (settimeofday(&tv, nullptr) != 0) {
            err = ESP_FAIL;
        }
    }
    if (err == ESP_OK) {
        /* A verified calendar makes hourly readback safe again. */
        s_calendar_stale = false;
        enable_readback_locked();
    } else {
        /* The write reached the chip and was not verified: the calendar may
         * hold any part of it, so readback must not install it. The preflight
         * codes would read as "untouched" to callers, so report this one. */
        ESP_LOGW(TAG, "RTC set not verified: %s", esp_err_to_name(err));
        disable_readback_locked();
        err = ESP_ERR_INVALID_RESPONSE;
    }
    pcf2131tfy_rtc_readback_release();
    return err;
}

extern "C" esp_err_t pcf2131tfy_rtc_set_epoch(time_t epoch_utc)
{
    struct tm utc_tm;
    gmtime_r(&epoch_utc, &utc_tm);
    return pcf2131tfy_rtc_set_time(&utc_tm);
}

extern "C" esp_err_t pcf2131tfy_rtc_sync_system_clock(void)
{
    if (!pcf2131tfy_rtc_readback_hold()) {
        return s_rtc_ready ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_STATE;
    }
    time_t now = 0;
    esp_err_t err = pcf2131tfy_rtc_get_time(&now);
    if (err == ESP_OK) {
        struct timeval tv = { .tv_sec = now, .tv_usec = 0 };
        if (settimeofday(&tv, nullptr) != 0) {
            err = ESP_FAIL;
        }
    }
    /* On failure (unreadable, never set, OSF) the system clock is untouched
     * rather than stamped with a bogus time. */
    pcf2131tfy_rtc_readback_release();
    return err;
}

static void rtc_sync_timer_cb(void *arg)
{
    (void)arg;
    /* Skip this tick rather than wait while a writer holds the clock. */
    if (s_lock == nullptr || xSemaphoreTakeRecursive(s_lock, 0) != pdTRUE) {
        return;
    }
    /* A callback dispatched before a stop can still get here after it. */
    const esp_err_t err = s_readback_enabled ? pcf2131tfy_rtc_sync_system_clock()
                                             : ESP_ERR_INVALID_STATE;
    (void)xSemaphoreGiveRecursive(s_lock);
    if (err != ESP_OK) {
        /* Common + benign while the RTC is unset; quiet at DEBUG. */
        ESP_LOGD(TAG, "periodic RTC sync skipped: %s", esp_err_to_name(err));
    }
}

static esp_err_t arm_timer(void)
{
    const uint64_t period_us = (uint64_t)s_sync_period_s * 1000000ULL;
    if (s_sync_timer == nullptr) {
        const esp_timer_create_args_t args = {
            .callback = &rtc_sync_timer_cb,
            .arg = nullptr,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "rtc_sync",
            .skip_unhandled_events = false,
        };
        const esp_err_t err = esp_timer_create(&args, &s_sync_timer);
        if (err != ESP_OK) {
            s_sync_timer = nullptr;
            return err;
        }
        ESP_LOGI(TAG, "periodic RTC->system clock sync every %u s", (unsigned)s_sync_period_s);
    }
    if (esp_timer_is_active(s_sync_timer)) {
        return ESP_OK;
    }
    return esp_timer_start_periodic(s_sync_timer, period_us);
}

extern "C" esp_err_t pcf2131tfy_rtc_set_periodic_sync_period(uint32_t period_seconds)
{
    if (period_seconds == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!pcf2131tfy_rtc_readback_hold()) {
        return ESP_ERR_TIMEOUT;
    }
    s_sync_period_s = period_seconds;
    pcf2131tfy_rtc_readback_release();
    return ESP_OK;
}

extern "C" esp_err_t pcf2131tfy_rtc_start_periodic_sync(uint32_t period_seconds)
{
    if (period_seconds == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!pcf2131tfy_rtc_readback_hold()) {
        return ESP_ERR_TIMEOUT;
    }
    s_sync_period_s = period_seconds;
    s_readback_enabled = true;
    const esp_err_t err = arm_timer();
    if (err != ESP_OK) {
        s_readback_enabled = false;
    }
    pcf2131tfy_rtc_readback_release();
    return err;
}

extern "C" esp_err_t pcf2131tfy_rtc_stop_periodic_sync(void)
{
    if (!pcf2131tfy_rtc_readback_hold()) {
        return ESP_ERR_TIMEOUT;
    }
    disable_readback_locked();
    pcf2131tfy_rtc_readback_release();
    return ESP_OK;
}

extern "C" bool pcf2131tfy_rtc_periodic_sync_enabled(void)
{
    return s_readback_enabled;
}
