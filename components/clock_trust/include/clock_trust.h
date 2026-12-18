#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Shared with the publish clock gate and the external set-time validation. */
#define CLOCK_TRUST_VALID_FLOOR_S 1704067200LL /* 2024-01-01T00:00:00Z */

/* Apply the persisted high-water mark as a boot-time lower bound. Call once,
 * after the RTC read and any flash_time fallback into the SYSTEM clock, before
 * any fallback is written into the RTC and before SNTP starts. `rtc_suspect`
 * is sticky boot evidence that the boot clock is a guess (RTC calendar invalid
 * or behind flash_time, OSF/read disagreement).
 * When `out_adopted` is true, `out_floor` is the epoch installed in the system
 * clock. Either, or adopting the floor, latches "unverified" in NVS: the latch
 * survives restarts because a fallback written into the RTC reads back as a
 * valid calendar. Write a fallback into the RTC only if
 * clock_trust_unverified_is_durable() then returns true. */
esp_err_t clock_trust_boot_guard(bool rtc_suspect, bool *out_adopted,
                                 time_t *out_floor);

/* Persist the current valid system epoch, monotonically. Intended for the
 * watchdog task's hourly cadence. Invalid/pre-2024 clocks are ignored. */
esp_err_t clock_trust_refresh_hwm(void);

/* Same operation for a known-good epoch (the accepted SNTP sample). */
esp_err_t clock_trust_refresh_hwm_at(time_t epoch_utc);

/* SNTP-accepted time: overwrites the stored floor in BOTH directions (network
 * time outranks the floor). Local sources must use the monotonic refresh
 * above; only the SNTP acceptance path may call this. */
esp_err_t clock_trust_set_hwm_authoritative(time_t epoch_utc);

/* Record that the running system clock was accepted from SNTP. Changes
 * clock_src only: this boot's sticky suspicion and the persisted latch stay. */
void clock_trust_note_sntp(void);

/* After SNTP set the system clock, report the result of writing it into the
 * RTC. ESP_OK clears the persisted latch for the next boot; anything else,
 * including ESP_ERR_INVALID_STATE, sets it, because what the RTC holds is
 * unverified. Returns true when hourly RTC readback may run. */
bool clock_trust_note_rtc_writeback(esp_err_t rtc_err);

/* Report an operator RTC set (serial `rtc set`, MQTT `set_time`). Call while
 * holding the RTC lock taken for the write, so a concurrent SNTP write-back
 * cannot land between the write and this update. ESP_OK: source rtc, latch
 * cleared. ESP_ERR_INVALID_STATE, ESP_ERR_TIMEOUT, ESP_ERR_INVALID_ARG: the
 * setter's preflight refusals, nothing reached the chip, nothing changes. Any
 * other error (pcf2131tfy_rtc_set_time reports every failure after the write
 * started as ESP_ERR_INVALID_RESPONSE): the latch is set. Periodic RTC drift correction does not call
 * this, so an SNTP-derived clock remains sntp. */
void clock_trust_note_operator_set(esp_err_t rtc_err);

/* True only while NVS is known to hold the unverified latch (last read or
 * write succeeded). A boot fallback must not reach the RTC otherwise. */
bool clock_trust_unverified_is_durable(void);

/* Cheap, allocation-free STATUS snapshot. `out_source` points at immutable
 * storage and is always one of "rtc", "hwm", or "sntp". */
void clock_trust_get_status(const char **out_source, bool *out_suspect);

#ifdef __cplusplus
}
#endif
