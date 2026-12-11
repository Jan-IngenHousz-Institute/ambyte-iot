#ifndef AMBYTE_DEVICE_COMMANDS_H
#define AMBYTE_DEVICE_COMMANDS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "esp_err.h"
#include "device_status_port.h"
#include "ambit_announcement_port.h"
#include "messaging_port.h"
#include "persistence_port.h"
#include "schedule_provenance_port.h"
#include "sensing_port.h"
#include "script_identity_port.h"
#include "uart_sensor_port.h"
#include "sensor_inventory.h"
#include "ambit_protocol.h"   /* ambit_spec_raw_t (cmd 35 frame) */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    esp_err_t status;
    char message[256];
} cmd_result_t;

typedef struct {
    /* Sensing ports */
    sensor_read_fn              read_env;
    clock_read_fn               read_clock;
    clock_set_fn                set_clock;    /* set RTC+system clock from a UTC epoch; NULL = unsupported */
    /* RTC Control_3 now and as read at boot (before BF was cleared); NULL = no RTC. */
    esp_err_t                 (*read_rtc_power)(uint8_t *ctrl3_now, uint8_t *ctrl3_at_boot,
                                                bool *at_boot_valid);
    int                       (*render_charger_diagnostics)(char *out, size_t cap, uint64_t *window_id, bool seal);
    void                      (*ack_charger_diagnostics)(uint64_t window_id);
    power_read_fn               read_power;   /* MP2731 charger telemetry; NULL = absent */
    power_get_vin_limit_fn      get_vin_limit;
    power_set_vin_limit_fn      set_vin_limit;
    power_get_iin_limit_fn      get_iin_limit;
    power_set_iin_limit_fn      set_iin_limit;
    power_get_aico_fn           get_aico;       /* NULL = no charger */
    power_set_aico_fn           set_aico;
    power_reset_aico_fn         reset_aico;
    power_redetect_fn           charger_redetect;      /* NULL = no charger */
    power_redetect_auto_fn      charger_redetect_auto; /* NULL = no charger */

    /* Persistence ports — one row per measurement event (event-document model) */
    measurement_next_id_fn            next_id;
    measurement_store_event_fn        store_event;
    measurement_claim_next_event_fn   claim_next_event;   /* used by sync_runner */
    measurement_mark_event_synced_fn  mark_event_synced;
    measurement_mark_event_pending_fn mark_event_pending;
    measurement_quarantine_fn         quarantine_event;    /* poison-event escape (see
                                                            * persistence_port.h); NULL =
                                                            * a stuck event defers forever */
    measurement_db_stats_fn           db_stats;            /* read-only event-table stats */

    /* Status port */
    status_set_fn               set_status;

    /* SD-card readiness probe for diagnostics and archive-aware operations.
     * NULL = SD layer absent. */
    bool                       (*sd_ready)(void);
    script_identity_read_fn      read_script_identity; /* active schedule + verified release provenance */
    ambit_announcement_store_port_t announcement_store; /* persisted DEVICE_INFO dedupe */

    /* Messaging ports (Phase 6A) */
    message_publish_fn                  publish;
    message_is_connected_fn             message_is_connected;
    message_error_disconnect_count_fn   error_disconnect_count;
    message_connection_stats_fn         connection_stats;
    message_set_publish_ack_handler_fn  set_publish_ack_handler;
    message_set_disconnect_handler_fn   set_disconnect_handler;  /* reverts the in-flight window on MQTT drop; NULL = only Wi-Fi drop does so */
    message_publish_refusal_stats_fn    publish_refusal_stats;   /* refused-PUBACK telemetry; NULL = not reported */

    /* Archive replay: true when `measure_id` belongs to a range re-appended from
     * the SD archive by evlog_replay. Replayed records were captured under an
     * earlier schedule, so the envelope omits workbook provenance for them
     * instead of stamping the currently installed schedule. NULL = never. */
    bool                              (*provenance_suppressed)(int64_t measure_id);

    /* Topic config (Phase 6A) */
    const char                         *topic_root;
    const char                         *device_id;

    /* Payload metadata (provisioned via BLE / NVS pre-pop) */
    const char                         *protocol_id;
    const char                         *device_name;
    const char                         *device_version;
    const char                         *device_firmware;
    const char                         *timezone;      /* boot fallback; IANA name, "" = unset */
    const char                       *(*current_timezone)(void); /* optional live, immutable name */
    void                             (*timezone_snapshot)(int64_t utc, const char **name, int32_t *offset);

    /* UART sensor ports (Phase 7) */
    uart_sensor_query_fn                uart_query;        /* AMBIT binary */
    /* Same, with a last-moment admission before the send (OTA_BEGIN under
     * brownout protection). NULL → admitted commands fail closed. */
    uart_sensor_admitted_query_fn       uart_query_admitted;
    uart_sensor_ping_fn                 uart_ping;
    uart_sensor_status_fn               uart_status;
    uart_sensor_text_query_fn           uart_text_query;   /* generic ASCII line */
    uart_sensor_stream_query_fn         uart_stream_query; /* multi-line until sentinel */

    /* Optional SD/persistence telemetry for the TELEMETRY heartbeat, so silent-loss
     * sites become visible in the field. Fills any non-NULL out-param; returns
     * ESP_OK if the event-log health snapshot was read. NULL = omit the SD fields. */
    /* sd_logger byte accounting rendered as one JSON object (storage.sdlog);
     * returns the length, or <= 0 to omit it. Optional. */
    int                               (*sdlog_render)(char *buf, size_t cap);
    esp_err_t                         (*sd_health)(bool *io_lost, uint64_t *free_bytes,
                                                   int64_t *skipped, int64_t *dropped,
                                                   int64_t *last_acked_id);

    /* Sync-runner health probes for TELEMETRY. Function pointers keep the domain
     * composition acyclic: sync_runner already depends on device_commands. */
    esp_err_t                         (*last_wd_reboot_reason)(char *out, size_t out_cap);
    bool                              (*watchdog_armed)(void);

    /* Transport gzip switch for canonical v3 publishes, read per publish so a
     * `cfg set publish_gzip 1` takes effect without a reboot (wired to
     * device_config_publish_gzip_enabled). NULL or false = plain JSON — the
     * deploy-now default until the OpenJII ingest confirms gzip support. Only
     * the envelope encoding changes; storage and the legacy v2 path never
     * compress. */
    bool                              (*publish_gzip_enabled)(void);

    /* Schedule-header provenance for the publish envelope (the workbook →
     * device → macro loop): fills the "workbook_version_id" and "macros"
     * splice, read once per publish so a schedule reload takes effect without
     * a reboot. NULL or any error = omit both keys and the envelope stays
     * byte-identical to today. A function pointer, not a direct
     * sched_runner call, because sched_runner already depends on this
     * component — the composition root (app_main) wires the two. */
    schedule_provenance_fn              schedule_provenance;
} device_commands_config_t;

