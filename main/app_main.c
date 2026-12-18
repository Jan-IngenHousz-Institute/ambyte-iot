#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "CLI.h"
#include "ambyte_mqtt_client.h"
#include "ambyte_status.h"
#include "certs.h"
#include "device_config.h"
#include "timezone.h"
#include "bme280.h"
#include "bench_diag.h"
#include "command_router.h"
#include "clock_trust.h"
#include "ota_update.h"
#include "iot_jobs.h"
#include "ambit_attach_gate.h"
#include "ambit_ota.h"
#include "ambit_flash.h"
#include "ambit_announcement_nvs.h"
#include "script_update.h"
#include "device_commands.h"
#include "diag.h"
#include "power_policy.h"
#include "power_protect.h"
#include "esp_err.h"
#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_pm.h"
#include "esp_sntp.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "i2c_bus.h"
#include "sched_runner.h"
#include "mp2731.h"
#include "maint_gate.h"
#include "nvs_flash.h"
#include "pcf2131tfy_rtc_api.h"
#include "sd_card.h"
#include "sd_logger.h"
#include "sd_diag.h"
#include "event_log.h"
#include "evlog_replay.h"
#include "sync_runner.h"
#include "status_heartbeat.h"
#include "uart_sensors.h"
#include "wifi_manager.h"
#include "usb_service.h"
#if CONFIG_AMBYTE_EVQ_HIL
#include "event_log_hil.h"   /* on-device verification build only */
#include "evq_hil.h"
#include "evq_hil_sdl.h"
#define HIL_TRACE(step) evq_hil_trace(step)
#else
#define HIL_TRACE(step) ((void)0)
#endif

#define APP_TAG "APP_MAIN"

/* Human-visible build marker, logged loudly at boot. For an OTA HW test, bump
 * this in the image you publish (e.g. "ota-test-1") so the new image is
 * unmistakable in the boot log vs. the one flashed over USB. Overridable from
 * platformio.ini build_flags as -DAMBYTE_FW_TAG=... if you prefer. */
#ifndef AMBYTE_FW_TAG
#define AMBYTE_FW_TAG "dev"
#endif

/* Phase-2 DFS frequency window (MHz) — THE knob: change these two values, then
 * rebuild + flash. (PlatformIO build_flags do NOT reach ESP-IDF component sources
 * here — verified the -D never lands on this file's compile — so set it HERE, not
 * in platformio.ini. A Kconfig option is the alternative if a sdkconfig knob is
 * wanted.) Valid ESP32-S3 freqs: min in {40, 80}, max = 160 (max=240 also needs
 * CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240). min=40 is HW-validated (1 h soak clean);
 * light_sleep stays off. */
#ifndef AMBYTE_PM_MIN_FREQ_MHZ
#define AMBYTE_PM_MIN_FREQ_MHZ 40
#endif
#ifndef AMBYTE_PM_MAX_FREQ_MHZ
#define AMBYTE_PM_MAX_FREQ_MHZ 160
#endif

/* Re-sync the ESP system clock from the RTC at this cadence (drift correction +
 * recovery if the RTC is set/validated after boot). */
#define APP_RTC_SYNC_INTERVAL_S 3600U

/* Operator RTC set (serial `rtc set`, MQTT `set_time`). The write, read-back
 * and trust update run under one RTC lock, so an SNTP write-back cannot land
 * between them and have its latch cleared by an older operator result. */
static esp_err_t app_operator_set_clock(time_t epoch_utc)
{
    if (!pcf2131tfy_rtc_readback_hold()) {
        return ESP_ERR_TIMEOUT;
    }
    const esp_err_t err = pcf2131tfy_rtc_set_epoch(epoch_utc);
    clock_trust_note_operator_set(err);
    pcf2131tfy_rtc_readback_release();
    return err;
}

static esp_err_t app_read_rtc_power(uint8_t *ctrl3_now, uint8_t *ctrl3_at_boot,
                                    bool *at_boot_valid)
{
    *at_boot_valid = pcf2131tfy_rtc_get_boot_control3(ctrl3_at_boot) == ESP_OK;
    return pcf2131tfy_rtc_get_control3(ctrl3_now);
}

/* esp-idf's default SNTP hook is weak, which lets us enforce the same 2024
 * validity floor as the publisher BEFORE settimeofday() can move the clock.
 * The esp_netif_sntp callback runs only after the default hook, which would be
 * too late: even a rejected packet could transiently stamp/store 1970 events.
 * Immediate stepping is intentional. Event timestamps are captured at store
 * time, and a queued event is immutable; elapsed-time caveats are audited in
 * ticket 09's report rather than hidden here.
 * CAVEATS (ticket-09 review n4/n5): overriding this weak symbol suppresses
 * IDF's sync-notification dispatch, so esp_netif_sntp_sync_wait() would block
 * forever — never use it in this firmware. And because the override always
 * calls settimeofday, EVERY sync (hourly re-syncs included, ms-scale) is an
 * immediate step, not a slew; smooth_sync=false below is not a per-sync choice. */
void sntp_sync_time(struct timeval *tv)
{
    if (tv == NULL || tv->tv_sec < (time_t)CLOCK_TRUST_VALID_FLOOR_S) {
        ESP_LOGE(APP_TAG, "SNTP sample rejected below 2024 floor: %lld",
                 (long long)(tv != NULL ? tv->tv_sec : 0));
        return;
    }

    /* No RTC readback or operator set may land between this step, the
     * write-back and the trust update. If the lock is busy, drop this sample;
     * lwIP polls again at CONFIG_LWIP_SNTP_UPDATE_DELAY. */
    if (!pcf2131tfy_rtc_readback_hold()) {
        ESP_LOGW(APP_TAG, "SNTP sample %lld dropped: RTC busy",
                 (long long)tv->tv_sec);
        return;
    }
    if (settimeofday(tv, NULL) != 0) {
        pcf2131tfy_rtc_readback_release();
        ESP_LOGE(APP_TAG, "SNTP settimeofday failed for epoch %lld",
                 (long long)tv->tv_sec);
        return;
    }
    sntp_set_sync_status(SNTP_SYNC_STATUS_COMPLETED);
    clock_trust_note_sntp();
    /* Captured error lines from now on carry utc_ms (diag_log.h). */
    diag_log_note_clock_valid(esp_timer_get_time());

    /* Make the correction survive a reboot/power interruption. The RTC setter
     * is UTC-pure (no process-global TZ changes) and reads the calendar back;
     * failure does not undo the accepted system-clock correction. */
    esp_err_t rtc_err = pcf2131tfy_rtc_set_epoch(tv->tv_sec);
    /* Only a verified write-back lets the next boot trust the RTC; anything
     * else (INVALID_STATE included: a failed probe reports it too) latches
     * "unverified" and stops readback of whatever the RTC still holds. */
    if (clock_trust_note_rtc_writeback(rtc_err)) {
        (void)pcf2131tfy_rtc_start_periodic_sync(APP_RTC_SYNC_INTERVAL_S);
    } else {
        (void)pcf2131tfy_rtc_stop_periodic_sync();
        ESP_LOGW(APP_TAG, "SNTP correction not written to the RTC: %s; "
                          "RTC stays unverified, periodic RTC sync stopped",
                 esp_err_to_name(rtc_err));
    }
    pcf2131tfy_rtc_readback_release();
    /* Authoritative write: SNTP may LOWER a poisoned floor (a clock that ran
     * fast poisons the monotonic hwm; without this, every boot re-adopts the
     * future value and the following SNTP step backwards re-wedges all
     * wall-clock deadlines — observed on the bench 2026-07-29). */
    esp_err_t hwm_err = clock_trust_set_hwm_authoritative(tv->tv_sec);
    if (hwm_err != ESP_OK) {
        ESP_LOGW(APP_TAG, "SNTP correction could not refresh time high-water: %s",
                 esp_err_to_name(hwm_err));
    }
    ESP_LOGI(APP_TAG, "SNTP synchronized epoch %lld; write-back attempted",
             (long long)tv->tv_sec);
}

/* Replace the first occurrence of `token` in NUL-terminated `buf` (capacity
 * `cap`) with `repl`, in place. No-op if the token is absent or the result
 * wouldn't fit. Used to expand a {MAC} placeholder in the provisioned MQTT
 * client-id / topic-root so every board gets a unique, MAC-derived identity
 * (avoids the AWS IoT duplicate-client-id disconnect loop when several boards
 * share one .env / certificate). */
static void subst_token(char *buf, size_t cap, const char *token, const char *repl)
{
    char *at = strstr(buf, token);
    if (at == NULL) {
        return;
    }
    size_t tok_len = strlen(token);
    size_t rep_len = strlen(repl);
    size_t tail    = strlen(at + tok_len);            /* chars after the token (excl. NUL) */
    if ((size_t)(at - buf) + rep_len + tail + 1 > cap) {
        return;                                       /* would overflow — leave as-is */
    }
    memmove(at + rep_len, at + tok_len, tail + 1);    /* shift tail, incl. NUL */
    memcpy(at, repl, rep_len);
}

static const i2c_bus_config_t s_i2c_bus_cfg = {
    .port = I2C_BUS_DEFAULT_PORT,
    .sda_gpio = I2C_BUS_DEFAULT_SDA_GPIO,
    .scl_gpio = I2C_BUS_DEFAULT_SCL_GPIO,
    .clock_speed_hz = I2C_BUS_DEFAULT_SPEED_HZ,
};

static esp_err_t app_init_nvs(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        err = nvs_flash_erase();
        if (err != ESP_OK) {
            return err;
        }
        err = nvs_flash_init();
    }

    return err;
}

/* ── Wi-Fi init + start (provisioning/connect logic in app_main) ─── */

static esp_err_t app_start_wifi(void)
{
    esp_err_t err = wifi_manager_init();
    if (err != ESP_OK) {
        return err;
    }
    ESP_LOGI(APP_TAG, "Wi-Fi manager initialized");

    err = wifi_manager_start();
    if (err != ESP_OK) {
        return err;
    }
    ESP_LOGI(APP_TAG, "Wi-Fi station started");
    return ESP_OK;
}

static esp_err_t app_publish_telemetry(void)
{
    return cmd_publish_status_event().status;
}

/* Heartbeats bypass the external-power gate, but preserve the sensor hold and
 * the legacy whole-measurement rollback switch used by the bulk publisher. */
static bool app_heartbeat_publish_allowed(void)
{
#if AMBYTE_PUBLISH_GATE_LEGACY
    return !device_commands_measurement_active();
#else
    return !device_commands_publish_hold_active();
#endif
}

/* bool(void) adapter over wifi_manager_is_provisioned(bool*) for the
 * status-LED blinker probe table. */
static bool app_wifi_provisioned(void)
{
    bool provisioned = false;
    (void)wifi_manager_is_provisioned(&provisioned);
    return provisioned;
}

/* Pause/resume the schedule runner task for the maintenance workers (self-OTA,
 * AMBIT OTA/probe/flash, script update). Stopping it quiesces the shared UART
 * and frees the task/TCB (~9 KB); the 64,536 B AMBIT payload reserve is taken
 * once at first start and stays RESIDENT across stop/start (deliberate — one
 * early contiguous block beats per-trace fragmentation). REFCOUNTED: the workers run on
 * independent tasks, so overlapping suspend windows must not let one worker's
 * resume restart the runner inside another's quiesced window. */
static portMUX_TYPE s_workload_mux    = portMUX_INITIALIZER_UNLOCKED;
static int          s_workload_susp_n = 0;

static void app_workload_suspend(void)
{
    taskENTER_CRITICAL(&s_workload_mux);
    bool first = (s_workload_susp_n++ == 0);
    taskEXIT_CRITICAL(&s_workload_mux);
    /* Includes the 5 s AMBIT boot grace after persisted-trace stop cleanup. */
    if (first && sched_runner_stop(10000) != ESP_OK) {
        ESP_LOGW(APP_TAG, "schedule runner did not stop before the maintenance op — "
                          "UART may be busy / heap may fragment");
    }
}

