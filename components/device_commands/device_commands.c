#include "charger_diagnostics_port.h"
#include "device_commands.h"
#include "power_policy.h"
#include "event_log.h"
#include "sd_diag.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "ambit_protocol.h"
#include "ambit_announcement.h"
#include "clock_trust.h"
#include "diag.h"
#include "envelope_provenance.h"
#include "power_protect.h"
#include "telemetry_publish.h"
#include "payload_gzip.h"
#include "payload_v3.h"
#include "timezone.h"

/* ESP32-S3 ROM miniz: the tdefl DEFLATE compressor lives in mask ROM (see
 * esp32s3.rom.ld), so transport gzip costs no flash. ROM miniz is built with
 * MINIZ_NO_MALLOC — the *_mem_to_heap conveniences are unusable — so the
 * publish path drives tdefl_init/tdefl_compress with its own heap buffers. */
#include "miniz.h"

#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_system.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_pm.h"
#include "esp_wifi.h"
#include "wifi_manager.h"
#include "driver/ledc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define TAG "dev_cmd"

#define MQTT_TOPIC_MAX        256
#define MQTT_PAYLOAD_MAX     (128U * 1024U)   /* AWS IoT max payload */

/* Bench-gated large-publish ceiling. The default derives from the normal store
 * cap plus 4 KiB of JSON-envelope headroom, so producer/store changes cannot
 * silently make a valid record hit the publish-policy archive path. A
 * conservative field build can set
 * -DAMBYTE_PUBLISH_MAX_BYTES=16384 until chunking exists. This gate is distinct
 * from the larger store cap: lowering it archives an over-cap event to the
 * event-log quarantine sidecar, increments s_oversize_skipped, and advances the
 * FIFO instead of silently dropping data or head-of-line blocking forever. */
#ifndef AMBYTE_PUBLISH_MAX_BYTES
#define AMBYTE_PUBLISH_MAX_BYTES (EVLOG_RECORD_CAP_NORMAL + 4096U)
#define AMBYTE_PUBLISH_CAP_IS_DEFAULT 1
#else
#define AMBYTE_PUBLISH_CAP_IS_DEFAULT 0
#endif

/* The three DC_*_ENVELOPE_FMT format strings live in envelope_provenance.h
 * (with the pure provenance-part builder) so the host test renders the REAL
 * production formats — a malformed key here would otherwise pass every
 * Python-side envelope reconstruction test. */

/* Large-publish heap gate (Track 1) — see the gate in cmd_mqtt_publish_next_event.
 * An arrun envelope can now approach 64 KiB and needs an outbox copy plus a
 * transient mbedTLS write buffer. The large mallocs route to PSRAM, while the
 * internal/DMA pools still need contiguous TLS/lwIP headroom. */
#define DC_PUBLISH_HEAP_HEADROOM   2048U   /* floor slack atop the envelope copy (payload_json is freed pre-publish; TLS write ~2.4 KB) */
/* Poison-event escape: after this many CONSECUTIVE heap-defers/publish-failures
 * of the SAME event, quarantine it (archive to SD + advance the cursor) so one
 * un-publishable record can't head-of-line-block the strict FIFO forever.
 * ~30 attempts ≈ 5 min at the observed drain cadence. Field-proven necessary
 * (2026-07-09): a 5.4 KB old-schema trace deferred 2092x over 5.6 h, wedging
 * ~8300 events behind it on a unit whose largest free block never recovers. */
#define DC_PUBLISH_STUCK_MAX       30

/* Window 16 + a full disconnect flush + margin. Producers still drop the newest
 * completion on overflow: the corresponding latch is restored, so its event-log
 * slot remains unadvanced and is eventually reaped/replayed. */
#define DC_ACK_QUEUE_DEPTH         32

_Static_assert(PUBLISH_WINDOW_SLOTS > 0 && PUBLISH_WINDOW_SLOTS <= 16,
               "device-command ACK table supports at most 16 publish slots");
_Static_assert(DC_ACK_QUEUE_DEPTH >= (2U * PUBLISH_WINDOW_SLOTS),
               "ACK queue must hold a full window plus disconnect-flush headroom");
_Static_assert(AMBYTE_PUBLISH_MAX_BYTES > 0 && AMBYTE_PUBLISH_MAX_BYTES < MQTT_PAYLOAD_MAX,
               "publish cap must be non-zero and below the broker payload limit");
#if AMBYTE_PUBLISH_CAP_IS_DEFAULT
_Static_assert(EVLOG_RECORD_CAP_NORMAL < AMBYTE_PUBLISH_MAX_BYTES,
               "default publish cap must exceed the normal store cap");
#endif

static device_commands_config_t s_cfg;

static const char *current_timezone(void)
{
    return s_cfg.current_timezone ? s_cfg.current_timezone() : s_cfg.timezone;
}

static ambit_announcement_tracker_t s_ambit_announcements;
static SemaphoreHandle_t s_ambit_announcement_mutex;
static StaticSemaphore_t s_ambit_announcement_mutex_control;
/* Serialises power_state_refresh: the blinker, the sync runner, the status
 * report and (since brownout protection) the power-guard tick all refresh the
 * cached read, and two interleaved power_gate_step calls could fake the
 * changing-frame evidence that AMBIT flashing and power_protect's exit window
 * trust. Never taken on the esp-mqtt task. */
static SemaphoreHandle_t   s_power_mtx;
static StaticSemaphore_t   s_power_mtx_control;
static bool s_initialized = false;
static char s_mac_str[18]; /* "XX:XX:XX:XX:XX:XX\0" */

/* In-flight publish tracking. This spinlock protects ONLY the small RAM table:
 * no allocation, logging, MQTT call, event-log call, or other I/O may occur
 * inside it. Consequently the esp-mqtt task can resolve msg_id -> measure_id in
 * a bounded critical section even while event_log's unrelated s_mtx is held for
 * seconds by FATFS. Task context only: this path is NOT
 * ISR-safe (portENTER_CRITICAL plus xQueueSend, not the FromISR variants). */
static portMUX_TYPE s_inflight_mtx = portMUX_INITIALIZER_UNLOCKED;

/* msg_id < 0 means the slot is reserved around esp_mqtt_client_publish(). The
 * reservation is installed BEFORE the synchronous socket write begins. If a
 * sub-ms PUBACK races the publish return on the other core, the ACK callback
 * parks it under the same lock; finalization resolves the returned id and emits
 * exactly one completion. */
typedef struct {
    bool      used;
    int64_t   measure_id;
    int       msg_id;
    int64_t   since_ms;
    size_t    envelope_bytes;
} dc_inflight_slot_t;

static dc_inflight_slot_t s_inflight[PUBLISH_WINDOW_SLOTS];

/* Only sync_runner calls publish, so at most one negative-id reservation exists.
 * Keep two unmatched callbacks beside that reservation: a command/status publish
 * can be ACKed in the same API-unlock gap immediately before OUR fast PUBACK.
 * One park entry dropped the second callback and recreated the 60 s duplicate;
 * two entries distinguish the unrelated id once publish() returns ours. */
#define DC_EARLY_ACK_PARKS 2U
typedef struct {
    int       msg_id;
    esp_err_t status;
} dc_early_ack_t;
static dc_early_ack_t s_early_acks[DC_EARLY_ACK_PARKS];
static size_t         s_early_ack_count;
/* Monotonic ms of the last successful PUBACK (end-to-end publish success). The
 * connectivity watchdog uses "time since" this to detect a device that should be
 * publishing but can't, and reboot it. Seeded to boot time in init. */
static int64_t s_last_publish_ok_ms  = 0;
/* Monotonic ms of the last ACCEPTED PUBACK (reason < 0x80) for ANY publish,
 * FIFO or not (the direct telemetry heartbeat has no slot); 0 = none this boot.
 * Unlike the watchdog clock it is not seeded at boot and a refused PUBACK does
 * not count: it backs the green LED, which must mean data reached AWS (field
 * 2026-12: green on a Wi-Fi with no internet hid a three-day outage). */
static int64_t s_last_delivered_ms   = 0;
/* Three default STATUS heartbeats (5 min): one lost PUBACK does not flicker. */
#define DC_DELIVERY_CONFIRMED_MS (15LL * 60 * 1000)

typedef enum {
    DC_ACK_PUBACK = 0,
    DC_ACK_PUBLISH_ERROR,
    DC_ACK_DISCONNECT,
} dc_ack_kind_t;

/* Completion crosses from the esp-mqtt task to the sole sync-runner consumer.
 * Carry measure_id as well as msg_id: the producer resolves the volatile latch
 * under s_inflight_mtx, while ONLY the consumer is allowed to touch event_log. */
typedef struct {
    int64_t       measure_id;
    int           msg_id;
    esp_err_t     status;
    dc_ack_kind_t kind;
    bool          refused;   /* broker ACKed with an MQTT 5 reason >= 0x80: dropped server-side */
} dc_ack_completion_t;

/* Broker refusals (PUBACK reason >= 0x80, e.g. 0x87 Not authorized while a topic
 * policy is missing). The record is reverted to PENDING, exactly like a transport
 * failure, so it republishes once the broker accepts again — but re-trying every
 * drain pass would hammer a broker that is refusing everything. The drain is
 * therefore held for a growing backoff after each refusal and released by the
 * next accepted PUBACK. The store keeps filling meanwhile: at the default cadence
 * the 9.375 MiB store holds roughly 17 h of records before NEW captures are
 * refused (sd_dropped), so a long refusal outage still needs an operator. */
#define DC_REFUSAL_HOLD_MIN_MS   (60LL * 1000)
#define DC_REFUSAL_HOLD_MAX_MS   (30LL * 60 * 1000)
static int64_t  s_refusal_hold_until_ms = 0;   /* guarded by s_inflight_mtx */
static int64_t  s_refusal_hold_ms       = 0;
static uint32_t s_refusals_since_ok     = 0;
static int64_t  s_last_refused_id       = 0;

static QueueHandle_t s_ack_queue = NULL;
static StaticQueue_t s_ack_queue_control;
static dc_ack_completion_t s_ack_queue_storage[DC_ACK_QUEUE_DEPTH];
/* Producer-side overflow telemetry. Incremented under s_inflight_mtx; drained,
 * cleared, and logged only by sync_runner so esp-mqtt never pays console latency. */
static uint32_t s_ack_drops = 0;

/* Genuine per-record failure streaks for the event-log window. Only the sole
 * sync-runner task touches this table. Success for B clears B alone; A's
 * poison-record evidence survives interleaving and can quarantine only when A
 * reaches the cursor frontier. */
typedef struct {
    int64_t measure_id;
    uint8_t failures;
} dc_stuck_slot_t;
static dc_stuck_slot_t s_stuck[PUBLISH_WINDOW_SLOTS];
/* Publish-cap skips are intentionally separate from poison-record retry counts:
 * these records are valid and preserved on SD, merely unsupported by this
 * build's link-size policy. Sole sync-runner writer, so no lock is required. */
static uint32_t s_oversize_skipped = 0;
static int64_t  s_oversize_warned_id = 0;

/* Monotonic milliseconds since boot — independent of the wall clock (which jumps
 * on RTC sync), so it measures elapsed in-flight time correctly. */
static inline int64_t mono_ms(void) { return esp_timer_get_time() / 1000; }

/* All helpers with `_locked` in the name require s_inflight_mtx. */
static int inflight_find_free_locked(void)
{
    for (size_t i = 0; i < PUBLISH_WINDOW_SLOTS; i++) {
        if (!s_inflight[i].used) return (int)i;
    }
    return -1;
}

static int inflight_find_msg_locked(int msg_id)
{
    for (size_t i = 0; i < PUBLISH_WINDOW_SLOTS; i++) {
        if (s_inflight[i].used && s_inflight[i].msg_id == msg_id) return (int)i;
    }
    return -1;
}

static void inflight_clear_locked(size_t idx)
{
    memset(&s_inflight[idx], 0, sizeof s_inflight[idx]);
}

static void early_acks_clear_locked(void)
{
    memset(s_early_acks, 0, sizeof s_early_acks);
    s_early_ack_count = 0;
}

static void inflight_usage_locked(size_t *slots, size_t *bytes)
{
    size_t n = 0, b = 0;
    for (size_t i = 0; i < PUBLISH_WINDOW_SLOTS; i++) {
        if (!s_inflight[i].used) continue;
        n++;
        b += s_inflight[i].envelope_bytes;
    }
    if (slots != NULL) *slots = n;
    if (bytes != NULL) *bytes = b;
}

/* Measurement activity spans both the schedule whole-cycle bracket and each raw
 * sensor transaction. It owns the PM no-light-sleep lock and telemetry signal.
 * The narrower publish hold below covers only raw transactions, allowing MQTT
 * publishing during the rest of a measurement routine. Both are counters (not
 * bools) so nested brackets don't clear them early. Single 32-bit access is
 * atomic on the ESP32; the sync runner only reads them. */
static volatile int s_measurement_active = 0;
static volatile int s_publish_hold = 0;
/* Phase 2: held across a measurement window so the SoC can't light-sleep mid
 * AMBIT UART / I2C read. NULL if PM is disabled (begin/end then no-op). */
static esp_pm_lock_handle_t s_no_ls_lock = NULL;

static cmd_result_t make_result(esp_err_t status, const char *fmt, ...)
{
    cmd_result_t r;
    r.status = status;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r.message, sizeof(r.message), fmt, ap);
    va_end(ap);
    return r;
}

/* ── Sync-runner wake hook ───────────────────────────────────────────────
 * The sole publisher (sync_runner) registers a task-notify here so it can sleep
 * until there's work instead of polling. Fired after every stored event, after
 * a raw publish hold clears, and when a measurement burst finishes. */
static void (*s_sync_notifier)(void) = NULL;

static void device_commands_publish_hold_begin(void);
static void device_commands_publish_hold_end(void);
static void sensor_transaction_begin(void);
static void sensor_transaction_end(void);

void device_commands_set_sync_notifier(void (*fn)(void)) { s_sync_notifier = fn; }

static inline void notify_sync(void)
{
    void (*fn)(void) = s_sync_notifier;   /* single read; set once at boot */
    if (fn != NULL) fn();
}

/* Non-blocking producer shared by PUBACK/error and disconnect callbacks. Queue
 * send/receive use zero wait: socket servicing must never wait for the drain.
 * Thirty-two entries cover a full ACK window plus a concurrent full disconnect
 * flush. If a future change violates that capacity contract, drop the NEW
 * completion without ever receiving from this producer task. Its latch is then
 * restored, so the record remains unadvanced and eventually replays; this
 * fail-closed policy can duplicate data but cannot skip it. */
static bool enqueue_ack_completion(const dc_ack_completion_t *completion)
{
    if (s_ack_queue == NULL) return false;

    if (xQueueSend(s_ack_queue, completion, 0) != pdTRUE) {
        portENTER_CRITICAL(&s_inflight_mtx);
        if (s_ack_drops != UINT32_MAX) s_ack_drops++;
        portEXIT_CRITICAL(&s_inflight_mtx);
        notify_sync();  /* drain logs the drop and re-claims the unadvanced record */
        return false;
    }

    /* Enqueue happens-before the wake: a runner that returned after its PUBACK
     * poll cap will see and apply this completion before it attempts a claim. */
    notify_sync();
    return true;
}

/* Internal ack handler — called by mqtt_client on its esp-mqtt task. This
 * function deliberately does only a bounded RAM-latch lookup, a zero-wait queue
 * send, and a task notify. In particular it must never call an s_cfg event-log
 * function: those take event_log's s_mtx across potentially 5 s FATFS I/O. */
static void on_publish_ack(int msg_id, esp_err_t status, void *ctx)
{
    (void)ctx;
    dc_ack_completion_t completion = {
        .measure_id = -1,
        .msg_id     = msg_id,
        .status     = status,
        .kind       = status == ESP_OK ? DC_ACK_PUBACK : DC_ACK_PUBLISH_ERROR,
        .refused    = status == ESP_ERR_NOT_ALLOWED,
    };

    bool matched = false;
    bool parked = false;
    bool park_overflow = false;
    int matched_idx = -1;
    dc_inflight_slot_t detached = {0};
    /* A refused PUBACK still proves the broker link is alive, so it counts for the
     * no-PUBACK reboot watchdog (rebooting cannot fix a missing topic policy and
     * would loop every 2 h for the whole outage). It does NOT mark the record
     * synced — see cmd_process_pending_acks. */
    int64_t acked_at_ms = (status == ESP_OK || status == ESP_ERR_NOT_ALLOWED) ? mono_ms() : 0;
    portENTER_CRITICAL(&s_inflight_mtx);
    if (status == ESP_OK) s_last_delivered_ms = acked_at_ms;
    matched_idx = inflight_find_msg_locked(msg_id);
    if (matched_idx >= 0) {
        detached = s_inflight[matched_idx];
        completion.measure_id = detached.measure_id;
        inflight_clear_locked((size_t)matched_idx);
        if (acked_at_ms != 0) s_last_publish_ok_ms = acked_at_ms;
        matched = true;
    } else {
        /* esp_mqtt_client_publish unlocks its API mutex just before returning.
         * On the other core, a local/sub-ms broker can therefore deliver PUBACK
         * while our slot still carries the reserved msg_id=-1. There is only one
         * publisher (sync_runner), hence at most one reservation. Preserve up to
         * two distinct early ids so an unrelated raw-publish ACK cannot consume
         * the only park position ahead of ours. */
        for (size_t i = 0; i < PUBLISH_WINDOW_SLOTS; i++) {
            if (!s_inflight[i].used || s_inflight[i].msg_id >= 0) continue;
            for (size_t j = 0; j < s_early_ack_count; j++) {
                if (s_early_acks[j].msg_id == msg_id) {
                    parked = true;  /* duplicate callback; one completion suffices */
                    break;
                }
            }
            if (!parked && s_early_ack_count < DC_EARLY_ACK_PARKS) {
                s_early_acks[s_early_ack_count++] = (dc_early_ack_t) {
                    .msg_id = msg_id,
                    .status = status,
                };
                parked = true;
            } else if (!parked) {
                park_overflow = true;
            }
            break;
        }
    }
    portEXIT_CRITICAL(&s_inflight_mtx);

    if (park_overflow) {
        /* A third distinct callback in the publish() API-unlock gap is not
         * correlatable with the single reservation. Preserve the fail-closed
         * behavior (60 s reap + duplicate) but leave a field/bench breadcrumb. */
        ESP_LOGW(TAG, "early-ACK park full: dropped distinct msg_id=%d status=%s; reservation will replay",
                 msg_id, esp_err_to_name(status));
    }
    if (parked || !matched) return;
    if (!enqueue_ack_completion(&completion)) {
        /* Preserve fail-closed replay on the structurally-unexpected overflow:
         * restore the mutual-exclusion token instead of losing both latch and
         * completion. A later duplicate PUBACK or the 60-s reaper retries it. */
        portENTER_CRITICAL(&s_inflight_mtx);
        int restore_idx = !s_inflight[matched_idx].used
            ? matched_idx : inflight_find_free_locked();
        if (restore_idx >= 0) s_inflight[restore_idx] = detached;
        portEXIT_CRITICAL(&s_inflight_mtx);
    }
}

/* Adapter so the MQTT transport's disconnect callback (message_disconnect_fn)
 * can drive the same in-flight-clear as the Wi-Fi disconnect path. */
static void on_mqtt_disconnect_cb(void *ctx)
{
    (void)ctx;
    device_commands_on_mqtt_disconnect();
}

