/* Exercise scheduled trace budgets against the production writer. The
 * saturated fixtures catch width drift. Separate, independently sized wire
 * responses cover both free-run encodings and a slow far-red run. */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "payload_v3.h"
#include "sched_spec.h"

static const char *k_shapes =
    "schema: jii.ambyte-schedule/v1-draft\n"
    "protocols:\n"
    "  SS:\n"
    "    - pulses: 45\n"
    "      freq: 1\n"
    "      actinic: 0\n"
    "  MPF:\n"
    "    - pulses: 40\n"
    "      freq: 10\n"
    "      actinic: 0\n"
    "    - pulses: 70\n"
    "      freq: 100\n"
    "      actinic: -250\n"
    "    - pulses: 10\n"
    "      freq: 100\n"
    "      actinic: -200\n"
    "    - pulses: 10\n"
    "      freq: 100\n"
    "      actinic: -160\n"
    "    - pulses: 10\n"
    "      freq: 100\n"
    "      actinic: -250\n"
    "    - pulses: 40\n"
    "      freq: 10\n"
    "      actinic: 0\n"
    "  burst_then_flash:\n"
    "    - pulses: 20\n"
    "      freq: 10\n"
    "      actinic: 0\n"
    "    - pulses: 100\n"
    "      freq: 500\n"
    "      actinic: 0\n"
    "      subsampling: 0\n"
    "    - pulses: 20\n"
    "      freq: 10\n"
    "      actinic: 0\n"
    "    - pulses: 70\n"
    "      freq: 100\n"
    "      actinic: -250\n"
    "    - pulses: 40\n"
    "      freq: 10\n"
    "      actinic: 0\n"
    "  fastest_and_fullest:\n"
    "    - pulses: 1999\n"
    "      freq: 2000\n"
    "      actinic: 0\n"
    "      subsampling: 0\n"
    "  slow_and_long:\n"
    "    - pulses: 1500\n"
    "      freq: 1\n"
    "      actinic: 0\n"
    "      subsampling: 0\n"
    "  averaged_ambient:\n"
    "    - pulses: 1200\n"
    "      freq: 1000\n"
    "      actinic: 0\n"
    "      subsampling: 2\n"
    "    - pulses: 200\n"
    "      freq: 50\n"
    "      actinic: 40\n"
    "      subsampling: 2\n"
    "  reflectance_every_pulse:\n"
    "    - pulses: 300\n"
    "      freq: 20\n"
    "      actinic: 0\n"
    "      type: 1\n"
    "    - pulses: 300\n"
    "      freq: 200\n"
    "      actinic: -100\n"
    "      type: 1\n"
    "  a_protocol_name_as_long_as_an_agent_might_reasonably_generate_for_one_candidate_round_17:\n"
    "    - pulses: 5\n"
    "      freq: 7\n"
    "      actinic: 0\n"
    "jobs:\n"
    "  health:\n"
    "    schedule: boot\n"
    "    steps:\n"
    "      - uses: device/status-report\n";

static uint32_t *alloc_fill(size_t n, uint32_t value)
{
    uint32_t *v = malloc((n ? n : 1) * sizeof(uint32_t));
    assert(v != NULL);
    for (size_t i = 0; i < n; i++) v[i] = value;
    return v;
}

