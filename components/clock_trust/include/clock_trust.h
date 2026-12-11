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
 * after RTC/flash_time bootstrap and before measurements can start. `rtc_suspect`
 * is sticky boot evidence that the RTC calendar was not trustworthy at boot
 * (OSF set, unreadable, or OSF/read disagreement).
 * When `out_adopted` is true, `out_floor` is the epoch installed in the system
 * clock; the composition root should also write that floor to the RTC so a
 * later periodic RTC sync cannot roll the clock back.
 * Any of those, or adopting the floor, latches "unverified" in NVS. The latch
 * survives restarts (a fallback written into the RTC reads back as a valid
 * calendar) and only SNTP or an explicit operator set clears it. */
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

/* Record that the running system clock was accepted from SNTP. This changes
 * clock_src and clears the persisted unverified latch for the next boot, but
 * deliberately does not clear this boot's sticky suspicion. */
void clock_trust_note_sntp(void);

/* Record an explicit operator/MQTT RTC set as the current source. Periodic RTC
 * drift correction does not call this, so an SNTP-derived clock remains sntp.
 * An operator set is verification, so it also clears the persisted latch. */
void clock_trust_note_rtc(void);

/* Cheap, allocation-free STATUS snapshot. `out_source` points at immutable
 * storage and is always one of "rtc", "hwm", or "sntp". */
void clock_trust_get_status(const char **out_source, bool *out_suspect);

#ifdef __cplusplus
}
#endif