esp_err_t device_commands_init(const device_commands_config_t *cfg);

/* This device's Wi-Fi STA MAC as "AA:BB:CC:DD:EE:FF" (read once at init). Returns
 * an empty string if the MAC was unavailable when device_commands_init ran. */
const char *device_commands_get_mac(void);

/* Compile-time escape hatch for field A/B testing. Set to 1 to restore the
 * legacy sync policy that pauses publishing for the whole measurement window;
 * the default pauses only for raw sensor transactions (publish_hold below). */
#ifndef AMBYTE_PUBLISH_GATE_LEGACY
#define AMBYTE_PUBLISH_GATE_LEGACY 0
#endif

/* Measurement-activity signal. The schedule whole-cycle bracket and each raw sensor
 * transaction assert this reference count. It retains the PM no-light-sleep
 * lock and measurement-end sync notification semantics, but the default publish
 * gate no longer consults it. Safe to nest. */
void device_commands_measurement_begin(void);
void device_commands_measurement_end(void);
bool device_commands_measurement_active(void);

/* Narrow publish hold asserted only around raw sensor transactions. This lets
 * an already-connected MQTT client publish during the rest of a measurement
 * routine without competing with UART traffic. */
bool device_commands_publish_hold_active(void);

/* MQTT transport failures observed inside a rolling window. Returns zero when
 * the transport does not provide health history. Cheap/read-only for watchdog
 * and TELEMETRY heartbeat use. */