esp_err_t device_commands_init(const device_commands_config_t *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    /* The delivery transition is a three-function contract. Accept persistence
     * fully wired or fully absent, never a partial setup where a successful
     * PUBACK could accidentally fall through to mark_event_pending. */
    bool any_delivery_fn = cfg->claim_next_event != NULL ||
                           cfg->mark_event_synced != NULL ||
                           cfg->mark_event_pending != NULL;
    bool all_delivery_fns = cfg->claim_next_event != NULL &&
                            cfg->mark_event_synced != NULL &&
                            cfg->mark_event_pending != NULL;
    if (any_delivery_fn && !all_delivery_fns) {
        ESP_LOGE(TAG, "incomplete persistence delivery callbacks");
        return ESP_ERR_INVALID_ARG;
    }
    s_cfg = *cfg;
    if (s_ambit_announcement_mutex == NULL) {
        s_ambit_announcement_mutex = xSemaphoreCreateMutexStatic(
            &s_ambit_announcement_mutex_control);
        if (s_ambit_announcement_mutex == NULL) return ESP_ERR_NO_MEM;
    }
    if (s_power_mtx == NULL) {
        s_power_mtx = xSemaphoreCreateMutexStatic(&s_power_mtx_control);
        if (s_power_mtx == NULL) return ESP_ERR_NO_MEM;
    }
    ambit_announcement_init(&s_ambit_announcements, s_cfg.announcement_store);
    if (s_ack_queue == NULL) {
        s_ack_queue = xQueueCreateStatic(DC_ACK_QUEUE_DEPTH,
                                         sizeof(dc_ack_completion_t),
                                         (uint8_t *)s_ack_queue_storage,
                                         &s_ack_queue_control);
        if (s_ack_queue == NULL) return ESP_ERR_NO_MEM;
    }
    portENTER_CRITICAL(&s_inflight_mtx);
    memset(s_inflight, 0, sizeof s_inflight);
    early_acks_clear_locked();
    s_ack_drops = 0;
    portEXIT_CRITICAL(&s_inflight_mtx);
    memset(s_stuck, 0, sizeof s_stuck);
    xQueueReset(s_ack_queue);
    s_initialized = true;
    /* Start the watchdog "last success" clock at boot, so a device that boots
     * with a backlog and never connects is given the full timeout before reboot. */
    s_last_publish_ok_ms = mono_ms();

    uint8_t mac[6];
    if (esp_wifi_get_mac(WIFI_IF_STA, mac) == ESP_OK) {
        snprintf(s_mac_str, sizeof(s_mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else {
        s_mac_str[0] = '\0';
    }

    if (s_cfg.set_publish_ack_handler != NULL) {
        s_cfg.set_publish_ack_handler(on_publish_ack, NULL);
    }
    /* Revert the in-flight window on an MQTT-level disconnect too, not just a
     * Wi-Fi drop — otherwise broker/TLS loss with Wi-Fi up wedges the drain. */
    if (s_cfg.set_disconnect_handler != NULL) {
        s_cfg.set_disconnect_handler(on_mqtt_disconnect_cb, NULL);
    }

    /* PM lock for the measurement window (Phase 2). Requires CONFIG_PM_ENABLE;
     * if PM is off this returns an error and the begin/end hooks stay no-ops. */
    if (s_no_ls_lock == NULL) {
        esp_err_t lerr = esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0,
                                            "ambit_meas", &s_no_ls_lock);
        if (lerr != ESP_OK) {
            s_no_ls_lock = NULL;
            ESP_LOGW(TAG, "PM lock unavailable (%s) — measurement won't block light sleep",
                     esp_err_to_name(lerr));
        }
    }

    ESP_LOGI(TAG, "Device commands initialized");
    ESP_LOGI(TAG, "  MAC:            %s", s_mac_str[0] ? s_mac_str : "(unavail)");
    ESP_LOGI(TAG, "  topic_root:     %s", s_cfg.topic_root      ? s_cfg.topic_root      : "(null)");
    ESP_LOGI(TAG, "  device_id:      %s", s_cfg.device_id       ? s_cfg.device_id       : "(null)");
    ESP_LOGI(TAG, "  protocol_id:    %s", s_cfg.protocol_id     ? s_cfg.protocol_id     : "(null)");
    ESP_LOGI(TAG, "  device_name:    %s", s_cfg.device_name     ? s_cfg.device_name     : "(null)");
    ESP_LOGI(TAG, "  device_version: %s", s_cfg.device_version  ? s_cfg.device_version  : "(null)");
    ESP_LOGI(TAG, "  device_firm:    %s", s_cfg.device_firmware ? s_cfg.device_firmware : "(null)");
    ESP_LOGI(TAG, "  timezone:       %s", (s_cfg.timezone && s_cfg.timezone[0]) ? s_cfg.timezone : "(unset)");
    return ESP_OK;
}

esp_err_t cmd_process_pending_acks(void)
{
    if (s_ack_queue == NULL) return ESP_ERR_INVALID_STATE;

    uint32_t ack_drops;
    portENTER_CRITICAL(&s_inflight_mtx);
    ack_drops = s_ack_drops;
    s_ack_drops = 0;
    portEXIT_CRITICAL(&s_inflight_mtx);
    if (ack_drops > 0) {
        ESP_LOGE(TAG, "ack queue full: dropped %u newest completion(s); "
                      "records remain unadvanced and will replay",
                 (unsigned)ack_drops);
    }

    dc_ack_completion_t completion;
    while (xQueuePeek(s_ack_queue, &completion, 0) == pdTRUE) {
        /* Sole-consumer contract: sync_runner is the only task that calls this
         * function. Applying PENDING/SYNCED here serializes completion with the
         * next claim and with note_publish_stuck(), so a deferred failure cannot
         * race a re-claim of the same measure_id. This is the synchronization;
         * do not move event-log calls back into an MQTT callback when ticket 05
         * replaces the scalar latch with a window. */
        esp_err_t err;
        if (completion.status == ESP_OK) {
            err = s_cfg.mark_event_synced != NULL
                ? s_cfg.mark_event_synced(completion.measure_id)
                : ESP_ERR_NOT_SUPPORTED;
            if (err == ESP_OK) {
                /* An accepted PUBACK ends any refusal hold: the broker takes our
                 * records again, drain at full speed. */
                portENTER_CRITICAL(&s_inflight_mtx);
                s_refusal_hold_until_ms = 0;
                s_refusal_hold_ms = 0;
                s_refusals_since_ok = 0;
                portEXIT_CRITICAL(&s_inflight_mtx);
            }
        } else if (s_cfg.mark_event_pending != NULL) {
            err = s_cfg.mark_event_pending(completion.measure_id);
            if (err == ESP_OK && completion.refused) {
                /* Record stays PENDING (never synced, never quarantined: this is a
                 * broker policy problem, not a poison record). Back the drain off
                 * so the FIFO is not spun against a refusing broker. */
                int64_t hold;
                portENTER_CRITICAL(&s_inflight_mtx);
                s_refusal_hold_ms = s_refusal_hold_ms == 0 ? DC_REFUSAL_HOLD_MIN_MS
                                  : (s_refusal_hold_ms * 2 > DC_REFUSAL_HOLD_MAX_MS
                                         ? DC_REFUSAL_HOLD_MAX_MS : s_refusal_hold_ms * 2);
                hold = s_refusal_hold_ms;
                s_refusal_hold_until_ms = mono_ms() + hold;
                s_refusals_since_ok++;
                s_last_refused_id = completion.measure_id;
                portEXIT_CRITICAL(&s_inflight_mtx);
                ESP_LOGW(TAG, "broker REFUSED id=%lld (msg_id=%d) — kept pending, publishing held %lld s",
                         (long long)completion.measure_id, completion.msg_id, (long long)(hold / 1000));
            }
        } else {
            err = ESP_ERR_NOT_SUPPORTED;
        }

        /* Init rejects a partial persistence callback set, so NOT_SUPPORTED is
         * unreachable in the normal configured drain. Keep it terminal anyway as
         * a defensive boundary for offline/test ports and future compositions. */
        bool terminal = err == ESP_ERR_INVALID_STATE || err == ESP_ERR_NOT_SUPPORTED;
        if (err != ESP_OK && !terminal) {
            /* TIMEOUT/I/O failures are transient: leave the head in place and
             * stop so the later wake/fallback retries without claiming around an
             * unapplied completion. */
            ESP_LOGW(TAG, "deferred %s msg_id=%d id=%lld apply failed (%s) — will retry",
                     completion.status == ESP_OK ? "PUBACK" : "pending-mark",
                     completion.msg_id, (long long)completion.measure_id,
                     esp_err_to_name(err));
            return err;
        }
        if (terminal) {
            /* Persistence reset/reopen deliberately abandons its RAM window.
             * INVALID_STATE means this id is already absent/advanced/reverted;
             * NOT_SUPPORTED means the backing store is offline. Retrying either
             * forever would pin the queue head and stop all future claims. Drop
             * the stale completion; the durable cursor is the replay authority. */
            ESP_LOGW(TAG, "dropping stale deferred %s msg_id=%d id=%lld after persistence reset (%s)",
                     completion.status == ESP_OK ? "PUBACK" : "pending-mark",
                     completion.msg_id, (long long)completion.measure_id,
                     esp_err_to_name(err));
        }

        dc_ack_completion_t removed;
        if (xQueueReceive(s_ack_queue, &removed, 0) != pdTRUE) {
            /* A persistence-reset/CLI-rewind callback may have reset the queue
             * after our peek. It also cleared every correlation latch, so there
             * is no completion left to preserve and claiming may safely resume. */
            ESP_LOGW(TAG, "ack queue reset while applying id=%lld; durable cursor will replay",
                     (long long)completion.measure_id);
            return ESP_OK;
        }
        if (!terminal) {
            if (completion.status == ESP_OK) {
                esp_err_t persist_err = ESP_ERR_TIMEOUT;
                if (s_ambit_announcement_mutex != NULL &&
                    xSemaphoreTake(s_ambit_announcement_mutex,
                                   pdMS_TO_TICKS(5000)) == pdTRUE) {
                    persist_err = ambit_announcement_ack(
                        &s_ambit_announcements, completion.measure_id);
                    xSemaphoreGive(s_ambit_announcement_mutex);
                }
                if (persist_err != ESP_OK && persist_err != ESP_ERR_NOT_FOUND) {
                    /* Delivery already succeeded. Keep the event-log ACK moving;
                     * leaving NVS unchanged deliberately causes a safe duplicate
                     * announcement after reboot instead of a permanent loss. */
                    ESP_LOGW(TAG, "announcement ACK persistence failed for id=%lld: %s",
                             (long long)completion.measure_id,
                             esp_err_to_name(persist_err));
                }
            }
            ESP_LOGD(TAG, "processed deferred %s msg_id=%d id=%lld",
                     completion.kind == DC_ACK_PUBACK ? "PUBACK" :
                     (completion.kind == DC_ACK_DISCONNECT ? "disconnect" : "publish error"),
                     completion.msg_id, (long long)completion.measure_id);
        }
    }
    return ESP_OK;
}

const char *device_commands_get_mac(void)
{
    return s_mac_str;   /* "" if esp_wifi_get_mac failed at init */
}

cmd_result_t cmd_set_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_initialized || s_cfg.set_status == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "status LED not available");
    }
    esp_err_t err = s_cfg.set_status(r, g, b);
    if (err != ESP_OK) {
        return make_result(err, "set_rgb failed: %s", esp_err_to_name(err));
    }
    return make_result(ESP_OK, "RGB set to (%u, %u, %u)", r, g, b);
}

/* ── PWM output (LEDC on GPIO4) ─────────────────────────────────────────
 *
 * A single LEDC timer/channel drives GPIO4. The duty resolution is chosen per
 * call as the largest that supports the requested frequency on the 80 MHz APB
 * clock (ESP32-S3 LEDC tops out at 14-bit). */
#define PWM_GPIO          4
#define PWM_TIMER         LEDC_TIMER_0
#define PWM_CHANNEL       LEDC_CHANNEL_0
#define PWM_SPEED_MODE    LEDC_LOW_SPEED_MODE   /* S3 has no high-speed mode */
#define PWM_SRC_CLK_HZ    80000000u             /* APB clock */
#define PWM_MAX_RES_BITS  14                    /* SOC_LEDC_TIMER_BIT_WIDTH (S3) */

static bool s_pwm_configured = false;

/* Largest duty resolution (bits) whose full-scale period fits freq_hz on the
 * APB clock. Returns 0 if the frequency is too high to represent. */
static int pwm_pick_resolution(uint32_t freq_hz)
{
    int bits = 0;
    while (bits < PWM_MAX_RES_BITS &&
           (1u << (bits + 1)) <= (PWM_SRC_CLK_HZ / freq_hz)) {
        bits++;
    }
    return bits;
}

cmd_result_t cmd_pwm(float duty_pct, uint32_t freq_hz, bool enable)
{
    if (duty_pct < 0.0f || duty_pct > 100.0f) {
        return make_result(ESP_ERR_INVALID_ARG,
                           "duty must be 0..100 (got %.2f)", (double)duty_pct);
    }

    if (!enable) {
        if (s_pwm_configured) {
            ledc_stop(PWM_SPEED_MODE, PWM_CHANNEL, 0);  /* hold pin low */
        }
        return make_result(ESP_OK, "PWM disabled on GPIO%d", PWM_GPIO);
    }

    if (freq_hz == 0) {
        return make_result(ESP_ERR_INVALID_ARG, "freq must be > 0");
    }
    int bits = pwm_pick_resolution(freq_hz);
    if (bits == 0) {
        return make_result(ESP_ERR_INVALID_ARG, "freq %u Hz too high (max %u Hz)",
                           (unsigned)freq_hz, (unsigned)(PWM_SRC_CLK_HZ / 2));
    }

    ledc_timer_config_t tcfg = {
        .speed_mode      = PWM_SPEED_MODE,
        .timer_num       = PWM_TIMER,
        .duty_resolution = (ledc_timer_bit_t)bits,
        .freq_hz         = freq_hz,
        .clk_cfg         = LEDC_USE_APB_CLK,
    };
    esp_err_t err = ledc_timer_config(&tcfg);
    if (err != ESP_OK) {
        return make_result(err, "ledc_timer_config(%u Hz, %d-bit) failed: %s",
                           (unsigned)freq_hz, bits, esp_err_to_name(err));
    }

    uint32_t full = 1u << bits;
    uint32_t raw  = (uint32_t)lroundf(duty_pct / 100.0f * (float)full);
    if (raw > full) {
        raw = full;
    }

    /* Re-running channel_config each enable is idempotent and re-asserts the
     * output after a prior disable (ledc_stop). */
    ledc_channel_config_t ccfg = {
        .gpio_num   = PWM_GPIO,
        .speed_mode = PWM_SPEED_MODE,
        .channel    = PWM_CHANNEL,
        .timer_sel  = PWM_TIMER,
        .intr_type  = LEDC_INTR_DISABLE,
        .duty       = raw,
        .hpoint     = 0,
    };
    err = ledc_channel_config(&ccfg);
    if (err != ESP_OK) {
        return make_result(err, "ledc_channel_config failed: %s",
                           esp_err_to_name(err));
    }
    s_pwm_configured = true;

    return make_result(ESP_OK, "PWM GPIO%d: %.2f%% @ %u Hz (%d-bit)",
                       PWM_GPIO, (double)duty_pct, (unsigned)freq_hz, bits);
}

cmd_result_t cmd_read_rtc(time_t *out_time)
{
    if (!s_initialized || s_cfg.read_clock == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "RTC not available");
    }
    if (out_time == NULL) {
        return make_result(ESP_ERR_INVALID_ARG, "out_time is NULL");
    }
    esp_err_t err = s_cfg.read_clock(out_time);
    if (err != ESP_OK) {
        return make_result(err, "RTC read failed: %s", esp_err_to_name(err));
    }
    return make_result(ESP_OK, "RTC: %lld", (long long)*out_time);
}

/* Sanity bounds for an externally-supplied clock (MQTT set_time). Reject anything
 * outside [2024-01-01, 2100-01-01) so a garbage/stale/replayed stamp — a never-set
 * 1970 clock, a corrupt payload, an absurd future — can't wreck the RTC. We do NOT
 * gate on distance from the current time: a wrong clock is the reason to call this,
 * so a freshness check would reject legitimate corrections (the current clock can't
 * be trusted). The operator must therefore NOT send set_time as a retained message. */
#define CMD_SET_RTC_MIN_EPOCH  1704067200LL   /* 2024-01-01T00:00:00Z */
#define CMD_SET_RTC_MAX_EPOCH  4102444800LL   /* 2100-01-01T00:00:00Z */

cmd_result_t cmd_set_rtc(int64_t epoch_utc)
{
    if (!s_initialized || s_cfg.set_clock == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "RTC set not available");
    }
    if (epoch_utc < CMD_SET_RTC_MIN_EPOCH || epoch_utc >= CMD_SET_RTC_MAX_EPOCH) {
        return make_result(ESP_ERR_INVALID_ARG,
                           "epoch %lld out of range [2024,2100)", (long long)epoch_utc);
    }
    esp_err_t err = s_cfg.set_clock((time_t)epoch_utc);
    if (err != ESP_OK) {
        return make_result(err, "RTC set failed: %s", esp_err_to_name(err));
    }
    char iso[32];
    struct tm tm_utc;
    time_t t = (time_t)epoch_utc;
    gmtime_r(&t, &tm_utc);
    strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
    return make_result(ESP_OK, "%s", iso);
}

cmd_result_t cmd_read_rtc_power(uint8_t *ctrl3_now, uint8_t *ctrl3_at_boot, bool *at_boot_valid)
{
    if (!s_initialized || s_cfg.read_rtc_power == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "RTC not available");
    }
    if (ctrl3_now == NULL || ctrl3_at_boot == NULL || at_boot_valid == NULL) {
        return make_result(ESP_ERR_INVALID_ARG, "NULL output");
    }
    esp_err_t err = s_cfg.read_rtc_power(ctrl3_now, ctrl3_at_boot, at_boot_valid);
    if (err != ESP_OK) {
        return make_result(err, "RTC ctrl3 read failed: %s", esp_err_to_name(err));
    }
    return make_result(ESP_OK, "ctrl3=0x%02x", *ctrl3_now);
}

/* Per-boot accounting, independent of schedule reloads and delivery retries.
 * These describe committed observations and failed sensor command attempts;
 * a power-shed job, a busy admission and a poll timeout are not read failures. */
static portMUX_TYPE s_measurement_mux = portMUX_INITIALIZER_UNLOCKED;
static uint64_t s_measurements_stored, s_measurement_store_failures, s_sensor_command_failures;

static void measurement_count(uint64_t *counter)
{
    portENTER_CRITICAL(&s_measurement_mux);
    if (*counter < UINT64_MAX) (*counter)++;
    portEXIT_CRITICAL(&s_measurement_mux);
}

static void sensor_command_failed(const uart_sensor_response_t *response, esp_err_t result)
{
    /* NOT_ALLOWED is a late admission veto, even though its wake succeeded. */
    if (response->exchange_attempted && result != ESP_ERR_NOT_ALLOWED)
        measurement_count(&s_sensor_command_failures);
}

static esp_err_t read_env_counted(measurement_t *out)
{
    if (s_cfg.read_env == NULL) return ESP_ERR_NOT_SUPPORTED;
    const esp_err_t err = s_cfg.read_env(out);
    if (err != ESP_OK) measurement_count(&s_sensor_command_failures);
    return err;
}

cmd_result_t cmd_device_status(bool *bme_ready, bool *rtc_ready, time_t *rtc_time)
{
    bool bme_ok = false;
    bool rtc_ok = false;

    if (s_initialized && s_cfg.read_env != NULL) {
        measurement_t m;
        bme_ok = (read_env_counted(&m) == ESP_OK);
    }

    if (s_initialized && s_cfg.read_clock != NULL) {
        time_t t = 0;
        if (s_cfg.read_clock(&t) == ESP_OK) {
            rtc_ok = true;
            if (rtc_time != NULL) {
                *rtc_time = t;
            }
        }
    }

    if (bme_ready != NULL) {
        *bme_ready = bme_ok;
    }
    if (rtc_ready != NULL) {
        *rtc_ready = rtc_ok;
    }

    return make_result(ESP_OK, "BME280=%s RTC=%s",
                       bme_ok ? "ok" : "unavail",
                       rtc_ok ? "ok" : "unavail");
}

cmd_result_t cmd_read_env(float *temp, float *hum, float *pres)
{
    if (!s_initialized || s_cfg.read_env == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "env sensor not available");
    }
    measurement_t m;
    esp_err_t err = read_env_counted(&m);
    if (err != ESP_OK) {
        return make_result(err, "env read failed: %s", esp_err_to_name(err));
    }
    if (temp != NULL) *temp = m.temperature_c;
    if (hum != NULL)  *hum = m.humidity_percent;
    if (pres != NULL) *pres = m.pressure_pa;
    return make_result(ESP_OK, "T=%.2fC H=%.1f%% P=%.0fPa",
                       m.temperature_c, m.humidity_percent, m.pressure_pa);
}

cmd_result_t cmd_read_power(power_reading_t *out)
{
    if (!s_initialized || s_cfg.read_power == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "power monitor not available");
    }
    power_reading_t p;
    esp_err_t err = s_cfg.read_power(&p);
    if (err != ESP_OK) {
        return make_result(err, "power read failed: %s", esp_err_to_name(err));
    }
    if (out != NULL) *out = p;
    return make_result(ESP_OK, "Vbat=%umV Vin=%umV Vsys=%umV Iin=%umA Icc=%umA",
                       p.battery_mv, p.input_mv, p.system_mv, p.input_ma, p.charge_ma);
}

cmd_result_t cmd_get_vin_limit(power_vin_limit_t *out)
{
    if (out == NULL) return make_result(ESP_ERR_INVALID_ARG, "VIN limit: output required");
    if (!s_initialized || s_cfg.get_vin_limit == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "charger VIN limit not available");
    }
    esp_err_t err = s_cfg.get_vin_limit(out);
    if (err != ESP_OK) {
        return make_result(err, "VIN limit read failed: %s", esp_err_to_name(err));
    }
    return make_result(ESP_OK, "VIN limit=%u mV REG01=0x%02X", out->mv, out->reg01);
}

cmd_result_t cmd_set_vin_limit(uint16_t mv, power_vin_limit_t *out)
{
    if (out == NULL || !power_vin_limit_valid_mv(mv)) {
        return make_result(ESP_ERR_INVALID_ARG, "VIN limit must be 3700..15200 mV in 100 mV steps");
    }
    if (!s_initialized || s_cfg.set_vin_limit == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "charger VIN limit not available");
    }
    esp_err_t err = s_cfg.set_vin_limit(mv, out);
    if (err != ESP_OK) {
        if (err == ESP_ERR_NOT_ALLOWED) {
            return make_result(err, "maintenance_active: VIN limit not changed (OTA/AMBIT flash in progress)");
        }
        return make_result(err, "VIN limit set/readback failed: %s; query before retrying",
                           esp_err_to_name(err));
    }
    return make_result(ESP_OK, "VIN limit=%u mV REG01=0x%02X (verified)", out->mv, out->reg01);
}

/* "register limit", never "input current": with EN_ILIM the ILIM-pin resistor
 * caps the input at the lower of the two, and nothing here measures which. */
static cmd_result_t iin_limit_result(const power_iin_limit_t *l, const char *suffix)
{
    const bool en_ilim = (l->reg00 & POWER_IIN_EN_ILIM_BIT) != 0;
    const bool hiz = (l->reg00 & POWER_IIN_HIZ_BIT) != 0;
    return make_result(ESP_OK, "IIN register limit=%u mA REG00=0x%02X EN_ILIM=%d HIZ=%d%s%s",
                       l->ma, l->reg00, en_ilim, hiz, suffix,
                       en_ilim ? "; ILIM pin may cap the input lower" : "");
}

cmd_result_t cmd_get_iin_limit(power_iin_limit_t *out)
{
    if (out == NULL) return make_result(ESP_ERR_INVALID_ARG, "IIN limit: output required");
    if (!s_initialized || s_cfg.get_iin_limit == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "charger IIN limit not available");
    }
    esp_err_t err = s_cfg.get_iin_limit(out);
    if (err != ESP_OK) {
        return make_result(err, "IIN limit read failed: %s", esp_err_to_name(err));
    }
    return iin_limit_result(out, "");
}

cmd_result_t cmd_set_iin_limit(uint16_t ma, power_iin_limit_t *out)
{
    if (out == NULL || !power_iin_limit_valid_ma(ma)) {
        return make_result(ESP_ERR_INVALID_ARG, "IIN limit must be 100..3250 mA in 50 mA steps");
    }
    if (!s_initialized || s_cfg.set_iin_limit == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "charger IIN limit not available");
    }
    esp_err_t err = s_cfg.set_iin_limit(ma, out);
    if (err != ESP_OK) {
        if (err == ESP_ERR_NOT_ALLOWED) {
            return make_result(err, "maintenance_active: IIN limit not changed (OTA/AMBIT flash in progress)");
        }
        return make_result(err, "IIN limit set/readback failed: %s; query before retrying",
                           esp_err_to_name(err));
    }
    return iin_limit_result(out, " (verified)");
}

/* One line for the CLI and the MQTT `detail`. iin_dpm is the limit AICO is
 * applying now; with EN_ILIM the ILIM pin may still cap below either. */
static cmd_result_t aico_result(const power_aico_t *a, const char *what)
{
    char last[32] = "none";
    if (a->has_reset) snprintf(last, sizeof last, "uptime %llds", (long long)(a->last_reset_ms / 1000));
    if (!a->status_valid) {
        /* The switch/reset itself is verified; only the reads after it failed. */
        return make_result(ESP_OK, "AICO %s%s REG02=0x%02X; status read after it failed (query aico again) "
                           "resets=%u failed=%u last_reset=%s next_check_in=%us",
                           a->enabled ? "on" : "off", what, a->reg02, (unsigned)a->resets,
                           (unsigned)a->failed, last, (unsigned)a->next_check_in_s);
    }
    return make_result(ESP_OK, "AICO %s%s REG02=0x%02X IIN register=%u mA IIN_DPM=%u mA AICO_STAT=%d "
                       "resets=%u failed=%u last_reset=%s next_check_in=%us",
                       a->enabled ? "on" : "off", what, a->reg02, a->iin_limit_ma, a->iin_dpm_ma,
                       a->aico_stat, (unsigned)a->resets, (unsigned)a->failed,
                       last, (unsigned)a->next_check_in_s);
}