/* The runner's worst-case unwind after a stop request: one 30 s trace fetch
 * (TRACE_FETCH_TIMEOUT_MS) plus a poll interval, reset-lock wait and 5 s
 * AMBIT boot grace. Resume must
 * out-retry that, or a stop that timed out leaves measurement permanently
 * dead (T3 review blocker 3). */
#define WORKLOAD_RESUME_RETRIES 90 /* 90 × 500 ms = 45 s > 30 s fetch + margin */

static void app_workload_resume(void)
{
    taskENTER_CRITICAL(&s_workload_mux);
    bool last = (s_workload_susp_n > 0 && --s_workload_susp_n == 0);
    taskEXIT_CRITICAL(&s_workload_mux);
    if (!last) return;

    /* Reloads /littlefs/schedule.yaml (or the embedded default). If the preceding
     * stop TIMED OUT (a step was stuck in a long C call), the old task is still
     * unwinding and start returns INVALID_STATE — without a retry the measurement
     * loop would silently stay dead until a manual `schedule start`/reboot.
     * Retry until the old task exits: the runner's lifecycle state machine
     * (STOPPED/STARTING/RUNNING/STOPPING) serializes the retry against any
     * concurrent CLI `schedule start`, so exactly one task comes up. */
    esp_err_t err = ESP_OK;
    for (int i = 0; i < WORKLOAD_RESUME_RETRIES; i++) {
        err = sched_runner_start();
        if (err != ESP_ERR_INVALID_STATE) break;
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    if (err != ESP_OK) {
        ESP_LOGW(APP_TAG, "schedule runner restart after maintenance op: %s", esp_err_to_name(err));
    }
}

/* Global maintenance lock (Item D). The three maintenance workers — self-OTA
 * (ota_update), AMBIT OTA/flash/probe/versions (ambit_ota), and schedule update
 * (script_update) — run on INDEPENDENT tasks with no shared "maintenance in
 * progress" gate. Two close-spaced commands of different types (or a QoS1
 * redelivery of one) could otherwise overlap: one worker resuming MQTT while
 * another still holds an HTTPS/TLS session → two TLS sessions on this no-PSRAM
 * board → OOM/crash — the exact thing the per-op quiesce exists to prevent; or one
 * worker's esp_restart firing while another is mid schedule rename.
 * A single flag, taken at each worker's op entry and released on completion, makes
 * the three mutually exclusive; a second concurrent op of any type is rejected as
 * "busy"/"dropped". */
static portMUX_TYPE  s_maint_mux  = portMUX_INITIALIZER_UNLOCKED;
/* The same lock now also admits charger register mutations (maint_gate.h):
 * maintenance and a charger write (VIN/IIN limit, AICO, re-detect pulse) are
 * mutually exclusive for the WHOLE mutation, not just at a snapshot check. */
static maint_gate_t s_maint_gate;

/* How long a maintenance op waits for in-flight charger mutations. The longest
 * is a manual re-detect (one pulse, then register scans at +1.5 s and +5 s);
 * everything else is a few I2C transactions. 20 s covers that with a slow bus;
 * a charger still busy after it means a sick bus, where an OTA should not
 * start anyway: the op reports busy, exactly like a concurrent maintenance op. */
#define APP_CHARGER_DRAIN_MS 20000

static bool app_maintenance_begin(void)
{
    sensor_inventory_veto_begin();
    taskENTER_CRITICAL(&s_maint_mux);
    maint_gate_result_t r = maint_gate_request(&s_maint_gate);
    taskEXIT_CRITICAL(&s_maint_mux);
    /* Only maintenance workers call this (never the esp-mqtt task), and they
     * hold no charger lock: waiting here cannot block a mutation's release. */
    const int64_t deadline = esp_timer_get_time() + (int64_t)APP_CHARGER_DRAIN_MS * 1000;
    while (r == MAINT_GATE_WAIT) {
        if (esp_timer_get_time() >= deadline) {
            taskENTER_CRITICAL(&s_maint_mux);
            r = maint_gate_poll(&s_maint_gate);   /* last look before giving up */
            if (r != MAINT_GATE_GRANTED) maint_gate_abandon(&s_maint_gate);
            taskEXIT_CRITICAL(&s_maint_mux);
            if (r != MAINT_GATE_GRANTED) {
                ESP_LOGW(APP_TAG, "maintenance refused: a charger mutation is still running after %d ms",
                         APP_CHARGER_DRAIN_MS);
                r = MAINT_GATE_BUSY;
            }
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
        taskENTER_CRITICAL(&s_maint_mux);
        r = maint_gate_poll(&s_maint_gate);
        taskEXIT_CRITICAL(&s_maint_mux);
    }
    const bool acquired = r == MAINT_GATE_GRANTED;
    if (!acquired) sensor_inventory_veto_end();
    return acquired;
}

static void app_maintenance_end(void)
{
    taskENTER_CRITICAL(&s_maint_mux);
    maint_gate_end(&s_maint_gate);
    taskEXIT_CRITICAL(&s_maint_mux);
    sensor_inventory_veto_end();
}

/* Registered with sync_runner as the all-reboot maintenance veto. This is the
 * same interlock used by OTA, script exec/update, and AMBIT flash: the narrower
 * OTA admission flag cannot protect sensor-board firmware writes. A pending
 * request counts as active, so automatic charger actions hold for it too. */
static bool app_maintenance_active(void)
{
    taskENTER_CRITICAL(&s_maint_mux);
    bool active = maint_gate_active(&s_maint_gate);
    taskEXIT_CRITICAL(&s_maint_mux);
    return active;
}

/* Charger mutation admission (mp2731_set_mutation_gate): never blocks. */
static bool app_charger_mutation_begin(void)
{
    taskENTER_CRITICAL(&s_maint_mux);
    const bool ok = maint_gate_mutation_begin(&s_maint_gate);
    taskEXIT_CRITICAL(&s_maint_mux);
    return ok;
}

static void app_charger_mutation_end(void)
{
    taskENTER_CRITICAL(&s_maint_mux);
    maint_gate_mutation_end(&s_maint_gate);
    taskEXIT_CRITICAL(&s_maint_mux);
}

/* Adopting a charger quarantine found at boot (mp2731_set_quarantine_adopt):
 * refused only while maintenance RUNS, never because a request is pending. */
static bool app_charger_quarantine_adopt(void)
{
    taskENTER_CRITICAL(&s_maint_mux);
    const bool ok = maint_gate_mutation_adopt(&s_maint_gate);
    taskEXIT_CRITICAL(&s_maint_mux);
    return ok;
}

/* Boot hold (HAR-310, Codex re-review of PR #112). Until the MP2731 has been
 * reconciled from its registers (mp2731_init reads REG09/REG0B and rebuilds a
 * quarantine for a BG_EN / USB_DET_EN left set across an ESP-only reboot),
 * the charger state is UNKNOWN, and maintenance must not be granted over it.
 * Several maintenance paths are configured before the I2C bus comes up (OTA,
 * AMBIT OTA, script update, command router), so rather than rely on none of
 * them running early, one charger admission is held from just after NVS
 * until the reconciliation is done: a request meanwhile waits (bounded by
 * APP_CHARGER_DRAIN_MS) like any in-flight charger mutation. Released on
 * every path past that point (idempotent). */
static bool s_charger_boot_hold;

static void app_charger_boot_hold_begin(void)
{
    s_charger_boot_hold = app_charger_mutation_begin();
}

static void app_charger_boot_hold_end(void)
{
    if (!s_charger_boot_hold) return;
    s_charger_boot_hold = false;
    app_charger_mutation_end();
}

/* Refcounted MQTT suspend/resume for the maintenance workers (belt-and-suspenders
 * to the maintenance lock above). Raw mqtt_client_stop/start are idempotent but
 * NOT refcounted — this wrapper restarts MQTT only when the LAST holder resumes,
 * so an overlapping suspend window can never let one resume reopen MQTT (and its
 * TLS heap) inside another's quiesced download. Mirrors app_workload_suspend/
 * resume. (Wi-Fi lifecycle events still call mqtt_client_stop/start directly; both
 * are guarded by the client's own started-flag, so mixing is safe.) */
static portMUX_TYPE s_comms_mux    = portMUX_INITIALIZER_UNLOCKED;
static int          s_comms_susp_n = 0;

static void app_comms_suspend(void)
{
    taskENTER_CRITICAL(&s_comms_mux);
    bool first = (s_comms_susp_n++ == 0);
    taskEXIT_CRITICAL(&s_comms_mux);
    if (first) mqtt_client_stop();
}

static void app_comms_resume(void)
{
    taskENTER_CRITICAL(&s_comms_mux);
    bool last = (s_comms_susp_n > 0 && --s_comms_susp_n == 0);
    taskEXIT_CRITICAL(&s_comms_mux);
    if (last) mqtt_client_start();
}

/* ── Shared maintenance worker (fix #3) ───────────────────────────────────
 * The three update workers (self-OTA, AMBIT OTA/flash/probe/versions, schedule
 * update) used to each spawn their own task ON DEMAND with a ~10 KB stack.
 * On the field's fragmented, no-PSRAM heap (largest free block seen pegged at
 * ~3.3 KB) that lazy xTaskCreate returned ESP_ERR_NO_MEM, so the very commands
 * meant to RECOVER a degraded unit (push a new schedule, reflash a mismatched
 * AMBIT) could not even launch — observed 2026-07-20 as "script_update(url) …
 * dispatch failed: ESP_ERR_NO_MEM". The maintenance lock already makes the three
 * mutually exclusive, so ONE resident worker suffices. Created here while the
 * heap is still clean (before the schedule runner starts), its stack can never fail to allocate;
 * dispatch is now just a small (~few-hundred-byte) job enqueue that fits even a
 * fragmented heap. Net resident cost is one stack (~10 KB) — replacing the old
 * resident 8 KB OTA task plus two on-demand 10 KB stacks. */
#define MAINT_WORKER_STACK 10240   /* max of the three old stacks (OTA 8K, ambit/script 10K) */
#define MAINT_WORKER_PRIO  4       /* same as the three old workers; below sched_runner(10) */
#define MAINT_WORKER_QLEN  4       /* a couple of ops may queue behind a long URL update */

typedef struct {
    void (*run)(void *arg);   /* the component's op handler; must free(arg) */
    void  *arg;               /* heap-owned request copy */
    int64_t queued_us;
    bool behind_refresh;
} maint_job_t;

static QueueHandle_t s_maint_q;
static TaskHandle_t s_maint_task;

/* Submit hook handed to every update worker's config. Enqueues a job for the
 * shared worker; returns false if the queue is full (op is then reported dropped
 * by the caller). The worker — not this call — runs run(arg) and frees arg. */
static bool app_maint_submit(void (*run)(void *arg), void *arg)
{
    if (s_maint_q == NULL || run == NULL) return false;
    maint_job_t job = { .run = run, .arg = arg, .queued_us = esp_timer_get_time(),
        .behind_refresh = sensor_inventory_refresh_owned() && uxQueueMessagesWaiting(s_maint_q) == 0 };
    if (xQueueSend(s_maint_q, &job, 0) != pdTRUE) return false;
    if (s_maint_task) xTaskNotifyGive(s_maint_task);
    return true;
}

/* A service Wi-Fi trial occupies this same resident worker. Queuing an update
 * behind it would execute after the trial, instead of preserving the existing
 * busy/drop/retry semantics at arrival. Filter every legacy producer here;
 * service jobs use the raw submit above. No component payload/schema changes. */
#include "service_admission.h"

static uint32_t app_maint_stack_margin(void)
{
    return s_maint_task ? uxTaskGetStackHighWaterMark(s_maint_task) * sizeof(StackType_t) : 0;
}

static bool app_service_boot_ready(void);
static void app_sensors_wake(void)
{
    /* Notification counts latch across the check/wait boundary, coalesce
     * bursts, and consume no slots in the four-job maintenance queue. */
    if (s_maint_task) xTaskNotifyGive(s_maint_task);
}
static void app_maint_worker(void *arg)
{
    (void)arg;
    s_maint_task = xTaskGetCurrentTaskHandle();
    ota_update_run_boot_confirm();
    for (;;) {
        uint32_t wait = app_service_boot_ready() ? sensor_inventory_wait_ms() : UINT32_MAX;
        TickType_t ticks = wait == UINT32_MAX ? portMAX_DELAY : pdMS_TO_TICKS(wait);
        if (wait && ticks == 0) ticks = 1;
        maint_job_t job;
        if (xQueueReceive(s_maint_q, &job, 0) == pdTRUE) {
            if (job.behind_refresh) {
                int64_t delay = esp_timer_get_time() - job.queued_us;
                sensor_inventory_note_job_wait(delay > UINT32_MAX ? UINT32_MAX : (uint32_t)delay);
            }
            job.run(job.arg);
        } else if (ulTaskNotifyTake(pdTRUE, ticks)) {
            if (sensor_inventory_busy()) sensor_inventory_tick();
        } else if (app_service_boot_ready()) sensor_inventory_tick();
    }
}

/* Boot-complete latch: Wi-Fi connects asynchronously, so an IP can land while
 * app_main is still initializing — and starting the MQTT TLS handshake (plus,
 * 10 s later, the backlog drain) at that moment starved the rest of the boot;
 * the console REPL sometimes never came up. on_got_ip therefore PARKS the MQTT
 * start until app_open_boot_gate() runs at the end of the startup sequence
 * (CLI, AMBIT firmware sync, the schedule runner). Mux-guarded: on_got_ip
 * runs on the esp_event task, concurrent with app_main. */
static portMUX_TYPE s_boot_mux      = portMUX_INITIALIZER_UNLOCKED;
static bool         s_boot_complete = false;
static bool         s_mqtt_deferred = false;

static bool app_service_boot_ready(void)
{
    taskENTER_CRITICAL(&s_boot_mux);
    bool ready = s_boot_complete;
    taskEXIT_CRITICAL(&s_boot_mux);
    return ready;
}

/* MQTT reconnects can land while the publisher is sleeping on its 30 s safety
 * fallback. Wake it immediately; sync_runner_notify() is a no-op before start. */
static void app_on_mqtt_connect(void *ctx)
{
    (void)ctx;
    sync_runner_notify();
}

/* Open the boot gate: deferred MQTT + the upload drain may start. MUST run on
 * EVERY app_main exit path that is reachable after the Wi-Fi connect kick-off —
 * an early `return` that skips it parks MQTT forever (on_got_ip defers while
 * the latch is closed) and the device never phones home. Idempotent. */
static void app_open_boot_gate(void)
{
    taskENTER_CRITICAL(&s_boot_mux);
    s_boot_complete = true;
    bool start_mqtt = s_mqtt_deferred;
    s_mqtt_deferred = false;
    taskEXIT_CRITICAL(&s_boot_mux);
    /* Skip the parked start if Wi-Fi dropped while boot was finishing — the
     * next GOT_IP starts MQTT directly now that the latch is open. */
    if (start_mqtt && wifi_manager_is_connected()) {
        ESP_LOGI(APP_TAG, "boot complete — starting deferred MQTT");
        mqtt_client_start();
    }
    sync_runner_boot_complete();
    usb_service_boot_ready();
    app_sensors_wake();
}

static esp_err_t app_init_i2c_and_sensors(void)
{
    esp_err_t err = i2c_bus_init(&s_i2c_bus_cfg);
    if (err != ESP_OK) {
        /* No RTC reachable: the clock is whatever survived the reset, a guess.
         * The guard still applies the floor and latches it before SNTP. */
        bool adopted = false;
        time_t floor = 0;
        (void)clock_trust_boot_guard(true, &adopted, &floor);
        return err;
    }
    ESP_LOGI(APP_TAG, "I2C bus initialized");

    err = pcf2131tfy_rtc_init();
    if (err != ESP_OK) {
        ESP_LOGE(APP_TAG, "RTC init failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(APP_TAG, "RTC initialized");
    }

    /* The provisioning NVS image embeds its build time (`flash_time`, see
     * tools/build_nvs_image.py). Used below as a clock bootstrap: applied only
     * when the clock is invalid or BEHIND it, so a correct RTC is never moved
     * (a running clock always reads ahead of the image build time). Accuracy =
     * the build→boot delay — minutes at worst in the normal flash workflow. */
    uint32_t flash_time = 0;
    if (device_config_get_flash_time(&flash_time) != ESP_OK) {
        flash_time = 0;
    }

    bool start_rtc_periodic_sync = false;
    bool rtc_trust_mismatch = false;
    /* The boot clock is a guess: no RTC, an invalid calendar, or flash_time
     * filled in. It stays suspect, across restarts, until SNTP confirms it. */
    bool boot_clock_guessed = true;
    /* Fallback epoch for the RTC. Written only after clock_trust has durably
     * latched "unverified": a reset in between would otherwise leave a guess
     * in the RTC that the next boot reads as a valid calendar. */
    time_t rtc_fallback_epoch = 0;
    if (pcf2131tfy_rtc_is_ready()) {
        bool osf_stopped = false;
        esp_err_t osf_err = pcf2131tfy_rtc_get_oscillator_stopped(&osf_stopped);
        /* Push the RTC into the ESP-IDF system clock so gettimeofday / time(NULL)
         * return real UTC (every measurement startTicks + MQTT timestamp depends
         * on this). A never-set RTC reports its time as invalid (OSF) and is
         * skipped. */
        bool clock_ok = (pcf2131tfy_rtc_sync_system_clock() == ESP_OK);
        boot_clock_guessed = !clock_ok;
        /* OSF=true should make the read invalid; OSF=false should make a
         * well-formed calendar readable. Any disagreement means the hardware
         * trust flag did not describe the calendar we actually consumed. Keep
         * that evidence sticky in STATUS even if a fallback later repairs it.
         * NOTE: this cross-check catches OTHER trust failures, not the observed
         * 2026-07-29 bench case (oscillator paused during a power cut and
         * resumed with OSF clear — reads valid, time silently behind). That
         * failure is invisible here BY CONSTRUCTION; the clock_trust high-water
         * floor below is the only defence. Do not weaken the HWM guard on the
         * assumption that OSF covers it. */
        rtc_trust_mismatch = osf_err != ESP_OK || (osf_stopped == clock_ok);
        if (rtc_trust_mismatch) {
            ESP_LOGE(APP_TAG, "RTC TRUST MISMATCH: OSF=%s read=%s (%s)",
                     osf_stopped ? "stopped" : "clear",
                     clock_ok ? "valid" : "invalid", esp_err_to_name(osf_err));
        }
        if (clock_ok) {
            ESP_LOGI(APP_TAG, "system clock synced from RTC");
        }

        if (flash_time != 0 && (!clock_ok || time(NULL) < (time_t)flash_time)) {
            /* System clock now; the RTC (which clears OSF when written, how a
             * factory-fresh RTC comes online) after the trust guard below. */
            struct timeval tv = { .tv_sec = (time_t)flash_time };
            settimeofday(&tv, NULL);
            boot_clock_guessed = true;
            rtc_fallback_epoch = (time_t)flash_time;
            ESP_LOGW(APP_TAG, "RTC %s — system clock set from flash time %lu "
                              "(accurate to the build->boot delay)",
                     clock_ok ? "behind the flash time" : "invalid",
                     (unsigned long)flash_time);
        } else if (!clock_ok) {
            ESP_LOGW(APP_TAG, "RTC time invalid/unreadable — system clock not set; "
                              "set the RTC and it will auto-sync (no reboot needed)");
        }
        start_rtc_periodic_sync = true;
    } else if (flash_time != 0 && time(NULL) < (time_t)flash_time) {
        /* No RTC at all (dev board): seed the system clock from the flash time
         * so timestamps beat 1970. Not battery-backed — resets every reboot. */
        struct timeval tv = { .tv_sec = (time_t)flash_time };
        settimeofday(&tv, NULL);
        ESP_LOGW(APP_TAG, "no RTC — system clock seeded from flash time %lu "
                          "(volatile; resets on reboot)", (unsigned long)flash_time);
    }

    /* The RTC's OSF was not reliable on the bench brownout. A durable hourly
     * high-water therefore acts as a monotonic lower bound even when the RTC
     * looks valid. If adopted, write the same floor to the RTC before enabling
     * its periodic readback; otherwise an offline unit could roll back again at
     * the first hourly RTC sync. */
    bool adopted_hwm = false;
    time_t hwm_floor = 0;
    esp_err_t trust_err = clock_trust_boot_guard(rtc_trust_mismatch || boot_clock_guessed,
                                                 &adopted_hwm, &hwm_floor);
    if (trust_err != ESP_OK) {
        ESP_LOGW(APP_TAG, "clock high-water guard unavailable: %s",
                 esp_err_to_name(trust_err));
    } else if (adopted_hwm) {
        rtc_fallback_epoch = hwm_floor;
    }
    if (rtc_fallback_epoch != 0 && pcf2131tfy_rtc_is_ready()) {
        esp_err_t fb_err = clock_trust_unverified_is_durable()
                               ? pcf2131tfy_rtc_set_epoch(rtc_fallback_epoch)
                               : ESP_ERR_INVALID_STATE;
        if (fb_err != ESP_OK) {
            /* The system clock keeps the fallback. Suppress RTC readback until
             * reboot or SNTP rather than re-introducing the stale calendar. */
            start_rtc_periodic_sync = false;
            ESP_LOGE(APP_TAG, "fallback %lld not written to the RTC (%s); "
                              "periodic RTC sync disabled",
                     (long long)rtc_fallback_epoch,
                     fb_err == ESP_ERR_INVALID_STATE ? "unverified latch not durable"
                                                     : esp_err_to_name(fb_err));
        }
    }

    if (start_rtc_periodic_sync) {
        /* Re-sync periodically: corrects drift over long uptimes and recovers the
         * clock without a reboot if the RTC is set/validated after boot. */
        pcf2131tfy_rtc_start_periodic_sync(APP_RTC_SYNC_INTERVAL_S);
    } else if (pcf2131tfy_rtc_is_ready()) {
        /* Readback stays off, but a verified SNTP or operator write starts it. */
        (void)pcf2131tfy_rtc_set_periodic_sync_period(APP_RTC_SYNC_INTERVAL_S);
    }

    /* Install the DST rule for the configured IANA timezone so the RTC-based
     * schedule runner fires jobs on LOCAL wall time. The RTC and every
     * stored timestamp stay UTC; this only affects on-device scheduling. Applied
     * before the schedule runner starts (app_init_littlefs, later in boot). */
    char tz[48];
    if (device_config_get_timezone(tz, sizeof(tz)) != ESP_OK) {
        tz[0] = '\0';
    }
    timezone_apply(tz);

    err = bme280_init(BME280_I2C_ADDR_SECONDARY);
    if (err != ESP_OK) {
        ESP_LOGE(APP_TAG, "BME280 init failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(APP_TAG, "BME280 initialized");
    }

    /* Charger re-detection never pulses under the maintenance lock (OTA /
     * AMBIT flash): docs/charger-redetect.md. Wired BEFORE mp2731_init, so
     * the quarantine rebuilt from REG09/REG0B at init (a BG_EN or USB_DET_EN
     * left set across an ESP-only reboot) is a held gate admission at once. */
    mp2731_redetect_set_veto(app_maintenance_active);
    mp2731_set_quarantine_adopt(app_charger_quarantine_adopt);
    mp2731_set_mutation_gate(app_charger_mutation_begin, app_charger_mutation_end);

    /* MP2731 charger — provides battery/input power telemetry. Absent on dev
     * boards without the charger; the read path degrades gracefully. */
    if (mp2731_init() == ESP_OK) {
        ESP_LOGI(APP_TAG, "MP2731 charger initialized");
    }

    return ESP_OK;
}

static esp_err_t app_init_sdcard(void)
{
    esp_err_t err = sdcard_init_default();
    if (err != ESP_OK) {
        ESP_LOGE(APP_TAG, "SD card init failed: %s", esp_err_to_name(err));
        return err;
    }

    err = sdcard_mount();
    if (err != ESP_OK) {
        ESP_LOGW(APP_TAG, "SD card mount failed, retrying in 500ms...");
        vTaskDelay(pdMS_TO_TICKS(500));
        err = sdcard_mount();
        if (err != ESP_OK) {
            ESP_LOGW(APP_TAG, "SD card mount retry failed: %s", esp_err_to_name(err));
            return err;
        }
    }
    ESP_LOGI(APP_TAG, "SD card mounted");
    return ESP_OK;
}

/* Hot-plug callback: fired by the sd_monitor task on every mount-state
 * transition. With the event store and the schedule both on INTERNAL flash, SD
 * loss no longer stops anything — measurement, storage, and publishing continue;
 * only the archive/log/AMBIT-firmware roles pause (each self-gates on mount
 * state). No import runs on insertion; the embedded default schedule covers a
 * blank unit and installed schedules live on internal littlefs. */
static void app_on_sd_state_change(bool mounted)
{
    if (!mounted) {
        ESP_LOGW(APP_TAG, "SD out — overflow/archive/logs paused; measurement continues on the internal store");
    }
    /* A card appearing (or leaving) changes what the keeper may do and whether
     * an SD-only backlog is readable: wake it rather than waiting a period. */
    event_log_sd_notify();
}

/* Pre-reboot power-safety hook (Item B). Every esp_restart() in the tree (OTA,
 * script_update, connectivity watchdog, CLI reboot, Wi-Fi clear) previously fired
 * with no fsync/unmount, and FATFS is not power-safe — a torn FAT/dir-entry write
 * could orphan clusters or, rarely, leave an unmountable card. Registering ONE
 * shutdown handler here (esp_register_shutdown_handler runs it before every
 * esp_restart) drains + closes the buffered SD writers and cleanly unmounts, so
 * ALL reboot paths benefit without touching each call site. Runs with the
 * scheduler still active, so the mutex/task handshakes inside are safe. */
static void app_prepare_reboot(void)
{
    /* Suspend the hot-plug monitor FIRST so its teardown can't race the final flush +
     * unmount below (audit R-9) — the drains then run monitor-free, and sdcard_unmount
     * sees no writer refs so it completes immediately. */
    sdcard_monitor_suspend();
    sd_diag_persist(true);          /* orderly reboot: snapshot unpersisted fault/refusal counts (NVS, not SD) */
    event_log_prepare_shutdown();   /* flush + fsync + close the events tail */
    sd_logger_prepare_shutdown();   /* drain the log ring + close the log file */
    (void)sdcard_unmount();         /* finalize FATFS metadata (f_mount(NULL)) */
}

/* ── Low-battery persistence guard ─────────────────────────────────────────
 * FATFS is not power-safe, and the one reset the app_prepare_reboot shutdown
 * handler can never cover is the battery dying: brownout/POR skip every handler,
 * and on a solar unit that happens on a schedule (every deep-discharge night).
 * Until now the device kept writing the event log right up to the brownout —
 * so each battery death rolled the dice on a FAT-metadata write in flight, which
 * is the leading candidate for the fleet's recurring corrupt-card bricks.
 *
 * This guard watches the MP2731 while on battery and, once the voltage sits
 * below the park floor, parks the SD CARD ONLY — flush + close the sd_logger
 * file, unmount — well before the rail can collapse. Since the event store
 * moved to internal littlefs (power-loss-safe), the schedule runner, storage,
 * and publishing all keep running to the very end: riding the battery down now
 * PRESERVES measurements instead of risking the volume that holds them. When external
 * power returns (or the battery recovers), the card is remounted and the
 * archive/log roles resume.
 *
 * Thresholds: the park floor sits below the LED low-battery warning (3500 mV)
 * but above where the pack protection / 3V3 regulator lets go; the resume level
 * needs real headroom above the floor because unloading the pack rebounds its
 * voltage ~100 mV — resuming on rebound would park/unpark in a thrash loop.
 * In practice a parked unit un-parks the next morning via input_present. */
#define PWRGUARD_POLL_MS     15000   /* MP2731 poll cadence (one verified read) */
/* Park floor 3300 mV / 3 reads, resume 3600 mV or input / 4 reads: see
 * POWER_GUARD_* in components/device_commands/include/power_policy.h.
 *
 * KNOWN LIMIT (2026-11-13): the MP2731's ADC only converts with an input present
 * (datasheet p.26), so on battery there is no fresh battery voltage to compare
 * with the floor. Every release before this one compared a stale frame (or the
 * idle charger's VBAT 0, which the guard skipped) - so this guard has most
 * likely never parked a field unit. It now refuses to act on such frames
 * instead of acting on them by accident; a real on-battery voltage source is
 * future work (docs/power-telemetry.md). */
/* The un-park path runs esp_vfs_fat_sdmmc_mount + event_log reopen — the same
 * heavy fan-out the SD monitor carries 12 KB for; 8 KB was marginal
 * there. Created once at boot while the heap is still clean. */
#define PWRGUARD_TASK_STACK  12288

static power_read_fn s_pwrguard_read;         /* MP2731 read fn, set before task start */
static volatile bool s_pwrguard_parked;       /* guard state; also vetoes self-reboots (below) */

/* The park and un-park sequences themselves (also driven by the evq_hil
 * verification build's sd_park/sd_unpark, so hardware tests exercise exactly
 * this path). */
static void app_sd_park_now(void)
{
#if CONFIG_AMBYTE_EVQ_HIL
    hil_sdl_guard_note(true);        /* H7 interlock: a quiesce spanning this park is void */
#endif
    sdcard_monitor_suspend();
    event_log_set_sd_parked(true);   /* keeper + claim: zero SD operations while parked */
    sd_logger_pause();               /* drain ring, fsync + close (resumable) */
    esp_err_t err = ESP_OK;
    for (int i = 0; i < 5; i++) {    /* TIMEOUT = in-flight FATFS op draining */
        err = sdcard_unmount();
        if (err != ESP_ERR_TIMEOUT) break;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (err != ESP_OK) {
        /* Writers are already halted, so a failed final unmount leaves an
         * idle-clean volume — log it, stay parked, don't re-arm writes. */
        ESP_LOGW(APP_TAG, "park: unmount incomplete (%s)", esp_err_to_name(err));
    }
}

static void app_sd_unpark_now(void)
{
#if CONFIG_AMBYTE_EVQ_HIL
    hil_sdl_guard_note(false);
#endif
    sd_logger_resume();
    /* Remount HERE (not via the monitor): the monitor was suspended while
     * it believed the card mounted, so an un-parked remount on its own
     * probe would look like no transition. Nothing else needs restoring —
     * the event store and the schedule runner never stopped. If the mount
     * fails (card pulled while parked), the resumed monitor's retry takes
     * over. */
    if (sdcard_mount() != ESP_OK) {
        ESP_LOGW(APP_TAG, "un-park: remount failed — SD monitor will keep retrying");
    }
    sdcard_monitor_resume();
    event_log_set_sd_parked(false);  /* wakes the keeper: resume overflow/delivery from SD */
}

static void app_power_guard_task(void *arg)
{
    (void)arg;
    /* The decision is power_policy.c (host-tested, same thresholds and streaks
     * as before). Since 2026-11-13 it parks only on FRESH evidence: a valid
     * charger frame that differs from the previous one, below the floor, on
     * battery. Anything else (stale/impossible frame, bus error, "no input" -
     * the MP2731's ADC does not run on battery, datasheet p.26) never parks,
     * and POWER_POLICY_INVALID_FAILOPEN_N such reads in a row un-park: a frozen
     * charger read must not keep the archive and the SD overflow offline. */
    power_guard_t guard;
    power_guard_init(&guard);
    int64_t last_warn_ms = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(PWRGUARD_POLL_MS));
        /* Brownout protection's exit window needs CONTINUOUS reads (a 60 s gap
         * restarts it): refresh device_commands' cached read from here too,
         * whoever else does or does not ask. */
        device_commands_power_tick();

        power_reading_t p = {0};
        const power_read_reason_t reason = power_read_reason_from_err(s_pwrguard_read(&p));
        const power_guard_action_t act =
            power_guard_step(&guard, reason, &p, app_maintenance_active());
        switch (act) {
        case POWER_GUARD_PARK:
            ESP_LOGW(APP_TAG, "battery %umV on battery power — parking the SD (FAT) "
                              "before brownout can tear it; measurement continues on "
                              "the internal store", (unsigned)p.battery_mv);
            /* Park scope shrank with the internal store: the schedule runner,
             * the event log, and publishing all keep running — littlefs on
             * internal flash is power-loss-safe, so riding the battery down now
             * PRESERVES data instead of risking it. Only the journal-less FAT
             * card needs to be out of harm's way. Monitor first so no remount/
             * teardown can race the flush + unmount below (same order as
             * app_prepare_reboot). */
            app_sd_park_now();
            s_pwrguard_parked = true;
            break;
        case POWER_GUARD_UNPARK:
            ESP_LOGW(APP_TAG, "power recovered (battery %umV, input %s) — resuming SD persistence",
                     (unsigned)p.battery_mv, p.input_present ? "present" : "absent");
            app_sd_unpark_now();
            s_pwrguard_parked = false;
            break;
        case POWER_GUARD_UNPARK_UNVERIFIED:
            ESP_LOGW(APP_TAG, "SD parked but %u charger reads in a row carry no battery "
                              "evidence (last: %s) - remounting rather than holding the "
                              "card offline on an unreadable charger",
                     (unsigned)POWER_POLICY_INVALID_FAILOPEN_N, power_read_reason_name(reason));
            app_sd_unpark_now();
            s_pwrguard_parked = false;
            break;
        case POWER_GUARD_HOLD: {
            const int64_t now = esp_timer_get_time() / 1000;
            if (reason != POWER_READ_OK && reason != POWER_READ_NO_INPUT &&
                (last_warn_ms == 0 || now - last_warn_ms >= 15 * 60 * 1000)) {
                ESP_LOGW(APP_TAG, "power guard: charger reading %s - not evidence; "
                                  "the SD stays as it is (parked=%d)",
                         power_read_reason_name(reason), s_pwrguard_parked ? 1 : 0);
                last_warn_ms = now;
            }
            break;
        }
        }
    }
}

static void app_start_power_guard(void)
{
    if (!mp2731_is_ready()) {
        /* Dev board / no charger: no battery to brown out, nothing to guard. */
        return;
    }
    s_pwrguard_read = mp2731_get_power_read_fn();
    if (xTaskCreate(app_power_guard_task, "pwr_guard", PWRGUARD_TASK_STACK,
                    NULL, 2, NULL) != pdPASS) {
        ESP_LOGW(APP_TAG, "low-battery persistence guard NOT started (task alloc failed)");
        return;
    }
    ESP_LOGI(APP_TAG, "low-battery persistence guard armed (park <%dmV, resume >=%dmV/ext)",
             (int)POWER_GUARD_PARK_MV, (int)POWER_GUARD_RESUME_MV);
}

/* Self-reboot veto handed to sync_runner (nightly maintenance + the conn/memory/
 * PUBACK watchdogs). Maintenance ops veto as before; a low-battery park now
 * vetoes too — an esp_restart on a parked unit would remount the SD at boot and
 * resume writing on a critically low battery, re-opening the exact mid-FAT-write
 * corruption window the park exists to close. Lifts when the guard un-parks. */
static bool app_self_reboot_veto(void)
{
    return app_maintenance_active() || s_pwrguard_parked;
}

/* ── Persistence health for the OTA boot-confirm gate ──────────────────────
 * Wired into ota_update_config_t.persistence_healthy — polled by the boot-confirm
 * gate after MQTT reconnects, before an image is marked valid. The store is on
 * internal flash now, so "persistence up" is unconditional on every healthy
 * unit: an image that cannot bring the internal event log up IS a regression,
 * no card-less-unit escape hatch needed. (The old "sd_card/ever_ok" NVS flag and
 * its SD-mounted arms are gone with the SD dependency; the stale NVS key is
 * simply ignored.) */
static bool app_persistence_healthy(void)
{
    bool avail = false;
    return event_log_db_stats(&avail, NULL, NULL, NULL) == ESP_OK && avail;
}

/* SD/persistence telemetry for the STATUS heartbeat (wired into
 * device_commands_config_t.sd_health). Composes the sd_card + event_log health
 * signals so silent-loss counters and free space reach the platform each cycle. */
static esp_err_t app_sd_health(bool *io_lost, uint64_t *free_bytes,
                               int64_t *skipped, int64_t *dropped, int64_t *last_acked_id)
{
    if (io_lost)    *io_lost = sdcard_io_lost();     /* SD (archive) subsystem state */
    /* free_bytes reports the INTERNAL store headroom — the number the pressure
     * watermark, reclaim and the storage-full refusal act on. The full SD-overflow
     * state (sd_state, blocked_reason, exact/floor pending split, refusals by
     * reason) is carried separately via event_log_health in the STATUS metadata. */
    if (free_bytes) { *free_bytes = 0; (void)event_log_free_bytes(free_bytes); }
    evlog_health_t h;
    if (event_log_health(&h) != ESP_OK) return ESP_FAIL;
    if (skipped)       *skipped       = h.skipped;
    if (dropped)       *dropped       = h.dropped;
    if (last_acked_id) *last_acked_id = h.last_acked_id;
    return ESP_OK;
}

static esp_err_t app_init_littlefs(void)
{
    esp_vfs_littlefs_conf_t lfs_conf = {
        .base_path = "/littlefs",
        .partition_label = "littlefs",
        .format_if_mount_failed = true,
        .grow_on_mount = true,
    };

    esp_err_t err = esp_vfs_littlefs_register(&lfs_conf);
    if (err != ESP_OK) {
        ESP_LOGE(APP_TAG, "LittleFS mount failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(APP_TAG, "LittleFS mounted");
    return ESP_OK;
}

/* Mount the internal event store: littlefs on the 9.4 MiB "storage" partition,
 * unused since the v1 layout (its `fat` subtype byte is legacy; esp_littlefs
 * finds it by LABEL with SUBTYPE_ANY, so the partition table — which cannot be
 * OTA'd — stays byte-identical for the fleet). format_if_mount_failed=true is
 * correct here, unlike on the SD: the first boot after this OTA finds stale FAT
 * bytes that were never reachable by any code path, not field data. */
static esp_err_t app_init_evstore(void)
{
    esp_vfs_littlefs_conf_t conf = {
        .base_path = EVSTORE_MOUNT,
        .partition_label = EVSTORE_PARTITION,
        .format_if_mount_failed = true,
        .grow_on_mount = true,
    };

    esp_err_t err = esp_vfs_littlefs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGE(APP_TAG, "event-store mount failed: %s", esp_err_to_name(err));
        return err;
    }
    uint64_t freeb = 0;
    (void)event_log_free_bytes(&freeb);
    ESP_LOGI(APP_TAG, "event store mounted at " EVSTORE_MOUNT " (%llu B free)",
             (unsigned long long)freeb);
    return ESP_OK;
}

/* ── SD keeper ──────────────────────────────────────────────────────────────
 * The keeper task now lives in event_log (event_log_sd_keeper_start): SD
 * overflow of UNSENT files (primary + mirror, verified before any flash copy is
 * reclaimed), bulk archive of delivered files, re-import after a rollback, and
 * the legacy /sdcard/events migration. It runs every 60 s and immediately when
 * the store crosses the pressure watermark or the 1000-store batch count, when
 * a card mounts, or when the power guard un-parks. A dead/absent/parked card
 * costs only skipped passes — measurement and publishing never wait on it. */

static void app_start_sched_runner(void)
{
    /* The runner compiles /littlefs/schedule.yaml when present and otherwise
     * runs the embedded default — so there is no "no script" dead end and no
     * SD recovery import: a fresh flash measures. */
    const esp_err_t err = sched_runner_start();
    if (err != ESP_OK) {
        ESP_LOGE(APP_TAG, "schedule runner failed to start: %s", esp_err_to_name(err));
        return;
    }

    ESP_LOGI(APP_TAG, "schedule runner started");
}

static void app_start_cli(void)
{
    const esp_err_t err = cli_start();
    if (err != ESP_OK) {
        ESP_LOGE(APP_TAG, "CLI start failed: %s", esp_err_to_name(err));
        return;
    }

    ESP_LOGI(APP_TAG, "CLI started");
}

/* ── Wi-Fi → MQTT lifecycle handlers ─────────────────────────────── */

static bool s_sntp_started;
/* SNTP waits for the RTC/clock_trust bootstrap: an early sync would race the
 * boot guard's latch read and be relabelled rtc. Both under s_boot_mux. */
static bool s_clock_bootstrapped;
static bool s_sntp_pending;

static bool s_sntp_starting;

static void app_start_sntp_once(void)
{
    /* GOT_IP (event loop) and the post-bootstrap hand-off (app_main) can both
     * call this; esp_netif_sntp_init is not reentrant. One caller claims it. */
    taskENTER_CRITICAL(&s_boot_mux);
    const bool claimed = !s_sntp_started && !s_sntp_starting;
    if (claimed) s_sntp_starting = true;
    taskEXIT_CRITICAL(&s_boot_mux);
    if (!claimed) return;

    /* Initialize only after GOT_IP: starting earlier just creates DNS/UDP churn
     * against a link that cannot answer. One pool server is enough; lwIP keeps
     * polling at CONFIG_LWIP_SNTP_UPDATE_DELAY (currently one hour), repairing
     * normal RTC drift after the first mandatory online correction. */
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    config.wait_for_sync = false;
    config.smooth_sync = false;
    esp_err_t err = esp_netif_sntp_init(&config);
    taskENTER_CRITICAL(&s_boot_mux);
    s_sntp_starting = false;
    /* INVALID_STATE: another owner initialized esp_netif_sntp first. Treat it
     * as running; repeated GOT_IP events must never restart/reset service. */
    s_sntp_started = (err == ESP_OK || err == ESP_ERR_INVALID_STATE);
    taskEXIT_CRITICAL(&s_boot_mux);
    if (err == ESP_OK) {
        ESP_LOGI(APP_TAG, "SNTP started (pool.ntp.org, immediate mode)");
    } else if (err == ESP_ERR_INVALID_STATE) {
        ESP_LOGW(APP_TAG, "SNTP already initialized");
    } else {
        ESP_LOGW(APP_TAG, "SNTP start failed: %s; retrying on next GOT_IP",
                 esp_err_to_name(err));
    }
}

static void on_got_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base; (void)id; (void)data;
    /* GOT_IP reaches every handler, including for a superseded connect
     * request's late association, which wifi_manager does not credit and is
     * about to tear down. Link services start only on the current link. */
    if (!wifi_manager_link_is_current()) {
        ESP_LOGW(APP_TAG, "IP on a superseded Wi-Fi link - not starting SNTP/MQTT");
        return;
    }
    taskENTER_CRITICAL(&s_boot_mux);
    bool clock_ready = s_clock_bootstrapped;
    if (!clock_ready) s_sntp_pending = true;
    taskEXIT_CRITICAL(&s_boot_mux);
    if (clock_ready) app_start_sntp_once();
    taskENTER_CRITICAL(&s_boot_mux);
    bool defer = !s_boot_complete;
    if (defer) {
        s_mqtt_deferred = true;
    }
    taskEXIT_CRITICAL(&s_boot_mux);
    if (defer) {
        ESP_LOGI(APP_TAG, "IP acquired — MQTT start deferred until boot completes");
        return;
    }
    ESP_LOGI(APP_TAG, "IP acquired — starting MQTT");
    mqtt_client_start();
}

static void on_wifi_disconnect(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base; (void)id;
    const wifi_event_sta_disconnected_t *disconnected = data;
    mqtt_client_note_wifi_disconnect(disconnected != NULL ? disconnected->reason : 0);
    /* A drop before boot completes cancels any parked MQTT start — the next
     * GOT_IP re-parks (or starts) it as appropriate. */
    taskENTER_CRITICAL(&s_boot_mux);
    s_mqtt_deferred = false;
    s_sntp_pending = false;
    taskEXIT_CRITICAL(&s_boot_mux);
    /* Only log + tear down if MQTT was actually running. Wi-Fi reconnect
     * attempts before we ever got an IP also fire this event, and there's
     * nothing to "stop" then — wifi_manager already logs the disconnect. */
    if (mqtt_client_is_running()) {
        ESP_LOGW(APP_TAG, "Wi-Fi disconnected — stopping MQTT");
        mqtt_client_stop();
        device_commands_on_mqtt_disconnect();
    }
}

void app_main(void)
{
#if CONFIG_AMBYTE_EVQ_HIL
    /* Verification build: the SD hold goes in before ANY other init, so no
     * record-directory writer can run ahead of the SD baseline capture. */
    HIL_TRACE("app_main_entry");
    event_log_hil_boot_init();
#endif
    /* SD-fault / refusal attribution must be live before the first SD writer
     * (sd_logger) can fail: validate/continue the RTC block now, merge the NVS
     * floor once NVS is up (sd_diag.h). */
    sd_diag_boot_early();
    /* Capture WARN/ERROR logs to the SD card (INFO/DEBUG go to the console only).
     * Verbose continuous logging concurrent with the events DB corrupted the FAT
     * on a consumer card, so the file is now low-volume + idle-quiet by design. */
    if (sd_logger_init() != ESP_OK) {
        ESP_LOGW(APP_TAG, "SD logger failed to start");
    }
    HIL_TRACE("sd_logger_init");
    /* Error-line capture (diag_log.h) chains onto sd_logger's hook installed
     * just above: esp_log -> diag -> sd_logger -> console. Installed this
     * early so boot-time errors reach the ring; it needs neither NVS nor the
     * event log (the sync_runner watchdog drains it once persistence is up). */
    diag_log_install();

    vTaskDelay(pdMS_TO_TICKS(5000));
    ESP_LOGI(APP_TAG, "app_main entered");
    ESP_LOGW(APP_TAG, "firmware build tag: %s", AMBYTE_FW_TAG);

    /* ── NVS ──────────────────────────────────────────────────────── */
    esp_err_t err = app_init_nvs();
    if (err != ESP_OK) {
        ESP_LOGE(APP_TAG, "NVS init failed: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(APP_TAG, "NVS initialized");
    app_charger_boot_hold_begin();   /* released once the charger is reconciled */
    sd_diag_boot_nvs();
    /* Boot counter + reset reason + coredump summary, read ONCE here in task
     * context and cached for every heartbeat / pong (diag.h). Read-only on the
     * coredump partition; never blocks boot. */
    diag_boot_init();
    ESP_LOGI(APP_TAG, "Free heap after NVS: %lu", (unsigned long)esp_get_free_heap_size());

    /* ── Power management (Phase 2, DFS-only) ─────────────────────────
     * Dynamic frequency scaling 80<->160 MHz so the CPU coasts at 80 MHz during
     * the long idle gaps between measurements. light_sleep stays OFF for now
     * (that step needs tickless idle + a full peripheral-bracket audit). DFS is
     * safe here: the AMBIT UART is pinned to XTAL, I2C is DFS-aware, the SPI/SD
     * driver holds its own APB lock, and measurement windows hold a
     * NO_LIGHT_SLEEP pm_lock. Requires CONFIG_PM_ENABLE; logs (and is harmless)
     * if PM is somehow disabled. */
    {
        esp_pm_config_t pm_cfg = {
            .max_freq_mhz       = AMBYTE_PM_MAX_FREQ_MHZ,
            .min_freq_mhz       = AMBYTE_PM_MIN_FREQ_MHZ,
            .light_sleep_enable = false,
        };
        esp_err_t pmerr = esp_pm_configure(&pm_cfg);
        ESP_LOGI(APP_TAG, "power mgmt: DFS %d-%d MHz, light_sleep=off (%s)",
                 AMBYTE_PM_MIN_FREQ_MHZ, AMBYTE_PM_MAX_FREQ_MHZ,
                 esp_err_to_name(pmerr));
    }

    /* ── Status LED ─────────────────────────────────────────────── */
    err = ambyte_status_init();
    if (err != ESP_OK) {
        ESP_LOGW(APP_TAG, "Status LED init failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(APP_TAG, "Status LED initialized");
    }

    /* ── Certs (NVS-backed) ──────────────────────────────────────── */
    err = certs_init();
    if (err != ESP_OK) {
        ESP_LOGW(APP_TAG, "certs_init failed: %s — TLS disabled", esp_err_to_name(err));
    }

    /* ── Runtime device config (NVS) ─────────────────────────────── */
    err = device_config_init();
    if (err != ESP_OK) {
        ESP_LOGW(APP_TAG, "device_config init failed: %s — using compile-time defaults",
                 esp_err_to_name(err));
    }

    /* ── Resolve config: NVS first, Kconfig fallback ─────────────── */
    static char mqtt_uri[256], mqtt_client_id[64], topic_root[256], device_id[64];
    if (device_config_get_mqtt_uri(mqtt_uri, sizeof(mqtt_uri)) != ESP_OK) {
        strncpy(mqtt_uri, CONFIG_AMBYTE_MQTT_URI, sizeof(mqtt_uri) - 1);
        mqtt_uri[sizeof(mqtt_uri) - 1] = '\0';
    }
    if (device_config_get_mqtt_client_id(mqtt_client_id, sizeof(mqtt_client_id)) != ESP_OK) {
        strncpy(mqtt_client_id, CONFIG_AMBYTE_MQTT_CLIENT_ID, sizeof(mqtt_client_id) - 1);
        mqtt_client_id[sizeof(mqtt_client_id) - 1] = '\0';
    }
    if (device_config_get_mqtt_topic_root(topic_root, sizeof(topic_root)) != ESP_OK) {
        strncpy(topic_root, CONFIG_AMBYTE_MQTT_TOPIC_ROOT, sizeof(topic_root) - 1);
        topic_root[sizeof(topic_root) - 1] = '\0';
    }

    /* Expand a {MAC} placeholder in the provisioned client-id / topic-root with
     * this board's Wi-Fi STA MAC, so boards sharing one .env get unique MQTT
     * identities (no AWS IoT duplicate-client-id disconnect loop). esp_read_mac
     * reads the efuse MAC directly — valid here even though Wi-Fi isn't started
     * yet (MQTT is configured before wifi_manager init). If neither value
     * contains {MAC}, this is a no-op and behaviour is unchanged.
     * NOTE: the resulting client-id/topic must be permitted by the device's AWS
     * IoT policy (which often pins them to the thing name) or the broker will
     * reject the connection. Colons match AMBYTE_DEVICE_ID style; switch the
     * format to colon-free hex here if AWS rejects them. */
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char mac_str[18];
    snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    subst_token(mqtt_client_id, sizeof(mqtt_client_id), "{MAC}", mac_str);
    subst_token(topic_root,     sizeof(topic_root),     "{MAC}", mac_str);
    cli_set_thing_name(mqtt_client_id);
    ESP_LOGI(APP_TAG, "MQTT identity: client_id=%s", mqtt_client_id);
    if (device_config_get_device_id(device_id, sizeof(device_id)) != ESP_OK) {
        strncpy(device_id, CONFIG_AMBYTE_DEVICE_ID, sizeof(device_id) - 1);
        device_id[sizeof(device_id) - 1] = '\0';
    }
    /* Expand {MAC} in device_id too — same placeholder support as client-id/
     * topic-root/device-name above, so a shared .env (AMBYTE_DEVICE_ID={MAC})
     * yields a per-board id in the payload instead of the literal token. No-op
     * when device_id has no {MAC} (e.g. a fixed AMBYTE_DEVICE_ID). */
    subst_token(device_id, sizeof(device_id), "{MAC}", mac_str);
    static char protocol_id[32], device_name[64], device_version[16],
                device_firmware[16], timezone[48];
    if (device_config_get_protocol_id(protocol_id, sizeof(protocol_id)) != ESP_OK) {
        protocol_id[0] = '\0';
    }
    if (device_config_get_device_name(device_name, sizeof(device_name)) != ESP_OK) {
        device_name[0] = '\0';
    }
    /* Expand {MAC} in device_name too — same placeholder support as client-id/
     * topic-root above, so a shared .env (AMBYTE_DEVICE_NAME=AMBYTE_{MAC}) yields
     * a per-board name in the payload instead of the literal token. No-op when
     * device_name has no {MAC} (e.g. the AmbyteOnAir default). */
    subst_token(device_name, sizeof(device_name), "{MAC}", mac_str);
    if (device_config_get_device_version(device_version, sizeof(device_version)) != ESP_OK) {
        device_version[0] = '\0';
    }
    if (device_config_get_device_firmware(device_firmware, sizeof(device_firmware)) != ESP_OK) {
        device_firmware[0] = '\0';
    }
    if (device_config_get_timezone(timezone, sizeof(timezone)) != ESP_OK) {
        timezone[0] = '\0';
    }

    /* Inbound command channel (Stage 2): full authorized topics from NVS config
     * (the AWS IoT policy grants Subscribe on cmd_topic, Publish on status_topic).
     * These are deployment-specific and independent of the telemetry topic_root —
     * they use the Thing name, not the MAC client-id. Fall back to a topic_root
     * derivation only if unprovisioned (older NVS). */
    static char command_topic[288], status_topic[288];
    if (device_config_get_command_topic(command_topic, sizeof(command_topic)) != ESP_OK) {
        snprintf(command_topic, sizeof(command_topic), "%s/cmd", topic_root);
    }
    /* One-time migration (2026-06-15): early units were provisioned with the reply
     * topic under experiment UUID a3b865d1, which the AWS IoT policy does NOT
     * authorize for publish — every command reply (pong/script_status/ota_status)
     * was rejected and dropped the device's MQTT connection. Repoint it to the
     * authorized 665b6b18 experiment with a /status leaf (policy grants
     * .../AMBYTE<MAC>/<seg>). Idempotent: fires only while the bad UUID is present.
     * Delivered via OTA, so field units self-heal without a reflash (OTA never
     * writes NVS); the corrected value is then read by the line below this boot. */
    {
        char cur_status[288];
        if (device_config_get_status_topic(cur_status, sizeof(cur_status)) == ESP_OK &&
            strstr(cur_status, "a3b865d1") != NULL) {
            esp_err_t merr = device_config_set_status_topic(
                "experiment/data_ingest/v1/665b6b18-3cfe-4d0a-85c7-3e84fa2f7834"
                "/multispeq/v1.0/AMBYTE_{MAC}/status");
            ESP_LOGW(APP_TAG,
                     "status-topic migration: a3b865d1 -> 665b6b18/.../AMBYTE_{MAC}/status (%s)",
                     esp_err_to_name(merr));
        }
    }
    if (device_config_get_status_topic(status_topic, sizeof(status_topic)) != ESP_OK) {
        snprintf(status_topic, sizeof(status_topic), "%s/status", topic_root);
    }
    /* Expand {MAC} here too — same placeholder support as client-id/topic-root,
     * so a shared .env can scope per-board command/status topics. No-op when the
     * provisioned topics use a fixed name (e.g. the Thing name). */
    subst_token(command_topic, sizeof(command_topic), "{MAC}", mac_str);
    subst_token(status_topic,  sizeof(status_topic),  "{MAC}", mac_str);

    /* ── MQTT Client ─────────────────────────────────────────────── */
    bool certs_ok = certs_are_provisioned();
    mqtt_client_config_t mqtt_cfg = {
        .broker_uri      = mqtt_uri,
        .client_id       = mqtt_client_id,
        .ca_cert_pem     = certs_ok ? certs_get_ca_cert()     : NULL,
        .device_cert_pem = certs_ok ? certs_get_device_cert() : NULL,
        .device_key_pem  = certs_ok ? certs_get_device_key()  : NULL,
        .command_topic   = command_topic,
    };
    err = mqtt_client_init(&mqtt_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(APP_TAG, "MQTT client init failed: %s — MQTT disabled", esp_err_to_name(err));
    }

    /* Route inbound commands (ping/ota_update/script_update) to the command router. */
    const esp_app_desc_t *running_app = esp_app_get_description();
    command_router_config_t cr_cfg = {
        .submit = app_maint_submit_legacy,
        .maintenance_begin = app_maintenance_begin,
        .maintenance_end = app_maintenance_end,
        .publish          = mqtt_client_get_publish_fn(),
        .status_topic     = status_topic,
        .device_id        = device_id,
        /* The COMPILED version of the running image, not the NVS
         * `firmware_ver` provisioning string: that string is written once at
         * USB flash time and never by OTA, so after any OTA it lies (the
         * fleet ponged "1"/"1.0.2" while running newer images). pong.fw is
         * what fleet_deploy targets version cohorts on — it must be true. */
        .firmware_version = running_app != NULL ? running_app->version : "",
    };
    if (command_router_init(&cr_cfg) == ESP_OK) {
        mqtt_client_get_set_received_handler_fn()(command_router_get_received_fn(), NULL);
        ESP_LOGI(APP_TAG, "command router wired (cmd topic: %s)", command_topic);
    }

    /* MQTT-triggered self-OTA (docs/ota-update-plan.md Stage 3). The worker
     * suspends MQTT during the download (the board can't hold two TLS sessions),
     * and confirms a just-applied image on the next MQTT reconnect + SD/persistence
     * health (else rolls back). Triggered by command_router's ota_update dispatch. */
    ota_update_config_t ota_cfg = {
        .publish              = mqtt_client_get_publish_fn(),
        .is_connected         = mqtt_client_get_is_connected_fn(),
        .comms_suspend        = app_comms_suspend,
        .comms_resume         = app_comms_resume,
        .workload_suspend     = app_workload_suspend,
        .workload_resume      = app_workload_resume,
        .maintenance_begin    = app_maintenance_begin,
        .maintenance_end      = app_maintenance_end,
        .submit               = app_maint_submit_legacy,
        .persistence_healthy  = app_persistence_healthy,
        .status_topic         = status_topic,
        .device_id            = device_id,
        .confirmed            = iot_jobs_kick,
    };
    if (ota_update_init(&ota_cfg) != ESP_OK) {
        ESP_LOGW(APP_TAG, "OTA worker not started");
    }

    /* openJII firmware rollouts arrive as AWS IoT Jobs. The Thing name is the
     * MQTT client id: the platform's Jobs policy only resolves when the two are
     * equal, which is how the flash GUI provisions platform-registered units.
     * Units on the shared legacy cert get their job subscriptions refused and
     * the module stays silent (iot_jobs.h). No TLS = not AWS = nothing to ask. */
    if (certs_ok) {
        iot_jobs_config_t jobs_cfg = {
            .thing_name       = mqtt_client_id,
            .family           = "ambyte",
            .running_version  = running_app != NULL ? running_app->version : "",
            .publish          = mqtt_client_get_publish_fn(),
            .add_subscription = mqtt_client_get_add_subscription_fn(),
            .connection_stats = mqtt_client_get_connection_stats_fn(),
        };
        err = iot_jobs_init(&jobs_cfg);
        if (err != ESP_OK) {
            ESP_LOGW(APP_TAG, "IoT Jobs listener not started: %s", esp_err_to_name(err));
        }
    }

    /* Host-driven AMBIT (C3) firmware update over UART. CLI-triggered
     * (`ambit_ota <ch> <url>`): downloads the C3 image to SD, suspends measurement + MQTT,
     * streams it to the sensor over the binary UART link; the AMBIT verifies and
     * reboots into its spare slot. Same quiesce hooks as the self-OTA. */
    ambit_ota_config_t ambit_ota_cfg = {
        .workload_suspend  = app_workload_suspend,
        .workload_resume   = app_workload_resume,
        .ping_cache_invalidate = uart_sensors_invalidate_ping_cache,
        .comms_suspend     = app_comms_suspend,
        .comms_resume      = app_comms_resume,
        .maintenance_begin = app_maintenance_begin,
        .maintenance_end   = app_maintenance_end,
        .submit            = app_maint_submit_legacy,
        .publish           = mqtt_client_get_publish_fn(),
        .is_connected      = mqtt_client_get_is_connected_fn(),
        .status_topic      = status_topic,
        .device_id         = device_id,
    };
    if (ambit_ota_init(&ambit_ota_cfg) != ESP_OK) {
        ESP_LOGW(APP_TAG, "AMBIT OTA worker not started");
    }
    /* Attach-time firmware gate: the schedule holds an AMBIT until this check
     * cleared (or updated) its firmware against the SD target. */
    ambit_attach_gate_set_kick(ambit_ota_request_attach_check);

    /* MQTT script_update replaces /littlefs/schedule.yaml (compiled with the
     * runner's validator, .bak kept) and restarts the schedule runner. */
    script_update_config_t script_cfg = {
        .publish          = mqtt_client_get_publish_fn(),
        .is_connected     = mqtt_client_get_is_connected_fn(),
        .status_topic     = status_topic,
        .device_id        = device_id,
        /* URL variant: stop the runner (defragment) and MQTT (free its TLS heap)
         * around the HTTPS download so the download's TLS handshake gets a clean
         * contiguous heap — same quiesce hooks as OTA. MQTT is resumed before the
         * status reply. */
        .workload_suspend  = app_workload_suspend,
        .workload_resume   = app_workload_resume,
        .comms_suspend     = app_comms_suspend,
        .comms_resume      = app_comms_resume,
        .maintenance_begin = app_maintenance_begin,
        .maintenance_end   = app_maintenance_end,
        .submit            = app_maint_submit_legacy,
    };
    if (script_update_init(&script_cfg) != ESP_OK) {
        ESP_LOGW(APP_TAG, "script_update worker not started");
    }

    /* Start the single shared maintenance worker now — the heap is still clean
     * (the schedule runner has not started), so its stack allocation cannot fail
     * like the old per-op lazy spawns did on a fragmented heap. Must run AFTER
     * the three *_init() calls above so their configs (used by the worker's
     * boot-confirm and job handlers) are stored. If it can't start, remote OTA /
     * AMBIT flash / script update are unavailable, but the device still measures
     * and publishes. */
    s_maint_q = xQueueCreate(MAINT_WORKER_QLEN, sizeof(maint_job_t));
    if (s_maint_q == NULL ||
        xTaskCreatePinnedToCore(app_maint_worker, "maint", MAINT_WORKER_STACK,
                                NULL, MAINT_WORKER_PRIO, &s_maint_task, 0) != pdPASS) {
        if (s_maint_q != NULL) { vQueueDelete(s_maint_q); s_maint_q = NULL; }
        ESP_LOGE(APP_TAG, "maintenance worker failed to start — remote OTA/flash/script disabled");
    } else {
        ESP_LOGI(APP_TAG, "maintenance worker started (shared, resident)");
    }

    /* ── Wi-Fi init + start ───────────────────────────────────────── */
    err = app_start_wifi();
    if (err != ESP_OK) {
        ESP_LOGE(APP_TAG, "Wi-Fi startup failed: %s", esp_err_to_name(err));
        app_charger_boot_hold_end();
        return;
    }
    ESP_LOGI(APP_TAG, "Free heap after WiFi: %lu", (unsigned long)esp_get_free_heap_size());

    /* ── Connect using NVS-stored credentials ─────────────────────── *
     * Provisioning is now delivered out-of-band by tools/build_nvs_image.py
     * flashing the NVS partition alongside the firmware. If the NVS hasn't
     * been pre-populated (or wifi_creds was not seeded), Wi-Fi simply fails
     * to connect and the device keeps running for CLI debugging. */
    bool provisioned = false;
    err = wifi_manager_is_provisioned(&provisioned);
    if (err != ESP_OK) {
        ESP_LOGW(APP_TAG, "Provisioning check failed: %s", esp_err_to_name(err));
    }
    if (!provisioned) {
        ambyte_status_set_rgb(20, 0, 0);  /* red = unprovisioned */
        ESP_LOGE(APP_TAG, "Device not provisioned — run tools/build_nvs_image.py and re-flash NVS");
    }

    /* ── Wi-Fi → MQTT lifecycle event handlers ────────────────────── */
    /* Registered BEFORE initiating the connect so a fast GOT_IP can't be missed:
     * on_got_ip starts MQTT, on_wifi_disconnect tears it down. The non-BT,
     * NVS-seeded provisioning path has no interactive flow these could disturb. */
    esp_event_handler_register(IP_EVENT,   IP_EVENT_STA_GOT_IP,         on_got_ip,          NULL);
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,  on_wifi_disconnect, NULL);

    /* Kick off Wi-Fi WITHOUT blocking the boot. A missing AP (reason=201,
     * NO_AP_FOUND) would otherwise stall here for the full connect timeout,
     * delaying everything below — sensors, SD, and the schedule runner, none
     * of which depend on Wi-Fi. Publishing is power-gated and drains in the
     * background once on_got_ip fires; the connect + MQTT start complete
     * asynchronously via the events registered above. */
    err = wifi_manager_connect_stored_async();
    if (err == ESP_OK) {
        ESP_LOGI(APP_TAG, "Wi-Fi connect initiated (continues in background)");
    } else {
        ESP_LOGW(APP_TAG, "Wi-Fi connect could not start: %s", esp_err_to_name(err));
    }

    /* ── I2C + Sensors ────────────────────────────────────────────── */
    err = app_init_i2c_and_sensors();
    /* The MP2731 is reconciled (or absent / the bus failed: nothing to
     * reconcile): a quarantine, if any, now holds its own admission. */
    app_charger_boot_hold_end();
    taskENTER_CRITICAL(&s_boot_mux);
    s_clock_bootstrapped = true;
    bool sntp_pending = s_sntp_pending;
    s_sntp_pending = false;
    taskEXIT_CRITICAL(&s_boot_mux);
    /* A pending start serves only a link still current and addressed (a
     * disconnect clears it); otherwise the next GOT_IP starts SNTP. */
    if (sntp_pending && wifi_manager_link_is_current() && wifi_manager_is_connected()) {
        app_start_sntp_once();
    }
    /* ── Brownout protection (power_protect.h) ──────────────────────────
     * Here, on BOTH sides of the I2C check: NVS and diag are up, the RTC and
     * clock_trust have just decided how far the clock can be trusted (the
     * brownout history needs that), and nothing that sheds has started yet:
     * AMBIT boot sync, the schedule runner and the MQTT command path (held
     * behind the boot gate) all come later. So the first action after a
     * brownout is already shed. */
    power_protect_boot();
    if (time(NULL) >= (time_t)CLOCK_TRUST_VALID_FLOOR_S) {
        /* RTC (or flash-time bootstrap) gave a real clock: error lines
         * captured from here on are UTC-stamped; earlier ones stay null. */
        diag_log_note_clock_valid(esp_timer_get_time());
    }
    if (err != ESP_OK) {
        ESP_LOGE(APP_TAG, "I2C startup failed: %s", esp_err_to_name(err));
        /* Aborting boot, but Wi-Fi is already connecting: open the gate so the
         * broken unit can still phone home over MQTT for remote diagnosis. */
        app_open_boot_gate();
        return;
    }

    /* ── UART Sensors (4 channels, Option D) ────────────────────── */
    bool uart_available = false;
    err = uart_sensors_init();
    if (err == ESP_OK) {
        uart_available = true;
        ESP_LOGI(APP_TAG, "UART sensors initialized");
        /* Auto-ping each channel at boot (up to 2 s per channel) */
        for (uint8_t ch = 0; ch < UART_SENSOR_NUM_CHANNELS; ch++) {
            bool conn = false;
            uart_sensors_get_ping_fn()(ch, &conn);
            ESP_LOGI(APP_TAG, "  AMBIT%u: %s", ch + 1,
                     conn ? "connected" : "disconnected");
        }
    } else {
        ESP_LOGW(APP_TAG, "UART sensors init failed: %s", esp_err_to_name(err));
    }
    ESP_LOGI(APP_TAG, "Free heap after UART: %lu", (unsigned long)esp_get_free_heap_size());

    /* ── SD Card ──────────────────────────────────────────────────── */
    bool sd_available = false;
    err = app_init_sdcard();
    HIL_TRACE("sd_mount");
    if (err == ESP_OK) {
        sd_available = true;
    } else {
        ESP_LOGW(APP_TAG, "SD card unavailable — archive/log roles offline; "
                          "measurement + publishing unaffected (internal store)");
    }

    /* ── LittleFS (script home) ───────────────────────────────────── */
    bool lfs_available = false;
    err = app_init_littlefs();
    if (err == ESP_OK) {
        lfs_available = true;
    } else {
        ESP_LOGE(APP_TAG, "LittleFS unavailable — schedule/script home missing");
    }

    /* ── Persistence (append-only event log on the INTERNAL store) ──
     * No SD/littlefs gating: the store partition is soldered down. If the mount
     * or the open fails, that is a real fault worth failing loudly, not a
     * missing-card condition to degrade around. */
    const bool telemetry_ids_available = event_log_init_ids() == ESP_OK;
    bool persistence_available = false;
    err = app_init_evstore();
    if (err == ESP_OK) {
        err = event_log_init();
        HIL_TRACE("event_log_init");
        if (err == ESP_OK) {
            persistence_available = true;
            ESP_LOGI(APP_TAG, "Persistence layer ready (internal store)");
        } else {
            ESP_LOGW(APP_TAG, "Persistence init failed: %s", esp_err_to_name(err));
        }
    }
    ESP_LOGI(APP_TAG, "Free heap after persistence: %lu", (unsigned long)esp_get_free_heap_size());

    /* ── SD hot-plug monitor ──────────────────────────────────────────
     * Start UNCONDITIONALLY, even if the boot mount failed. The monitor is the only
     * path that remounts a card absent/failed at boot, so gating it on boot-mount
     * success would permanently disable SD for the whole session on a transient
     * boot-time fault (audit D3). Harmless when no card is present (it just polls).
     * The static-stack task (audit D4) cannot fail to start on a fragmented heap. */
    {
        esp_err_t mon_err = sdcard_start_monitor(2000, app_on_sd_state_change);
        if (mon_err != ESP_OK) {
            ESP_LOGW(APP_TAG, "SD monitor failed to start: %s", esp_err_to_name(mon_err));
        }
    }

    /* ── SD keeper (legacy-backlog migration + bulk archive) ──────────
     * Started only when persistence is up — both of its jobs write into or read
     * out of the internal store. Missing-task fallback: nothing breaks, the
     * store just retains synced files until eviction bounds them. */
    if (persistence_available) {
        if (event_log_sd_keeper_start() != ESP_OK) {
            ESP_LOGW(APP_TAG, "SD keeper not started (task alloc failed) — "
                              "no SD overflow/archive/migration this session");
        }
        HIL_TRACE("keeper_start");
    }

    /* ── Pre-reboot SD power-safety hook (Item B) ─────────────────────
     * Registered unconditionally so a card the monitor mounts LATER still gets a
     * clean unmount on the next reboot. esp_register_shutdown_handler invokes it
     * before every esp_restart(); the drain/unmount are no-ops when nothing is
     * mounted, so it is safe even if the boot mount failed. */
    if (esp_register_shutdown_handler(app_prepare_reboot) != ESP_OK) {
        ESP_LOGW(APP_TAG, "could not register SD pre-reboot flush handler");
    }

    /* ── Low-battery persistence guard ─────────────────────────────────
     * The shutdown handler above covers every esp_restart(); this covers the one
     * reset it can't — the battery dying under the FAT. Started here (after the
     * monitor + shutdown hook, before the heap fills) so its 12 KB stack and the
     * park/unpark machinery are guaranteed to exist on every battery unit. */
    app_start_power_guard();

    /* ── Hardware inventory ───────────────────────────────────────── */
    ESP_LOGI(APP_TAG, "BOOT: BME280=%s RTC=%s SD=%s LFS=%s DB=%s UART=%s",
             bme280_is_ready() ? "OK" : "ABSENT",
             pcf2131tfy_rtc_is_ready() ? "OK" : "ABSENT",
             sd_available ? "OK" : "ABSENT",
             lfs_available ? "OK" : "ABSENT",
             persistence_available ? "OK" : "ABSENT",
             uart_available ? "OK" : "ABSENT");

    /* ── Compose device_commands (DDD composition root) ───────────── */
    device_commands_config_t cmd_cfg = {
        .read_env               = bme280_get_sensor_read_fn(),
        .read_clock             = pcf2131tfy_rtc_get_clock_read_fn(),
        .set_clock              = app_operator_set_clock,
        .read_rtc_power         = app_read_rtc_power,
        .read_power             = mp2731_is_ready() ? mp2731_get_power_read_fn() : NULL,
        .render_charger_diagnostics = mp2731_is_ready() ? mp2731_render_diagnostics : NULL,
        .ack_charger_diagnostics = mp2731_ack_diagnostics,
        .get_vin_limit          = mp2731_is_ready() ? mp2731_get_vin_limit : NULL,
        .set_vin_limit          = mp2731_is_ready() ? mp2731_set_vin_limit : NULL,
        .get_iin_limit          = mp2731_is_ready() ? mp2731_get_iin_limit : NULL,
        .set_iin_limit          = mp2731_is_ready() ? mp2731_set_iin_limit : NULL,
        .get_aico               = mp2731_is_ready() ? mp2731_get_aico : NULL,
        .set_aico               = mp2731_is_ready() ? mp2731_set_aico : NULL,
        .reset_aico             = mp2731_is_ready() ? mp2731_reset_aico : NULL,
        .charger_redetect       = mp2731_is_ready() ? mp2731_charger_redetect : NULL,
        .charger_redetect_auto  = mp2731_is_ready() ? mp2731_redetect_auto : NULL,
        .set_status             = ambyte_status_get_set_fn(),
        /* The SD monitor can mount a card that was absent at boot, so keep both
         * probes wired for the whole session. They fail closed while unmounted. */
        .sd_ready               = sdcard_is_mounted,
        .read_script_identity   = script_update_get_identity,
        .announcement_store    = ambit_announcement_nvs_port(),
        .next_id            = telemetry_ids_available ? event_log_get_next_id_fn()            : NULL,
        .store_event        = persistence_available ? event_log_get_store_event_fn()        : NULL,
        .claim_next_event   = persistence_available ? event_log_get_claim_next_event_fn()   : NULL,
        .mark_event_synced  = persistence_available ? event_log_get_mark_event_synced_fn()  : NULL,
        .mark_event_pending = persistence_available ? event_log_get_mark_event_pending_fn() : NULL,
        .quarantine_event   = persistence_available ? event_log_get_quarantine_fn()         : NULL,
        .db_stats           = persistence_available ? event_log_get_db_stats_fn()           : NULL,
        .sd_health          = persistence_available ? app_sd_health                         : NULL,
        .sdlog_render       = sd_logger_render_json,
        .publish                = mqtt_client_get_publish_fn(),
        .message_is_connected   = mqtt_client_get_is_connected_fn(),
        .error_disconnect_count = mqtt_client_get_error_disconnect_count_fn(),
        .connection_stats       = mqtt_client_get_connection_stats_fn(),
        .set_publish_ack_handler = mqtt_client_get_set_ack_handler_fn(),
        .set_disconnect_handler = mqtt_client_get_set_disconnect_handler_fn(),
        .topic_root             = topic_root,
        .device_id              = device_id,
        .protocol_id            = protocol_id,
        .device_name            = device_name,
        .device_version         = device_version,
        .device_firmware        = device_firmware,
        .timezone               = timezone,
        .current_timezone       = timezone_current_name,
        .timezone_snapshot      = timezone_snapshot,
        .uart_query             = uart_available ? uart_sensors_get_query_fn()       : NULL,
        .uart_query_admitted    = uart_available ? uart_sensors_get_admitted_query_fn() : NULL,
        .uart_ping              = uart_available ? uart_sensors_get_ping_fn()        : NULL,
        .uart_status            = uart_available ? uart_sensors_get_status_fn()      : NULL,
        .uart_text_query        = uart_available ? uart_sensors_get_text_query_fn()  : NULL,
        .uart_stream_query      = uart_available ? uart_sensors_get_stream_query_fn(): NULL,
        .last_wd_reboot_reason  = sync_runner_get_last_wd_reboot_reason,
        .watchdog_armed         = sync_runner_watchdog_armed,
        .publish_gzip_enabled   = device_config_publish_gzip_enabled,
        .schedule_provenance    = sched_runner_provenance_port,
        .publish_refusal_stats  = mqtt_client_get_publish_refusal_stats_fn(),
        /* Replayed archive records were captured under an earlier schedule:
         * the envelope omits workbook provenance for them. */
        .provenance_suppressed  = evlog_replay_covers,
    };
    device_commands_init(&cmd_cfg);
    device_commands_sensors_start(uart_available ? uart_sensors_inspect : NULL,
        uart_available ? uart_sensors_recover : NULL, app_sensors_wake);
    if (persistence_available) {
        /* SD restore rebuilds event_log's volatile claim window. Clear the peer
         * MQTT latch/queue through a registered callback rather than coupling
         * the infrastructure component directly to device_commands. */
        event_log_set_reset_notifier(device_commands_on_persistence_reset);

        /* Operator-driven re-send from the SD archive (MQTT evlog_replay). Resumes
         * a job interrupted by a reset; inert otherwise. */
        evlog_replay_config_t rp_cfg = {
            .publish          = mqtt_client_get_publish_fn(),
            .status_topic     = status_topic,
            .device_id        = device_id,
            .firmware_version = running_app != NULL ? running_app->version : "",
            .notify_publisher = sync_runner_notify,
        };
        if (evlog_replay_init(&rp_cfg) != ESP_OK) {
            ESP_LOGW(APP_TAG, "evlog_replay init failed — archive replay unavailable this session");
        }
    }

    /* ── CLI ──────────────────────────────────────────────────────────
     * Console first: everything below (sync runner, AMBIT firmware sync, the
     * schedule runner) can take seconds to minutes, and the operator needs a
     * live prompt while it runs. Commands degrade gracefully for anything not
     * started yet. */
    const usb_service_config_t service_config = {
        .submit = app_maint_submit,
        .maintenance_begin = app_maintenance_begin, .maintenance_end = app_maintenance_end,
        .boot_ready = app_service_boot_ready, .worker_stack = app_maint_stack_margin,
        .runner_stack = sched_runner_stack_margin,
    };
    if (usb_service_init(&service_config) != ESP_OK) {
        ESP_LOGW(APP_TAG, "USB service store unavailable; inspect svc/identity and use legacy recovery");
    }
    app_start_cli();
#if CONFIG_AMBYTE_EVQ_HIL
    evq_hil_set_park_hooks(app_sd_park_now, app_sd_unpark_now);
    evq_hil_register();
    HIL_TRACE("cli");
#endif

    /* Canonical telemetry goes straight to the ingest topic, independently of
     * the FIFO's power gate and store availability. It shares only the NVS ID
     * allocator; durable telemetry below still queues normally on battery. */
    const status_heartbeat_config_t heartbeat_cfg = {
        .publish_snapshot = app_publish_telemetry,
        .mqtt_connected = mqtt_client_get_is_connected_fn(),
        .wifi_connected = wifi_manager_is_connected,
        .publish_allowed = app_heartbeat_publish_allowed,
    };
    esp_err_t heartbeat_err = status_heartbeat_start(&heartbeat_cfg);
    if (heartbeat_err != ESP_OK) {
        ESP_LOGE(APP_TAG, "status heartbeat not started: %s", esp_err_to_name(heartbeat_err));
    }

    /* ── Background MQTT sync + stored TELEMETRY heartbeat ──────────── */
    if (persistence_available) {
        uint32_t heartbeat_s = 300;                       /* default 5 min */
        (void)device_config_get_heartbeat_s(&heartbeat_s); /* NVS override */
        /* Veto = maintenance op in flight OR low-battery park (see app_self_reboot_veto). */
        sync_runner_set_maintenance_probe(app_self_reboot_veto);
        esp_err_t sr_err = sync_runner_start(heartbeat_s);
        HIL_TRACE("sync_runner_start");
        if (sr_err != ESP_OK) {
            ESP_LOGW(APP_TAG, "sync_runner_start failed: %s", esp_err_to_name(sr_err));
        } else {
            mqtt_client_get_set_connect_handler_fn()(app_on_mqtt_connect, NULL);
        }
    } else {
        ESP_LOGW(APP_TAG, "persistence unavailable — background sync, stored TELEMETRY, "
                          "nightly reboot, and connection/memory/PUBACK self-healing disabled");
    }

    /* ── Field-status LED blinker. Probes are cheap reads of cached state. ── */
    {
        static const ambyte_blinker_config_t blink_cfg = {
            .sd_mounted        = sdcard_is_mounted,
            .delivery_confirmed = device_commands_delivery_confirmed,
            .provisioned       = app_wifi_provisioned,
            .script_running    = sched_runner_is_running,
            .on_external_power = device_commands_publish_power_ok,
            .battery_mv        = device_commands_last_battery_mv,
        };
        if (ambyte_status_blinker_start(&blink_cfg) != ESP_OK) {
            ESP_LOGW(APP_TAG, "status-LED blinker not started");
        }
    }

    /* ── AMBIT firmware sync from SD ──────────────────────────────────
     * BEFORE the runner starts: the shared UART is still free (no quiesce
     * dance) and probing may hard-reset all four AMBITs — ambit_flash assumes
     * exclusive UART before the runner exists. Bricked/blank units are
     * revived via the ROM bootloader; flashing is power-gated like MQTT
     * publishing. Detect-only `ambit_check` remains available from the CLI. */
    if (sd_available && uart_available) {
        /* The boot flash holds the maintenance admission like every other
         * AMBIT flash (PR #112 round 3): refused while a charger quarantine
         * is held, and it vetoes charger pulses while it runs. The charger
         * boot hold was released after app_init_i2c_and_sensors, long before
         * this, so the flash never waits on our own hold. */
        ambit_flash_set_maintenance(app_maintenance_begin, app_maintenance_end);
        (void)ambit_flash_boot_sync();
        HIL_TRACE("ambit_boot_sync");
    }

    /* ── Start the measurement loop ───────────────────────────────── */
    app_start_sched_runner();

    /* ── Boot complete: release MQTT + the upload drain ───────────────
     * Everything is initialized and the schedule runner is up — the TLS
     * handshake and backlog drain can no longer compete with the startup
     * sequence. */
    app_open_boot_gate();

#if CONFIG_AMBYTE_BENCH_DIAG
    const esp_err_t bench_diag_err = bench_diag_start();
    if (bench_diag_err != ESP_OK) {
        ESP_LOGE(APP_TAG, "bench diagnostics unavailable: %s",
                 esp_err_to_name(bench_diag_err));
    }
#endif

    ESP_LOGI(APP_TAG, "Startup sequence complete, free heap: %lu, largest block: %u",
             (unsigned long)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}