uint32_t device_commands_mqtt_error_disconnects(uint32_t window_s);

/* Register a callback fired whenever a measurement event is stored, a raw
 * publish hold clears, or a measurement burst finishes. The sync_runner uses it
 * to wake and drain on demand instead of polling. NULL clears it. The hook runs
 * in the caller's task context; keep it cheap (a task notify). */
void device_commands_set_sync_notifier(void (*fn)(void));

/* Publish power gate: since 2026-11-13 ALWAYS true (never hold field data back
 * on a charger reading; see device_commands.c). Still refreshes the observed
 * power state (cached 5 s) that publish_gate_reason and the flash gate use. */
bool device_commands_publish_power_ok(void);

/* AMBIT flashing power check: fail-CLOSED. True only on fresh, positive
 * evidence of external power: the latest charger read valid with input
 * present AND the ADC frame changed recently (power_gate_flash_ok). False with
 * no charger monitor (a real unit whose charger failed its boot probe looks the
 * same) unless the build sets AMBYTE_FLASH_WITHOUT_CHARGER. */
bool device_commands_flash_power_ok(void);

/* Refresh the cached charger read (at most every 5 s) so brownout protection
 * keeps seeing reads even when nothing else asks. The power guard task calls
 * it on its 15 s poll. No-op without a charger. */
void device_commands_power_tick(void);

/* Observed power state, as a stable telemetry string:
 * starting | external_power | on_battery | power_unverified | no_charger. */
const char *device_commands_publish_gate_reason(void);

cmd_result_t cmd_set_rgb(uint8_t r, uint8_t g, uint8_t b);
cmd_result_t cmd_read_rtc(time_t *out_time);
/* Set the RTC (and system clock) from a UTC epoch (seconds). Validates a sane
 * range and returns the applied UTC time (ISO-8601) in .message on success. The
 * epoch MUST be UTC — the RTC is UTC by design. Used by MQTT set_time and the
 * serial `rtc set`; the injected set_clock records the clock's trust. */
cmd_result_t cmd_set_rtc(int64_t epoch_utc);
/* RTC Control_3 (battery switch-over mode, BF, BLF), now and at boot. */
cmd_result_t cmd_read_rtc_power(uint8_t *ctrl3_now, uint8_t *ctrl3_at_boot, bool *at_boot_valid);
cmd_result_t cmd_device_status(bool *bme_ready, bool *rtc_ready, time_t *rtc_time);
cmd_result_t cmd_read_env(float *temp, float *hum, float *pres);

/* Read on-board power telemetry (battery / input / system voltage, charge /
 * input current) from the MP2731 charger. Pass NULL to ignore the values; the
 * result message carries a human-readable summary. ESP_ERR_NOT_SUPPORTED when
 * no power monitor is wired in. */
cmd_result_t cmd_read_power(power_reading_t *out);

/* Live charger register only; no NVS override. Set validates 3700..15200 mV in
 * 100 mV steps and returns the verified hardware readback. out is required. */
cmd_result_t cmd_get_vin_limit(power_vin_limit_t *out);
cmd_result_t cmd_set_vin_limit(uint16_t mv, power_vin_limit_t *out);