cmd_result_t cmd_get_aico(power_aico_t *out)
{
    if (out == NULL) return make_result(ESP_ERR_INVALID_ARG, "AICO: output required");
    if (!s_initialized || s_cfg.get_aico == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "charger AICO not available");
    }
    esp_err_t err = s_cfg.get_aico(out);
    if (err != ESP_OK) return make_result(err, "AICO read failed: %s", esp_err_to_name(err));
    return aico_result(out, "");
}

cmd_result_t cmd_set_aico(bool enabled, power_aico_t *out)
{
    if (out == NULL) return make_result(ESP_ERR_INVALID_ARG, "AICO: output required");
    if (!s_initialized || s_cfg.set_aico == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "charger AICO not available");
    }
    esp_err_t err = s_cfg.set_aico(enabled, out);
    if (err != ESP_OK) {
        if (err == ESP_ERR_NOT_ALLOWED) {
            return make_result(err, "maintenance_active: AICO not changed (OTA/AMBIT flash in progress)");
        }
        return make_result(err, "AICO set/readback failed: %s; query before retrying",
                           esp_err_to_name(err));
    }
    return aico_result(out, " (verified)");
}

cmd_result_t cmd_reset_aico(power_aico_t *out)
{
    if (out == NULL) return make_result(ESP_ERR_INVALID_ARG, "AICO: output required");
    if (!s_initialized || s_cfg.reset_aico == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "charger AICO not available");
    }
    esp_err_t err = s_cfg.reset_aico(out);
    if (err == ESP_ERR_NOT_ALLOWED) return make_result(err, "maintenance_active: AICO reset refused (OTA/AMBIT flash in progress)");
    if (err == ESP_ERR_TIMEOUT) return make_result(err, "AICO reset refused: charger busy (re-detect); retry later");
    if (err != ESP_OK) return make_result(err, "AICO reset failed: %s", esp_err_to_name(err));
    return aico_result(out, ", REG00 rewritten (verified)");
}

cmd_result_t cmd_charger_redetect(power_redetect_method_t method, power_redetect_report_t *out)
{
    if (out == NULL || (method != POWER_REDETECT_BG_EN && method != POWER_REDETECT_DPDM)) {
        return make_result(ESP_ERR_INVALID_ARG, "charger re-detect: method must be bg_en or dpdm");
    }
    if (!s_initialized || s_cfg.charger_redetect == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "charger re-detect not available");
    }
    const char *name = method == POWER_REDETECT_BG_EN ? "bg_en" : "dpdm";
    const esp_err_t err = s_cfg.charger_redetect(method, out);
    switch (err) {
    case ESP_OK:
        if (method == POWER_REDETECT_BG_EN) {
            return make_result(ESP_OK, "re-detect bg_en: REG09 0x%02X->0x%02X->0x%02X (1 latched, 0 verified)",
                               out->reg_before, out->reg_set, out->reg_after);
        }
        return make_result(ESP_OK, "re-detect dpdm: REG0B 0x%02X->0x%02X->0x%02X (bit5 %s%s)",
                           out->reg_before, out->reg_set, out->reg_after,
                           out->latched ? "latched" : "read back 0: self-cleared or ignored",
                           out->restored ? ", restored to 0" : "");
    case ESP_ERR_NOT_ALLOWED:
        return make_result(err, "maintenance_active: re-detect %s refused (OTA/AMBIT flash in progress)", name);
    case ESP_ERR_TIMEOUT:
        return make_result(err, "re-detect %s busy: another re-detect or charger read holds the charger", name);
    case ESP_ERR_NOT_FINISHED:
        if (out->snapshots == 0) {
            return make_result(err, "re-detect %s refused: a previous pulse left REG09 BG_EN or REG0B "
                                    "USB_DET_EN not proven back at 0; the driver retries the restore "
                                    "on every charger read", name);
        }
        return make_result(err, "re-detect %s failed: %s", name, esp_err_to_name(err));
    case ESP_ERR_INVALID_RESPONSE:
        return make_result(err, "re-detect bg_en FAILED: BG_EN=1 never latched (REG09 0x%02X->0x%02X), "
                                "so no 1->0 edge happened", out->reg_before, out->reg_set);
    case ESP_ERR_INVALID_STATE:
        if (out->snapshots == 0) return make_result(err, "re-detect %s: charger not ready", name);
        return make_result(err, "re-detect %s FAILED: bit still set at the end (REG%02X 0x%02X); "
                                "the driver retries the clear on every read", name, out->reg, out->reg_after);
    default:
        return make_result(err, "re-detect %s failed: %s", name, esp_err_to_name(err));
    }
}

cmd_result_t cmd_charger_redetect_auto(int set, power_redetect_auto_t *out)
{
    if (out == NULL || set < -1 || set > 1) {
        return make_result(ESP_ERR_INVALID_ARG, "charger re-detect auto: expected query, on or off");
    }
    if (!s_initialized || s_cfg.charger_redetect_auto == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "charger re-detect not available");
    }
    const esp_err_t err = s_cfg.charger_redetect_auto(set, out);
    if (err == ESP_ERR_INVALID_STATE) {
        return make_result(err, "auto re-detect stays off: a pulsed bit (REG09 BG_EN or REG0B "
                                "USB_DET_EN) is not yet proven back at 0");
    }
    if (err != ESP_OK) {
        return make_result(err, "auto re-detect failed: %s", esp_err_to_name(err));
    }
    return make_result(ESP_OK, "auto re-detect %s (state %s, disabled_reason %s, attempts %u, "
                               "charging %u, last %s, next in %us)",
                       out->enabled ? "ON" : "OFF", out->state, out->disabled_reason,
                       (unsigned)out->attempts, (unsigned)out->charging, out->last_outcome,
                       (unsigned)out->next_in_s);
}

/* Return current UTC milliseconds since epoch, sourced from the IDF's internal
 * clock (settimeofday'd from the RTC at boot — see components/pcf2131tfy_rtc).
 * Cheap: one syscall, no I2C transactions. */
static int64_t now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000 + (int64_t)tv.tv_usec / 1000;
}

/* ── Publish power gate ──────────────────────────────────────────────────
 * Since 2026-11-13 the publish gate NEVER closes while a charger is fitted.
 * Phase 1 drained the backlog only on external power, keyed on the MP2731's
 * VIN reading. But the charger ADC does not convert without input (datasheet
 * p.26) and its result registers are never cleared, so on battery that reading
 * was a stale frame: an all-zero one held 14:63:93:37:A3:FC's data back for
 * 9+ h, frozen charging frames kept other Uluru units publishing anyway, and
 * a stale-but-plausible frame cannot be told from a fresh one on this silicon.
 * The user's decision after Uluru ran a whole day without charging: keep
 * sending always. The cost is battery: the gate no longer saves energy at
 * night. The charger is still read every PUB_GATE_EVAL_INTERVAL_MS so the
 * heartbeat can report the power state (publish_gate_reason) and AMBIT
 * flashing can demand fresh evidence of external power (power_policy.c). */
#define PUB_GATE_EVAL_INTERVAL_MS   5000    /* re-read the charger at most this often */
#define PUB_GATE_WARN_INTERVAL_MS (15 * 60 * 1000)  /* unreadable-charger WARN rate limit */

/* AMBIT auto-flash without a charger: refused, because a real unit whose
 * charger failed its boot probe (I2C fault) also has read_power == NULL. Only a
 * dev/bench build that has no charger at all may opt in (build flag). */
#ifndef AMBYTE_FLASH_WITHOUT_CHARGER
#define AMBYTE_FLASH_WITHOUT_CHARGER 0
#endif

static power_gate_t        s_pub_gate;           /* power-state tracker, "starting" */
static bool                s_pub_gate_inited  = false;
static int64_t             s_pub_gate_eval_ms = 0;  /* last charger evaluation (0 = never) */
static int64_t             s_pub_gate_warn_ms = 0;  /* last unreadable-charger WARN */

/* Last known battery voltage, latched on every VALID charger read (the power
 * gate and status report both feed it). 0 = never read; the envelope's
 * `device_battery` field is omitted in that case. */
static uint32_t s_last_batt_mv = 0;

/* Read the charger (at most every PUB_GATE_EVAL_INTERVAL_MS) and feed the
 * power-state tracker. Never decides publishing. */
static void power_state_refresh(void)
{
    if (s_power_mtx == NULL || xSemaphoreTake(s_power_mtx, portMAX_DELAY) != pdTRUE) return;
    if (!s_pub_gate_inited) {
        power_gate_init(&s_pub_gate);
        s_pub_gate_inited = true;
    }
    /* MONOTONIC time for the cache and every age below: AMBIT attach and boot
     * sync decide on this cached state, and a wall-clock step back (SNTP/RTC)
     * must never freeze it - with the wall clock, a step back by 100 s skipped
     * every read for 100 s while the cached flash evidence stayed valid. */
    const int64_t now = mono_ms();
    if (!power_refresh_due(s_pub_gate_eval_ms, now, PUB_GATE_EVAL_INTERVAL_MS)) {
        xSemaphoreGive(s_power_mtx);
        return;
    }
    s_pub_gate_eval_ms = now != 0 ? now : 1;

    power_reading_t p = {0};
    const esp_err_t err = s_cfg.read_power(&p);
    const power_read_reason_t reason = power_read_reason_from_err(err);
    if (reason == POWER_READ_OK) {
        s_last_batt_mv = p.battery_mv;
    }
    if (power_gate_step(&s_pub_gate, reason, reason == POWER_READ_OK ? &p : NULL)) {
        ESP_LOGI(TAG, "power state: %s (reading=%s; publishing continues)",
                 power_gate_reason_name(s_pub_gate.reason), power_read_reason_name(reason));
    }
    /* Brownout protection (power_protect.h) sees every read, with the same
     * fresh-external-power evidence the AMBIT flash gate uses: its 30-min exit
     * window and its low-voltage trigger both demand changing frames. */
    power_protect_on_power_read(reason, reason == POWER_READ_OK ? &p : NULL,
                                power_gate_flash_ok(&s_pub_gate));
    if (s_pub_gate.reason == POWER_GATE_REASON_POWER_UNVERIFIED &&
        s_pub_gate.invalid_streak >= POWER_POLICY_INVALID_FAILOPEN_N &&
        (s_pub_gate_warn_ms == 0 || (now - s_pub_gate_warn_ms) >= PUB_GATE_WARN_INTERVAL_MS)) {
        ESP_LOGW(TAG, "charger unreadable: %u reads in a row without evidence (last: %s); "
                      "publishing continues, AMBIT flashing refused",
                 (unsigned)s_pub_gate.invalid_streak, power_read_reason_name(reason));
        s_pub_gate_warn_ms = now;
    }
    xSemaphoreGive(s_power_mtx);
}

bool device_commands_publish_power_ok(void)
{
    /* Always true: never hold field data back on a power reading (see above).
     * The call still refreshes the observed power state for telemetry. */
    if (s_initialized && s_cfg.read_power != NULL) {
        power_state_refresh();
        return power_publish_ok(&s_pub_gate);
    }
    return true;
}

bool device_commands_flash_power_ok(void)
{
    if (!s_initialized || s_cfg.read_power == NULL) {
        /* No charger reading = no evidence: refuse (fail-closed). A protected
         * unit refuses too, even on a build that flashes without a charger. */
        return AMBYTE_FLASH_WITHOUT_CHARGER != 0 && !power_protect_blocks_flash();
    }
    power_state_refresh();
    /* Defence in depth: each flash path also checks power protection itself
     * (with its own refusal detail), but no future caller of this gate may
     * flash an AMBIT on a unit that just browned out. */
    if (power_protect_blocks_flash()) return false;
    return power_gate_flash_ok(&s_pub_gate);
}

void device_commands_power_tick(void)
{
    if (s_initialized && s_cfg.read_power != NULL) power_state_refresh();
}

const char *device_commands_publish_gate_reason(void)
{
    if (!s_initialized || s_cfg.read_power == NULL) {
        return power_gate_reason_name(POWER_GATE_REASON_NO_CHARGER);
    }
    return power_gate_reason_name(s_pub_gate_inited ? s_pub_gate.reason
                                                    : POWER_GATE_REASON_STARTING);
}

cmd_result_t cmd_record_env(int64_t *out_measure_id, measurement_t *out_reading)
{
    if (!s_initialized || s_cfg.read_env == NULL ||
        s_cfg.store_event == NULL || s_cfg.next_id == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "env/persistence not available");
    }

    int64_t start_ms = now_ms();
    measurement_t m;
    esp_err_t err = read_env_counted(&m);
    int64_t end_ms = now_ms();
    if (err != ESP_OK) {
        return make_result(err, "env read failed: %s", esp_err_to_name(err));
    }
    if (out_reading) *out_reading = m;

    int64_t mid = 0;
    if ((err = s_cfg.next_id(&mid)) != ESP_OK) {
        return make_result(err, "next_id failed: %s", esp_err_to_name(err));
    }

    /* An explicit stored BME280 read is an intentional extra observation using
     * the same canonical telemetry family as the heartbeat. Its health groups
     * remain present-but-empty because this command sampled only the BME280. */
    char payload[768];
    char build_error[96];
    payload_v3_telemetry_input_t input = {
        .measure_id = mid,
        .device = s_mac_str,
        .observed_utc_ms = start_ms,
        .observations_valid = true,
        .air_temperature = m.temperature_c,
        .relative_humidity = m.humidity_percent,
        .air_pressure = m.pressure_pa,
    };
    if (!payload_v3_build_telemetry(payload, sizeof payload, &input,
                                    build_error, sizeof build_error)) {
        return make_result(ESP_ERR_INVALID_SIZE, "telemetry build failed: %s", build_error);
    }

    measurement_event_desc_t d = {
        .measure_id   = mid,
        .device       = s_mac_str,
        .tag          = MEASUREMENT_TAG_TELEMETRY,
        .cmd_raw      = "device.bme280",
        .start_ms     = start_ms,
        .end_ms       = end_ms,
        .payload_json = payload,
    };
    err = s_cfg.store_event(&d);
    measurement_count(err == ESP_OK ? &s_measurements_stored : &s_measurement_store_failures);
    if (err != ESP_OK) {
        return make_result(err, "store failed: %s", esp_err_to_name(err));
    }
    notify_sync();   /* wake the publisher */

    if (out_measure_id) *out_measure_id = mid;
    return make_result(ESP_OK,
                       "recorded env id=%lld: T=%.2fC H=%.1f%% P=%.0fPa",
                       (long long)mid, m.temperature_c,
                       m.humidity_percent, m.pressure_pa);
}

cmd_result_t cmd_log(const char *msg)
{
    if (msg == NULL) {
        return make_result(ESP_ERR_INVALID_ARG, "msg is NULL");
    }
    ESP_LOGI(TAG, "%s", msg);
    return make_result(ESP_OK, "logged");
}

cmd_result_t cmd_sleep_ms(uint32_t ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms));
    return make_result(ESP_OK, "slept %lu ms", (unsigned long)ms);
}

cmd_result_t cmd_sd_ready(bool *out_ready)
{
    if (out_ready == NULL) {
        return make_result(ESP_ERR_INVALID_ARG, "out_ready is NULL");
    }
    if (!s_initialized || s_cfg.sd_ready == NULL) {
        *out_ready = false;
        return make_result(ESP_ERR_NOT_SUPPORTED, "SD port not wired");
    }
    *out_ready = s_cfg.sd_ready();
    return make_result(ESP_OK, "SD: %s", *out_ready ? "ready" : "out");
}

cmd_result_t cmd_next_measure_id(int64_t *out_id)
{
    if (!s_initialized || s_cfg.next_id == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "persistence not available");
    }
    esp_err_t err = s_cfg.next_id(out_id);
    if (err != ESP_OK) {
        return make_result(err, "next_id failed: %s", esp_err_to_name(err));
    }
    return make_result(ESP_OK, "next_id: %lld", (long long)*out_id);
}

cmd_result_t cmd_mqtt_status(void)
{
    if (!s_initialized || s_cfg.message_is_connected == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "MQTT not available");
    }
    bool connected = s_cfg.message_is_connected();
    return make_result(ESP_OK, "MQTT: %s", connected ? "connected" : "disconnected");
}

int64_t device_commands_deliverable_pending(void)
{
    evlog_health_t h;
    if (event_log_health(&h) == ESP_OK) return h.deliverable_pending;
    int64_t pending = 0;
    (void)cmd_db_status(NULL, NULL, &pending, NULL);
    return pending;
}

cmd_result_t cmd_db_status(bool *available, int64_t *total,
                           int64_t *pending, int64_t *next_id)
{
    if (!s_initialized || s_cfg.db_stats == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "persistence not available");
    }
    bool    avail = false;
    int64_t tot = 0, pend = 0, nid = 0;
    esp_err_t err = s_cfg.db_stats(&avail, &tot, &pend, &nid);
    if (err != ESP_OK) {
        return make_result(err, "db stats failed: %s", esp_err_to_name(err));
    }
    if (available) *available = avail;
    if (total)     *total     = tot;
    if (pending)   *pending   = pend;
    if (next_id)   *next_id   = nid;
    return make_result(ESP_OK, "DB=%s total=%lld pending=%lld next_id=%lld",
                       avail ? "online" : "offline",
                       (long long)tot, (long long)pend, (long long)nid);
}

/* ── Event store + publish (one row/event; one message per measure_id) ── */

cmd_result_t cmd_store_event(const measurement_event_desc_t *desc)
{
    if (!s_initialized || s_cfg.store_event == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "event storage not available (no SD?)");
    }
    if (desc == NULL || desc->payload_json == NULL ||
        desc->tag == NULL || desc->tag[0] == '\0') {
        return make_result(ESP_ERR_INVALID_ARG, "store_event: null arg");
    }
    esp_err_t err = s_cfg.store_event(desc);
    if (strcmp(desc->tag, MEASUREMENT_TAG_MEASUREMENT) == 0)
        measurement_count(err == ESP_OK ? &s_measurements_stored : &s_measurement_store_failures);
    if (err != ESP_OK) {
        return make_result(err, "store_event(%s) failed: %s",
                           desc->cmd_raw ? desc->cmd_raw : "", esp_err_to_name(err));
    }
    notify_sync();   /* wake the publisher */
    return make_result(ESP_OK, "stored event id=%lld (%s)",
                       (long long)desc->measure_id, desc->cmd_raw ? desc->cmd_raw : "");
}

/* Publish the next pending event as one MQTT message (one measure_id = one
 * message). Keeps the cloud's `sample:[…]` wrapper; the event's quantities are
 * nested under `data`. */
static dc_stuck_slot_t *stuck_slot(int64_t mid, bool create)
{
    dc_stuck_slot_t *free_slot = NULL;
    for (size_t i = 0; i < PUBLISH_WINDOW_SLOTS; i++) {
        if (s_stuck[i].measure_id == mid) return &s_stuck[i];
        if (free_slot == NULL && s_stuck[i].measure_id == 0) free_slot = &s_stuck[i];
    }
    if (create && free_slot != NULL) {
        free_slot->measure_id = mid;
        return free_slot;
    }
    return NULL;
}

static void clear_publish_stuck(int64_t mid)
{
    dc_stuck_slot_t *slot = stuck_slot(mid, false);
    if (slot != NULL) memset(slot, 0, sizeof *slot);
}

/* Count only record-local heap/publish failures, keyed independently for every
 * measure_id in the window. A later record's success clears only its own entry.
 * Quarantine still fails closed for a non-frontier id; the capped counter stays
 * live and retries once that record becomes the cursor frontier. */
static unsigned note_publish_stuck(int64_t mid)
{
    dc_stuck_slot_t *slot = stuck_slot(mid, true);
    if (slot == NULL) {
        ESP_LOGE(TAG, "stuck-counter table full for id=%lld — holding record", (long long)mid);
        return 0;
    }
    if (slot->failures < UINT8_MAX) slot->failures++;
    if (slot->failures < DC_PUBLISH_STUCK_MAX || s_cfg.quarantine_event == NULL) {
        return slot->failures;
    }

    esp_err_t err = s_cfg.quarantine_event(mid);
    if (err == ESP_OK) {
        ESP_LOGE(TAG, "event id=%lld quarantined after %d consecutive failed publish "
                      "attempts — archived on SD, drain unblocked",
                 (long long)mid, (int)slot->failures);
        memset(slot, 0, sizeof *slot);
    } else {
        ESP_LOGW(TAG, "quarantine of stuck event id=%lld failed (%s) — will retry",
                 (long long)mid, esp_err_to_name(err));
        slot->failures = DC_PUBLISH_STUCK_MAX - 1U;
    }
    return slot->failures;
}

/* Raw-DEFLATE provider for payload_gzip using the ROM tdefl compressor. 128
 * probes ≈ zlib level 6 (the exact benchmarked setting: 690 B for the 60-point
 * compact v3 fixture vs 733 B at level 1). The compressor state is a large
 * single-shot heap block (~160 KiB with the ROM's TDEFL_LESS_MEMORY build), so
 * SPIRAM_MALLOC_ALWAYSINTERNAL routes it to PSRAM and it never competes with
 * the internal/DMA pools the publish heap gate protects. */
static bool dc_rom_deflate(void *ctx, const uint8_t *src, size_t src_len,
                           uint8_t *out, size_t out_cap, size_t *out_len)
{
    (void)ctx;
    tdefl_compressor *comp = malloc(sizeof(tdefl_compressor));
    if (comp == NULL) return false;
    bool ok = tdefl_init(comp, NULL, NULL, 128) == TDEFL_STATUS_OKAY;
    size_t in_len = src_len;
    size_t produced = out_cap;
    if (ok) {
        ok = tdefl_compress(comp, src, &in_len, out, &produced, TDEFL_FINISH)
                 == TDEFL_STATUS_DONE
             && in_len == src_len;
    }
    free(comp);
    if (!ok) return false;
    *out_len = produced;
    return true;
}

/* base64(gzip("[<payload_json>]")) for the gzip transport envelope, or NULL on
 * any allocation/compression failure — the caller then publishes the plain v3
 * envelope, so a failed gzip can never lose or delay a measurement. All
 * buffers are transient and freed here; only the returned base64 string (heap,
 * caller frees) outlives the call. */
static char *dc_gzip_sample_b64(const char *payload_json)
{
    size_t payload_len = strlen(payload_json);
    size_t src_len = payload_len + 2U; /* wrapping "[" + "]" */
    char *src = malloc(src_len);
    if (src == NULL) return NULL;
    src[0] = '[';
    memcpy(src + 1, payload_json, payload_len);
    src[src_len - 1U] = ']';

    size_t scratch_cap = payload_gzip_stream_cap(payload_gzip_deflate_bound(src_len));
    uint8_t *scratch = malloc(scratch_cap);
    size_t b64_cap = payload_gzip_base64_cap(scratch_cap);
    char *b64 = malloc(b64_cap);
    bool ok = scratch != NULL && b64 != NULL &&
              payload_gzip_encode_base64((const uint8_t *)src, src_len,
                                         dc_rom_deflate, NULL,
                                         scratch, scratch_cap,
                                         b64, b64_cap, NULL);
    free(scratch);
    free(src);
    if (!ok) {
        free(b64);
        return NULL;
    }
    return b64;
}

