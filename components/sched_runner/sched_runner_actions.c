/*
 * sched_runner_actions.c — run functions for the action catalog, bound into
 * the sched_spec table by sched_runner_bind_actions(). Each is a fused,
 * task-level operation (the spec never sees trigger/poll/fetch loops), ported
 * from the previous field measurement implementation:
 *
 *   ambit/trace        ← run_trace behavior (ping gate, parallel trigger,
 *                        per-channel engine-aware run estimate — never polled
 *                        before 100 % of it — then every 500 ms, fetch + store
 *                        on done, broken past est + deadline_margin)
 *   ambit/spectrum     ← spectrum read + store (missing id = failure);
 *                        `raw: true` = AMBIT cmd 35 (get_spec_raw) → ambit.spectrum/2,
 *                        else cmd 31 (get_spec) → ambit.spectrum/1
 *   ambit/leaf-temp    ← leaf/chip temperature read + store
 *   ambit/actinic      ← cmd_ambit_actinic, mandatory duration, off on stop
 *   device/status-report ← cmd_store_status_event (firmware heartbeat schema)
 *   db/store-event     ← generic event store, tag MEASUREMENT, $-placeholders
 *   device/log, device/sleep
 *
 * Inputs arrive pre-validated and typed by the compiler; these functions
 * never parse. Every action polls sched_runner_should_stop() between UART
 * transactions — before/after every poll, fetch, read or pulse, and before
 * moving to the next channel — so sched_runner_stop() lands within one poll
 * interval plus one transaction. Routine failures are NOT logged here (the
 * failure-streak throttle in run_job is the single logging path, or a
 * persistently failing job floods the log); the action records the reason in
 * ctx->fail_detail via act_fail() and run_job logs it when the throttle
 * decides to. Sensor actions are ping-gated: the 5-minute negative ping
 * cache in uart_sensors is the absent-channel flood fix and stays in
 * firmware, so a schedule that names an empty channel costs one ping per
 * cache TTL, not one wake burst per firing.
 */

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "ambit_attach_gate.h"
#include "ambit_protocol.h"   /* AMBIT_ASYNC_* run-state constants */
#include "ambit_trace.h"
#include "device_commands.h"
#include "device_config.h"
#include "sched_runner.h"
#include "sched_runner_priv.h"
#include "time_sync.h"
#include "timezone.h"
#include "uart_sensors.h"

#define TAG "sched_act"

/* ── parallel-run tuning retained from the field schedule ────────────── */
#define POLL_INTERVAL_MS   500    /* gap between poll sweeps */
/* A channel is polled only once its FULL run estimate has elapsed (it used
 * to start at 90 %). The AMBIT runs cmd 22 inline on its serial loop: a poll
 * that lands mid-run gets no answer, and its wake bytes are mangled by the
 * UART wake from light sleep, queued, and parsed after the run — desyncing
 * the next poll/fetch. On AMBIT fw 1.4.0 (paced engine: ~44.4 s for the
 * 45-pulse SS, against a 45.3 s free-run estimate) the 90 % start put ~7 such
 * polls into every SS run of the first-polled channel, and channel 0 stopped
 * delivering SS traces for hours (Nergena, 2026-10-05). The estimate itself
 * carries the guard over the measured run (ambit_trace.h), so there is no
 * extra offset here; the deadline margin still absorbs slow runs. */
#define TRACE_TRIGGER_TIMEOUT_MS 3000   /* covers wake + ack only */
/* The install check and the writer share one buffer limit. Only this
 * adapter sees both headers, keeping sched_spec independent of the codec. */
_Static_assert(SCHED_SPEC_TRACE_PAYLOAD_CAP == AMBIT_RUN_PAYLOAD_CAP,
               "schedule payload rule must use the trace buffer's cap");
#define TRACE_FETCH_TIMEOUT_MS  30000   /* must cover the array stream */
#define TRACE_POLL_TIMEOUT_MS   400     /* a measuring AMBIT fails fast */

/* Runner-task owned, sticky for this generation. Set BEFORE a persistent
 * trigger: a lost acknowledgement does not mean the AMBIT stayed idle. Fetch,
 * later dark segments and ping failures cannot prove a previous run is off. */
static bool s_persist_attempted;