/* Live charger input current limit REGISTER (REG00[5:0]); no NVS override.
 * Set validates 100..3250 mA in 50 mA steps, preserves REG00 bits 7:6 (HIZ,
 * EN_ILIM) and returns the verified hardware readback. out is required. */
cmd_result_t cmd_get_iin_limit(power_iin_limit_t *out);
cmd_result_t cmd_set_iin_limit(uint16_t ma, power_iin_limit_t *out);

/* Charger AICO (docs/charger-aico.md): live REG02 bit 0, no NVS. get reads
 * REG02/00/14/15 + reset counters; set changes only REG02 bit 0 (verified);
 * reset rewrites REG00 with its own value now (re-arms AICO). out is required. */
cmd_result_t cmd_get_aico(power_aico_t *out);
cmd_result_t cmd_set_aico(bool enabled, power_aico_t *out);
cmd_result_t cmd_reset_aico(power_aico_t *out);

/* Charger input re-detection (docs/charger-redetect.md): one manual BG_EN or
 * DP/DM pulse with before/after register snapshots in *out (blocks ~5 s), and
 * the RAM-only automatic re-detection switch (set -1 query, 0 off, 1 on). */
cmd_result_t cmd_charger_redetect(power_redetect_method_t method, power_redetect_report_t *out);
cmd_result_t cmd_charger_redetect_auto(int set, power_redetect_auto_t *out);

/* Drive a PWM signal on GPIO4 via LEDC. duty_pct is 0..100 (float precision);
 * freq_hz is the PWM frequency in Hz (e.g. 10000). When enable is false the
 * output is stopped and the pin held low (duty/freq ignored). The duty
 * resolution is chosen automatically from freq_hz (up to 14-bit). */
cmd_result_t cmd_pwm(float duty_pct, uint32_t freq_hz, bool enable);

/* Read BME280 and persist temperature/humidity/pressure as one event
 * (payload {"temperature":..,"humidity":..,"pressure":..}, cmd_raw
 * "device.bme280"). The background sync task (sync_runner) publishes it as one
 * MQTT message. Either out-pointer may be NULL; out_reading receives the
 * measured values. */
cmd_result_t cmd_record_env(int64_t *out_measure_id, measurement_t *out_reading);

/* Returns true when the archive/log SD card is mounted. The event store is on
 * internal littlefs and does not depend on this state. */
cmd_result_t cmd_sd_ready(bool *out_ready);
cmd_result_t cmd_log(const char *msg);
cmd_result_t cmd_sleep_ms(uint32_t ms);

/* Point-in-time device status (Wi-Fi + provisioning, event DB, MP2731 power and
 * publish-gate state) — the same facts the `status` CLI prints. Gathered by
 * cmd_status_report() for the firmware heartbeat, which stores it as a sensor="status"
 * event so the sole publisher (sync_runner) forwards it under the power gate. */
typedef struct {
    bool            wifi_connected;
    bool            provisioned;
    bool            db_online;
    int64_t         pending;
    bool            power_valid;        /* false if no charger / read failed */
    power_read_reason_t power_reason;   /* why (POWER_READ_OK when power_valid) */
    bool            charger_regs_valid; /* the live REG0C/REG0D bytes below were read */
    uint8_t         charger_status_reg; /* MP2731 REG0C, also for rejected frames */
    uint8_t         charger_fault_reg;  /* MP2731 REG0D, also for rejected frames */
    power_reading_t power;              /* valid only when power_valid; zeroed otherwise */
    bool            publish_gate_open;  /* device_commands_publish_power_ok() */
    const char     *publish_gate_reason; /* power_gate_reason_name(), static string */
    bool            env_valid;          /* false if no BME280 / read failed */
    float           temperature_c;      /* valid only when env_valid */
    float           humidity_percent;   /* valid only when env_valid */
    float           pressure_pa;        /* valid only when env_valid */
} device_status_snapshot_t;

cmd_result_t cmd_status_report(device_status_snapshot_t *out);
/* Caller frees *out on success. Live reads can advance history, but this preview
 * neither persists nor publishes, allocates an event id, or consumes ranges. */
