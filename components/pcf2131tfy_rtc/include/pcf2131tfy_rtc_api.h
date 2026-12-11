#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "esp_err.h"
#include "sensing_port.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t pcf2131tfy_rtc_init(void);

bool pcf2131tfy_rtc_is_ready(void);

/* True if the seconds-register oscillator-stop flag is set (read without
 * clearing it), or if the RTC was found paused at boot (Control_1 STOP) and no
 * verified write has replaced its calendar. Either way the calendar is not a
 * running clock. A trust signal, not merely a readiness bit: boot telemetry
 * keeps evidence that the RTC stopped even when a later fallback write clears
 * it. */
esp_err_t pcf2131tfy_rtc_get_oscillator_stopped(bool *out_stopped);

/* Read Control_3 without changing it: PWRMNG[7:5] (battery switch-over mode),
 * BTSE, BF (switched to battery since last clear), BLF (backup supply low). */
esp_err_t pcf2131tfy_rtc_get_control3(uint8_t *out_ctrl3);

/* Control_3 as read at init, before BF was cleared. BF=1 here means the RTC
 * ran on its backup supply since the previous clear. */
esp_err_t pcf2131tfy_rtc_get_boot_control3(uint8_t *out_ctrl3);

/* ESP_ERR_INVALID_STATE also while the calendar is stale: the RTC was paused
 * at boot (Control_1 STOP, left set by init) and no verified write has
 * replaced the time it froze at. get_oscillator_stopped reports it as stopped. */
esp_err_t pcf2131tfy_rtc_get_time(time_t *out_time);
clock_read_fn pcf2131tfy_rtc_get_clock_read_fn(void);

/* Set the RTC from a broken-down UTC time, read it back, and on success push
 * it into the system clock and try to restart hourly readback (if a period
 * was configured and its timer starts). ESP_OK only if the calendar reads back
 * at the requested second or up to two seconds later. Nothing reached the
 * chip for
 * ESP_ERR_INVALID_ARG (bad calendar), ESP_ERR_INVALID_STATE (no RTC this boot)
 * and ESP_ERR_TIMEOUT (RTC lock busy). Every failure after the write started
 * is ESP_ERR_INVALID_RESPONSE and also stops hourly readback, because the
 * calendar may hold part of the write. `utc_tm` is not modified. */
esp_err_t pcf2131tfy_rtc_set_time(const struct tm *utc_tm);

/* Convenience: set_time from a UTC epoch (seconds). Matches clock_set_fn. */
esp_err_t pcf2131tfy_rtc_set_epoch(time_t epoch_utc);

/* Read the RTC and push it into the ESP system clock (settimeofday) when the
 * read is valid (oscillator running). No-op leaving the system clock untouched
 * when the RTC time is invalid/unreadable (e.g. a never-set RTC). Returns the
 * read result. */
esp_err_t pcf2131tfy_rtc_sync_system_clock(void);

/* Start the background re-sync of the system clock from the RTC
 * every `period_seconds`. Idempotent; period_seconds must be > 0. */
esp_err_t pcf2131tfy_rtc_start_periodic_sync(uint32_t period_seconds);

/* Record the re-sync period without starting it, for a boot that kept a
 * fallback out of the RTC: a later verified set_time() then starts it. */
esp_err_t pcf2131tfy_rtc_set_periodic_sync_period(uint32_t period_seconds);

/* Stop the periodic re-sync, e.g. while the RTC may hold a stale fallback. A
 * callback already dispatched sees the stop and does nothing. A later start,
 * or a verified pcf2131tfy_rtc_set_time(), resumes it. */
esp_err_t pcf2131tfy_rtc_stop_periodic_sync(void);
bool pcf2131tfy_rtc_periodic_sync_enabled(void);

/* The RTC lock (recursive). Every function above that touches the chip takes
 * it (the boot Control_3 copy is cached at init); hold it across a
 * wall-clock change and the RTC write and trust update that go with it, so no
 * readback or other RTC access lands in between. Returns false when the lock
 * is busy (wait 1 s): the caller must then not write the clock. Returns true
 * without locking only when there is no RTC this boot. */
bool pcf2131tfy_rtc_readback_hold(void);
void pcf2131tfy_rtc_readback_release(void);

#ifdef __cplusplus
}
#endif