void sched_runner_cleanup_lights(void)
{
    if (!s_persist_attempted) return;
    /* A measuring AMBIT cannot service off commands. Reset aborts even an
     * autonomous run, then its application startup disables the AS7341 LED.
     * CHIP_EN is shared: unfinished/buffered runs on ALL channels are lost.
     * Do this before publishing STOPPED, including stops between actions or
     * while idle. No ping gate: its negative cache may describe a busy AMBIT.
     * If another UART owner holds a lock, remain STOPPING and retry; callers
     * can time out, but must never observe a falsely successful stop. */
    while (uart_sensors_reset_all(1000) != ESP_OK) {
        ESP_LOGW(TAG, "waiting to reset AMBITs after persistent trace");
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    s_persist_attempted = false;
}

/* ── step input access ────────────────────────────────────────────────── */

static const sched_entry_t *step_input(const sched_step_t *step,
                                       const sched_program_t *prog,
                                       const char *name)
{
    for (int e = 0; e < step->entry_count; e++) {
        const sched_entry_t *en = &prog->entries[step->entry_start + e];
        if (strcmp(step->action->inputs[en->input_idx].name, name) == 0) return en;
    }
    return NULL;
}

/* Channel mask. n == 0 (input absent) means "all channels that answer a
 * ping" — the document is experiment intent, channel topology is device
 * state, so ping-gating below decides what actually runs either way. */
static uint8_t channels_mask(const sched_step_t *step, const sched_program_t *prog)
{
    const sched_entry_t *en = step_input(step, prog, "channels");
    if (en == NULL || en->type != SCHED_VAL_CHANNELS || en->u.chans.n == 0) {
        return (1u << UART_SENSOR_NUM_CHANNELS) - 1u;
    }
    uint8_t mask = 0;
    for (uint8_t i = 0; i < en->u.chans.n; i++) mask |= (uint8_t)(1u << en->u.chans.v[i]);
    return mask;
}

static bool ch_ping(uint8_t ch)
{
    bool connected = false;
    cmd_result_t r = cmd_uart_ping(ch, &connected);
    return r.status == ESP_OK && connected;
}

/* Present AND cleared by the attach-time firmware gate (ambit_attach_gate.h): an
 * AMBIT whose (MAC, firmware) has not been checked against the SD target is not
 * measured; the check runs on the maintenance worker and updates it first if it
 * is older. An identity that cannot be read is never held (it cannot be
 * auto-updated). `may_fetch` false = identity from the cache only, for loops that
 * run while another channel is already measuring (no cmd33 on the wire then; the
 * caller prefetched identities before its first trigger). */
static bool ch_gate(uint8_t ch, bool may_fetch)
{
    if (!ch_ping(ch)) return false;
    ambit_device_info_t inf;
    const bool known = may_fetch ? (cmd_ambit_device_info(ch, &inf).status == ESP_OK && inf.valid)
                                 : (cmd_ambit_device_info_cached(ch, &inf) && inf.valid);
    const bool was_held = ambit_attach_gate_held(ch);
    const bool allow = ambit_attach_gate_allow(ch, known ? inf.device_id : NULL, known ? inf.fw_version : NULL,
                                               esp_timer_get_time() / 1000);
    if (!allow && !was_held) {
        ESP_LOGW(TAG, "AMBIT%u %s fw %s: holding measurement until its firmware is checked "
                      "against the SD target", ch + 1, inf.device_id, inf.fw_version);
    } else if (allow && was_held) {
        ESP_LOGW(TAG, "AMBIT%u %s fw %s: firmware check passed, measuring", ch + 1, inf.device_id, inf.fw_version);
    }
    return allow;
}

static bool ch_present(uint8_t ch)
{
    return ch_gate(ch, true);
}

/* Record a routine failure's context for run_job's throttled log line and
 * return ESP_FAIL. The action itself stays silent (single logging path). */
static esp_err_t act_fail(sched_runner_act_ctx_t *ctx, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ctx->fail_detail, sizeof(ctx->fail_detail), fmt, ap);
    va_end(ap);
    return ESP_FAIL;
}

/* Interruptible sleep in 100 ms chunks; returns false when the runner is
 * stopping. The chunk bounds the stop latency, not the timing accuracy. */
static bool act_sleep_ms(uint32_t ms)
{
    while (ms > 0) {
        if (sched_runner_should_stop()) return false;
        uint32_t chunk = ms > 100 ? 100 : ms;
        vTaskDelay(pdMS_TO_TICKS(chunk));
        ms -= chunk;
    }
    return true;
}

static int64_t now_wall_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

/* ── ambit/trace ───────────────────────────────────────────────────────── */

/* Caller-owned per-channel trigger→fetch attribution. Static (not stack):
 * four pendings carry the 544 B cmd buffer + 512 B protocol ref each, which
 * would eat most of the runner's 8 KiB stack. Only the runner task touches
 * them; this adapter keeps only the catalog-facing names. */
static ambit_trace_pending_t s_pend[UART_SENSOR_NUM_CHANNELS];

static const sched_protocol_t *find_protocol(const sched_program_t *prog,
                                             const char *name)
{
    for (int p = 0; p < prog->protocol_count; p++) {
        const char *pn = sched_pool_str(prog, prog->protocols[p].name_off);
        if (pn != NULL && strcmp(pn, name) == 0) return &prog->protocols[p];
    }
    return NULL;
}