cmd_result_t cmd_preview_status_json(char **out);

/* Broker-refusal state of the publisher: refusals (PUBACK reason >= 0x80) since
 * the last accepted PUBACK, remaining drain hold in ms, and the last refused
 * measure_id. Any out-pointer may be NULL. */
void device_commands_refusal_status(uint32_t *refusals_since_ok, int64_t *hold_remaining_ms,
                                    int64_t *last_refused_id);

/* Store one ambyte.telemetry/1 heartbeat event (tag TELEMETRY, onboard provenance)
 * built from cmd_status_report. Called by sync_runner on its heartbeat period — status
 * reporting is firmware-owned so a bad installed schedule cannot silence it.
 * Does not wake the sync runner (the caller is the sync runner). */
cmd_result_t cmd_store_status_event(void);
/* Fresh canonical telemetry on topic_root, bypassing only the backlog/power
 * gate. Uses the shared ID allocator but never claims or ACKs a stored event. */
cmd_result_t cmd_publish_status_event(void);

/* Drain captured ESP_LOGE lines (diag_log.h) into ONE ambyte.log/1 event (tag
 * LOG) through the normal producer API: next_id + store_event, so the id is
 * allocated under event_log's mutex and the cursor is never touched. Task
 * context only — called from the sync_runner watchdog task's 60 s tick. At
 * most one record per 60 s; ESP_ERR_NOT_FOUND = nothing to report (or too
 * soon). A failed store keeps every line for the next attempt. */
cmd_result_t cmd_store_log_event(void);

/* Last battery voltage (mV) latched from any successful charger read;
 * 0 = never read. Cheap probe (no I2C) for the status-LED blinker. */
uint32_t device_commands_last_battery_mv(void);

/* Store one measurement event descriptor (see persistence_port.h). Canonical v3
 * objects live whole in payload_json; old/generic rows retain the v2 split fields.
 * desc->payload_json and desc->tag are required; channel/device/cmd_raw/
 * metadata_json may be NULL/"". Requires the SD-backed event log. */
cmd_result_t cmd_store_event(const measurement_event_desc_t *desc);

/* Send an ASCII command and relay response bytes until a newline-terminated
 * line contains `sentinel` (or timeout). Pre-wakes the port. This diagnostic
 * transport never stores; `write` receives the exact sensor bytes in order,
 * including the terminating newline, without a response-sized allocation. */
cmd_result_t cmd_uart_stream_query(uint8_t channel, const char *cmd,
                                   const char *sentinel, uint32_t timeout_ms,
                                   uart_sensor_stream_write_fn write,
                                   void *write_ctx, size_t *out_len);
cmd_result_t cmd_next_measure_id(int64_t *out_id);

/* MQTT commands (Phase 6A) */
/* Publish the next pending event as one MQTT message (one measure_id = one
 * message; used by the sync_runner). */
cmd_result_t cmd_mqtt_publish_next_event(void);
cmd_result_t cmd_mqtt_status(void);

/* Event-DB / sync-backlog stats. *available = DB online (SD mounted), *total
 * rows, *pending = rows not yet synced (sync_state != SYNCED), *next_id = next
 * measure_id. Any out-pointer may be NULL. */
cmd_result_t cmd_db_status(bool *available, int64_t *total,
                           int64_t *pending, int64_t *next_id);

/* UART sensor commands — raw (Phase 7) */
cmd_result_t cmd_uart_query(uint8_t channel, const uint8_t cmd[8],
                            const uint8_t *extra, size_t extra_len,
                            size_t expect_raw,
                            uart_sensor_response_t *response,
                            uint32_t timeout_ms);
cmd_result_t cmd_uart_ping(uint8_t channel, bool *connected);
cmd_result_t cmd_uart_status(void);