/* Stress the writer with saturated counts and delayed recorded times. */
static size_t saturated_trace(const sched_program_t *prog, const sched_protocol_t *proto,
                              const sched_run_budget_t *b)
{
    payload_v3_segment_t segs[SCHED_SPEC_MAX_SEGMENTS];
    size_t nseg = 0;
    for (int i = 0; i < proto->segment_count; i++) {
        const sched_segment_t *s = &proto->segments[i];
        assert(s->type != 0);
        segs[nseg++] = (payload_v3_segment_t) {
            .type = s->type, .pulses = s->pulses, .freq = s->freq,
            .actinic = 255, .subsampling = s->subsampling,
        };
    }

    /* Shift the edges towards the end of the timing allowance. */
    const uint64_t nominal_ms = (uint64_t)b->pulse_ms + 500u + 100u * b->active_segments;
    const uint64_t shift_us = (nominal_ms / 4u + 4000u) * 1000u;
    uint32_t *edges = alloc_fill(b->points, 0);
    uint64_t cursor = 160100u + shift_us;
    size_t k = 0;
    for (size_t i = 0; i < nseg; i++) {
        const uint64_t period = 1000000u / segs[i].freq;
        for (uint16_t p = 0; p < segs[i].pulses; p++) {
            assert(cursor <= UINT32_MAX);
            edges[k++] = (uint32_t)cursor;
            cursor += period;
        }
        cursor += 12000u;
    }
    assert(k == b->points);
    const uint32_t run_us = (uint32_t)cursor;
    assert((uint64_t)run_us / 1000u <= nominal_ms + nominal_ms / 4u + 5000u);

    size_t temps = 1u + (size_t)(run_us / 2000000u);
    if (temps > 512u) temps = 512u;
    uint32_t *env = alloc_fill(temps, (uint32_t)(uint16_t)(int16_t)-27315); /* -273.15 */
    uint32_t *env_ms = alloc_fill(temps, 0);
    for (size_t i = 0; i < temps; i++) env_ms[i] = (uint32_t)(i * 2000u) + (run_us % 2000000u) / 1000u;

    uint32_t *sig = alloc_fill(b->points, 70000u); /* clamps to 65535 */
    uint32_t *amb = alloc_fill(b->ambient_points, 70000u);
    uint32_t *refl = alloc_fill(b->reflection_points, 70000u);
    uint32_t timing[2] = { 0u, run_us };

    payload_v3_array_t arrays[10];
    size_t na = 0;
    arrays[na++] = (payload_v3_array_t) { 0, (uint16_t)temps, env };
    arrays[na++] = (payload_v3_array_t) { 1, (uint16_t)b->points, sig };
    arrays[na++] = (payload_v3_array_t) { 2, (uint16_t)b->points, sig };
    if (b->ambient_points > 0) {
        arrays[na++] = (payload_v3_array_t) { 3, (uint16_t)b->ambient_points, amb };
        arrays[na++] = (payload_v3_array_t) { 4, (uint16_t)b->ambient_points, amb };
    }
    if (b->reflection_points > 0) {
        arrays[na++] = (payload_v3_array_t) { 5, (uint16_t)b->reflection_points, refl };
        arrays[na++] = (payload_v3_array_t) { 6, (uint16_t)b->reflection_points, refl };
    }
    arrays[na++] = (payload_v3_array_t) { 7, 2, timing };
    arrays[na++] = (payload_v3_array_t) { 8, (uint16_t)temps, env_ms };
    arrays[na++] = (payload_v3_array_t) { 9, (uint16_t)b->points, edges };

    /* The replayable command at its cap (AMBIT_CMD_ASCII_CAP 544 incl. NUL). */
    char cmd[544];
    memset(cmd, '9', sizeof(cmd) - 1);
    cmd[sizeof(cmd) - 1] = '\0';

    char device[20] = {0}, tag[32] = {0};
    memset(device, 1, sizeof(device) - 1); /* six-byte JSON escapes */
    memset(tag, 1, sizeof(tag) - 1);
    payload_v3_trace_input_t input = {
        .measure_id = INT64_MAX,
        .channel = "uart_3",
        .device = device,
        .sensor_id = "3C:DC:75:0E:02:B8",
        .start_utc_ms = 9999999999999LL,
        .end_utc_ms = 9999999999999LL,
        .protocol_name = sched_pool_str(prog, proto->name_off),
        .protocol_tag = tag,
        .protocol_cmd = cmd,
        .segments = segs,
        .segment_count = nseg,
        .calibration_present = true,
        .cal_version = 0xffffffffU,
        .tick_factor = 0.9399,
        .gains_present = true,
        .gains = { 255, 255, 255, 255, 255, 255 },
        .currents_present = true,
        .currents = { 255, 255, 255 },
        .arrays = arrays,
        .array_count = na,
    };
    static char out[262144];
    char error[128] = { 0 };
    if (!payload_v3_build_trace(out, sizeof(out), &input, error, sizeof(error))) {
        printf("FAIL %s: builder refused the fixture: %s\n", input.protocol_name, error);
        exit(1);
    }
    const size_t len = strlen(out);
    free(edges); free(env); free(env_ms); free(sig); free(amb); free(refl);
    return len;
}

/* A program rejected for installation must survive OTA unchanged. Check the
 * first warning against the install diagnostic, including its YAML location. */