static esp_err_t act_ambit_trace(void *vctx, const sched_step_t *step,
                                 const sched_program_t *prog)
{
    sched_runner_act_ctx_t *ctx = vctx;
    const sched_entry_t *e_proto  = step_input(step, prog, "protocol");
    const sched_entry_t *e_hold   = step_input(step, prog, "hold_window");
    const sched_entry_t *e_tag    = step_input(step, prog, "tag");
    const sched_entry_t *e_margin = step_input(step, prog, "deadline_margin");

    const char *pname = (e_proto && e_proto->type == SCHED_VAL_STR)
                            ? sched_pool_str(prog, e_proto->u.str_off) : NULL;
    const sched_protocol_t *proto = pname ? find_protocol(prog, pname) : NULL;
    if (proto == NULL) {
        /* The compiler guarantees the reference; a miss is a build bug, and
         * it fails every firing — route it through the throttled path. */
        return act_fail(ctx, "unknown protocol '%s'", pname ? pname : "?");
    }
    /* tag labels WHY the job fired ("edge"); it rides alongside the protocol
     * name rather than replacing it. Writing it into protocol_ref.protocol —
     * which fw ≤ 2.0.0 did — made protocol.name="edge" and lost "MPF" entirely,
     * so a filter on the protocol silently missed every tagged run. `label` is
     * console-only, where the tag is the more useful of the two. */
    const char *tag = (e_tag && e_tag->type == SCHED_VAL_STR)
                          ? sched_pool_str(prog, e_tag->u.str_off) : NULL;
    const char *label = tag != NULL ? tag : pname;
    const bool hold_window = e_hold != NULL && e_hold->u.i != 0;
    const int64_t margin_ms = e_margin ? e_margin->u.i : 15000;

    /* Six-field segments map one-to-one; both structs are the AMBIT wire
     * format, T1's in firmware order, T2's compile-checked. */
    ambit_trace_segment_t segs[SCHED_SPEC_MAX_SEGMENTS];
    const int nseg = proto->segment_count;
    for (int i = 0; i < nseg; i++) {
        segs[i] = (ambit_trace_segment_t) {
            .type        = proto->segments[i].type,
            .far_red     = proto->segments[i].far_red != 0,
            .pulses      = proto->segments[i].pulses,
            .freq        = proto->segments[i].freq,
            .actinic     = proto->segments[i].actinic,
            .subsampling = proto->segments[i].subsampling,
        };
    }
    const uint8_t mask = channels_mask(step, prog);

    /* Reserve setup across ALL channels before triggering the first leaf.
     * Missing identity on a later parallel channel cannot cause cmd33 reads
     * while an earlier one is already measuring. */
    sensor_inventory_veto_begin();
    for (uint8_t ch = 0; ch < UART_SENSOR_NUM_CHANNELS; ++ch) {
        if (!(mask & (1u << ch)) || sched_runner_should_stop()) continue;
        if (ch_ping(ch)) { ambit_device_info_t info; (void)cmd_ambit_device_info(ch, &info); }
    }
    if (hold_window) device_commands_measurement_begin();

    ambit_trace_options_t opts = {
        .persist         = proto->persist,
        .allow_interrupt = proto->allow_interrupt != 0,
        .timeout_ms      = TRACE_TRIGGER_TIMEOUT_MS,
    };
    snprintf(opts.protocol_ref.protocol, sizeof(opts.protocol_ref.protocol),
             "%s", pname);
    if (tag != NULL) {
        snprintf(opts.protocol_ref.tag, sizeof(opts.protocol_ref.tag), "%s", tag);
    }

    int pending_count = 0;
    int64_t t0[UART_SENSOR_NUM_CHANNELS] = { 0 };
    /* Per channel: one gateway carries AMBITs on different firmware (the
     * Nergena cohort mixes 1.4.0 on channels 0/1 with 1.3.0 on 2/3), and the
     * two engines have different time bases (ambit_trace.h). Poll start AND
     * deadline use this one value, from the single helper in ambit_trace. */
    int64_t est_ms[UART_SENSOR_NUM_CHANNELS] = { 0 };
    for (uint8_t ch = 0; ch < UART_SENSOR_NUM_CHANNELS; ch++) {
        if (!(mask & (1u << ch))) continue;
        if (sched_runner_should_stop()) break;
        if (!ch_gate(ch, false)) continue;   /* identities prefetched above */
        if (sched_runner_should_stop()) break; /* between ping and trigger */
        if (opts.persist) s_persist_attempted = true;
        cmd_result_t r = ambit_trace_trigger(ch, segs, (size_t)nseg, &opts, &s_pend[ch]);
        if (r.status == ESP_OK) {
            t0[ch] = esp_timer_get_time() / 1000;
            /* Cache-only identity: building the run array inside the trigger
             * already fetched it (or failed to), and the AMBIT is measuring
             * now, so a UART fetch here could not be answered anyway. An
             * unknown identity resolves to the paced (longer) estimate. */
            ambit_device_info_t info;
            const bool known = cmd_ambit_device_info_cached(ch, &info);
            est_ms[ch] = ambit_trace_estimate_ms_for(
                segs, (size_t)nseg, ambit_trace_engine_for(known ? &info : NULL));
            pending_count++;
        } else {
            (void)act_fail(ctx, "ch%u trigger: %s", ch, r.message);
        }
    }

    int fetched = 0, chan_failed = 0;
    while (pending_count > 0) {
        if (!act_sleep_ms(POLL_INTERVAL_MS)) break; /* exit cleanup resets persisted runs */
        int64_t now = esp_timer_get_time() / 1000;
        for (uint8_t ch = 0; ch < UART_SENSOR_NUM_CHANNELS; ch++) {
            if (t0[ch] == 0) continue;
            if (sched_runner_should_stop()) break; /* before the next channel */
            int64_t elapsed = now - t0[ch];
            /* Inside its run window the channel is measuring by definition:
             * no poll, so nothing lands on a light-sleeping AMBIT. */
            if (elapsed < est_ms[ch]) continue;
            uint8_t st = 0xFF;
            cmd_result_t pr = cmd_ambit_poll(ch, &st, TRACE_POLL_TIMEOUT_MS);
            if (sched_runner_should_stop()) break; /* between poll and fetch */
            if (pr.status == ESP_OK && st == AMBIT_ASYNC_DONE) {
                ambit_trace_result_t res;
                cmd_result_t fr = ambit_trace_fetch(ch, &s_pend[ch], true,
                                                    TRACE_FETCH_TIMEOUT_MS, &res);
                if (fr.status == ESP_OK) {
                    if (res.measure_id < 0) {
                        /* Warn even on partial loss. A completed fetch still
                         * advances the sequence: a later step may be the one
                         * that switches off a persisted actinic LED. */
                        ESP_LOGW(TAG, "%s ch%u: %u points measured but not stored",
                                 label, ch, (unsigned)res.points);
                    } else {
                        ESP_LOGI(TAG, "%s ch%u: %u points, %.1fC, stored %lld "
                                 "(%llds after trigger, est %llds)",
                                 label, ch, (unsigned)res.points, res.leaf_temp,
                                 (long long)res.measure_id, (long long)(elapsed / 1000),
                                 (long long)(est_ms[ch] / 1000));
                    }
                    fetched++;
                } else {
                    (void)act_fail(ctx, "ch%u fetch: %s", ch, fr.message);
                    chan_failed++;
                }
                t0[ch] = 0;
                pending_count--;
            } else if (pr.status == ESP_OK && st == AMBIT_ASYNC_ERROR) {
                (void)act_fail(ctx, "ch%u: ambit reported run error", ch);
                t0[ch] = 0;
                pending_count--;
                chan_failed++;
            } else if (elapsed > est_ms[ch] + margin_ms) {
                (void)act_fail(ctx, "ch%u: no result after %lldms (est %lldms) — ambit broken?",
                               ch, (long long)elapsed, (long long)est_ms[ch]);
                t0[ch] = 0;
                pending_count--;
                chan_failed++;
            }
            /* else idle/busy — or no answer at all: a run slightly past its
             * estimate looks exactly like that (the AMBIT cannot answer while
             * measuring), so the channel stays "measuring" until the deadline.
             * Same accounting as before; only the pre-window polls are gone. */
        }
    }

    /* Preserve acquisition's existing recovery policy. A lost ACK or an
     * unproven completion keeps its inventory busy bit: refresh must wait for
     * a later definitive acquisition result or an existing reset owner. */
    if (hold_window) device_commands_measurement_end();
    sensor_inventory_veto_end();

    /* Failure accounting: "no AMBIT responded" and "every triggered channel
     * failed" are job failures. One completed fetch counts as success even
     * when storage failed. A stop abort is neither (run_job skips
     * counting when should_stop is set). */
    if (pending_count + fetched + chan_failed == 0) {
        return act_fail(ctx, "no AMBIT responded");
    }
    if (fetched == 0 && !sched_runner_should_stop()) {
        if (ctx->fail_detail[0] == '\0') (void)act_fail(ctx, "no channel stored");
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* ── ambit/spectrum, ambit/leaf-temp ───────────────────────────────────── */

/* Shared store shape for spectrum and leaf-temperature actions: provenance
 * metadata from the cached device info, store through the fused helper. */
static int64_t store_small(uint8_t ch, const char *cmd_raw, const char *payload,
                           int64_t start_ms, int64_t end_ms)
{
    ambit_device_info_t info;
    const char *dev = ambit_device_name(ch, &info);
    char meta[200];
    int o = snprintf(meta, sizeof meta, "{");
    o += ambit_config_kvs(&info, meta + o, sizeof meta - o);
    snprintf(meta + o, sizeof meta - o, "}");
    return ambit_store_small(ch, dev, cmd_raw, meta, start_ms, end_ms, payload);
}

/* Spectra are on the schema-tagged v3 family, so their provenance lives inside
 * the payload and the v2 metadata splice above does not apply. cmd_raw is still
 * stored for replay diagnostics; the publisher routes on the schema prefix.
 * The caller resolves identity once so the cmd 35 firmware gate and the store
 * share the same cached view. */
static int64_t store_spectrum(uint8_t ch, const char *dev, const ambit_device_info_t *info,
                              const uint16_t *spec, float par,
                              int64_t start_ms, int64_t end_ms)
{
    char chan[12];
    snprintf(chan, sizeof chan, "uart_%u", (unsigned)ch);
    int64_t mid = 0;
    if (cmd_next_measure_id(&mid).status != ESP_OK) return -1;

    payload_v3_spectrum_input_t in = {
        .measure_id          = mid,
        .channel             = chan,
        .device              = dev,
        .sensor_id           = info->valid ? info->device_id : NULL,
        .start_utc_ms        = start_ms,
        .end_utc_ms          = end_ms,
        .calibration_present = info->valid,
        .cal_version         = info->cal_version,
        .par                 = (double)par,
    };
    for (size_t i = 0; i < PAYLOAD_V3_SPECTRUM_BINS; ++i) in.spectrum[i] = spec[i];

    char payload[PAYLOAD_V3_SPECTRUM_CAP];
    char err[96];
    if (!payload_v3_build_spectrum(payload, sizeof payload, &in, err, sizeof err)) {
        ESP_LOGE(TAG, "spectrum payload build failed: %s", err);
        return -1;
    }
    measurement_event_desc_t d = {
        .measure_id = mid,
        .channel    = chan,
        .device     = dev,
        .tag        = MEASUREMENT_TAG_MEASUREMENT,
        .cmd_raw    = "get_par",
        .start_ms   = start_ms,
        .end_ms     = end_ms,
        .payload_json = payload,
    };
    return cmd_store_event(&d).status == ESP_OK ? mid : -1;
}

/* cmd 35 sibling: the decoded frame goes out as ambit.spectrum/2. The frame is
 * copied field by field into the payload input because payload_codec does not
 * see ambit_protocol.h (its host test builds the codec alone). */
static int64_t store_spectrum_raw(uint8_t ch, const char *dev, const ambit_device_info_t *info,
                                  const ambit_spec_raw_t *f,
                                  int64_t start_ms, int64_t end_ms)
{
    char chan[12];
    snprintf(chan, sizeof chan, "uart_%u", (unsigned)ch);
    int64_t mid = 0;
    if (cmd_next_measure_id(&mid).status != ESP_OK) return -1;

    payload_v3_spectrum_raw_input_t in = {
        .measure_id          = mid,
        .channel             = chan,
        .device              = dev,
        .sensor_id           = info->valid ? info->device_id : NULL,
        .start_utc_ms        = start_ms,
        .end_utc_ms          = end_ms,
        .calibration_present = info->valid,
        .cal_version         = info->cal_version,
        .atime               = f->atime,
        .astep               = f->astep,
        .gain_low            = f->gain_low,
        .gain_high           = f->gain_high,
        .tint_ms             = (double)ambit_spec_tint_ms(f->atime, f->astep),
        .flags               = f->flags,
        .sat_mask            = f->sat_mask,
        .clip_mask           = f->clip_mask,
        .par                 = (double)f->par,
        .par_tier2           = (double)f->par_tier2,
    };
    for (size_t i = 0; i < PAYLOAD_V3_SPECTRUM_BINS; ++i) {
        in.spectrum[i]     = f->raw[i];
        in.spectrum_cal[i] = (double)f->chan[i];
    }

    char payload[PAYLOAD_V3_SPECTRUM_RAW_CAP];
    char err[96];
    if (!payload_v3_build_spectrum_raw(payload, sizeof payload, &in, err, sizeof err)) {
        ESP_LOGE(TAG, "spectrum raw payload build failed: %s", err);
        return -1;
    }
    measurement_event_desc_t d = {
        .measure_id = mid,
        .channel    = chan,
        .device     = dev,
        .tag        = MEASUREMENT_TAG_MEASUREMENT,
        .cmd_raw    = "get_spec_raw",
        .start_ms   = start_ms,
        .end_ms     = end_ms,
        .payload_json = payload,
    };
    return cmd_store_event(&d).status == ESP_OK ? mid : -1;
}

/* cmd 35 shipped in AMBIT fw 1.2.0; an older image logs "Bad command" and
 * answers nothing, so asking it costs the full 5 s query timeout per read per
 * channel — before every MPF in a qE schedule. Gate on the cached identity
 * instead and fall back to cmd 31, which every AMBIT answers. Unknown
 * identity (fetch failed) tries cmd 35 and lets the read report. */
static bool ambit_supports_spec_raw(const ambit_device_info_t *info)
{
    if (!info->valid) return true;
    unsigned major = 0, minor = 0;
    if (sscanf(info->fw_version, "%u.%u", &major, &minor) != 2) return true;
    return major > 1 || (major == 1 && minor >= 2);
}

static esp_err_t act_ambit_spectrum(void *vctx, const sched_step_t *step,
                                    const sched_program_t *prog)
{
    sched_runner_act_ctx_t *ctx = vctx;
    const uint8_t mask = channels_mask(step, prog);
    const sched_entry_t *e_raw = step_input(step, prog, "raw");
    const bool want_raw = e_raw != NULL && e_raw->u.i != 0;
    /* One WARN per channel per boot when `raw: true` degrades to cmd 31: the
     * data says which schema it got, and repeating the line every five
     * minutes for the life of an old AMBIT is the flood the throttle exists
     * to prevent. */
    static uint8_t s_raw_fallback_warned = 0;
    int present = 0, stored_ok = 0;
    for (uint8_t ch = 0; ch < UART_SENSOR_NUM_CHANNELS; ch++) {
        if (!(mask & (1u << ch))) continue;
        if (sched_runner_should_stop()) break;
        if (!ch_present(ch)) continue;
        if (sched_runner_should_stop()) break; /* between ping and read */
        present++;
        ambit_device_info_t info;
        const char *dev = ambit_device_name(ch, &info);
        const bool use_raw = want_raw && ambit_supports_spec_raw(&info);
        if (want_raw && !use_raw && !(s_raw_fallback_warned & (1u << ch))) {
            s_raw_fallback_warned |= (uint8_t)(1u << ch);
            ESP_LOGW(TAG, "%s: spectra ch%u: AMBIT fw %s predates cmd 35 (1.2.0); "
                     "using cmd 31 (ambit.spectrum/1)", ctx->job_name, ch, info.fw_version);
        }
        int64_t start_ms = now_wall_ms();
        int64_t mid;
        float par;
        if (use_raw) {
            ambit_spec_raw_t f;
            cmd_result_t r = cmd_ambit_get_spec_raw(ch, &f);
            int64_t end_ms = now_wall_ms();
            if (r.status != ESP_OK) {
                (void)act_fail(ctx, "spectra ch%u: raw read failed: %s", ch, r.message);
                continue;
            }
            par = f.par;
            mid = store_spectrum_raw(ch, dev, &info, &f, start_ms, end_ms);
        } else {
            uint16_t spec[10] = { 0 };
            par = 0;
            cmd_result_t r = cmd_ambit_get_spec(ch, spec, &par);
            int64_t end_ms = now_wall_ms();
            if (r.status != ESP_OK) {
                (void)act_fail(ctx, "spectra ch%u: read failed: %s", ch, r.message);
                continue;
            }
            mid = store_spectrum(ch, dev, &info, spec, par, start_ms, end_ms);
        }
        /* A missing stored id is a failure, not a warning — a measurement
         * that did not persist did not happen. */
        if (mid < 0) {
            (void)act_fail(ctx, "spectra ch%u: PAR=%.2f store failed", ch, (double)par);
            continue;
        }
        ESP_LOGI(TAG, "%s: spectra ch%u: PAR=%.2f%s id=%lld",
                 ctx->job_name, ch, (double)par, use_raw ? " (cmd35)" : "", (long long)mid);
        stored_ok++;
    }
    if (present == 0) {
        return act_fail(ctx, "spectra: no AMBIT responded");
    }
    if (stored_ok != present && ctx->fail_detail[0] == '\0') {
        (void)act_fail(ctx, "spectra: %d/%d channels stored", stored_ok, present);
    }
    return stored_ok == present ? ESP_OK : ESP_FAIL;
}

static esp_err_t act_ambit_leaf_temp(void *vctx, const sched_step_t *step,
                                     const sched_program_t *prog)
{
    sched_runner_act_ctx_t *ctx = vctx;
    const uint8_t mask = channels_mask(step, prog);
    int present = 0, stored_ok = 0;
    for (uint8_t ch = 0; ch < UART_SENSOR_NUM_CHANNELS; ch++) {
        if (!(mask & (1u << ch))) continue;
        if (sched_runner_should_stop()) break;
        if (!ch_present(ch)) continue;
        if (sched_runner_should_stop()) break; /* between ping and read */
        present++;
        int64_t start_ms = now_wall_ms();
        float leaf = 0, chip = 0;
        cmd_result_t r = cmd_ambit_get_temp(ch, &leaf, &chip);
        int64_t end_ms = now_wall_ms();
        if (r.status != ESP_OK) {
            (void)act_fail(ctx, "leaf-temp ch%u: read failed: %s", ch, r.message);
            continue;
        }
        char payload[64];
        snprintf(payload, sizeof payload, "{\"leaf\":%.2f,\"chip\":%.2f}",
                 (double)leaf, (double)chip);
        int64_t mid = store_small(ch, "get_temp", payload, start_ms, end_ms);
        if (mid < 0) {
            (void)act_fail(ctx, "leaf-temp ch%u: store failed", ch);
            continue;
        }
        stored_ok++;
    }
    if (present == 0) return act_fail(ctx, "leaf-temp: no AMBIT responded");
    return stored_ok == present ? ESP_OK : ESP_FAIL;
}

/* ── ambit/actinic ─────────────────────────────────────────────────────── */

static esp_err_t act_ambit_actinic(void *vctx, const sched_step_t *step,
                                   const sched_program_t *prog)
{
    sched_runner_act_ctx_t *ctx = vctx;
    const sched_entry_t *e_level = step_input(step, prog, "level");
    const sched_entry_t *e_dur   = step_input(step, prog, "duration");
    const int32_t level = e_level ? (int32_t)e_level->u.i : 0;
    const int64_t duration_ms = e_dur ? e_dur->u.i : 0;
    const uint8_t mask = channels_mask(step, prog);
    if (duration_ms <= 0) return ESP_ERR_INVALID_ARG; /* compiler enforces ≥ 1 */

    /* Cmd 4 type 5 pulses the actinic LED at `var` current for `var2`×100 ms,
     * self-timed on the AMBIT. var2 is a byte, so a long duration is a chain
     * of ≤25.5 s pulses with a stop check between them. */
    #define ACTINIC_CHUNK_MS 25500
    uint8_t dac[UART_SENSOR_NUM_CHANNELS] = { 0 };
    bool lit[UART_SENSOR_NUM_CHANNELS] = { false };
    esp_err_t result = ESP_OK;

    for (uint8_t ch = 0; ch < UART_SENSOR_NUM_CHANNELS; ch++) {
        if (!(mask & (1u << ch))) continue;
        if (sched_runner_should_stop()) break;
        if (!ch_present(ch)) continue;
        if (sched_runner_should_stop()) break; /* between ping and info read */
        ambit_device_info_t info;
        cmd_result_t ir = cmd_ambit_device_info(ch, &info);
        if (ir.status != ESP_OK || !info.valid) {
            (void)act_fail(ctx, "actinic ch%u: no device info (%s)", ch, ir.message);
            result = ESP_FAIL;
            continue;
        }
        /* WRENCH convention (ambit_actinic_to_dac): negative = raw DAC,
         * positive = PAR µmol converted by the calibration coefficient. */
        dac[ch] = ambit_actinic_to_dac((int16_t)level, info.actinic_coef);
    }

    int64_t remaining = duration_ms;
    while (remaining > 0 && !sched_runner_should_stop()) {
        const int chunk = remaining > ACTINIC_CHUNK_MS ? ACTINIC_CHUNK_MS : (int)remaining;
        for (uint8_t ch = 0; ch < UART_SENSOR_NUM_CHANNELS; ch++) {
            if (sched_runner_should_stop()) break; /* before the next channel */
            if (!(mask & (1u << ch))) continue;
            if (!ch_present(ch)) continue;
            if (sched_runner_should_stop()) break; /* between ping and pulse */
            cmd_result_t r = cmd_ambit_actinic(ch, 5, dac[ch], (uint8_t)(chunk / 100));
            if (r.status != ESP_OK) {
                (void)act_fail(ctx, "actinic ch%u: %s", ch, r.message);
                result = ESP_FAIL;
            } else {
                lit[ch] = true;
            }
        }
        if (!act_sleep_ms((uint32_t)chunk)) break; /* stop requested */
        remaining -= chunk;
    }

    /* Cleanup runs even on stop. The pulse self-terminates; the additional
     * zero-current request maps to cmd 4 type 0 (off only), never a 4 mA pulse. */
    for (uint8_t ch = 0; ch < UART_SENSOR_NUM_CHANNELS; ch++) {
        if (!lit[ch]) continue;
        (void)cmd_ambit_actinic(ch, 5, 0, 1);
    }
    #undef ACTINIC_CHUNK_MS
    return result;
}

/* ── device/status-report ──────────────────────────────────────────────── */

static esp_err_t act_status_report(void *vctx, const sched_step_t *step,
                                   const sched_program_t *prog)
{
    sched_runner_act_ctx_t *ctx = vctx;
    if (step_input(step, prog, "tags") != NULL) {
        /* v1: the STATUS payload has no room for schedule tags (319 B
         * headroom, device_commands.c budget comment) — accepted and ignored
         * rather than failing a schedule that carries them. */
        ESP_LOGW(TAG, "%s: status-report tags are not supported in v1 — ignored",
                 ctx->job_name);
    }
    cmd_result_t r = cmd_store_status_event();
    if (r.status != ESP_OK) {
        return act_fail(ctx, "status-report: %s", r.message);
    }
    return ESP_OK;
}

/* ── db/store-event ────────────────────────────────────────────────────── */

/* Resolve a $-placeholder to its typed JSON token (the writer itself lives in
 * sched_runner_json.c, host-tested). Unset device facts resolve to "" / 0
 * rather than failing the event — a partially-provisioned unit still
 * reports. */
static void jw_placeholder(sched_jw_t *w, const char *ph,
                           const sched_runner_act_ctx_t *ctx)
{
    if (sched_jw_job_placeholder(w, ph, ctx)) {
        return;
    } else if (strcmp(ph, "$deployment") == 0) {
        /* Read at action time so a retained set_location command takes effect
         * on the next event without stopping/reloading a running campaign. */
        char deployment[64] = "";
        (void)device_config_get_deployment(deployment, sizeof(deployment));
        sched_jw_str(w, deployment);
    } else if (strcmp(ph, "$lat") == 0 || strcmp(ph, "$lon") == 0) {
        double lat, lon;
        time_sync_get_location(&lat, &lon, NULL);
        sched_jw_raw(w, "%.5f", strcmp(ph, "$lat") == 0 ? lat : lon);
    } else if (strcmp(ph, "$tz") == 0) {
        char tz[48] = "";
        (void)device_config_get_timezone(tz, sizeof(tz));
        sched_jw_str(w, tz);
    } else if (strcmp(ph, "$boot_epoch") == 0) {
        sched_jw_raw(w, "%lld", (long long)ctx->boot_epoch);
    } else if (strcmp(ph, "$uptime_ms") == 0) {
        sched_jw_raw(w, "%lld", (long long)(esp_timer_get_time() / 1000));
    } else if (strcmp(ph, "$sd_ready") == 0) {
        bool ready = false;
        (void)cmd_sd_ready(&ready);
        sched_jw_raw(w, "%s", ready ? "true" : "false");
    } else {
        sched_jw_str(w, ph); /* compiler validated the set; unreachable */
    }
}

static esp_err_t act_db_store_event(void *vctx, const sched_step_t *step,
                                    const sched_program_t *prog)
{
    sched_runner_act_ctx_t *ctx = vctx;
    char chan[12] = "";
    const sched_entry_t *e_chan = step_input(step, prog, "channel");
    if (e_chan != NULL) snprintf(chan, sizeof chan, "uart_%d", (int)e_chan->u.i);

    const sched_entry_t *e_kind = step_input(step, prog, "kind");
    const char *kind = (e_kind && e_kind->type == SCHED_VAL_STR)
                           ? sched_pool_str(prog, e_kind->u.str_off) : NULL;

    int64_t measure_id = 0;
    cmd_result_t idr = cmd_next_measure_id(&measure_id);
    if (idr.status != ESP_OK) {
        return act_fail(ctx, "store-event: no measure id: %s", idr.message);
    }

    /* kind stamps into data.kind (design catalog row). The compiler REQUIRES
     * kind (T3 review blocker 5: an omitted kind — e.g. a store-event step
     * with no `with:` at all — reached jw_str(NULL) and reboot-looped the
     * device); the runtime guard stays as belt-and-braces — absent kind
     * simply omits the member instead of dereferencing NULL. 768 B covers
     * 16 keys of realistic field data with placeholder expansions; overflow
     * fails the step loudly instead of storing a torn object. */
    char payload[768], metadata[768];
    if (!sched_build_map_json(payload, sizeof payload, "data",
                              kind != NULL ? "kind" : NULL, kind,
                              step, prog, ctx, jw_placeholder)) {
        return act_fail(ctx, "store-event: data map too large");
    }
    const bool has_meta = step_input(step, prog, "metadata") != NULL;
    if (has_meta && !sched_build_map_json(metadata, sizeof metadata, "metadata",
                                          NULL, NULL, step, prog, ctx,
                                          jw_placeholder)) {
        return act_fail(ctx, "store-event: metadata map too large");
    }

    const int64_t now = now_wall_ms();
    measurement_event_desc_t d = {
        .measure_id    = measure_id,
        .channel       = chan,
        .tag           = MEASUREMENT_TAG_MEASUREMENT,
        .start_ms      = now,
        .end_ms        = now,
        .metadata_json = has_meta ? metadata : NULL,
        .payload_json  = payload,
    };
    cmd_result_t r = cmd_store_event(&d);
    if (r.status != ESP_OK) {
        return act_fail(ctx, "store-event: %s", r.message);
    }
    ESP_LOGI(TAG, "%s: stored event id=%lld %s", ctx->job_name,
             (long long)measure_id, payload);
    return ESP_OK;
}

/* ── device/log, device/sleep ──────────────────────────────────────────── */

static esp_err_t act_device_log(void *vctx, const sched_step_t *step,
                                const sched_program_t *prog)
{
    sched_runner_act_ctx_t *ctx = vctx;
    const sched_entry_t *e_msg = step_input(step, prog, "message");
    const char *msg = (e_msg && e_msg->type == SCHED_VAL_STR)
                          ? sched_pool_str(prog, e_msg->u.str_off) : "(empty)";
    ESP_LOGI(TAG, "%s: %s", ctx->job_name, msg);
    return ESP_OK;
}

static esp_err_t act_device_sleep(void *vctx, const sched_step_t *step,
                                  const sched_program_t *prog)
{
    (void)vctx;
    const sched_entry_t *e_dur = step_input(step, prog, "duration");
    const int64_t ms = e_dur ? e_dur->u.i : 0;
    if (ms <= 0) return ESP_ERR_INVALID_ARG;
    (void)act_sleep_ms((uint32_t)ms); /* honours stop; run_job sees the flag */
    return ESP_OK;
}

/* ── binding ───────────────────────────────────────────────────────────── */

void sched_runner_bind_actions(void)
{
    static bool s_bound = false;
    if (s_bound) return;
    /* Every catalog action must have a run function before the first start;
     * a miss is a code bug, not a runtime condition. */
    ESP_ERROR_CHECK(sched_action_bind("ambit/trace",          &s_act_ctx, act_ambit_trace));
    ESP_ERROR_CHECK(sched_action_bind("ambit/spectrum",       &s_act_ctx, act_ambit_spectrum));
    ESP_ERROR_CHECK(sched_action_bind("ambit/leaf-temp",      &s_act_ctx, act_ambit_leaf_temp));
    ESP_ERROR_CHECK(sched_action_bind("ambit/actinic",        &s_act_ctx, act_ambit_actinic));
    ESP_ERROR_CHECK(sched_action_bind("device/status-report", &s_act_ctx, act_status_report));
    ESP_ERROR_CHECK(sched_action_bind("db/store-event",       &s_act_ctx, act_db_store_event));
    ESP_ERROR_CHECK(sched_action_bind("device/log",           &s_act_ctx, act_device_log));
    ESP_ERROR_CHECK(sched_action_bind("device/sleep",         &s_act_ctx, act_device_sleep));
    s_bound = true;
}