/* Generic ASCII line-oriented UART query (transport/diagnostic — NEVER stores;
 * schema-v2 rule: measurement commands store, transport commands don't).
 *
 * Sends `cmd` followed by `terminator` over UART channel `channel`, then
 * reads one line (until `terminator` again) into `out_resp` or aborts after
 * `timeout_ms`. If the first line echoes the sent command verbatim it is
 * discarded and the next line is returned. `out_resp` is always set
 * (NUL-terminated, possibly empty) on return.
 */
cmd_result_t cmd_uart_text_query(uint8_t channel,
                                 const char *cmd, const char *terminator,
                                 uint32_t timeout_ms,
                                 char *out_resp, size_t resp_cap,
                                 size_t *resp_len);

/* Ambit sensor commands — typed wrappers (Phase 7) */

/* Configuration (ack-only — no CMD_END) */
cmd_result_t cmd_ambit_set_gains(uint8_t ch, uint8_t fluo, uint8_t fluoref,
                                  uint8_t ir, uint8_t irref,
                                  uint8_t sun, uint8_t leaf);
cmd_result_t cmd_ambit_set_currents(uint8_t ch, uint8_t i620, uint8_t i720,
                                     uint8_t ir);
cmd_result_t cmd_ambit_config_detector(uint8_t ch);

/* Queries (immediate raw response) */
cmd_result_t cmd_ambit_get_temp(uint8_t ch, float *leaf_temp, float *chip_temp);
cmd_result_t cmd_ambit_get_spec(uint8_t ch, uint16_t spec[10], float *par);
/* Cmd 35 (AMBIT fw >= 1.2.0): the decoded 80-byte get_spec_raw frame. Fails
 * with a timeout on older AMBITs (they answer nothing) and with
 * ESP_ERR_INVALID_VERSION on an unknown frame format. */
cmd_result_t cmd_ambit_get_spec_raw(uint8_t ch, ambit_spec_raw_t *out);
cmd_result_t cmd_ambit_get_temp_raw(uint8_t ch, float *leaf, float *leaf1,
                                     float *chip, int16_t raw[4]);
cmd_result_t cmd_ambit_get_info(uint8_t ch, uint8_t info_type,
                                 uint8_t *out, size_t out_size, size_t *out_len);

/* Cached per-channel AMBIT identity + config for event provenance.
 *
 * Two halves with different lifecycles:
 *  - identity/calibration (valid, device_id, fw_version, cal_version, ambit_name,
 *    actinic_coef): STATIC per connection. Fetched once via cmd 33 (FW + calib)
 *    and cached; a measurement reads them with zero UART cost. A complete
 *    ambit.device/1 event is emitted only when the persisted stable identity /
 *    firmware / calibration tuple changes, not merely on reconnect.
 *  - gains/currents: MUTABLE, but only the ambyte changes them (cmd 1/cmd 2;
 *    the AMBIT has no read-back). Tracked at set-time, so they're known without
 *    a query. Reset to "unset" on (re)connect (the AMBIT booted with its own
 *    defaults, unknown to us, until a set_gains/set_currents). */


/* Return cached identity+config for `ch`, lazily fetching identity on first use
 * (one-time UART cost, then free). *out is zeroed + valid=false on a fetch
 * failure (gains/currents fields still reflect any tracked set commands). */
cmd_result_t cmd_ambit_device_info(uint8_t ch, ambit_device_info_t *out);
/* Cache-only read: true + *out when the channel's identity is cached, false
 * without touching the UART otherwise. For callers that must never block on a
 * fetch (the TELEMETRY heartbeat runs on the watchdog task). */
bool cmd_ambit_device_info_cached(uint8_t ch, ambit_device_info_t *out);
/* Drop a channel's identity cache AND tracked gains/currents so the next read
 * re-fetches. Stable-tuple persistence decides whether inventory changed. */