/* ── workbook provenance splice ──────────────────────────────────────── *
 * One optional envelope part beside battpart/tzpart: "workbook_version_id"
 * (the experiment's pinned workbook version — the platform's macro-execution
 * join key) and "macros" (the workbook's macro cells, stamped into the
 * schedule header at install time). The rendering is the pure, host-tested
 * envelope_provenance_part(); this shim only fetches the schedule runner's
 * header snapshot through the config port, once per publish, so a schedule
 * reload takes effect on the next envelope; the event's payload JSON is
 * threaded through so each macro's `when:` conditions filter the part for
 * THIS row. When the header declares neither key the part is empty and the
 * envelope is byte-identical to today.
 *
 * Static, not stack: cmd_mqtt_publish_next_event has exactly one caller task
 * (the sync_runner drain loop), and its 8 KiB stack already carries the
 * claim/envelope path — 2.6 KiB of additional stack frame is not an option.
 * s_wbpart is sized to the worst case documented in envelope_provenance.c
 * (88 B workbook key + 1348 B macros key + slack), so the part can never be
 * dropped for lack of room on a valid snapshot. */
static schedule_provenance_t s_prov;
static char s_wbpart[1440];

static void dc_build_provenance_part(const char *payload_json)
{
    s_wbpart[0] = '\0';
    if (s_cfg.schedule_provenance == NULL ||
        s_cfg.schedule_provenance(&s_prov) != ESP_OK) return;
    /* payload_json routes each macro's `when:` conditions against THIS event:
     * the rendered s_wbpart lists only the macros openJII should run for it. */
    envelope_provenance_part(&s_prov, payload_json, s_wbpart, sizeof(s_wbpart));
}

cmd_result_t cmd_mqtt_publish_next_event(void)
{
    if (!s_initialized || s_cfg.publish == NULL ||
        s_cfg.claim_next_event == NULL || s_cfg.mark_event_pending == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "MQTT or persistence not available");
    }
    /* Don't even claim an event if the broker isn't connected — Wi-Fi/MQTT
     * may be down and we'd just shove bytes at a dead pipe (the esp-mqtt
     * client would reject/drop them). Keeps events PENDING for the
     * next cycle and lets sync_runner_drain exit silently. */
    if (s_cfg.message_is_connected != NULL && !s_cfg.message_is_connected()) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "MQTT not connected");
    }
    /* Refusal hold: the broker acknowledged-but-refused a record recently. Keep
     * everything PENDING and let the fallback wake retry after the backoff. */
    {
        int64_t until, now = mono_ms();
        portENTER_CRITICAL(&s_inflight_mtx);
        until = s_refusal_hold_until_ms;
        portEXIT_CRITICAL(&s_inflight_mtx);
        if (until > now) {
            return make_result(ESP_ERR_NOT_SUPPORTED, "broker refused publishes — holding %lld s",
                               (long long)((until - now) / 1000));
        }
    }
    /* Power gate lives solely in sync_runner_is_allowed() now — sync_runner is
     * the only caller of this function, so one check there is sufficient and
     * unbypassable. Count admission is checked before touching FATFS; byte
     * admission is exact once the envelope exists. */
    size_t active_slots = 0, outstanding_bytes = 0;
    portENTER_CRITICAL(&s_inflight_mtx);
    inflight_usage_locked(&active_slots, &outstanding_bytes);
    portEXIT_CRITICAL(&s_inflight_mtx);
    if (active_slots >= PUBLISH_WINDOW_SLOTS || outstanding_bytes >= PUBLISH_WINDOW_BYTES) {
        return make_result(ESP_ERR_INVALID_STATE,
                           "publish window full (%u/%u slots, %u/%u bytes)",
                           (unsigned)active_slots, (unsigned)PUBLISH_WINDOW_SLOTS,
                           (unsigned)outstanding_bytes, (unsigned)PUBLISH_WINDOW_BYTES);
    }

    measurement_event_t e;
    esp_err_t err = s_cfg.claim_next_event(&e);
    if (err == ESP_ERR_NOT_FOUND) {
        return make_result(ESP_ERR_NOT_FOUND, "no pending measurements");
    }
    if (err != ESP_OK) {
        return make_result(err, "claim_next_event failed: %s", esp_err_to_name(err));
    }

    /* Build the MQTT envelope as a string, splicing already-valid JSON verbatim.
     * New firmware-owned v3 objects are complete canonical sample objects in the
     * payload column, so the publisher only adds the unchanged outer envelope.
     * Every old SD backlog record and generic legacy event still follows the
     * frozen v2 builder below. This schema-keyed split is the dual-read migration
     * rule and lets upgrades drain historical v2 without creating mixed objects.
     *
     * The legacy path builds schema v2 by splicing the already-valid
     * payload (and metadata) JSON in verbatim — no cJSON_Parse round-trip. The old
     * parse→tree→print path needed ~4× the payload in heap (a node per number),
     * which OOMs on this tight heap for multi-array runs, and scaled with point
     * count. This needs one buffer ≈ payload size + a fixed envelope. The
     * channel/device/tag/cmd_raw/config strings are controlled (firmware-built or
     * provisioned, sanitized by the event log) so they are quoted directly;
     * payload_json/metadata_json are already valid JSON.
     *
     * Envelope `timestamp` = the MEASUREMENT time (startTicks): the cloud
     * pipeline aliases it to measurement_time_utc, so battery-queued events must
     * carry their capture time, not the publish time. Publish time goes into the
     * sample as `published`. */
    char meas_ts[32], pub_ts[32], meas_local[40];
    const char *zone = current_timezone();
    int32_t local_offset;
    if (s_cfg.timezone_snapshot) {
        s_cfg.timezone_snapshot((int64_t)(e.start_ticks_ms / 1000), &zone, &local_offset);
    } else {
        local_offset = timezone_utc_offset_seconds((int64_t)(e.start_ticks_ms / 1000));
    }
    {
        struct tm tm_info;
        time_t ts = (time_t)(e.start_ticks_ms / 1000);
        gmtime_r(&ts, &tm_info);
        strftime(meas_ts, sizeof(meas_ts), "%Y-%m-%dT%H:%M:%SZ", &tm_info);
        ts = time(NULL);
        gmtime_r(&ts, &tm_info);
        strftime(pub_ts, sizeof(pub_ts), "%Y-%m-%dT%H:%M:%SZ", &tm_info);

        /* timestamp_local: the SAME instant as `timestamp` (measurement start),
         * rendered in the device's local zone with an explicit ±HH:MM suffix so it
         * is unambiguous ISO-8601 (not bare wall time) and encodes DST. The offset
         * is DST-resolved for that instant, matching the scheduler's frame — so a
         * battery-queued winter event localizes with the winter offset. Use the
         * PURE timezone_utc_offset_seconds(); timezone_localize() must NOT be called
         * here — it mutates time_sync's stored offset (a scheduler-only side effect). */
        int32_t off = local_offset;
        time_t loc = (time_t)(e.start_ticks_ms / 1000) + off;
        gmtime_r(&loc, &tm_info);
        size_t k = strftime(meas_local, sizeof(meas_local), "%Y-%m-%dT%H:%M:%S", &tm_info);
        int32_t ao = off < 0 ? -off : off;
        snprintf(meas_local + k, sizeof(meas_local) - k, "%c%02d:%02d",
                 off < 0 ? '-' : '+', (int)(ao / 3600), (int)((ao % 3600) / 60));
    }

    /* "" → JSON null for the optional provenance strings. */
    char chanbuf[16], devbuf[32];
    if (e.channel[0] != '\0') snprintf(chanbuf, sizeof(chanbuf), "\"%s\"", e.channel);
    else                      strcpy(chanbuf, "null");
    if (e.device[0] != '\0')  snprintf(devbuf, sizeof(devbuf), "\"%s\"", e.device);
    else                      strcpy(devbuf, "null");
    /* cmd_raw is variable-length (a full "arrun …" can be ~520 B) → heap-quoted;
     * NULL falls back to the JSON null literal in the splice below. */
    const bool canonical_v3 = payload_v3_is_canonical_object(e.payload_json);
    char *cmdbuf = NULL;
    if (!canonical_v3 && e.cmd_raw != NULL && e.cmd_raw[0] != '\0') {
        size_t cn = strlen(e.cmd_raw);
        cmdbuf = malloc(cn + 3);
        if (cmdbuf == NULL) {
            s_cfg.mark_event_pending(e.measure_id);
            measurement_event_free(&e);
            return make_result(ESP_ERR_NO_MEM, "cmd_raw buf alloc failed (%u B)", (unsigned)(cn + 3));
        }
        cmdbuf[0] = '"';
        memcpy(cmdbuf + 1, e.cmd_raw, cn);
        cmdbuf[cn + 1] = '"';
        cmdbuf[cn + 2] = '\0';
    }
    const char *cmdfield = cmdbuf ? cmdbuf : "null";

    /* Optional envelope fields — empty string when absent. */
    char battpart[48] = "";
    if (s_last_batt_mv != 0) {
        snprintf(battpart, sizeof(battpart), "\"device_battery\":%.3f,",
                 (double)s_last_batt_mv / 1000.0);
    }
    char tzpart[96] = "";
    if (zone != NULL && zone[0] != '\0') {
        snprintf(tzpart, sizeof(tzpart), "\"timezone\":\"%s\",", zone);
    }
    /* Workbook provenance ("" when the schedule header declares none — the
     * envelope then stays byte-identical to an unstamped schedule). Built once
     * per publish, filtered against THIS event's payload so the six sizing
     * sites below still see the exact part that goes on the wire. */
    if (s_cfg.provenance_suppressed != NULL && s_cfg.provenance_suppressed(e.measure_id)) {
        /* Replayed from the SD archive: captured under an earlier schedule, and
         * the record stores no provenance of its own. Omit the workbook part
         * rather than attribute today's schedule to an old measurement. */
        s_wbpart[0] = '\0';
    } else {
        dc_build_provenance_part(e.payload_json);
    }

    const char *meta = e.metadata_json;          /* already a JSON object, or NULL */
    const char *fw   = s_cfg.device_firmware  ? s_cfg.device_firmware  : "";
    const char *dn   = s_cfg.device_name      ? s_cfg.device_name      : "";
    const char *dv   = s_cfg.device_version   ? s_cfg.device_version   : "";

    /* Transport gzip attempt (canonical v3 only — the frozen v2 backlog path
     * never changes shape). Runs before sizing so the publish cap, heap gate
     * and MQTT window all see the real envelope length. Failure or a
     * not-smaller result falls back to the plain envelope. */
    char *gz_b64 = NULL;
    if (canonical_v3 && s_cfg.publish_gzip_enabled != NULL &&
        s_cfg.publish_gzip_enabled()) {
        gz_b64 = dc_gzip_sample_b64(e.payload_json);
        if (gz_b64 == NULL) {
            ESP_LOGW(TAG, "event id=%lld gzip transport failed — publishing plain v3",
                     (long long)e.measure_id);
        }
    }

    /* Size the exact serialized envelope before any large allocation. This lets
     * a lowered publish cap identify a valid 64-KiB stored record and archive it
     * without first tripping the ordinary internal/DMA heap gate. */
    int n;
    if (canonical_v3) {
        n = snprintf(NULL, 0, DC_V3_EVENT_ENVELOPE_FMT,
                     e.payload_json, meas_ts, battpart, tzpart, s_wbpart,
                     s_mac_str, dn, dv, fw);
        if (gz_b64 != NULL) {
            int n_gz = snprintf(NULL, 0, DC_V3_GZ_EVENT_ENVELOPE_FMT,
                                gz_b64, meas_ts, battpart, tzpart, s_wbpart,
                                s_mac_str, dn, dv, fw);
            /* Keep gzip only when strictly smaller: base64 costs 4/3× and tiny
             * telemetry objects can lose to their own gzip header. */
            if (n_gz >= 0 && (n < 0 || n_gz < n)) {
                n = n_gz;
            } else {
                free(gz_b64);
                gz_b64 = NULL;
            }
        }
    } else {
        n = snprintf(NULL, 0, DC_EVENT_ENVELOPE_FMT,
            (long long)e.measure_id, (long long)e.start_ticks_ms, (long long)e.end_ticks_ms,
            meas_local, pub_ts, chanbuf, devbuf, cmdfield, e.tag,
            meta ? meta : "null", e.payload_json,
            meas_ts, battpart, tzpart, s_wbpart,
            s_mac_str, dn, dv, fw);
    }
    if (n < 0) {
        free(cmdbuf);
        free(gz_b64);
        s_cfg.mark_event_pending(e.measure_id);
        measurement_event_free(&e);
        return make_result(ESP_FAIL, "envelope sizing failed");
    }
    size_t payload_len = (size_t)n;
    size_t cap = payload_len + 1U;

    /* This policy branch is intended for builds that deliberately lower the
     * publish ceiling (for example 16 KiB) below the normal store capability.
     * The derived default includes envelope headroom above every stored record. */
    if (payload_len > AMBYTE_PUBLISH_MAX_BYTES) {
        int64_t mid = e.measure_id;
        free(cmdbuf);
        free(gz_b64);
        esp_err_t pending_err = s_cfg.mark_event_pending(mid);
        if (s_oversize_warned_id != mid) {
            ESP_LOGW(TAG, "event id=%lld envelope %u B exceeds AMBYTE_PUBLISH_MAX_BYTES=%u — preserving in quarantine sidecar",
                     (long long)mid, (unsigned)payload_len,
                     (unsigned)AMBYTE_PUBLISH_MAX_BYTES);
            s_oversize_warned_id = mid;
        }
        if (pending_err != ESP_OK) {
            measurement_event_free(&e);
            return make_result(pending_err,
                               "publish-cap event id=%lld could not revert claim: %s",
                               (long long)mid, esp_err_to_name(pending_err));
        }

        esp_err_t quarantine_err = s_cfg.quarantine_event != NULL
            ? s_cfg.quarantine_event(mid) : ESP_ERR_NOT_SUPPORTED;
        measurement_event_free(&e);
        if (quarantine_err == ESP_OK) {
            s_oversize_skipped++;
            clear_publish_stuck(mid);
            return make_result(ESP_OK,
                               "publish-cap skip id=%lld (%u>%u B): archived on SD (oversize_skipped=%u)",
                               (long long)mid, (unsigned)payload_len,
                               (unsigned)AMBYTE_PUBLISH_MAX_BYTES,
                               (unsigned)s_oversize_skipped);
        }
        return make_result(quarantine_err,
                           "publish-cap event id=%lld waiting for frontier/archive: %s",
                           (long long)mid, esp_err_to_name(quarantine_err));
    }

    /* Window-aware heap gate. MALLOC_CAP_8BIT totals include PSRAM and therefore
     * cannot prove that lwIP/Wi-Fi/TLS allocations fit. Charge the already queued
     * envelopes plus this allocation and fixed TLS headroom against BOTH largest
     * internal-DRAM and DMA-capable blocks. A failure reverts only this event-log
     * slot. ESP_ERR_NO_MEM makes sync_runner return from the drain pass, so the
     * next notification/fallback wake provides a much longer settle than the
     * removed 300 ms scripting-GC retry. Poison attribution is unchanged or
     * looser: a record is charged only when the pre-claim outstanding byte count
     * was zero, while queued envelopes suppress attribution. Removal therefore
     * cannot accelerate quarantine. */
    size_t heap_need = outstanding_bytes + cap + DC_PUBLISH_HEAP_HEADROOM;
    size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    size_t largest_dma = heap_caps_get_largest_free_block(MALLOC_CAP_DMA);
    bool heap_tight = largest_internal < heap_need || largest_dma < heap_need;
    if (heap_tight) {
        free(cmdbuf);
        free(gz_b64);
        s_cfg.mark_event_pending(e.measure_id);
        int64_t mid = e.measure_id;
        measurement_event_free(&e);
        /* If earlier envelopes are what make the pool tight, this is ordinary
         * window backpressure, not evidence that `mid` is poisonous. */
        unsigned attempt = outstanding_bytes == 0 ? note_publish_stuck(mid) : 0;
        return make_result(ESP_ERR_NO_MEM,
                           "publish deferred (window heap): id=%lld need=%uB int_largest=%u dma_largest=%u (attempt %u/%u)",
                           (long long)mid, (unsigned)heap_need,
                           (unsigned)largest_internal, (unsigned)largest_dma,
                           attempt, (unsigned)DC_PUBLISH_STUCK_MAX);
    }

    char *payload = malloc(cap);
    if (payload == NULL) {
        free(cmdbuf);
        free(gz_b64);
        s_cfg.mark_event_pending(e.measure_id);
        measurement_event_free(&e);
        return make_result(ESP_ERR_NO_MEM, "envelope alloc failed (%u B)", (unsigned)cap);
    }

    if (canonical_v3 && gz_b64 != NULL) {
        n = snprintf(payload, cap, DC_V3_GZ_EVENT_ENVELOPE_FMT,
                     gz_b64, meas_ts, battpart, tzpart, s_wbpart,
                     s_mac_str, dn, dv, fw);
    } else if (canonical_v3) {
        n = snprintf(payload, cap, DC_V3_EVENT_ENVELOPE_FMT,
                     e.payload_json, meas_ts, battpart, tzpart, s_wbpart,
                     s_mac_str, dn, dv, fw);
    } else {
        n = snprintf(payload, cap, DC_EVENT_ENVELOPE_FMT,
            (long long)e.measure_id, (long long)e.start_ticks_ms, (long long)e.end_ticks_ms,
            meas_local, pub_ts, chanbuf, devbuf, cmdfield, e.tag,
            meta ? meta : "null", e.payload_json,
            meas_ts, battpart, tzpart, s_wbpart,
            s_mac_str, dn, dv, fw);
    }
    free(cmdbuf);
    free(gz_b64);

    if (n < 0 || (size_t)n >= cap) {
        free(payload);
        s_cfg.mark_event_pending(e.measure_id);
        measurement_event_free(&e);
        return make_result(ESP_ERR_NO_MEM, "envelope build failed (n=%d cap=%u)",
                           n, (unsigned)cap);
    }

    /* Exact MQTT-window admission uses the serialized envelope length, not the
     * raw event-log line. If 15 small envelopes leave less room than this one,
     * revert this ONE claim and wait for completions; the event-log FIFO returns
     * it before admitting a newer offset, so the window cannot wedge or skip.
     * An empty MQTT window deliberately admits one envelope even above the
     * nominal byte budget; it serializes the link just like event_log's lone
     * maximum record. Once any envelope is outstanding, the budget is strict. */
    portENTER_CRITICAL(&s_inflight_mtx);
    inflight_usage_locked(&active_slots, &outstanding_bytes);
    portEXIT_CRITICAL(&s_inflight_mtx);
    if (active_slots >= PUBLISH_WINDOW_SLOTS ||
        (outstanding_bytes > 0 &&
         outstanding_bytes + payload_len > PUBLISH_WINDOW_BYTES)) {
        int64_t mid = e.measure_id;
        free(payload);
        s_cfg.mark_event_pending(mid);
        measurement_event_free(&e);
        return make_result(ESP_ERR_INVALID_STATE,
                           "publish window byte/slot budget deferred id=%lld (%u/%u slots, %u+%u/%u bytes)",
                           (long long)mid, (unsigned)active_slots,
                           (unsigned)PUBLISH_WINDOW_SLOTS, (unsigned)outstanding_bytes,
                           (unsigned)payload_len, (unsigned)PUBLISH_WINDOW_BYTES);
    }

    /* The envelope now holds its own copy of the event's JSON, so free the claimed
     * event's heap strings (up to the 64-KiB record cap: payload + metadata + cmd)
     * BEFORE the publish. Otherwise they sit alongside esp-mqtt's outbox copy and
     * the mbedTLS write buffer. Only the heap pointers are
     * freed/nulled; e.measure_id/tag/channel (scalar + fixed arrays) stay valid for
     * the logging, latch, and return below, and the later measurement_event_free
     * calls become safe no-ops. */
    measurement_event_free(&e);

    if (payload_len >= MQTT_PAYLOAD_MAX) {
        ESP_LOGW(TAG, "event payload %u bytes exceeds %u; may be rejected",
                 (unsigned)payload_len, (unsigned)MQTT_PAYLOAD_MAX);
    }
    /* Lean ingest topic: publish to the provisioned 7-segment topic_root
     * (…/{experimentId}/{sensorType}/{sensorVersion}/{sensorId}) with NO
     * trailing protocolId segment. openJII e38cdd45b made that shape canonical
     * ("new publishers must use the shape without protocolId"); the old
     * hardcoded "/1234" suffix put every publish on the transitional legacy
     * channel with a fabricated protocol id. Protocol attribution now travels
     * in the payload (`protocol.id`, optional), never in the topic. */
    char topic[MQTT_TOPIC_MAX];
    snprintf(topic, sizeof(topic), "%s", s_cfg.topic_root ? s_cfg.topic_root : "");

    ESP_LOGI(TAG, "publish event -> %s (id=%lld, tag=%s, ch=%s, %u bytes)",
             topic, (long long)e.measure_id, e.tag,
             e.channel[0] ? e.channel : "-", (unsigned)payload_len);

    /* Heap probe for large payloads (arrun traces can approach 64 KiB): QoS1
     * retains an outbox copy while TLS writes sequential fragments. Large copies
     * follow the PSRAM malloc policy, but capability-specific largest blocks are
     * still logged to diagnose internal/DMA starvation. */
    if (payload_len > 2048) {
        ESP_LOGW(TAG, "large publish %u B (id=%lld): heap free=%u largest=%u",
                 (unsigned)payload_len, (long long)e.measure_id,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    }

    /* Reserve the correlation token BEFORE publish. esp_mqtt_client_publish()
     * writes this QoS-1 packet synchronously on the drain task, so sixteen
     * back-to-back calls genuinely reach the wire without waiting for PUBACKs.
     * It then marks each outbox item TRANSMITTED, which keeps ticket 01's 10 s
     * message_retransmit_timeout policy effective. The API mutex unlocks just
     * before return, hence the early-ACK parks still close the cross-core gap. */
    int slot_idx = -1;
    int64_t latched_at_ms = mono_ms();
    portENTER_CRITICAL(&s_inflight_mtx);
    slot_idx = inflight_find_free_locked();
    if (slot_idx >= 0) {
        early_acks_clear_locked();
        s_inflight[slot_idx] = (dc_inflight_slot_t) {
            .used           = true,
            .measure_id     = e.measure_id,
            .msg_id         = -1,
            .since_ms       = latched_at_ms,
            .envelope_bytes = payload_len,
        };
    }
    portEXIT_CRITICAL(&s_inflight_mtx);
    if (slot_idx < 0) {
        int64_t mid = e.measure_id;
        free(payload);
        s_cfg.mark_event_pending(mid);
        return make_result(ESP_ERR_INVALID_STATE, "publish window filled before send id=%lld",
                           (long long)mid);
    }

    int msg_id = 0;
    err = s_cfg.publish(topic, payload, payload_len, &msg_id);
    free(payload);
    if (err != ESP_OK) {
        bool owned_reservation = false;
        portENTER_CRITICAL(&s_inflight_mtx);
        if (s_inflight[slot_idx].used &&
            s_inflight[slot_idx].measure_id == e.measure_id &&
            s_inflight[slot_idx].msg_id < 0) {
            inflight_clear_locked((size_t)slot_idx);
            early_acks_clear_locked();
            owned_reservation = true;
        }
        portEXIT_CRITICAL(&s_inflight_mtx);

        ESP_LOGW(TAG, "publish failed id=%lld (%u B): int_largest=%u dma_largest=%u",
                 (long long)e.measure_id, (unsigned)payload_len,
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA));
        /* publish() aborts the connection on a synchronous write failure. If its
         * nested disconnect callback detached the reservation, that queued
         * completion owns the PENDING transition. Otherwise this sync-runner
         * call still owns the claim and reverts it directly. */
        if (owned_reservation) s_cfg.mark_event_pending(e.measure_id);
        /* The stuck counter quarantines poison records, not healthy records caught
         * in a network outage. The transport reports INVALID_STATE when the
         * connection vanished before/during publish; it may also drop between the call
         * and this check. Only a failure while still connected is record-local. */
        bool transport_refused = err == ESP_ERR_INVALID_STATE ||
            (s_cfg.message_is_connected != NULL && !s_cfg.message_is_connected());
        if (!transport_refused) {
            note_publish_stuck(e.measure_id);   /* live-link per-record failure */
        }
        measurement_event_free(&e);
        return make_result(err, "event publish failed: %s", esp_err_to_name(err));
    }

    /* Finalize the reservation. If the PUBACK was already parked, detach the
     * slot into the normal completion queue now. Otherwise publishing proceeds
     * with the concrete msg_id installed. */
    bool reservation_present = false;
    bool early_matched = false;
    dc_inflight_slot_t detached = {0};
    dc_ack_completion_t early_completion = {
        .measure_id = e.measure_id,
        .msg_id = msg_id,
        .status = ESP_OK,
        .kind = DC_ACK_PUBACK,
    };
    int64_t finalized_at_ms = mono_ms();
    portENTER_CRITICAL(&s_inflight_mtx);
    if (s_inflight[slot_idx].used &&
        s_inflight[slot_idx].measure_id == e.measure_id &&
        s_inflight[slot_idx].msg_id < 0) {
        reservation_present = true;
        s_inflight[slot_idx].msg_id = msg_id;
        for (size_t i = 0; i < s_early_ack_count; i++) {
            if (s_early_acks[i].msg_id == msg_id) {
                detached = s_inflight[slot_idx];
                early_completion.status = s_early_acks[i].status;
                early_completion.kind = s_early_acks[i].status == ESP_OK
                    ? DC_ACK_PUBACK : DC_ACK_PUBLISH_ERROR;
                early_completion.refused = s_early_acks[i].status == ESP_ERR_NOT_ALLOWED;
                inflight_clear_locked((size_t)slot_idx);
                if (early_completion.status == ESP_OK || early_completion.refused) {
                    s_last_publish_ok_ms = finalized_at_ms;   /* link proven, see on_publish_ack */
                }
                early_matched = true;
                break;
            }
        }
        early_acks_clear_locked();
    }
    portEXIT_CRITICAL(&s_inflight_mtx);

    int64_t mid = e.measure_id;
    measurement_event_free(&e);
    /* A positive msg_id is a successful wire write even if its nested
     * disconnect callback already detached the reservation. Clear only this
     * record's poison streak before the race-owned early return (review m8). */
    clear_publish_stuck(mid);  /* B success cannot erase A's streak. */
    if (!reservation_present) {
        return make_result(ESP_ERR_INVALID_STATE,
                           "publish id=%lld raced disconnect; pending completion owns replay",
                           (long long)mid);
    }

    if (early_matched && !enqueue_ack_completion(&early_completion)) {
        detached.msg_id = msg_id;
        portENTER_CRITICAL(&s_inflight_mtx);
        int restore_idx = !s_inflight[slot_idx].used
            ? slot_idx : inflight_find_free_locked();
        if (restore_idx >= 0) s_inflight[restore_idx] = detached;
        portEXIT_CRITICAL(&s_inflight_mtx);
    }
    return make_result(ESP_OK, "published event id=%lld msg_id=%d", (long long)mid, msg_id);
}

