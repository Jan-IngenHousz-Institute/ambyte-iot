/*
 * sched_budget: what one firing of a protocol costs: samples, time, light
 * and stored bytes. Pure arithmetic over the compiled segments, shared by the
 * compiler's run-limit rules and by `sched_host --budget`.
 */

#include "sched_spec.h"

#include <string.h>

/* ── ambit.trace/3 size model ────────────────────────────────────────────
 *
 * Mirrors the scheduled inputs to payload_v3_build_trace without depending
 * on payload_codec. The host tests exercise the production writer. See
 * sched_spec.h for the timing and array assumptions.
 *
 * The fixed allowance covers the replay command (544 B buffer), 16 decoded
 * segments (<= 44 B each), identity, calibration, timestamps and framing.
 * Protocol names are YAML keys with no JSON escapes, and the runner sets
 * no protocol ID. Allow for escaped device and tag bytes (19 and 31 bytes
 * before escaping) and the short free-run t0/dt and t_est fields. */
#define BOUND_FIXED_BYTES        2048u
#define BOUND_TAG_BYTES          32u   /* AMBIT_PROTOCOL_TAG_CAP */
/* `,"fluo_630_signal":{"u":"count","t":[` + `],"v":[` + `]}` is 46 B for the
 * longest series name. */
#define BOUND_SERIES_BYTES       48u
#define BOUND_COUNT_VALUE_BYTES  6u    /* "65535," */
#define BOUND_TEMP_VALUE_BYTES   8u    /* "-273.15," */
/* The AMBIT resamples leaf temperature at most every 2 s into a 512-entry
 * buffer (PAM.cpp d_env->init(512)); the first sample is taken at run start. */
#define BOUND_TEMP_PERIOD_MS     2000u
#define BOUND_TEMP_MAX_SAMPLES   512u
/* Paced-engine wall time on top of the pulse train: 500 ms per run and 100 ms
 * per segment (ambit_trace.h). This allowance only affects payload sizing. */
#define BOUND_RUN_SETUP_MS       500u
#define BOUND_SEGMENT_MS         100u

static uint32_t decimal_digits(uint32_t v)
{
    uint32_t n = 1;
    while (v >= 10u) { v /= 10u; n++; }
    return n;
}

void sched_protocol_budget(const sched_program_t *prog, const sched_protocol_t *proto,
                           sched_run_budget_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (proto == NULL) return;

    bool far_red = false;
    uint64_t pulse_us = 0, led_us = 0;
    for (int i = 0; i < proto->segment_count && i < SCHED_SPEC_MAX_SEGMENTS; i++) {
        const sched_segment_t *s = &proto->segments[i];
        if (s->type == 0 || s->freq == 0 || s->pulses == 0) continue;
        const uint32_t optional = s->subsampling == 0 ? 0u
                                : s->subsampling == 1 ? (uint32_t)s->pulses
                                                      : (uint32_t)s->pulses / 8u;
        if (s->far_red) far_red = true;
        out->active_segments++;
        out->points += s->pulses;
        out->ambient_points += optional;
        if (s->type == 1) out->reflection_points += optional;
        const uint64_t us = (uint64_t)s->pulses * 1000000u / s->freq;
        pulse_us += us;
        /* ambit_actinic_to_dac maps valid PAR to at least 4 and out-of-range
         * levels to zero. Both AMBIT trace engines turn codes 0..3 off. */
        const bool raw_on = s->actinic >= -255 && s->actinic <= -4;
        const bool par_on = s->actinic >= 1 && s->actinic <= 9999;
        if (raw_on || par_on) led_us += us;
        if (s->freq > out->max_freq) out->max_freq = s->freq;
        if (s->actinic < 0 && (uint16_t)(-(int32_t)s->actinic) > out->max_raw_code) {
            out->max_raw_code = (uint16_t)(-(int32_t)s->actinic);
        }
        if (s->actinic > 0 && (uint16_t)s->actinic > out->max_par) {
            out->max_par = (uint16_t)s->actinic;
        }
    }
    /* 16 segments x 65535 pulses at 1 Hz is 1.05e12 µs: clamp into uint32 ms. */
    const uint64_t pulse_ms = (pulse_us + 999u) / 1000u;
    const uint64_t led_ms = (led_us + 999u) / 1000u;
    out->pulse_ms = pulse_ms > UINT32_MAX ? UINT32_MAX : (uint32_t)pulse_ms;
    out->led_on_ms = led_ms > UINT32_MAX ? UINT32_MAX : (uint32_t)led_ms;
    if (out->points == 0) return;

    uint64_t run_ms = pulse_ms + BOUND_RUN_SETUP_MS +
                      (uint64_t)BOUND_SEGMENT_MS * out->active_segments;
    run_ms += (run_ms + 3u) / 4u + 5000u;
    /* Far-red illumination can stretch even the following lines' offsets.
     * Budget the full clock and temperature buffer for the entire run. The
     * sensor owns the pacing floor, and pulse_ms remains nominal. */
    const uint64_t run_s = far_red ? UINT32_MAX / 1000000u : run_ms / 1000u;
    /* "<integer digits>.dddd," */
    const uint64_t time_bytes =
        decimal_digits(run_s > UINT32_MAX ? UINT32_MAX : (uint32_t)run_s) + 6u;

    uint64_t temp_samples = 2u + run_ms / BOUND_TEMP_PERIOD_MS;
    if (far_red || temp_samples > BOUND_TEMP_MAX_SAMPLES) temp_samples = BOUND_TEMP_MAX_SAMPLES;

    const char *name = prog != NULL ? sched_pool_str(prog, proto->name_off) : NULL;
    uint64_t bytes = BOUND_FIXED_BYTES + BOUND_TAG_BYTES + (name != NULL ? strlen(name) : 0u);
    const uint64_t per_count = time_bytes + BOUND_COUNT_VALUE_BYTES;
    bytes += 2u * (BOUND_SERIES_BYTES + (uint64_t)out->points * per_count);
    if (out->ambient_points > 0) {
        bytes += 2u * (BOUND_SERIES_BYTES + (uint64_t)out->ambient_points * per_count);
    }
    if (out->reflection_points > 0) {
        bytes += 2u * (BOUND_SERIES_BYTES + (uint64_t)out->reflection_points * per_count);
    }
    bytes += BOUND_SERIES_BYTES + temp_samples * (time_bytes + BOUND_TEMP_VALUE_BYTES);
    out->payload_bound = bytes > UINT32_MAX ? UINT32_MAX : (uint32_t)bytes;
}