void cmd_ambit_device_info_invalidate(uint8_t ch);
/* Compose once after Wi-Fi hardware initialization supplies entropy; no
 * connection or network request is needed. Refresh itself uses the resident
 * maintenance worker, while every console read is cache-only. */
void device_commands_sensors_start(sensor_inspect_fn_t inspect, sensor_recover_fn_t recover, void (*wake)(void));

/* Measurements (FSM response) */
cmd_result_t cmd_ambit_run(uint8_t ch, const uint8_t *run_arr, uint8_t arr_len,
                            uint8_t led_persist, bool allow_interrupt,
                            uart_sensor_response_t *response, uint32_t timeout_ms);
cmd_result_t cmd_ambit_run_mpf(uint8_t ch, uint16_t length, uint8_t interval,
                                bool change_act, uint8_t act,
                                uart_sensor_response_t *response, uint32_t timeout_ms);

/* Parallel measurement protocol (trigger → poll → fetch). cmd_ambit_trigger
 * (cmd 22) starts a retained run and returns on ack; cmd_ambit_poll (cmd 23)
 * reads the async state byte (AMBIT_ASYNC_* in ambit_protocol.h), mapping a
 * timeout to "busy"; cmd_ambit_fetch (cmd 24) streams the buffered arrays,
 * yielding the same `response` as cmd_ambit_run. */
cmd_result_t cmd_ambit_trigger(uint8_t ch, const uint8_t *run_arr, uint8_t arr_len,
                                uint8_t led_persist, bool allow_interrupt,
                                uint32_t timeout_ms);
cmd_result_t cmd_ambit_poll(uint8_t ch, uint8_t *state, uint32_t timeout_ms);
cmd_result_t cmd_ambit_fetch(uint8_t ch, uart_sensor_response_t *response,
                                uint32_t timeout_ms);

/* Actions (wait for CMD_END, no response data) */
cmd_result_t cmd_ambit_blink(uint8_t ch, uint8_t ambit_id, uint8_t intensity);
cmd_result_t cmd_ambit_calibrate_baseline(uint8_t ch);
/* A type-5 zero-current request is off-only (cmd 4 type 0), with no pulse or
 * duration. Other types and nonzero-current pulses retain their wire form. */
cmd_result_t cmd_ambit_actinic(uint8_t ch, uint8_t type, uint8_t var, uint8_t var2);

/* Write commands (extra data buffered, wait for CMD_END) */
cmd_result_t cmd_ambit_set_metadata(uint8_t ch, const uint8_t *metadata, size_t len);

/* AMBIT OTA-over-UART (cmds 25-28). Stream a new C3 firmware image: begin(size),
 * then data(seq, chunk) for each <=AMBIT_OTA_CHUNK_MAX-byte chunk in order, then
 * end() (the AMBIT verifies the image + reboots into the new slot). *status (may
 * be NULL) receives the AMBIT's 1-byte reply — 0 = ok; non-zero = a per-command
 * error code (OTA_DATA: 1 CRC, 2 out-of-order, 3 write-fail, 4 bad-len, 5 short,
 * 6 no-begin). The CRC16 over each chunk is computed here. Orchestrated by
 * components/ambit_ota; not for schedule actions. */
cmd_result_t cmd_ambit_ota_begin(uint8_t ch, uint32_t image_size, uint8_t *status);
/* OTA_BEGIN (the AMBIT erases its inactive slot) with an admission asked inside
 * the UART transaction, after the channel wait and the wake, immediately
 * before the command is sent. Refused → status ESP_ERR_NOT_ALLOWED, nothing
 * sent. DATA / END / ABORT of an update that has begun stay ungated. */
cmd_result_t cmd_ambit_ota_begin_admitted(uint8_t ch, uint32_t image_size, uint8_t *status,
                                          bool (*admit)(void));
cmd_result_t cmd_ambit_ota_data(uint8_t ch, uint16_t seq,
                                const uint8_t *chunk, uint8_t len, uint8_t *status);