/* ── Status report + heartbeat publish ─────────────────────────────────── */

cmd_result_t cmd_status_report(device_status_snapshot_t *out)
{
    if (out == NULL) {
        return make_result(ESP_ERR_INVALID_ARG, "status_report: null out");
    }
    memset(out, 0, sizeof(*out));

    out->wifi_connected = wifi_manager_is_connected();
    (void)wifi_manager_is_provisioned(&out->provisioned);

    int64_t total = 0, next_id = 0;
    (void)cmd_db_status(&out->db_online, &total, &out->pending, &next_id);

    out->power_reason = POWER_READ_UNAVAILABLE;
    if (s_cfg.read_power != NULL) {
        const esp_err_t perr = s_cfg.read_power(&out->power);
        out->power_reason = power_read_reason_from_err(perr);
        out->power_valid = perr == ESP_OK;
        /* The driver read the live status/fault registers whenever its verdict
         * is a judgement of the frame (not a bus error / absent charger). */
        out->charger_regs_valid = out->power_reason == POWER_READ_OK ||
                                  out->power_reason == POWER_READ_NO_INPUT ||
                                  out->power_reason == POWER_READ_ADC_TIMEOUT ||
                                  out->power_reason == POWER_READ_IMPLAUSIBLE;
        out->charger_status_reg = out->power.status_reg;
        out->charger_fault_reg = out->power.fault_reg;
        if (out->power_valid) {
            s_last_batt_mv = out->power.battery_mv;
        } else {
            /* A rejected frame is not a measurement: never report its numbers. */
            memset(&out->power, 0, sizeof out->power);
        }
    }
    out->publish_gate_open = device_commands_publish_power_ok();
    out->publish_gate_reason = device_commands_publish_gate_reason();

    /* On-board BME280 environment, so every heartbeat carries T/H/P even when
     * the schedule is idle (broken/missing schedule, or power-gated). Same
     * keys/format as the device.bme280 measurement event (cmd_record_env). */
    if (s_cfg.read_env != NULL) {
        measurement_t m;
        if (read_env_counted(&m) == ESP_OK) {
            out->env_valid         = true;
            out->temperature_c     = m.temperature_c;
            out->humidity_percent  = m.humidity_percent;
            out->pressure_pa       = m.pressure_pa;
        }
    }

    return make_result(ESP_OK, "status report");
}

/* Build + store one ambyte.telemetry/1 heartbeat from one live snapshot.
 * Status reporting stays firmware-owned so a missing/invalid schedule cannot
 * silence it. cmd_status_report performs the BME280 read exactly once; this
 * function groups that observation beside health in ONE stored row. It never
 * stores the old companion environment event and never wakes a UART channel. */
static cmd_result_t emit_status_event(bool direct, char **preview_out)
{
    const bool preview = preview_out != NULL;
    if (preview) *preview_out = NULL;
    if (!s_initialized || (!preview && ((!direct && s_cfg.store_event == NULL) || s_cfg.next_id == NULL))) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "persistence not available");
    }
    /* Required memory FIRST. Optional diagnostics must not consume the last
     * block large enough for the gateway's only firmware-owned liveness row. */
    char *payload = malloc(PAYLOAD_V3_TELEMETRY_CAP);
    if (payload == NULL) return make_result(ESP_ERR_NO_MEM, "telemetry buffer alloc failed");

    device_status_snapshot_t s;
    cmd_result_t r = cmd_status_report(&s);
    if (r.status != ESP_OK) {
        free(payload);
        return r;
    }

    /* Preview uses synthetic id 0 and never reserves an event-store id. */
    int64_t mid = 0;
    esp_err_t err = preview ? ESP_OK : s_cfg.next_id(&mid);
    if (err != ESP_OK) {
        free(payload);
        return make_result(err, "next_id failed: %s", esp_err_to_name(err));
    }

    const int64_t now = now_ms();
    uint32_t mqtt_connects = 0;
    int64_t conn_age_s = -1;
    char last_disc_reason[24] = {0};
    if (s_cfg.connection_stats != NULL) {
        s_cfg.connection_stats(&mqtt_connects, &conn_age_s,
                               last_disc_reason, sizeof last_disc_reason);
    }
    uint32_t publish_refused = 0;
    int last_puback_reason = 0;
    if (s_cfg.publish_refusal_stats != NULL) {
        s_cfg.publish_refusal_stats(&publish_refused, &last_puback_reason, NULL);
    }
    int64_t refusal_hold_ms = 0;
    device_commands_refusal_status(NULL, &refusal_hold_ms, NULL);

    const esp_app_desc_t *app = esp_app_get_description();
    bool wd_armed = s_cfg.watchdog_armed != NULL && s_cfg.watchdog_armed();
    char wd_reason[16] = {0};
    if (s_cfg.last_wd_reboot_reason != NULL)
        (void)s_cfg.last_wd_reboot_reason(wd_reason, sizeof wd_reason);
    const char *clock_source = "rtc";
    bool clock_suspect = false;
    clock_trust_get_status(&clock_source, &clock_suspect);
    script_identity_t script_identity = {0};
    const bool script_valid = s_cfg.read_script_identity != NULL &&
                              s_cfg.read_script_identity(&script_identity) == ESP_OK;

    payload_v3_telemetry_input_t input = {
        .measure_id = mid,
        .device = s_mac_str,
        .observed_utc_ms = now,
        .observations_valid = s.env_valid,
        .air_temperature = s.temperature_c,
        .relative_humidity = s.humidity_percent,
        .air_pressure = s.pressure_pa,
        .connectivity_valid = true,
        .wifi = s.wifi_connected,
        .provisioned = s.provisioned,
        .publish_gate = s.publish_gate_open,
        .mqtt_reconnects = mqtt_connects,
        .last_disc_reason = last_disc_reason,
        .conn_age_s = conn_age_s,
        .publish_refused = publish_refused,
        .last_puback_reason = last_puback_reason,
        .refusal_hold_s = refusal_hold_ms / 1000,
        .pending = s.pending,
        .power_valid = s.power_valid,
        .power_reason = s_cfg.read_power != NULL ? power_read_reason_name(s.power_reason) : NULL,
        .power_regs_valid = s.charger_regs_valid,
        .power_status_reg = s.charger_status_reg,
        .power_fault_reg = s.charger_fault_reg,
        .publish_gate_reason = s.publish_gate_reason,
        .battery_v = (double)s.power.battery_mv / 1000.0,
        .input_v = (double)s.power.input_mv / 1000.0,
        .system_v = (double)s.power.system_mv / 1000.0,
        .input_ma = s.power.input_ma,
        .charge_ma = s.power.charge_ma,
        .input_present = s.power.input_present,
        .charge_status = s.power.charge_status,
        .runtime_valid = true,
        .uptime_s = esp_timer_get_time() / 1000000LL,
        .psram_free_kb = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024U,
        .psram_largest_kb = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024U,
        .psram_size_kb = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024U,
        .heap_dma_largest_kb = heap_caps_get_largest_free_block(MALLOC_CAP_DMA) / 1024U,
        .heap_int_free_kb = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024U,
        .heap_int_largest_kb = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024U,
        .wd_armed = wd_armed,
        .last_wd_reboot_reason = wd_reason,
        /* Remote diagnostics (2026-11): cached once at boot by diag_boot_init,
         * so the heartbeat path never touches NVS or the coredump partition. */
        .reset_reason = diag_reset_reason(),
        .boot_count = diag_boot_count(),
        .crash_json = diag_crash_json(),
        .clock_valid = true,
        .clock_source = clock_source,
        .clock_suspect = clock_suspect,
        .software_valid = true,
        .firmware = app != NULL ? app->version : "",
        .script_valid = script_valid,
        .script_sha256 = script_identity.sha256,
        .script_version = script_identity.version,
        .script_built_against_fw = script_identity.built_against_fw,
        .script_installed_on_fw = script_identity.installed_on_fw,
        .script_metadata_verified = script_identity.release_metadata_verified,
        /* Database availability is independent of the optional SD health
         * callback; an SD probe failure must not erase a known db_online leaf. */
        .storage_db_valid = true,
        .db_online = s.db_online,
    };

    portENTER_CRITICAL(&s_measurement_mux);
    input.measurement_stats_valid = true;
    input.measurements_stored = s_measurements_stored;
    input.measurement_store_failures = s_measurement_store_failures;
    input.sensor_command_failures = s_sensor_command_failures;
    portEXIT_CRITICAL(&s_measurement_mux);

    if (s_cfg.sd_health != NULL) {
        bool io_lost = false;
        uint64_t free_bytes = 0;
        if (s_cfg.sd_health(&io_lost, &free_bytes, &input.sd_skipped,
                            &input.sd_dropped, &input.last_acked_id) == ESP_OK) {
            input.storage_sd_valid = true;
            input.sd_free_kb = free_bytes / 1024U;
            input.sd_io_lost = io_lost;
        }
    }
    {
        evlog_health_t eh;
        if (event_log_health(&eh) == ESP_OK) {
            input.evq_valid = true;
            input.evq_pending_exact = eh.pending_exact;
            input.evq_storage_blocked = eh.storage_blocked;
            input.evq_pending = eh.pending;
            input.evq_deliverable_pending = eh.deliverable_pending;
            input.evq_flash_pending = eh.flash_pending;
            input.evq_sd_pending = eh.sd_pending;
            input.evq_reimport_pending = eh.reimport_pending;
            input.evq_sd_state = event_log_sd_state_name(eh.sd_state);
            input.evq_head_block = event_log_block_name(eh.head_block);
            input.evq_blocked_reason = event_log_blocked_reason_name(eh.blocked_reason);
            input.evq_corrupt_medium = event_log_medium_name(eh.corrupt_medium);
            input.evq_refused_full = eh.refused_full;
            input.evq_refused_media = eh.refused_media;
            input.evq_refused_too_large = eh.refused_too_large;
            input.evq_refused_unavailable = eh.refused_unavailable;
            input.evq_quarantined_poison = eh.quarantined_poison;
            input.evq_quarantined_malformed = eh.quarantined_malformed;
            input.evq_skipped_unindexed_gap = eh.skipped_unindexed_gap;
            input.evq_corrupt_detected = eh.corrupt_detected;
            input.evq_spool_files = eh.spool_files;
            input.evq_spool_errors = eh.spool_errors;
            input.evq_mirror_used = eh.mirror_used;
            input.evq_reclaimed_files = eh.reclaimed_files;
            input.evq_archived_files = eh.archived_files;
            input.evq_reimported_files = eh.reimported_files;
            input.evq_sd_retired_names = eh.sd_retired_names;
            input.evq_sd_bad_copies = eh.sd_bad_copies;
            input.evq_sd_rename_ambiguous = eh.sd_rename_ambiguous;
            input.evq_sd_verify_fail = eh.sd_verify_fail;
        }
    }
    /* Retained SD-fault / refusal attribution (never stored on the SD). The
     * heartbeat cadence is also the NVS snapshot cadence (rate-limited inside).
     * Rendered into one transient heap block (freed after the payload is
     * built): no resident DRAM. */
    enum { DIAG_JSON_CAP = 768, SDLOG_JSON_CAP = 384 };
    char *diag_mem = malloc(DIAG_JSON_CAP + SDLOG_JSON_CAP + PP_JSON_CAP);
    if (diag_mem != NULL) {
        if (!preview) sd_diag_persist(false);
        sd_diag_block_t db;
        sd_diag_get(&db);
        /* A worst-case counter set can exceed the slice: then the heartbeat
         * omits it (never a truncated object); `evlog` still renders all. */
        if (sd_diag_render_json(&db, diag_mem, DIAG_JSON_CAP) > 0) input.sd_diag_json = diag_mem;
        char *sdlog = diag_mem + DIAG_JSON_CAP;
        if (s_cfg.sdlog_render != NULL && s_cfg.sdlog_render(sdlog, SDLOG_JSON_CAP) > 0) {
            input.sdlog_json = sdlog;
        }
        /* health.power_protect (power_protect.h): rendered from RAM, never an
         * NVS access. In this transient block, not on the 7.5 KiB watchdog
         * stack; omitted (never truncated) if the block or the render fails. */
        char *pp = sdlog + SDLOG_JSON_CAP;
        if (power_protect_render_json(pp, PP_JSON_CAP) > 0) input.power_protect_json = pp;
    }

    /* The 2 KiB diagnostic object is transient heap memory, not watchdog stack.
     * No failed scan/build/send may consume the pending voltage range. */
    uint64_t charger_window_id = 0;
    char *charger_json = NULL;
    if (s_cfg.render_charger_diagnostics != NULL) {
        charger_json = malloc(CHARGER_DIAGNOSTICS_JSON_CAP);
        if (charger_json != NULL &&
            s_cfg.render_charger_diagnostics(charger_json, CHARGER_DIAGNOSTICS_JSON_CAP, &charger_window_id, !preview) > 0)
            input.charger_diagnostics_json = charger_json;
    }
    bool charger_included = input.charger_diagnostics_json != NULL;

    char channels[PAYLOAD_V3_MAX_ATTACHED][12];
    /* One info record PER SLOT, not one reused local. payload_v3_attached_sensor_t
     * stores borrowed pointers into these structs and the builder only reads them
     * after the loop, so a single loop-scoped `ai` made every slot alias the last
     * channel's strings — the 2026-09 soak showed both UARTs reporting one
     * sensor_id, differing only in the by-value cal_version. ~76 B/slot on the
     * 7680 B watchdog stack. */
    ambit_device_info_t infos[PAYLOAD_V3_MAX_ATTACHED];
    for (uint8_t ch = 0; ch < PAYLOAD_V3_MAX_ATTACHED; ++ch) {
        const size_t slot = input.attached_count;
        ambit_device_info_t *ai = &infos[slot];
        if (!cmd_ambit_device_info_cached(ch, ai)) continue;
        input.attached_count++;
        snprintf(channels[slot], sizeof channels[slot], "uart_%u", (unsigned)ch);
        input.attached[slot] = (payload_v3_attached_sensor_t) {
            .present = true,
            .channel = channels[slot],
            .sensor_id = ai->device_id,
            .firmware = ai->fw_version,
            .hardware_revision = ai->hw_rev,
            .name = ai->ambit_name,
            /* Calibration is optional in telemetry cache references. A failed
             * calibration fetch must not masquerade as CRC 00000000. */
            .cal_version_present = ai->tick_factor > 0.0f,
            .cal_version = ai->cal_version,
        };
    }

    char build_error[96];
    bool built = payload_v3_build_telemetry(payload, PAYLOAD_V3_TELEMETRY_CAP, &input,
                                            build_error, sizeof build_error);
    if (!built && (input.attached_count > 0 || input.sd_diag_json != NULL)) {
        /* A malformed/stale peripheral cache must not silence the gateway's
         * only firmware-owned health event. Retry without the optional attached
         * sensor references (and the optional SD diag objects, which a
         * worst-case counter set could push over the budget); the DEVICE_INFO
         * path and `evlog` still report them, and a later heartbeat restores them. */
        ESP_LOGW(TAG, "telemetry build retry without optional parts: %s", build_error);
        input.attached_count = 0;
        input.sd_diag_json = input.sdlog_json = NULL;
        built = payload_v3_build_telemetry(payload, PAYLOAD_V3_TELEMETRY_CAP, &input,
                                           build_error, sizeof build_error);
    }
    if (!built && input.charger_diagnostics_json != NULL) {
        /* Diagnostic growth or damage must never silence gateway liveness. */
        input.charger_diagnostics_json = NULL;
        charger_included = false;
        built = payload_v3_build_telemetry(payload, PAYLOAD_V3_TELEMETRY_CAP, &input,
                                           build_error, sizeof build_error);
    }
    free(charger_json);
    free(diag_mem);                    /* rendered into the payload (or unused) */
    input.sd_diag_json = input.sdlog_json = input.power_protect_json = NULL;
    if (!built) {
        free(payload);
        return make_result(ESP_ERR_INVALID_SIZE, "telemetry build failed: %s", build_error);
    }

    if (preview) {
        *preview_out = payload; /* caller frees; no store/publish/ack below */
        return make_result(ESP_OK, "preview only: synthetic measure_id=0");
    }

    measurement_event_desc_t d = {
        .measure_id    = mid,
        .device        = s_mac_str,
        .tag           = MEASUREMENT_TAG_TELEMETRY,
        .start_ms      = now,
        .end_ms        = now,
        .payload_json  = payload,
    };
    if (direct) {
        telemetry_publish_config_t config = {
            .publish = s_cfg.publish, .topic = s_cfg.topic_root,
            .device_id = s_mac_str, .device_name = s_cfg.device_name,
            .device_version = s_cfg.device_version, .device_firmware = s_cfg.device_firmware,
            .timezone = current_timezone(), .provenance = s_cfg.schedule_provenance,
        };
        err = telemetry_publish(&config, payload, now,
                                s.power_valid ? s.power.battery_mv : 0);
    } else {
        err = s_cfg.store_event(&d);
    }
    free(payload);
    if (err != ESP_OK) {
        return make_result(err, "telemetry delivery failed: %s", esp_err_to_name(err));
    }
    if (charger_included && s_cfg.ack_charger_diagnostics != NULL)
        s_cfg.ack_charger_diagnostics(charger_window_id);
    return make_result(ESP_OK, "TELEMETRY id=%lld gate=%s Vbat=%umV",
                       (long long)mid, s.publish_gate_open ? "OPEN" : "CLOSED",
                       (unsigned)(s.power_valid ? s.power.battery_mv : 0));
}

cmd_result_t cmd_store_status_event(void)
{
    return emit_status_event(false, NULL);
}

cmd_result_t cmd_publish_status_event(void)
{
    return emit_status_event(true, NULL);
}

cmd_result_t cmd_preview_status_json(char **out)
{
    if (out == NULL) return make_result(ESP_ERR_INVALID_ARG, "preview: null output");
    return emit_status_event(false, out);
}

/* ── ambyte.log/1: captured error lines (diag_log.h) ──────────────────────
 * Producer, not publisher: the record joins the FIFO like any measurement and
 * leaves through the windowed QoS1 publisher (at-least-once; a duplicate after
 * a lost PUBACK is acceptable, a skip never happens). The 4 KiB build buffer
 * is a transient heap block in the watchdog task — never touched by the hook,
 * which only ever sees diag_log's static ring. */