static sched_run_budget_t check_modes(const char *segments, const char *reason)
{
    char yaml[1024], err[256], warning[256];
    int n = snprintf(yaml, sizeof yaml,
        "schema: jii.ambyte-schedule/v1-draft\nprotocols:\n  P:\n%s"
        "jobs:\n  run:\n    schedule: boot\n    steps:\n"
        "      - uses: ambit/trace\n        with:\n          protocol: P\n"
        "          deadline_margin: 60s\n", segments);
    assert(n > 0 && (size_t)n < sizeof yaml);
    static sched_program_t legacy, checked;
    assert(sched_compile_text(yaml, n, &legacy, err, sizeof err) == ESP_OK);
    assert(legacy.protocol_count == 1 && legacy.job_count == 1);
    assert(sched_compile_text_opts(yaml, n, &checked, warning, sizeof warning,
                                   SCHED_COMPILE_WARN) == ESP_OK);
    assert(memcmp(&checked, &legacy, sizeof legacy) == 0);
    esp_err_t rc = sched_compile_text_opts(yaml, n, &checked, err, sizeof err,
                                            SCHED_COMPILE_INSTALL);
    if (reason) {
        assert(rc == ESP_FAIL && strstr(err, reason));
        assert(strncmp(err, "4:5: ", 5) == 0 || strncmp(err, "4:7: ", 5) == 0);
        assert(strcmp(err, warning) == 0);
    } else {
        assert(rc == ESP_OK && !warning[0]);
    }
    sched_run_budget_t budget;
    sched_protocol_budget(&legacy, &legacy.protocols[0], &budget);
    return budget;
}

/* These array lengths, levels and offsets are independent of the budget.
 * A regular free-run trace fits using t0/dt, even though its protocol is
 * refused for a new installation that might have paced sensors. */
static void check_wire_shapes(void)
{
    const char *regular = "    - pulses: 1500\n      freq: 100\n      actinic: 0\n"
                          "      subsampling: 1\n";
    const char *mixed = "    - pulses: 581\n      freq: 1000\n      actinic: 0\n"
                        "    - pulses: 581\n      freq: 997\n      actinic: 0\n";
    const char *far_red = "    - pulses: 150\n      freq: 2\n      actinic: 0\n"
                          "      type: 1\n      far_red: true\n"
                          "    - pulses: 560\n      freq: 2000\n      actinic: 0\n      type: 1\n";
    uint32_t counts[1500], edges[710], env[48] = {2022}, offsets[48] = {0};
    for (size_t i = 0; i < 1500; i++) counts[i] = 65535;
    uint32_t timing[2] = {0, 14100000};
    payload_v3_segment_t segments[2] = {
        { .type = 2, .pulses = 1500, .freq = 100, .subsampling = 1 },
    };
    payload_v3_array_t arrays[10] = {
        {0, 1, env}, {7, 2, timing}, {1, 1500, counts}, {2, 1500, counts},
        {3, 1500, counts}, {4, 1500, counts},
    };
    payload_v3_trace_input_t input = {
        .measure_id = 12345678, .channel = "uart_1", .device = "AMBIT",
        .sensor_id = "00:11:22:33:44:55", .start_utc_ms = 1790000000000LL,
        .end_utc_ms = 1790000014100LL, .protocol_name = "P",
        .protocol_cmd = "arrun 1,0,2,0,5,220,0,100,0,1",
        .segments = segments, .segment_count = 1, .calibration_present = true,
        .tick_factor = 0.94, .arrays = arrays, .array_count = 6,
    };
    static char out[100000];
    char err[128];
    sched_run_budget_t b = check_modes(regular, "per trace");
    assert(payload_v3_build_trace(out, sizeof out, &input, err, sizeof err));
    assert(strstr(out, "\"dt\":") && strstr(out, "\"t_est\":true"));
    assert(strlen(out) < SCHED_SPEC_TRACE_PAYLOAD_CAP && strlen(out) <= b.payload_bound);

    b = check_modes(mixed, NULL);
    segments[0].pulses = 581;
    segments[0].freq = 1000;
    segments[1] = segments[0];
    segments[1].freq = 997;
    input.segment_count = 2;
    input.protocol_cmd = "arrun 2,0,2,0,2,69,3,232,0,1,2,0,2,69,3,229,0,1";
    timing[1] = 1100000;
    input.end_utc_ms = input.start_utc_ms + 1100;
    for (int i = 2; i < 6; i++) arrays[i].length = 1162;
    arrays[6] = (payload_v3_array_t){8, 1, offsets};
    input.array_count = 7;
    assert(payload_v3_build_trace(out, sizeof out, &input, err, sizeof err));
    assert(!strstr(out, "\"dt\":") && strstr(out, "\"t\":[0,0.0009"));
    assert(strlen(out) <= b.payload_bound);

    /* A 2 Hz far-red line runs slowly enough that the following burst
     * crosses 100 s. The old nominal model counted only two integer digits. */
    b = check_modes(far_red, "per trace");
    assert(b.pulse_ms == 75280);
    segments[0] = (payload_v3_segment_t){.type=1, .pulses=150, .freq=2, .subsampling=1};
    segments[1] = (payload_v3_segment_t){.type=1, .pulses=560, .freq=2000, .subsampling=1};
    input.protocol_cmd = "arrun 2,0,1,1,0,150,0,2,0,1,1,0,2,48,7,208,0,1";
    for (int i = 0; i < 150; i++) edges[i] = 2200100u + i * 679340u;
    for (int i = 150; i < 710; i++) edges[i] = 103432100u + (i - 150) * 500u;
    for (int i = 1; i < 48; i++) {
        offsets[i] = edges[3 * (i - 1)] / 1000u + 5u;
        env[i] = 2022;
    }
    timing[1] = edges[709] + 800u;
    input.end_utc_ms = input.start_utc_ms + timing[1] / 1000u;
    arrays[0].length = 48;
    for (int i = 2; i < 8; i++) arrays[i] = (payload_v3_array_t){i - 1, 710, counts};
    arrays[8] = (payload_v3_array_t){8, 48, offsets};
    arrays[9] = (payload_v3_array_t){9, 710, edges};
    input.array_count = 10;
    assert(payload_v3_build_trace(out, sizeof out, &input, err, sizeof err));
    assert(strlen(out) >= SCHED_SPEC_TRACE_PAYLOAD_CAP && strlen(out) <= b.payload_bound);
}