cmd_result_t cmd_ambit_ota_end(uint8_t ch, uint8_t *status);
cmd_result_t cmd_ambit_ota_abort(uint8_t ch, uint8_t *status);
/* Mark the AMBIT's just-booted image valid (cancel its pending rollback). Sent
 * after the post-OTA reboot once the new image is seen to answer; if never sent,
 * the AMBIT bootloader rolls back to the previous image on its next reboot. */
cmd_result_t cmd_ambit_ota_confirm(uint8_t ch, uint8_t *status);

/* Apply queued PUBACK/error/disconnect completions to persistence. The sync
 * runner is the sole caller/consumer; MQTT and Wi-Fi callbacks only enqueue and
 * wake it, so their event tasks never wait on event_log's FATFS mutex. Must run
 * before the next claim. Retryable failures (for example mutex timeout) remain
 * queued; reset/offline terminal states are dropped so stale ids cannot wedge
 * the restored durable cursor. */
esp_err_t cmd_process_pending_acks(void);

/* Detach every unacknowledged publish-window slot and enqueue one PENDING
 * transition per record. Called from both the Wi-Fi disconnect handler and, via
 * set_disconnect_handler, the MQTT-level disconnect. This function never
 * touches persistence; the sync runner applies the transitions through
 * cmd_process_pending_acks(). */
void device_commands_on_mqtt_disconnect(void);

/* Reconcile the volatile MQTT half after persistence reopens and discards its
 * RAM claim window. Clears the latch table + completion queue and wakes the
 * drain; the durable cursor is then re-claimed. No event-log call is made. */
void device_commands_on_persistence_reset(void);

/* Clear the whole in-flight publish table and completion queue WITHOUT marking
 * records pending — the caller is about to rewind persistence (see
 * event_log_rewind), so they become pending by position. Late PUBACKs for the
 * abandoned ids are no-ops. Used by the `evlog rewind` CLI command. */
void device_commands_abort_inflight(void);

/* Revert one stale in-flight publish slot to PENDING if it has been latched longer
 * than max_age_ms. A lost/expired PUBACK (e.g. esp-mqtt outbox expiry) with the
 * connection nominally up leaves no callback, so without this the frontier can
 * wedge until reboot. Reset/offline terminal states clear the volatile token;
 * retryable persistence errors restore it. Returns true if a stale slot was
 * reaped. Called by the sync_runner while draining. */
bool device_commands_reap_stale_inflight(int64_t max_age_ms);

/* Diagnostic: report the oldest in-flight publish slot. *msg_id and *measure_id
 * are -1 when idle; *age_ms is ms since that slot was latched. */
void device_commands_inflight_status(int *msg_id, int64_t *measure_id, int64_t *age_ms);

/* Snapshot active/reserved MQTT slot count and exact serialized envelope bytes.
 * Any out-pointer may be NULL. */
void device_commands_window_status(size_t *slots, size_t *bytes);

/* Records the drain can reach right now (event_log health's deliverable_pending:
 * 0 while the delivery head waits on an unreadable SD copy). Liveness
 * watchdogs use this instead of the raw pending count. */
int64_t device_commands_deliverable_pending(void);

/* Test hook: inject a fake, already-stale in-flight slot (no real measure_id) so
 * the reaper path can be exercised on hardware without engineering a lost PUBACK.
 * The next sync_runner drain (kick it with sync_runner_notify) reaps it. */
void device_commands_inject_stale_inflight(void);

/* Milliseconds since the last successful PUBACK (monotonic; seeded to boot time).
 * The connectivity watchdog uses this to detect a device that should be
 * publishing but cannot. */
int64_t device_commands_ms_since_publish_ok(void);

/* True when AWS accepted a publish (PUBACK reason < 0x80) within the last
 * 15 min. False at boot until the first accepted PUBACK. Backs the green LED. */
bool device_commands_delivery_confirmed(void);

#ifdef __cplusplus
}
#endif

#endif