cmd_result_t cmd_store_log_event(void)
{
    if (!s_initialized || s_cfg.store_event == NULL || s_cfg.next_id == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "persistence not available");
    }
    const int64_t up_us = esp_timer_get_time();
    const int64_t utc_ms = now_ms();
    /* Same 2024 validity floor as SNTP/publisher: a clock below it has never
     * been set, and lines must then carry utc_ms:null rather than 1970. */
    const bool clock_valid = utc_ms >= CLOCK_TRUST_VALID_FLOOR_S * 1000LL;
    if (clock_valid) diag_log_note_clock_valid(up_us);

    diag_log_batch_t batch;
    if (!diag_log_seal(&batch, up_us)) {
        return make_result(ESP_ERR_NOT_FOUND, "no log lines to store");
    }
    char *payload = malloc(DIAG_LOG_RECORD_CAP + 1U);
    if (payload == NULL) {
        diag_log_unseal();
        return make_result(ESP_ERR_NO_MEM, "log record buffer alloc failed");
    }
    int64_t mid = 0;
    esp_err_t err = s_cfg.next_id(&mid);
    if (err != ESP_OK) {
        free(payload);
        diag_log_unseal();
        return make_result(err, "next_id failed: %s", esp_err_to_name(err));
    }
    const diag_log_render_ctx_t ctx = {
        .measure_id = mid, .device = s_mac_str, .observed_utc_ms = utc_ms,
        .boot_count = diag_boot_count(), .now_uptime_us = up_us,
        .clock_valid = clock_valid, .now_utc_ms = utc_ms,
    };
    if (diag_log_render(&batch, &ctx, payload, DIAG_LOG_RECORD_CAP + 1U) < 0) {
        free(payload);
        diag_log_unseal();
        return make_result(ESP_ERR_INVALID_SIZE, "log record render failed");
    }
    const measurement_event_desc_t d = {
        .measure_id = mid, .device = s_mac_str, .tag = MEASUREMENT_TAG_LOG,
        .start_ms = utc_ms, .end_ms = utc_ms, .payload_json = payload,
    };
    err = s_cfg.store_event(&d);
    free(payload);
    if (err != ESP_OK) {
        diag_log_unseal();          /* every line stays for the next minute */
        return make_result(err, "log record store failed: %s", esp_err_to_name(err));
    }
    diag_log_commit(&batch, up_us);
    return make_result(ESP_OK, "LOG id=%lld lines=%u dropped=%u rate_limited=%u",
                       (long long)mid, (unsigned)batch.used, (unsigned)batch.dropped,
                       (unsigned)batch.rate_limited);
}

/* Last battery voltage latched from any successful charger read (power gate /
 * status report). 0 = never read. Probe for the status-LED blinker. */
uint32_t device_commands_last_battery_mv(void)
{
    return s_last_batt_mv;
}

cmd_result_t cmd_uart_stream_query(uint8_t channel, const char *cmd,
                                   const char *sentinel, uint32_t timeout_ms,
                                   uart_sensor_stream_write_fn write,
                                   void *write_ctx, size_t *out_len)
{
    if (!s_initialized || s_cfg.uart_stream_query == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "UART stream query not available");
    }
    if (channel >= UART_SENSOR_NUM_CHANNELS || cmd == NULL || cmd[0] == '\0' ||
            sentinel == NULL || sentinel[0] == '\0' ||
            write == NULL || out_len == NULL || timeout_ms == 0) {
        return make_result(ESP_ERR_INVALID_ARG, "stream_query: bad args");
    }
    /* Start the one wall-clock budget before the outer transaction bracket.
     * The UART adapter passes this same absolute deadline through both mutexes,
     * wake, sensor read, and sink delivery instead of restarting timeout_ms at
     * each layer. */
    const int64_t deadline_us = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    sensor_transaction_begin();
    esp_err_t err = s_cfg.uart_stream_query(channel, cmd, "\n", sentinel,
                                            write, write_ctx, out_len, deadline_us);
    sensor_transaction_end();
    if (err == ESP_ERR_TIMEOUT) {
        return make_result(ESP_ERR_TIMEOUT, "stream timeout (no '%s')", sentinel ? sentinel : "");
    }
    if (err != ESP_OK) {
        return make_result(err, "stream_query ch%u failed: %s", channel, esp_err_to_name(err));
    }
    return make_result(ESP_OK, "stream ch%u: %u bytes", channel, (unsigned)*out_len);
}

void device_commands_on_mqtt_disconnect(void)
{
    /* This callback runs on esp-mqtt/sys_evt stacks and can be nested inside the
     * sync-runner's synchronous publish() failure. A 16-element detach array
     * consumed ~960 B in the review build. Detach and enqueue ONE slot per lock
     * acquisition instead: queue order remains table order, no I/O occurs under
     * the portMUX, and this frame stays small on all three callers. */
    while (true) {
        size_t detached_idx = PUBLISH_WINDOW_SLOTS;
        dc_inflight_slot_t detached = {0};
        portENTER_CRITICAL(&s_inflight_mtx);
        for (size_t i = 0; i < PUBLISH_WINDOW_SLOTS; i++) {
            if (!s_inflight[i].used) continue;
            detached_idx = i;
            detached = s_inflight[i];
            inflight_clear_locked(i);
            if (detached.msg_id < 0) early_acks_clear_locked();
            break;
        }
        portEXIT_CRITICAL(&s_inflight_mtx);
        if (detached_idx == PUBLISH_WINDOW_SLOTS) break;

        dc_ack_completion_t completion = {
            .measure_id = detached.measure_id,
            .msg_id     = detached.msg_id,
            .status     = ESP_FAIL,
            .kind       = DC_ACK_DISCONNECT,
        };
        if (!enqueue_ack_completion(&completion)) {
            portENTER_CRITICAL(&s_inflight_mtx);
            int restore_idx = !s_inflight[detached_idx].used
                ? (int)detached_idx : inflight_find_free_locked();
            if (restore_idx >= 0) s_inflight[restore_idx] = detached;
            portEXIT_CRITICAL(&s_inflight_mtx);
            /* Do not detach the restored slot again in a tight loop while the
             * queue is full. Its token remains fail-closed for the reaper. */
            break;
        }
    }
}

void device_commands_on_persistence_reset(void)
{
    /* event_log has discarded its volatile claim window after an SD reopen.
     * Atomically discard the peer correlation tokens, then reset stale queued
     * completions. The durable cursor will re-claim every unresolved record;
     * late callbacks find no msg-id match and are harmless duplicates. */
    portENTER_CRITICAL(&s_inflight_mtx);
    memset(s_inflight, 0, sizeof s_inflight);
    early_acks_clear_locked();
    s_ack_drops = 0;
    portEXIT_CRITICAL(&s_inflight_mtx);
    if (s_ack_queue != NULL) xQueueReset(s_ack_queue);
    notify_sync();
}

void device_commands_abort_inflight(void)
{
    portENTER_CRITICAL(&s_inflight_mtx);
    memset(s_inflight, 0, sizeof s_inflight);
    early_acks_clear_locked();
    portEXIT_CRITICAL(&s_inflight_mtx);
    /* CLI task versus sync-runner consumer: xQueueReset may race a consumer that
     * already peeked/applied the head. That race is benign — its final receive
     * returns INVALID_STATE, the runner retries, and rewind still owns the cursor. */
    if (s_ack_queue != NULL) xQueueReset(s_ack_queue);
    /* Deliberately does NOT mark_event_pending: the caller (evlog rewind) has
     * already moved the persistence cursor, so the event is pending by position.
     * Drop deferred completions too; a late PUBACK for the abandoned msg_id is a
     * harmless no-op because the RAM latch and event_log claim are both cleared. */
}

bool device_commands_reap_stale_inflight(int64_t max_age_ms)
{
    bool    stale = false;
    int64_t mid   = -1;
    int64_t now   = mono_ms();
    int stale_idx = -1;
    dc_inflight_slot_t detached = {0};
    portENTER_CRITICAL(&s_inflight_mtx);
    for (size_t i = 0; i < PUBLISH_WINDOW_SLOTS; i++) {
        if (s_inflight[i].used && (now - s_inflight[i].since_ms) >= max_age_ms) {
            stale = true;
            stale_idx = (int)i;
            detached = s_inflight[i];
            mid = detached.measure_id;
            inflight_clear_locked(i);
            if (detached.msg_id < 0) early_acks_clear_locked();
            break;  /* one slot per call; drain immediately loops and re-checks */
        }
    }
    portEXIT_CRITICAL(&s_inflight_mtx);

    if (stale) {
        ESP_LOGW(TAG, "reaped stale in-flight publish (id=%lld) — no PUBACK in %lld ms, will re-publish",
                 (long long)mid, (long long)max_age_ms);
        /* mid < 0 = an injected test slot (no real event): clear only. */
        if (mid >= 0 && s_cfg.mark_event_pending != NULL) {
            esp_err_t err = s_cfg.mark_event_pending(mid);
            if (err == ESP_ERR_INVALID_STATE || err == ESP_ERR_NOT_SUPPORTED) {
                /* event_log reset/offline is terminal for this volatile token.
                 * Restoring it would wedge the reaper forever; the durable
                 * cursor will replay the record when persistence is available. */
                ESP_LOGW(TAG, "discarding stale latch id=%lld after persistence reset (%s)",
                         (long long)mid, esp_err_to_name(err));
            } else if (err != ESP_OK) {
                /* Keep one retry token if persistence was temporarily busy;
                 * otherwise the claimed event-log slot could become orphaned. */
                portENTER_CRITICAL(&s_inflight_mtx);
                int restore_idx = !s_inflight[stale_idx].used
                    ? stale_idx : inflight_find_free_locked();
                if (restore_idx >= 0) s_inflight[restore_idx] = detached;
                portEXIT_CRITICAL(&s_inflight_mtx);
                return false;
            }
        }
    }
    return stale;
}

void device_commands_refusal_status(uint32_t *refusals_since_ok, int64_t *hold_remaining_ms,
                                    int64_t *last_refused_id)
{
    int64_t now = mono_ms();
    portENTER_CRITICAL(&s_inflight_mtx);
    if (refusals_since_ok)  *refusals_since_ok = s_refusals_since_ok;
    if (hold_remaining_ms)  *hold_remaining_ms = s_refusal_hold_until_ms > now ? s_refusal_hold_until_ms - now : 0;
    if (last_refused_id)    *last_refused_id = s_last_refused_id;
    portEXIT_CRITICAL(&s_inflight_mtx);
}

int64_t device_commands_ms_since_publish_ok(void)
{
    portENTER_CRITICAL(&s_inflight_mtx);
    int64_t t = s_last_publish_ok_ms;
    portEXIT_CRITICAL(&s_inflight_mtx);
    return mono_ms() - t;
}

bool device_commands_delivery_confirmed(void)
{
    portENTER_CRITICAL(&s_inflight_mtx);
    int64_t t = s_last_delivered_ms;
    portEXIT_CRITICAL(&s_inflight_mtx);
    return t != 0 && mono_ms() - t <= DC_DELIVERY_CONFIRMED_MS;
}

void device_commands_inflight_status(int *msg_id, int64_t *measure_id, int64_t *age_ms)
{
    int     mi  = -1;
    int64_t me  = -1;
    int64_t age = 0;
    int64_t now = mono_ms();
    portENTER_CRITICAL(&s_inflight_mtx);
    for (size_t i = 0; i < PUBLISH_WINDOW_SLOTS; i++) {
        if (!s_inflight[i].used) continue;
        int64_t candidate_age = now - s_inflight[i].since_ms;
        if (me < 0 || candidate_age > age) {
            mi = s_inflight[i].msg_id;
            me = s_inflight[i].measure_id;
            age = candidate_age;
        }
    }
    portEXIT_CRITICAL(&s_inflight_mtx);
    if (msg_id)     *msg_id     = mi;
    if (measure_id) *measure_id = me;
    if (age_ms)     *age_ms     = age;
}

void device_commands_window_status(size_t *slots, size_t *bytes)
{
    size_t n = 0, b = 0;
    portENTER_CRITICAL(&s_inflight_mtx);
    inflight_usage_locked(&n, &b);
    portEXIT_CRITICAL(&s_inflight_mtx);
    if (slots != NULL) *slots = n;
    if (bytes != NULL) *bytes = b;
}

void device_commands_inject_stale_inflight(void)
{
    int64_t stale_since_ms = mono_ms() - (10 * 60 * 1000);
    bool inserted = false;
    portENTER_CRITICAL(&s_inflight_mtx);
    int idx = inflight_find_free_locked();
    if (idx >= 0) {
        s_inflight[idx] = (dc_inflight_slot_t) {
            .used       = true,
            .measure_id = -1,          /* no real event — reaper touches no data */
            .msg_id     = 0x7FFFFFFF,  /* bogus id no PUBACK will ever match */
            .since_ms   = stale_since_ms,
        };
        inserted = true;
    }
    portEXIT_CRITICAL(&s_inflight_mtx);
    if (inserted) {
        ESP_LOGW(TAG, "injected fake stale in-flight slot (test hook) — expect a reap on next drain");
    } else {
        ESP_LOGW(TAG, "cannot inject stale slot: publish window is full");
    }
}

/* ── Measurement activity + narrow publish hold ─────────────────────────
 * Measurement activity retains its whole-cycle PM/telemetry semantics. The
 * sync runner normally consults publish_hold instead; the legacy escape hatch
 * switches it back to measurement_active at compile time. */
void device_commands_measurement_begin(void)
{
    /* Acquire the PM lock on the outermost begin (0->1) so light sleep can't gate
     * the UART/I2C clocks while a burst is in flight; nested begins don't re-acquire. */
    if (s_measurement_active++ == 0 && s_no_ls_lock != NULL) {
        esp_pm_lock_acquire(s_no_ls_lock);
    }
}
void device_commands_measurement_end(void)
{
    /* Release only on a genuine 1->0 transition (balances the begin acquire). */
    if (s_measurement_active > 0 && --s_measurement_active == 0 && s_no_ls_lock != NULL) {
        esp_pm_lock_release(s_no_ls_lock);
    }
    if (s_measurement_active == 0) notify_sync();  /* burst done — let the runner drain */
}
bool device_commands_measurement_active(void) { return s_measurement_active > 0; }

static void device_commands_publish_hold_begin(void)
{
    s_publish_hold++;
}

static void device_commands_publish_hold_end(void)
{
    if (s_publish_hold > 0 && --s_publish_hold == 0) {
        /* A raw transaction can end while the outer schedule measurement bracket is
         * still active. Wake the runner here so the newly narrow gate matters. */
        notify_sync();
    }
}

bool device_commands_publish_hold_active(void) { return s_publish_hold > 0; }

static void sensor_transaction_begin(void)
{
    device_commands_measurement_begin();
    device_commands_publish_hold_begin();
}

static void sensor_transaction_end(void)
{
    device_commands_publish_hold_end();
    device_commands_measurement_end();
}

uint32_t device_commands_mqtt_error_disconnects(uint32_t window_s)
{
    return s_cfg.error_disconnect_count != NULL
        ? s_cfg.error_disconnect_count(window_s) : 0;
}

/* ── UART sensor commands — raw interface (Phase 7) ─────────────── */

/* Generic binary query: sends the 8-byte `cmd` (+ optional `extra` payload)
 * to an AMBIT sensor on `channel` (0-3) using the ambit-1 ESP protocol.
 *
 * `expect_raw` selects the response mode:
 *   UART_QUERY_ACK_ONLY  — return after CMD_DONE (0xA1); no response data, no CMD_END
 *   0                    — FSM data-transfer mode: wait for structured array data via
 *                          handshake (for measurement commands 20, 21)
 *   >0                   — immediate raw response: read exactly N bytes after CMD_DONE,
 *                          then verify CMD_END (0xF0) follows (for query commands 31-34)
 *
 * Caller must free response via uart_sensor_response_free().
 * Low-level binary query used by native adapters.
 * CLI: not exposed directly (use typed ambit_* commands instead)                      */
cmd_result_t cmd_uart_query(uint8_t channel, const uint8_t cmd[8],
                            const uint8_t *extra, size_t extra_len,
                            size_t expect_raw,
                            uart_sensor_response_t *response,
                            uint32_t timeout_ms)
{
    if (!s_initialized || s_cfg.uart_query == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "UART sensors not available");
    }
    if (channel >= UART_SENSOR_NUM_CHANNELS) {
        return make_result(ESP_ERR_INVALID_ARG, "invalid channel %u", channel);
    }
    sensor_transaction_begin();
    esp_err_t err = s_cfg.uart_query(channel, cmd, extra, extra_len,
                                     expect_raw, response, timeout_ms);
    sensor_transaction_end();
    if (err != ESP_OK) {
        return make_result(err, "UART ch%u query failed: %s",
                           channel, esp_err_to_name(err));
    }
    if (expect_raw > 0) {
        return make_result(ESP_OK, "UART ch%u: %u raw bytes",
                           channel, (unsigned)response->raw_len);
    }
    return make_result(ESP_OK, "UART ch%u: %u arrays received",
                       channel, response->array_count);
}

/* Ping: send wake byte (0xAA) to the AMBIT sensor, wait for ack (0x80).
 * Result is cached for 10 seconds to avoid hammering the bus.
 * Ping one sensor channel.
 * CLI:  ping_uart <ch>                                                */
cmd_result_t cmd_uart_ping(uint8_t channel, bool *connected)
{
    if (!s_initialized || s_cfg.uart_ping == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "UART sensors not available");
    }
    if (channel >= UART_SENSOR_NUM_CHANNELS) {
        return make_result(ESP_ERR_INVALID_ARG, "invalid channel %u", channel);
    }
    sensor_transaction_begin();
    esp_err_t err = s_cfg.uart_ping(channel, connected);
    sensor_transaction_end();
    if (err != ESP_OK) {
        return make_result(err, "UART ch%u ping failed: %s",
                           channel, esp_err_to_name(err));
    }
    return make_result(ESP_OK, "AMBIT%u: %s",
                       channel + 1, *connected ? "connected" : "disconnected");
}

/* Report connection state of all 4 UART channels.
 * Return the UART transport status.
 * CLI:  uart_status                                                   */
cmd_result_t cmd_uart_status(void)
{
    if (!s_initialized || s_cfg.uart_status == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "UART sensors not available");
    }
    static const char *state_str[] = { "disconnected", "connected", "busy" };
    char buf[200];
    int pos = 0;
    for (uint8_t ch = 0; ch < UART_SENSOR_NUM_CHANNELS; ch++) {
        uart_sensor_state_t st = UART_SENSOR_DISCONNECTED;
        s_cfg.uart_status(ch, &st);
        int n = snprintf(buf + pos, sizeof(buf) - (size_t)pos,
                         "AMBIT%u:%s ", ch + 1,
                         (st < 3) ? state_str[st] : "?");
        if (n > 0 && pos + n < (int)sizeof(buf)) {
            pos += n;
        }
    }
    return make_result(ESP_OK, "%s", buf);
}

/* Generic ASCII line-oriented query — sends "<cmd><terminator>", reads one
 * line back, and discards the first line if it echoes the command verbatim.
 * Transport/diagnostic only: NEVER stores (schema-v2 rule — measurement
 * commands store, transport commands don't). See device_commands.h. */
cmd_result_t cmd_uart_text_query(uint8_t channel,
                                 const char *cmd, const char *terminator,
                                 uint32_t timeout_ms,
                                 char *out_resp, size_t resp_cap,
                                 size_t *resp_len)
{
    if (!s_initialized || s_cfg.uart_text_query == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "UART sensors not available");
    }
    if (channel >= UART_SENSOR_NUM_CHANNELS) {
        return make_result(ESP_ERR_INVALID_ARG, "invalid channel %u", channel);
    }
    if (cmd == NULL || terminator == NULL || out_resp == NULL ||
        resp_len == NULL || resp_cap < 2) {
        return make_result(ESP_ERR_INVALID_ARG, "bad args");
    }

    int64_t t0_us = esp_timer_get_time();  /* monotonic, for echo-retry budget */
    *resp_len = 0;
    out_resp[0] = '\0';

    /* First attempt — full timeout budget. */
    sensor_transaction_begin();
    esp_err_t err = s_cfg.uart_text_query(channel, cmd, terminator,
                                          out_resp, resp_cap, resp_len, timeout_ms);

    /* Echo handling: if the first line equals the sent cmd, throw it away and
     * read the next line with whatever budget is left. The line we just read
     * is already in out_resp without the terminator. */
    if (err == ESP_OK) {
        size_t cmd_len = strlen(cmd);
        if (*resp_len == cmd_len && memcmp(out_resp, cmd, cmd_len) == 0) {
            int64_t elapsed_us = esp_timer_get_time() - t0_us;
            int64_t remaining_ms = ((int64_t)timeout_ms * 1000 - elapsed_us) / 1000;
            if (remaining_ms <= 0) {
                err = ESP_ERR_TIMEOUT;
                *resp_len = 0;
                out_resp[0] = '\0';
            } else {
                /* Read another line — pass an empty cmd so nothing is re-sent. */
                *resp_len = 0;
                out_resp[0] = '\0';
                err = s_cfg.uart_text_query(channel, "", terminator,
                                            out_resp, resp_cap, resp_len,
                                            (uint32_t)remaining_ms);
            }
        }
    }
    sensor_transaction_end();

    /* On hard error (other than timeout) propagate. */
    if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
        return make_result(err, "uart_text_query ch%u failed: %s",
                           channel, esp_err_to_name(err));
    }

    if (err == ESP_ERR_TIMEOUT) {
        return make_result(ESP_ERR_TIMEOUT, "ch%u: no response within %ums",
                           channel, (unsigned)timeout_ms);
    }
    return make_result(ESP_OK, "ch%u: %u bytes", channel, (unsigned)*resp_len);
}

/* ── Typed Ambit commands ────────────────────────────────────────── *
 *
 * Each function wraps one ambit-1 ESP binary command (see ambit_protocol.h
 * for command IDs). The ambit-1 protocol is:
 *   Wake (0xAA×3) → Ack (0x80) → Header (0xA0) + 8-byte cmd [+extra]
 *   → CMD_DONE (0xA1) → [response] → [CMD_END (0xF0)]
 *
 * Four response patterns exist:
 *   ACK_ONLY  — cmds 1, 2, 10: CMD_DONE only, no CMD_END (config)
 *   RAW       — cmds 31-34:    CMD_DONE → N fixed bytes → CMD_END (query)
 *   FSM       — cmds 20, 21:   CMD_DONE → FSM handshake arrays → CMD_END (measurement)
 *   ACTION    — cmds 4-6, 17-18, 37: CMD_DONE → [work] → CMD_END (no data returned)
 * ────────────────────────────────────────────────────────────────── */

/* Helper: send an ack-only command (no response, no CMD_END) */
static cmd_result_t ambit_ack_only(uint8_t ch, const uint8_t cmd[8])
{
    if (!s_initialized || s_cfg.uart_query == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "UART sensors not available");
    }
    uart_sensor_response_t resp;
    memset(&resp, 0, sizeof(resp));
    esp_err_t err = s_cfg.uart_query(ch, cmd, NULL, 0,
                                     UART_QUERY_ACK_ONLY, &resp, 5000);
    uart_sensor_response_free(&resp);
    if (err != ESP_OK) {
        return make_result(err, "AMBIT%u cmd %u failed: %s",
                           ch + 1, cmd[0], esp_err_to_name(err));
    }
    return make_result(ESP_OK, "AMBIT%u cmd %u OK", ch + 1, cmd[0]);
}