int main(void)
{
    check_wire_shapes();
    sched_run_budget_t skipped = check_modes(
        "    - pulses: 5\n      freq: 9000\n      actinic: 0\n      type: 0\n"
        "    - pulses: 2000\n      freq: 3000\n      actinic: 0\n", "v2 fallback shape");
    assert(skipped.points == 2000 && skipped.active_segments == 1);
    static sched_program_t prog;
    char err[256];
    if (sched_compile_text_opts(k_shapes, strlen(k_shapes), &prog, err, sizeof(err),
                                SCHED_COMPILE_INSTALL) != ESP_OK) {
        printf("FAIL shapes do not compile: %s\n", err);
        return 1;
    }
    int failures = 0;
    for (int i = 0; i < prog.protocol_count; i++) {
        const sched_protocol_t *proto = &prog.protocols[i];
        sched_run_budget_t b;
        sched_protocol_budget(&prog, proto, &b);
        const size_t real = saturated_trace(&prog, proto, &b);
        const char *name = sched_pool_str(&prog, proto->name_off);
        printf("BUDGET %.24s pulses=%lu real=%zu bound=%lu\n", name,
               (unsigned long)b.points, real, (unsigned long)b.payload_bound);
        if (real > b.payload_bound) {
            printf("FAIL %s: real payload %zu B exceeds the bound %lu B\n",
                   name, real, (unsigned long)b.payload_bound);
            failures++;
        }
        /* Slack has a fixed part and a proportional part. Fixed: the bound
         * always reserves 16 decoded segments (660 B more than a one-segment
         * run uses) and about 300 B of spare in the header allowance.
         * Proportional: times that happen to render one digit short. */
        if ((uint64_t)b.payload_bound * 100u > (uint64_t)real * 112u + 120000u) {
            printf("FAIL %s: bound %lu B is too far above the saturated fixture %zu B\n",
                   name, (unsigned long)b.payload_bound, real);
            failures++;
        }
    }
    if (failures != 0) return 1;
    printf("SCHED_BUDGET_HOST_OK %d shapes\n", prog.protocol_count);
    return 0;
}