/* Helper: send a command that returns CMD_END but no data (action) */
static cmd_result_t ambit_action(uint8_t ch, const uint8_t cmd[8],
                                 const uint8_t *extra, size_t extra_len,
                                 uint32_t timeout_ms)
{
    if (!s_initialized || s_cfg.uart_query == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "UART sensors not available");
    }
    uart_sensor_response_t resp;
    memset(&resp, 0, sizeof(resp));
    esp_err_t err = s_cfg.uart_query(ch, cmd, extra, extra_len,
                                     0, &resp, timeout_ms);
    uart_sensor_response_free(&resp);
    if (err != ESP_OK) {
        return make_result(err, "AMBIT%u cmd %u failed: %s",
                           ch + 1, cmd[0], esp_err_to_name(err));
    }
    return make_result(ESP_OK, "AMBIT%u cmd %u OK", ch + 1, cmd[0]);
}

/* Per-channel AMBIT identity + config cache. Identity/calibration is fetched
 * once via cmd 33 (see ambit_info_fetch below); gains/currents are tracked here
 * at set-time. Written from the single measurement task, so no lock as long as
 * that stays the only writer. */
#define AMBIT_INFO_NUM_CH 4


/* Inventory announcements are keyed by stable sensor identity, not channel.
 * Persist four last-delivered tuples so a transient UART reconnect, reboot, or
 * channel move does not republish acknowledged calibration. A sensor-id match
 * with changed firmware/cal CRC replaces its own slot; a fifth distinct sensor
 * evicts round-robin. Merely entering the event log is not delivery: stage the
 * tuple after store, then persist it only when that exact measure_id receives a
 * PUBACK and advances persistence. A brownout or dropped row may duplicate the
 * inventory event later, but can never suppress its only cloud copy. The measurement
 * measurement task stages while sync_runner acknowledges, so both operations
 * share the dedicated mutex created during device_commands_init(). */
#define AMBIT_ANNOUNCE_SLOTS AMBIT_ANNOUNCEMENT_SLOTS
_Static_assert(AMBIT_INFO_NUM_CH == AMBIT_ANNOUNCEMENT_SLOTS,
               "announcement tuple capacity must match physical channels");

static int ambit_announce_slot(const ambit_device_info_t *info, bool *unchanged)
{
    ambit_announcement_tuple_t candidate = {
        .valid = true,
        .cal_version = info->cal_version,
    };
    snprintf(candidate.sensor_id, sizeof candidate.sensor_id, "%s", info->device_id);
    snprintf(candidate.firmware, sizeof candidate.firmware, "%s", info->fw_version);
    const char *attached[AMBIT_ANNOUNCE_SLOTS] = {0};
    ambit_device_info_t identities[AMBIT_ANNOUNCE_SLOTS];
    for (size_t i = 0; i < AMBIT_ANNOUNCE_SLOTS; ++i) {
        if (cmd_ambit_device_info_cached((uint8_t)i, &identities[i])) attached[i] = identities[i].device_id;
    }
    if (s_ambit_announcement_mutex == NULL ||
        xSemaphoreTake(s_ambit_announcement_mutex,
                       pdMS_TO_TICKS(5000)) != pdTRUE) return -1;
    const int slot = (int)ambit_announcement_select(
        &s_ambit_announcements, &candidate, attached, unchanged);
    xSemaphoreGive(s_ambit_announcement_mutex);
    return slot;
}

static esp_err_t ambit_announce_stage(int slot, const ambit_device_info_t *info,
                                     int64_t measure_id)
{
    if (slot < 0 || slot >= (int)AMBIT_ANNOUNCE_SLOTS) return ESP_ERR_INVALID_ARG;
    ambit_announcement_tuple_t tuple = {
        .valid = true,
        .cal_version = info->cal_version,
    };
    snprintf(tuple.sensor_id, sizeof tuple.sensor_id, "%s", info->device_id);
    snprintf(tuple.firmware, sizeof tuple.firmware, "%s", info->fw_version);
    if (s_ambit_announcement_mutex == NULL ||
        xSemaphoreTake(s_ambit_announcement_mutex,
                       pdMS_TO_TICKS(5000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    esp_err_t err = ambit_announcement_stage(
        &s_ambit_announcements, (size_t)slot, &tuple, measure_id);
    xSemaphoreGive(s_ambit_announcement_mutex);
    return err;
}

/* Missing calibration is retried by the idle inventory worker. A cache lookup
 * during another leaf's acquisition must never attempt a late UART read. */
#define AMBIT_CAL_FETCH_TRIES 3
#define AMBIT_CAL_RETRY_DELAY_MS 150

/* Cmd 1 — Set photodetector gains on the ADPD6100.
 * Values 1-6 map to gain levels (0 = skip / keep current).
 * Must be called before cmd_ambit_config_detector() or cmd_ambit_run().
 * Native AMBIT gain configuration primitive. */
cmd_result_t cmd_ambit_set_gains(uint8_t ch, uint8_t fluo, uint8_t fluoref,
                                  uint8_t ir, uint8_t irref,
                                  uint8_t sun, uint8_t leaf)
{
    uint8_t cmd[8] = { AMBIT_CMD_SET_GAINS, fluo, fluoref, ir, irref, sun, leaf, 0 };
    cmd_result_t r = ambit_ack_only(ch, cmd);
    /* Track at set-time — the AMBIT has no read-back, and we're the only setter,
     * so this stays authoritative for the event metadata. */
    if (r.status == ESP_OK && ch < AMBIT_INFO_NUM_CH) {
        const uint8_t gains[6] = {fluo, fluoref, ir, irref, sun, leaf};
        sensor_inventory_config(ch, gains, NULL);
    }
    return r;
}

/* Cmd 2 — Set LED drive currents (0-126).
 * i620 = 620nm pulsed, i720 = 720nm pulsed, ir = far-red DC.
 * Must be called before cmd_ambit_config_detector() or cmd_ambit_run().
 * Native AMBIT current configuration primitive. */
cmd_result_t cmd_ambit_set_currents(uint8_t ch, uint8_t i620, uint8_t i720,
                                     uint8_t ir)
{
    uint8_t cmd[8] = { AMBIT_CMD_SET_CURRENTS, i620, i720, ir, 0, 0, 0, 0 };
    cmd_result_t r = ambit_ack_only(ch, cmd);
    if (r.status == ESP_OK && ch < AMBIT_INFO_NUM_CH) {
        const uint8_t currents[3] = {i620, i720, ir};
        sensor_inventory_config(ch, NULL, currents);
    }
    return r;
}

/* Cmd 10 — Apply stored gains and currents to the ADPD6100 detector.
 * Configures the detector into ARRAY_MODE1. Call after set_gains/set_currents,
 * or omit if cmd_ambit_run() auto-configures when mode differs.
 * Native AMBIT detector configuration primitive. */
cmd_result_t cmd_ambit_config_detector(uint8_t ch)
{
    uint8_t cmd[8] = { AMBIT_CMD_CONFIG_DETECTOR, 0, 0, 0, 0, 0, 0, 0 };
    return ambit_ack_only(ch, cmd);
}

/* Cmd 32 — Read leaf and chip temperature from the MLX90632 IR sensor.
 * Returns temperatures in Celsius (ambit sends int16 × 10, we divide).
 * Response: 4 bytes (2 × int16_t little-endian).
 * Read leaf and chip temperature.
 * CLI:  ambit_temp <ch>                                               */
cmd_result_t cmd_ambit_get_temp(uint8_t ch, float *leaf_temp, float *chip_temp)
{
    if (!s_initialized || s_cfg.uart_query == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "UART sensors not available");
    }
    uint8_t cmd[8] = { AMBIT_CMD_GET_TEMP, 0, 0, 0, 0, 0, 0, 0 };
    uart_sensor_response_t resp;
    memset(&resp, 0, sizeof(resp));
    esp_err_t err = s_cfg.uart_query(ch, cmd, NULL, 0,
                                     AMBIT_RESP_TEMP_SIZE, &resp, 5000);
    if (err != ESP_OK || resp.raw == NULL || resp.raw_len < AMBIT_RESP_TEMP_SIZE) {
        uart_sensor_response_free(&resp);
        sensor_command_failed(&resp, err);
        return make_result(err != ESP_OK ? err : ESP_FAIL,
                           "AMBIT%u get_temp failed", ch + 1);
    }
    int16_t t1, t2;
    memcpy(&t1, resp.raw + 0, 2);
    memcpy(&t2, resp.raw + 2, 2);
    if (leaf_temp) *leaf_temp = (float)t1 / 10.0f;
    if (chip_temp) *chip_temp = (float)t2 / 10.0f;
    uart_sensor_response_free(&resp);
    return make_result(ESP_OK, "AMBIT%u T=%.1fC chip=%.1fC",
                       ch + 1, (float)t1 / 10.0f, (float)t2 / 10.0f);
}

/* Cmd 31 — Read spectral channels from the AS7341 and compute PAR.
 * Response: 24 bytes = 10 × uint16 channels + 1 × float32 PAR.
 * Read spectrum and PAR.
 * CLI:  ambit_spec <ch>                                               */
cmd_result_t cmd_ambit_get_spec(uint8_t ch, uint16_t spec[10], float *par)
{
    if (!s_initialized || s_cfg.uart_query == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "UART sensors not available");
    }
    uint8_t cmd[8] = { AMBIT_CMD_GET_SPEC, 0, 0, 0, 0, 0, 0, 0 };
    uart_sensor_response_t resp;
    memset(&resp, 0, sizeof(resp));
    esp_err_t err = s_cfg.uart_query(ch, cmd, NULL, 0,
                                     AMBIT_RESP_SPEC_SIZE, &resp, 5000);
    if (err != ESP_OK || resp.raw == NULL || resp.raw_len < AMBIT_RESP_SPEC_SIZE) {
        uart_sensor_response_free(&resp);
        sensor_command_failed(&resp, err);
        return make_result(err != ESP_OK ? err : ESP_FAIL,
                           "AMBIT%u get_spec failed", ch + 1);
    }
    /* spec[0..9] are uint16 channels, spec[10..11] hold a float (PAR) */
    if (spec) memcpy(spec, resp.raw, 20);
    if (par)  memcpy(par, resp.raw + 20, 4);
    uart_sensor_response_free(&resp);
    return make_result(ESP_OK, "AMBIT%u spectrum OK", ch + 1);
}

/* Cmd 35 — get_spec_raw (AMBIT fw >= 1.2.0): the same AS7341 read as cmd 31,
 * reported as unscaled counts + the exposure they were taken under (atime,
 * astep, per-bank gain ordinals) + saturation/clip masks + the three-tier
 * calibrated spectrum and PAR. Response: 80 bytes, byte-explicit
 * little-endian (layout in ambit_protocol.h next to ambit_spec_raw_t).
 *
 * Decoded field by field rather than blitted: the frame is padding-free by
 * construction, but the point of a byte-explicit layout is that neither side
 * depends on the other's struct alignment. memcpy of the multi-byte fields is
 * exact because the S3 is little-endian like the sender.
 *
 * The frame's `par` is NOT cmd 31's PAR (spec_coef * legacy integer weights);
 * it is par_slope * (par_weight . basic_counts) + par_intercept. Callers must
 * keep the two under different schemas (ambit.spectrum/1 vs /2).
 *
 * An older AMBIT logs "Bad command" and sends nothing, so an unsupported
 * firmware surfaces here as the query timeout, not as an error frame. The
 * schedule action gates on the cached firmware version to avoid paying that
 * 5 s per read; this primitive just reports it.
 * CLI:  ambit_spec_raw <ch>                                           */
cmd_result_t cmd_ambit_get_spec_raw(uint8_t ch, ambit_spec_raw_t *out)
{
    if (!s_initialized || s_cfg.uart_query == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "UART sensors not available");
    }
    uint8_t cmd[8] = { AMBIT_CMD_GET_SPEC_RAW, 0, 0, 0, 0, 0, 0, 0 };
    uart_sensor_response_t resp;
    memset(&resp, 0, sizeof(resp));
    esp_err_t err = s_cfg.uart_query(ch, cmd, NULL, 0,
                                     AMBIT_RESP_SPEC_RAW_SIZE, &resp, 5000);
    if (err != ESP_OK || resp.raw == NULL || resp.raw_len < AMBIT_RESP_SPEC_RAW_SIZE) {
        uart_sensor_response_free(&resp);
        sensor_command_failed(&resp, err);
        return make_result(err != ESP_OK ? err : ESP_FAIL,
                           "AMBIT%u get_spec_raw failed (needs AMBIT fw >= 1.2.0)", ch + 1);
    }
    const uint8_t *b = resp.raw;
    if (b[0] != AMBIT_SPEC_RAW_FORMAT) {
        /* A format bump means the layout below is wrong for this frame; refuse
         * rather than publish misaligned counts as science data. */
        unsigned fmt = b[0];
        uart_sensor_response_free(&resp);
        return make_result(ESP_ERR_INVALID_VERSION,
                           "AMBIT%u get_spec_raw frame format %u unsupported (want %u)",
                           ch + 1, fmt, (unsigned)AMBIT_SPEC_RAW_FORMAT);
    }
    ambit_spec_raw_t f;
    memset(&f, 0, sizeof f);
    f.format    = b[0];
    f.atime     = b[1];
    f.gain_low  = b[2];
    f.gain_high = b[3];
    memcpy(&f.astep,     b + 4,  2);
    memcpy(&f.flags,     b + 6,  2);
    memcpy(&f.sat_mask,  b + 8,  2);
    memcpy(&f.clip_mask, b + 10, 2);
    memcpy(f.raw,        b + 12, sizeof f.raw);    /* 10 x u16 -> ends at 32 */
    memcpy(f.chan,       b + 32, sizeof f.chan);   /* 10 x f32 -> ends at 72 */
    memcpy(&f.par,       b + 72, 4);
    memcpy(&f.par_tier2, b + 76, 4);
    uart_sensor_response_free(&resp);
    if (out) *out = f;
    return make_result(ESP_OK, "AMBIT%u spectrum raw OK PAR=%.2f flags=0x%04x",
                       ch + 1, (double)f.par, (unsigned)f.flags);
}

/* Cmd 34 — Extended temperature read: two leaf algorithms + chip + 4 raw
 * MLX90632 register values for diagnostics.
 * Response: 14 bytes (7 × int16_t: leaf*10, leaf1*10, chip*10, a1..a4).
 * Read the raw temperature response. */
cmd_result_t cmd_ambit_get_temp_raw(uint8_t ch, float *leaf, float *leaf1,
                                     float *chip, int16_t raw[4])
{
    if (!s_initialized || s_cfg.uart_query == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "UART sensors not available");
    }
    uint8_t cmd[8] = { AMBIT_CMD_GET_TEMP_RAW, 0, 0, 0, 0, 0, 0, 0 };
    uart_sensor_response_t resp;
    memset(&resp, 0, sizeof(resp));
    esp_err_t err = s_cfg.uart_query(ch, cmd, NULL, 0,
                                     AMBIT_RESP_TEMP_RAW_SIZE, &resp, 5000);
    if (err != ESP_OK || resp.raw == NULL || resp.raw_len < AMBIT_RESP_TEMP_RAW_SIZE) {
        uart_sensor_response_free(&resp);
        sensor_command_failed(&resp, err);
        return make_result(err != ESP_OK ? err : ESP_FAIL,
                           "AMBIT%u get_temp_raw failed", ch + 1);
    }
    int16_t vals[7];
    memcpy(vals, resp.raw, 14);
    if (leaf)  *leaf  = (float)vals[0] / 10.0f;
    if (leaf1) *leaf1 = (float)vals[1] / 10.0f;
    if (chip)  *chip  = (float)vals[2] / 10.0f;
    if (raw) {
        raw[0] = vals[3]; raw[1] = vals[4];
        raw[2] = vals[5]; raw[3] = vals[6];
    }
    uart_sensor_response_free(&resp);
    return make_result(ESP_OK, "AMBIT%u T=%.1f/%.1f/%.1fC",
                       ch + 1, (float)vals[0]/10.f, (float)vals[1]/10.f, (float)vals[2]/10.f);
}

/* Cmd 33 — Retrieve sensor identity/calibration data.
 *   info_type=1: ambit_calibration_t (~136 B) — name, MLX coefficients,
 *                ADPD offsets, actinic/spec coefficients, emissivity
 *   info_type=2: ambit_fw_info_t (~48 B) — FW version, MAC, build date
 *   info_type=3: ambit_metadata_t (~248 B) — GPS, altitude, user notes
 * Raw struct bytes are copied into `out`. Struct layouts defined in
 * ambit_protocol.h (must match ambit-1 nvs1.h on ESP32 Xtensa alignment).
 * Read an AMBIT information block.
 * CLI:  ambit_info <ch> <1|2|3>                                       */
cmd_result_t cmd_ambit_get_info(uint8_t ch, uint8_t info_type,
                                 uint8_t *out, size_t out_size, size_t *out_len)
{
    if (!s_initialized || s_cfg.uart_query == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "UART sensors not available");
    }
    size_t expect = 0;
    switch (info_type) {
    case AMBIT_INFO_CALIBRATION: expect = sizeof(ambit_calibration_t); break;
    case AMBIT_INFO_FW:          expect = sizeof(ambit_fw_info_t);     break;
    case AMBIT_INFO_METADATA:    expect = sizeof(ambit_metadata_t);    break;
    default:
        return make_result(ESP_ERR_INVALID_ARG, "info_type must be 1-3");
    }

    uint8_t cmd[8] = { AMBIT_CMD_GET_INFO, info_type, 0, 0, 0, 0, 0, 0 };
    uart_sensor_response_t resp;
    memset(&resp, 0, sizeof(resp));
    esp_err_t err = s_cfg.uart_query(ch, cmd, NULL, 0, expect, &resp, 5000);
    if (err != ESP_OK || resp.raw == NULL) {
        uart_sensor_response_free(&resp);
        return make_result(err != ESP_OK ? err : ESP_FAIL,
                           "AMBIT%u get_info(%u) failed", ch + 1, info_type);
    }
    size_t copy = resp.raw_len < out_size ? resp.raw_len : out_size;
    if (out && copy > 0) memcpy(out, resp.raw, copy);
    if (out_len) *out_len = resp.raw_len;
    uart_sensor_response_free(&resp);
    return make_result(ESP_OK, "AMBIT%u info(%u): %u bytes",
                       ch + 1, info_type, (unsigned)resp.raw_len);
}

/* ── Cached AMBIT device identity (deviceID / fw_version / cal_version) ──────
 * The cache + setters live above (near cmd_ambit_set_gains); below is the
 * one-time fetch that fills identity/calibration and announces it. */

/* Emit one ambit.device/1 event (tag DEVICE_INFO, channel uart_<ch>) carrying
 * complete identity and calibration only when the persisted stable tuple
 * changes. Best-effort: a store failure must not fail the identity fetch. */
#define AMBIT_DEVICE_PAYLOAD_CAP 1536U
static bool ambit_emit_device_info(uint8_t ch, const ambit_device_info_t *e,
                                   const ambit_calibration_t *cal, bool have_cal)
{
    if (s_cfg.store_event == NULL || s_cfg.next_id == NULL || !have_cal || cal == NULL)
        return false; /* ambit.device/1 never permits a partial calibration object. */
    bool unchanged = false;
    const int announce_slot = ambit_announce_slot(e, &unchanged);
    if (unchanged) return true;

    int64_t mid = 0;
    if (s_cfg.next_id(&mid) != ESP_OK) return false;
    char chan[12];
    snprintf(chan, sizeof chan, "uart_%u", (unsigned)ch);
    const int64_t observed = now_ms();
    payload_v3_device_input_t input = {
        .measure_id = mid,
        .channel = chan,
        .device = e->ambit_name[0] ? e->ambit_name : "ambit",
        .observed_utc_ms = observed,
        .sensor_id = e->device_id,
        .name = e->ambit_name[0] ? e->ambit_name : "ambit",
        .firmware = e->fw_version,
        .hardware_revision = e->hw_rev,
        .cal_version = e->cal_version,
        .temp_offset = cal->temp_offset,
        .temp_slope = cal->temp_slope,
        .actinic_coef = cal->actinic_coef,
        .spec_coef = cal->spec_coef,
        .act = {cal->act_50, cal->act_100, cal->act_150, cal->act_200, cal->act_250},
        .mlx_emissivity = cal->mlx_emissivity,
        .sun_coef = cal->sun_coef,
        .tick_factor = cal->tick_factor,
    };
    memcpy(input.mlx_coef, cal->mlx_coef, sizeof input.mlx_coef);
    memcpy(input.adpd, cal->adpd, sizeof input.adpd);
    /* This path may run inside the deep measurement→late-calibration
     * recovery chain. Keep the bounded device object off that 8-KiB task
     * stack; ownership remains local and event storage consumes it
     * synchronously before free, so no persistent cross-caller scratch races. */
    char *payload = malloc(AMBIT_DEVICE_PAYLOAD_CAP);
    if (payload == NULL) {
        ESP_LOGW(TAG, "AMBIT%u device object allocation failed", ch + 1);
        return false;
    }
    char build_error[96];
    if (!payload_v3_build_device(payload, AMBIT_DEVICE_PAYLOAD_CAP, &input,
                                 build_error, sizeof build_error)) {
        ESP_LOGW(TAG, "AMBIT%u device object build failed: %s", ch + 1, build_error);
        free(payload);
        return false;
    }
    measurement_event_desc_t d = {
        .measure_id   = mid,
        .channel      = chan,
        .device       = (e->ambit_name[0] != '\0') ? e->ambit_name : "ambit",
        .tag          = MEASUREMENT_TAG_DEVICE_INFO,
        .cmd_raw      = "get_info",
        .start_ms     = observed,
        .end_ms       = observed,
        .payload_json = payload,
    };
    const bool stored = s_cfg.store_event(&d) == ESP_OK;
    free(payload);
    if (stored) {
        esp_err_t stage_err = ambit_announce_stage(announce_slot, e, mid);
        if (stage_err != ESP_OK) {
            ESP_LOGW(TAG, "AMBIT%u announcement tuple staging failed: %s",
                     ch + 1, esp_err_to_name(stage_err));
        }
        notify_sync();
        ESP_LOGI(TAG, "AMBIT%u ambit.device/1 stored (%s cal=%08lx)",
                 ch + 1, e->ambit_name, (unsigned long)e->cal_version);
    }
    return stored;
}

_Static_assert(sizeof(ambit_calibration_t) == SENSOR_CAL_BYTES, "frozen calibration layout");
_Static_assert(sizeof(ambit_fw_info_t) == 48, "frozen firmware layout");
static portMUX_TYPE s_sensor_cache_mux = portMUX_INITIALIZER_UNLOCKED;
static void inventory_lock(void) { portENTER_CRITICAL(&s_sensor_cache_mux); }
static void inventory_unlock(void) { portEXIT_CRITICAL(&s_sensor_cache_mux); }
static int64_t inventory_now(void) { return esp_timer_get_time(); }
static int64_t inventory_utc(void) { return now_ms(); }
static void inventory_yield(uint32_t ms) { vTaskDelay(pdMS_TO_TICKS(ms) ? pdMS_TO_TICKS(ms) : 1); }
static uint8_t inventory_clock(bool *suspect)
{
    const char *source = NULL; clock_trust_get_status(&source, suspect);
    return source && !strcmp(source, "rtc") ? 1 : source && !strcmp(source, "hwm") ? 2 : source && !strcmp(source, "sntp") ? 3 : 0;
}
extern void sched_resource_sample(void) __attribute__((weak));
static void inventory_sample(void) { if (sched_resource_sample) sched_resource_sample(); }
static bool inventory_announce(uint8_t ch, const ambit_device_info_t *e, const void *raw)
{
    ambit_calibration_t cal; memcpy(&cal, raw, sizeof cal);
    return ambit_emit_device_info(ch, e, &cal, true);
}
void device_commands_sensors_start(sensor_inspect_fn_t inspect, sensor_recover_fn_t recover, void (*wake)(void))
{
    const sensor_inventory_ports_t ports = {.now_us = inventory_now, .utc_ms = inventory_utc,
        .clock = inventory_clock, .lock = inventory_lock, .unlock = inventory_unlock,
        .yield_ms = inventory_yield, .wake = wake, .sample = inventory_sample,
        .inspect = inspect, .recover = recover, .announce = inventory_announce};
    uint64_t boot = (uint64_t)esp_random() << 32 | esp_random();
    while (!boot) boot = (uint64_t)esp_random() << 32 | esp_random();
    sensor_inventory_init(&ports, boot);
}
static esp_err_t ambit_info_fetch(uint8_t ch)
{
    /* Preserve the legacy lazy discovery path before an acquisition. The
     * bank veto prevents idle refresh from interleaving its three blocks. */
    if (sensor_inventory_blocked(ch)) return ESP_ERR_INVALID_STATE;
    sensor_inventory_veto_begin();
    if (!sensor_inventory_legacy_read_begin(ch)) { sensor_inventory_veto_end(); return ESP_ERR_INVALID_STATE; }
    ambit_fw_info_t fw; size_t got = 0;
    cmd_result_t r = cmd_ambit_get_info(ch, AMBIT_INFO_FW, (uint8_t *)&fw, sizeof fw, &got);
    esp_err_t result = r.status;
    if (result == ESP_OK && !sensor_inventory_accept(ch, 2, &fw, got)) result = ESP_FAIL;
    if (result == ESP_OK) {
        for (int attempt = 0; attempt < AMBIT_CAL_FETCH_TRIES; ++attempt) {
            if (attempt) vTaskDelay(pdMS_TO_TICKS(AMBIT_CAL_RETRY_DELAY_MS));
            ambit_calibration_t cal; got = 0;
            r = cmd_ambit_get_info(ch, AMBIT_INFO_CALIBRATION, (uint8_t *)&cal, sizeof cal, &got);
            if (r.status == ESP_OK && sensor_inventory_accept(ch, 1, &cal, got)) break;
        }
    }
    sensor_inventory_legacy_read_end();
    sensor_inventory_veto_end();
    return result;
}
cmd_result_t cmd_ambit_device_info(uint8_t ch, ambit_device_info_t *out)
{
    if (ch >= AMBIT_INFO_NUM_CH || out == NULL) return make_result(ESP_ERR_INVALID_ARG, "device_info: bad channel/arg");
    if (!sensor_inventory_cached(ch, out)) {
        esp_err_t error = ambit_info_fetch(ch);
        if (error != ESP_OK || !sensor_inventory_cached(ch, out)) {
            memset(out, 0, sizeof *out);
            return make_result(error != ESP_OK ? error : ESP_FAIL, "AMBIT%u device_info fetch failed", ch + 1);
        }
    }
    sensor_inventory_announce_pending(ch);
    return make_result(ESP_OK, "AMBIT%u %s fw=%s cal=%08lx", ch + 1, out->device_id, out->fw_version, (unsigned long)out->cal_version);
}
bool cmd_ambit_device_info_cached(uint8_t ch, ambit_device_info_t *out)
{ return sensor_inventory_cached(ch, out); }
void cmd_ambit_device_info_invalidate(uint8_t ch)
{ sensor_inventory_invalidate(ch); }

/* This delays acquisition-owned completion checks; it is not a proof that
 * a faulty leaf has finished. Take the slower normal engine allowances and
 * the trace runner's default 15s deadline margin. Arm after query return so
 * UART/ACK waits can only postpone, never advance, a recovery exchange. */
static uint32_t ambit_run_window_ms(const uint8_t *arr, uint8_t count)
{
    uint32_t ms = 15500u + 300u * count;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *line = arr + i * 8u;
        uint32_t pulses = (uint32_t)line[2] * 256u + line[3];
        uint32_t freq = (uint32_t)line[4] * 256u + line[5];
        if (!freq) freq = 1;
        ms += (pulses * 1000u + freq - 1u) / freq;
    }
    return ms;
}

/* Cmd 21 — Run an array-mode measurement on the ADPD6100.
 * `run_arr` is a flat byte array of arr_len × 8 bytes. Each 8-byte line
 * encodes: line_type, ir_on, sample_num(H), sample_num(L), freq(H),
 * freq(L), actinic, subsampling. Max 16 lines.
 * The extra payload is sent before CMD_DONE (buffered in ambit RX FIFO).
 * Response: FSM handshake — up to 7 data arrays (env, fluor, fluoref,
 * sun, leaf, 730, 730ref), each as {index, uint32_t[], length}.
 * Typical duration: seconds to ~60s depending on sample count.
 * Run a native AMBIT protocol. */
cmd_result_t cmd_ambit_run(uint8_t ch, const uint8_t *run_arr, uint8_t arr_len,
                            uint8_t led_persist, bool allow_interrupt,
                            uart_sensor_response_t *response, uint32_t timeout_ms)
{
    if (!s_initialized || s_cfg.uart_query == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "UART sensors not available");
    }
    if (arr_len == 0 || arr_len > 16 || run_arr == NULL) {
        return make_result(ESP_ERR_INVALID_ARG, "arr_len must be 1-16");
    }
    uint64_t epoch = sensor_inventory_acquire_run(ch);
    if (!epoch) return make_result(ESP_ERR_INVALID_STATE, "AMBIT%u acquisition busy", ch + 1);
    uint8_t cmd[8] = { AMBIT_CMD_RUN, arr_len, led_persist,
                       (uint8_t)(allow_interrupt ? 1 : 0), 0, 0, 0, 0 };
    memset(response, 0, sizeof(*response));
    esp_err_t err = s_cfg.uart_query(ch, cmd, run_arr, (size_t)arr_len * 8,
                                     0, response, timeout_ms);
    if (err != ESP_OK) {
        sensor_inventory_run_window(ch, epoch, ambit_run_window_ms(run_arr, arr_len));
        sensor_command_failed(response, err);
        return make_result(err, "AMBIT%u run failed: %s",
                           ch + 1, esp_err_to_name(err));
    }
    sensor_inventory_complete_epoch(ch, epoch);
    /* Frozen cmd 21 has no error byte after CMD_DONE. A triggered abort ends
     * with CMD_END and no arrays; transport success alone is not a measurement.
     * Keep the wire protocol intact while making this visible to every caller. */
    if (response->array_count == 0U) {
        sensor_command_failed(response, err);
        return make_result(ESP_ERR_INVALID_RESPONSE, "AMBIT%u run returned no result arrays", ch + 1);
    }
    return make_result(ESP_OK, "AMBIT%u run: %u arrays",
                       ch + 1, response->array_count);
}

/* Cmd 20 — Run a multi-phase fluorescence (MPF) measurement.
 * `length` = total measurement points (uint16, encoded as [1]<<7 | [2]),
 * `interval` = sampling interval, `change_act`/`act` = actinic control.
 * Response: FSM handshake data arrays (same as cmd 21).
 * Run the native MPF protocol. */
cmd_result_t cmd_ambit_run_mpf(uint8_t ch, uint16_t length, uint8_t interval,
                                bool change_act, uint8_t act,
                                uart_sensor_response_t *response, uint32_t timeout_ms)
{
    if (!s_initialized || s_cfg.uart_query == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "UART sensors not available");
    }
    uint64_t epoch = sensor_inventory_acquire_run(ch);
    if (!epoch) return make_result(ESP_ERR_INVALID_STATE, "AMBIT%u acquisition busy", ch + 1);
    uint8_t cmd[8] = { AMBIT_CMD_RUN_MPF,
                       (uint8_t)(length >> 7), (uint8_t)(length & 0x7F),
                       interval, (uint8_t)(change_act ? 1 : 0), act, 0, 0 };
    memset(response, 0, sizeof(*response));
    esp_err_t err = s_cfg.uart_query(ch, cmd, NULL, 0, 0, response, timeout_ms);
    if (err != ESP_OK) {
        uint32_t period = (uint32_t)interval * 100u;
        sensor_inventory_run_window(ch, epoch, 15500u + (uint32_t)length * (period > 100u ? period : 100u));
        sensor_command_failed(response, err);
        return make_result(err, "AMBIT%u run_mpf failed: %s",
                           ch + 1, esp_err_to_name(err));
    }
    sensor_inventory_complete_epoch(ch, epoch);
    return make_result(ESP_OK, "AMBIT%u mpf: %u arrays",
                       ch + 1, response->array_count);
}

/* ── Parallel measurement protocol (trigger → poll → fetch) ─────────────────
 * Lets the host start a run on every AMBIT back-to-back and collect them
 * afterwards, instead of blocking the whole run per channel. The four C3s
 * measure concurrently; the host only ever holds the (single shared) bus for a
 * short trigger/poll/fetch transaction. These deliberately do NOT bracket the
 * measurement gate — the schedule runner asserts it once across the cycle. */

/* Cmd 22 — Trigger an async (retained) run. Same payload as cmd 21; the ambit
 * acks CMD_DONE (ACK_ONLY) and then runs into its own buffers, staying silent
 * until FETCH. Keep timeout_ms short — this only covers wake + ack. */
cmd_result_t cmd_ambit_trigger(uint8_t ch, const uint8_t *run_arr, uint8_t arr_len,
                               uint8_t led_persist, bool allow_interrupt,
                               uint32_t timeout_ms)
{
    if (!s_initialized || s_cfg.uart_query == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "UART sensors not available");
    }
    if (arr_len == 0 || arr_len > 16 || run_arr == NULL) {
        return make_result(ESP_ERR_INVALID_ARG, "arr_len must be 1-16");
    }
    uint64_t epoch = sensor_inventory_acquire_run(ch);
    if (!epoch) return make_result(ESP_ERR_INVALID_STATE, "AMBIT%u acquisition busy", ch + 1);
    uint8_t cmd[8] = { AMBIT_CMD_RUN_START, arr_len, led_persist,
                       (uint8_t)(allow_interrupt ? 1 : 0), 0, 0, 0, 0 };
    uart_sensor_response_t resp;
    memset(&resp, 0, sizeof(resp));
    esp_err_t err = s_cfg.uart_query(ch, cmd, run_arr, (size_t)arr_len * 8,
                                     UART_QUERY_ACK_ONLY, &resp, timeout_ms);
    uart_sensor_response_free(&resp);
    sensor_inventory_run_window(ch, epoch, ambit_run_window_ms(run_arr, arr_len));
    if (err != ESP_OK) {
        sensor_command_failed(&resp, err);
        return make_result(err, "AMBIT%u trigger failed: %s", ch + 1, esp_err_to_name(err));
    }
    return make_result(ESP_OK, "AMBIT%u triggered", ch + 1);
}

/* Cmd 23 — Poll async run state into *state (AMBIT_ASYNC_IDLE|DONE|ERROR). A
 * measuring ambit doesn't answer, so ESP_ERR_TIMEOUT here means "busy" — the
 * caller maps it. Keep timeout_ms short (a few wake retries) so a busy/locked
 * channel fails fast instead of spraying wake bytes at a measuring sensor. */
cmd_result_t cmd_ambit_poll(uint8_t ch, uint8_t *state, uint32_t timeout_ms)
{
    if (!s_initialized || s_cfg.uart_query == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "UART sensors not available");
    }
    if (state) *state = 0xFF;   /* unknown until the ambit answers */
    uint64_t epoch = sensor_inventory_run_epoch(ch);
    uint8_t cmd[8] = { AMBIT_CMD_STATUS, 0, 0, 0, 0, 0, 0, 0 };
    uart_sensor_response_t resp;
    memset(&resp, 0, sizeof(resp));
    esp_err_t err = s_cfg.uart_query(ch, cmd, NULL, 0,
                                     AMBIT_RESP_STATUS_SIZE, &resp, timeout_ms);
    if (err != ESP_OK || resp.raw == NULL || resp.raw_len < AMBIT_RESP_STATUS_SIZE) {
        uart_sensor_response_free(&resp);
        return make_result(err != ESP_OK ? err : ESP_FAIL,
                           "AMBIT%u poll: no answer", ch + 1);
    }
    if (state) *state = resp.raw[0];
    uint8_t st = resp.raw[0];
    if (st == AMBIT_ASYNC_ERROR || st == AMBIT_ASYNC_IDLE || st == AMBIT_ASYNC_DONE) sensor_inventory_complete_epoch(ch, epoch);
    uart_sensor_response_free(&resp);
    return make_result(ESP_OK, "AMBIT%u state=%u", ch + 1, (unsigned)st);
}

/* Cmd 24 — Fetch the retained run result. The ambit streams its buffered arrays
 * back over the FSM exactly like cmd 21, so `response` is identical to
 * cmd_ambit_run's output. timeout_ms must cover the stream (scale with size). */
cmd_result_t cmd_ambit_fetch(uint8_t ch, uart_sensor_response_t *response,
                             uint32_t timeout_ms)
{
    if (!s_initialized || s_cfg.uart_query == NULL) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "UART sensors not available");
    }
    uint64_t epoch = sensor_inventory_run_epoch(ch);
    uint8_t cmd[8] = { AMBIT_CMD_FETCH, 0, 0, 0, 0, 0, 0, 0 };
    memset(response, 0, sizeof(*response));
    esp_err_t err = s_cfg.uart_query(ch, cmd, NULL, 0, 0, response, timeout_ms);
    if (err != ESP_OK) {
        sensor_command_failed(response, err);
        return make_result(err, "AMBIT%u fetch failed: %s", ch + 1, esp_err_to_name(err));
    }
    if (response->array_count == 0U) {
        sensor_command_failed(response, err);
        return make_result(ESP_ERR_INVALID_RESPONSE, "AMBIT%u fetch: no retained result", ch + 1);
    }
    sensor_inventory_complete_epoch(ch, epoch);
    return make_result(ESP_OK, "AMBIT%u fetch: %u arrays", ch + 1, response->array_count);
}

/* Cmd 5 — Blink the AS7341 LED for visual identification.
 * `ambit_id` 0-3 selects blink pattern, `intensity` 5-253 sets brightness.
 * Blocks until blink completes (a few seconds).
 * Blink an AMBIT indicator.
 * CLI:  ambit_blink <ch> <id> <intensity>                             */
cmd_result_t cmd_ambit_blink(uint8_t ch, uint8_t ambit_id, uint8_t intensity)
{
    uint8_t cmd[8] = { AMBIT_CMD_BLINK, ambit_id, intensity, 0, 0, 0, 0, 0 };
    return ambit_action(ch, cmd, NULL, 0, 10000);
}

/* Cmd 6 — Run ADPD6100 fluorescence offset calibration.
 * Measures dark baseline and stores offsets (adpd_lit, adpd_sun, adpd_leaf,
 * adpd_730, adpd_730r) in the ambit's NVS. Factory/maintenance command.
 * Blocks for several seconds.
 * Calibrate the AMBIT baseline. */
cmd_result_t cmd_ambit_calibrate_baseline(uint8_t ch)
{
    uint8_t cmd[8] = { AMBIT_CMD_CALIBRATE_BASELINE, 0, 0, 0, 0, 0, 0, 0 };
    return ambit_action(ch, cmd, NULL, 0, 30000);
}

/* Cmd 4 — Actinic LED control and calibration.
 *   type=1: test actinics — ramps LED current (var), blocks ~6s
 *   type=2: set actinic coefficient (float packed in cmd[3..6])
 *   type=4: set spectral coefficient
 *   type=5: pulse LED at `var` current for `var2`×100 ms
 * Factory/calibration command.
 * Set AMBIT actinic output. */
cmd_result_t cmd_ambit_actinic(uint8_t ch, uint8_t type, uint8_t var, uint8_t var2)
{
    /* AMBIT cmd 4 always starts with AS_LED_OFF(). Type 0 then goes straight
     * to CMD_END, without changing calibration or enabling the LED. Type 5
     * with current 0 is NOT off: the driver clamps it to 4 mA and the pulse
     * handler calls AS_LED_ON() unconditionally. Normalize every zero-current
     * pulse here so CLI callers and runner cleanup share the true off path.
     * This works with the existing AMBIT firmware; no new wire verb is needed. */
    if (type == 5 && var == 0) {
        type = 0;
        var2 = 0;
    }
    uint8_t cmd[8] = { AMBIT_CMD_ACTINIC, type, var, var2, 0, 0, 0, 0 };
    return ambit_action(ch, cmd, NULL, 0, 15000);
}

/* Cmd 37 — Write metadata (GPS coordinates, altitude, user notes) to
 * the ambit's NVS. `metadata` should be a serialised ambit_metadata_t
 * (~248 bytes). The struct's eof_mark must be 2025 for the ambit to
 * accept the write. Data is sent as `extra` before CMD_DONE; the ambit
 * reads it from its UART RX FIFO after acknowledging.
 * Set AMBIT metadata. */
cmd_result_t cmd_ambit_set_metadata(uint8_t ch, const uint8_t *metadata, size_t len)
{
    uint8_t cmd[8] = { AMBIT_CMD_SET_METADATA, 0, 0, 0, 0, 0, 0, 0 };
    return ambit_action(ch, cmd, metadata, len, 5000);
}

/* ── AMBIT OTA-over-UART (cmds 25-28) ───────────────────────────────────────
 * Each command sends its 8-byte header (+ optional chunk payload) and reads the
 * AMBIT's 1-byte status reply (DONE + status + END). The ambit_ota component
 * orchestrates begin → data* → end; these only frame one exchange. */

static uint16_t ambit_crc16_ccitt(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (uint8_t b = 0; b < 8; b++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

/* Send one OTA command (cmd[8] + optional extra) and read the 1-byte status.
 * `admit` != NULL routes through the admitted query port (fail-closed if it is
 * not wired); a refusal comes back as ESP_ERR_NOT_ALLOWED with nothing sent. */
static cmd_result_t ambit_ota_cmd(uint8_t ch, const uint8_t cmd[8],
                                  const uint8_t *extra, size_t extra_len,
                                  uint8_t *status, uint32_t timeout_ms,
                                  bool (*admit)(void))
{
    if (!s_initialized || (admit == NULL ? s_cfg.uart_query == NULL : s_cfg.uart_query_admitted == NULL)) {
        return make_result(ESP_ERR_NOT_SUPPORTED, "UART sensors not available");
    }
    uart_sensor_response_t resp;
    memset(&resp, 0, sizeof(resp));
    esp_err_t err = admit == NULL
        ? s_cfg.uart_query(ch, cmd, extra, extra_len, 1 /* 1-byte status */, &resp, timeout_ms)
        : s_cfg.uart_query_admitted(ch, cmd, extra, extra_len, 1, &resp, timeout_ms, admit);
    if (err == ESP_ERR_NOT_ALLOWED) {
        uart_sensor_response_free(&resp);
        return make_result(err, "AMBIT%u OTA cmd %u refused: power protection", ch + 1, cmd[0]);
    }
    if (err != ESP_OK || resp.raw == NULL || resp.raw_len < 1) {
        uart_sensor_response_free(&resp);
        return make_result(err != ESP_OK ? err : ESP_FAIL,
                           "AMBIT%u OTA cmd %u: no answer", ch + 1, cmd[0]);
    }
    uint8_t st = resp.raw[0];
    if (status) *status = st;
    uart_sensor_response_free(&resp);
    return make_result(ESP_OK, "AMBIT%u OTA cmd %u status=%u", ch + 1, cmd[0], st);
}

cmd_result_t cmd_ambit_ota_begin_admitted(uint8_t ch, uint32_t image_size, uint8_t *status,
                                          bool (*admit)(void))
{
    uint8_t cmd[8] = { AMBIT_CMD_OTA_BEGIN,
                       (uint8_t)image_size,         (uint8_t)(image_size >> 8),
                       (uint8_t)(image_size >> 16), (uint8_t)(image_size >> 24),
                       0, 0, 0 };
    /* begin() erases the target OTA partition (~hundreds of ms) — allow time. */
    return ambit_ota_cmd(ch, cmd, NULL, 0, status, 15000, admit);
}

cmd_result_t cmd_ambit_ota_begin(uint8_t ch, uint32_t image_size, uint8_t *status)
{
    return cmd_ambit_ota_begin_admitted(ch, image_size, status, NULL);
}

cmd_result_t cmd_ambit_ota_data(uint8_t ch, uint16_t seq,
                                const uint8_t *chunk, uint8_t len, uint8_t *status)
{
    if (chunk == NULL || len == 0 || len > AMBIT_OTA_CHUNK_MAX) {
        return make_result(ESP_ERR_INVALID_ARG, "OTA chunk len must be 1-%d", AMBIT_OTA_CHUNK_MAX);
    }
    uint8_t cmd[8] = { AMBIT_CMD_OTA_DATA, len,
                       (uint8_t)seq, (uint8_t)(seq >> 8), 0, 0, 0, 0 };
    uint8_t extra[AMBIT_OTA_CHUNK_MAX + 2];
    memcpy(extra, chunk, len);
    uint16_t crc = ambit_crc16_ccitt(chunk, len);
    extra[len]     = (uint8_t)crc;
    extra[len + 1] = (uint8_t)(crc >> 8);
    return ambit_ota_cmd(ch, cmd, extra, (size_t)len + 2, status, 5000, NULL);
}

cmd_result_t cmd_ambit_ota_end(uint8_t ch, uint8_t *status)
{
    uint8_t cmd[8] = { AMBIT_CMD_OTA_END, 0, 0, 0, 0, 0, 0, 0 };
    return ambit_ota_cmd(ch, cmd, NULL, 0, status, 10000, NULL);
}

cmd_result_t cmd_ambit_ota_abort(uint8_t ch, uint8_t *status)
{
    uint8_t cmd[8] = { AMBIT_CMD_OTA_ABORT, 0, 0, 0, 0, 0, 0, 0 };
    return ambit_ota_cmd(ch, cmd, NULL, 0, status, 5000, NULL);
}

cmd_result_t cmd_ambit_ota_confirm(uint8_t ch, uint8_t *status)
{
    uint8_t cmd[8] = { AMBIT_CMD_OTA_CONFIRM, 0, 0, 0, 0, 0, 0, 0 };
    return ambit_ota_cmd(ch, cmd, NULL, 0, status, 5000, NULL);
}
