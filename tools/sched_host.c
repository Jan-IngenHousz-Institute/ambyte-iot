/*
 * sched_host.c — host CLI for the schedule spec, built from the same sources
 * the device compiles (plus time_sync.c and a fixed-offset localize stub), so
 * "passes CI" and "parses on the device" are the same check by construction.
 *
 *   sched_host --check <file>           compile; print errors, exit non-zero
 *   sched_host --schema                 action table as JSON Schema draft-07
 *   sched_host --simulate <file> --lat <deg> --lon <deg> --tz-offset-s <s>
 *                       --date YYYY-MM-DD [--days N]
 *                                       print the firing table per job
 *   sched_host --budget <file> [--date YYYY-MM-DD [--lat <deg>] [--lon <deg>]
 *                       [--tz-offset-s <s>] [--days N]]
 *                                       per protocol: samples, time, light and
 *                                       payload bound against install limits;
 *                                       per job: pulses and light per firing, with
 *                                       --date, summed over the simulated days
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sched_spec.h"

/* The due model's time base is local unix seconds; the host feeds local
 * times in directly, so localization is the identity. time_sync holds the
 * site lat/lon/offset for the sun math (set from --lat/--lon/--tz-offset-s). */
static int64_t local_identity(void *ctx, int64_t utc_unix)
{
    (void)ctx;
    return utc_unix;
}

static char *read_file(const char *path, size_t *len_out)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0 || n > SCHED_YAML_MAX_FILE_BYTES + 1) {
        fclose(f);
        return NULL;
    }
    char *buf = malloc((size_t)n + 1);
    if (buf == NULL) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return NULL; }
    fclose(f);
    buf[n] = '\0';
    *len_out = (size_t)n;
    return buf;
}

/* Every host mode checks admission, including a simulation without a
 * budget table. The on-device boot compatibility exception stays local. */
static bool load_schedule(const char *path, sched_program_t *prog)
{
    size_t len;
    char *text = read_file(path, &len);
    if (text == NULL) {
        fprintf(stderr, "%s: cannot read file (or exceeds %d bytes)\n",
                path, SCHED_YAML_MAX_FILE_BYTES);
        return false;
    }
    char err[256];
    const esp_err_t rc = sched_compile_text_opts(text, len, prog, err, sizeof(err),
                                                 SCHED_COMPILE_INSTALL);
    free(text);
    if (rc != ESP_OK) fprintf(stderr, "%s:%s\n", path, err);
    return rc == ESP_OK;
}

static int cmd_check(const char *path)
{
    static sched_program_t prog;
    if (!load_schedule(path, &prog)) return 1;
    printf("OK %s: %d job(s), %d protocol(s), %d B pool, %d entries\n",
           sched_pool_str(&prog, prog.name_off) != NULL
               ? sched_pool_str(&prog, prog.name_off) : "(unnamed)",
           prog.job_count, prog.protocol_count, prog.pool_used, prog.entry_count);
    return 0;
}

/* ── budget ───────────────────────────────────────────────────────────── */

static const sched_entry_t *step_entry(const sched_program_t *prog,
                                       const sched_step_t *step, const char *name)
{
    for (int e = 0; e < step->entry_count; e++) {
        const sched_entry_t *en = &prog->entries[step->entry_start + e];
        if (strcmp(step->action->inputs[en->input_idx].name, name) == 0) return en;
    }
    return NULL;
}

static const sched_protocol_t *protocol_by_name(const sched_program_t *prog, const char *name)
{
    for (int i = 0; i < prog->protocol_count; i++) {
        const char *pn = sched_pool_str(prog, prog->protocols[i].name_off);
        if (pn != NULL && name != NULL && strcmp(pn, name) == 0) return &prog->protocols[i];
    }
    return NULL;
}

typedef struct {
    bool has_actinic;   /* include off-only jobs */
    uint32_t traces;    /* ambit/trace steps */
    uint64_t points;    /* measuring pulses */
    uint64_t pulse_ms;
    uint64_t led_on_ms; /* protocols' lit segments plus ambit/actinic steps */
} job_budget_t;

/* Sum each step once, irrespective of how many channels it targets. */
static job_budget_t job_budget(const sched_program_t *prog, const sched_job_t *job)
{
    job_budget_t jb = { 0 };
    for (int si = 0; si < job->step_count; si++) {
        const sched_step_t *step = &job->steps[si];
        if (strcmp(step->action->name, "ambit/trace") == 0) {
            const sched_entry_t *en = step_entry(prog, step, "protocol");
            const sched_protocol_t *proto = en != NULL && en->type == SCHED_VAL_STR
                ? protocol_by_name(prog, sched_pool_str(prog, en->u.str_off)) : NULL;
            if (proto == NULL) continue;
            sched_run_budget_t b;
            sched_protocol_budget(prog, proto, &b);
            jb.traces++;
            jb.points += b.points;
            jb.pulse_ms += b.pulse_ms;
            jb.led_on_ms += b.led_on_ms;
        } else if (strcmp(step->action->name, "ambit/actinic") == 0) {
            jb.has_actinic = true;
            const sched_entry_t *level = step_entry(prog, step, "level");
            const sched_entry_t *dur = step_entry(prog, step, "duration");
            if (level != NULL && dur != NULL && level->u.i != 0) jb.led_on_ms += (uint64_t)dur->u.i;
        }
    }
    return jb;
}

static void print_protocol_budgets(const sched_program_t *prog)
{
    printf("# limits per run: %d Hz, %d pulses, %d B payload buffer including NUL\n",
           SCHED_SPEC_AMBIT_MAX_FREQ_HZ, SCHED_SPEC_AMBIT_MAX_POINTS,
           SCHED_SPEC_TRACE_PAYLOAD_CAP);
    printf("%-20s %4s %6s %6s %9s %9s %8s %9s %5s\n", "protocol", "segs", "pulses",
           "max_hz", "pulse_s", "led_on_s", "max_led", "payload_B", "cap");
    for (int i = 0; i < prog->protocol_count; i++) {
        const sched_protocol_t *proto = &prog->protocols[i];
        sched_run_budget_t b;
        sched_protocol_budget(prog, proto, &b);
        /* Raw codes and PAR are different scales; show whichever was authored,
         * and both when a protocol mixes them (qE: 500 umol light, raw flash). */
        char led[24] = "-";
        if (b.max_raw_code && b.max_par) {
            snprintf(led, sizeof(led), "r%u/p%u", (unsigned)b.max_raw_code, (unsigned)b.max_par);
        } else if (b.max_raw_code) {
            snprintf(led, sizeof(led), "raw %u", (unsigned)b.max_raw_code);
        } else if (b.max_par) {
            snprintf(led, sizeof(led), "par %u", (unsigned)b.max_par);
        }
        printf("%-20s %4u %6lu %6u %9.3f %9.3f %8s %9lu %4lu%%\n",
               sched_pool_str(prog, proto->name_off), (unsigned)b.active_segments,
               (unsigned long)b.points, (unsigned)b.max_freq, b.pulse_ms / 1000.0,
               b.led_on_ms / 1000.0, led, (unsigned long)b.payload_bound,
               (unsigned long)((uint64_t)b.payload_bound * 100u / SCHED_SPEC_TRACE_PAYLOAD_CAP));
    }
}

/* fires == NULL prints the per-firing columns only. */
static void print_job_budgets(const sched_program_t *prog, const size_t *fires, int days)
{
    printf("# commanded light summed over job steps, excluding light persisted between runs\n");
    printf("# an AMBIT outside a step's channels receives less; pulse_s is nominal even for far-red\n");
    if (fires != NULL) {
        printf("%-20s %6s %8s %9s %9s | %6s %10s %10s %10s  (%d day%s)\n", "job", "traces",
               "pulses", "pulse_s", "led_on_s", "fires", "pulses", "pulse_s", "led_on_s",
               days, days == 1 ? "" : "s");
    } else {
        printf("%-20s %6s %8s %9s %9s\n", "job", "traces", "pulses", "pulse_s", "led_on_s");
    }
    uint64_t sum_points = 0, sum_pulse = 0, sum_led = 0;
    for (int j = 0; j < prog->job_count; j++) {
        const job_budget_t jb = job_budget(prog, &prog->jobs[j]);
        if (jb.traces == 0 && !jb.has_actinic) continue;
        printf("%-20s %6u %8llu %9.3f %9.3f", sched_pool_str(prog, prog->jobs[j].name_off),
               (unsigned)jb.traces, (unsigned long long)jb.points, jb.pulse_ms / 1000.0,
               jb.led_on_ms / 1000.0);
        if (fires != NULL) {
            const uint64_t n = fires[j];
            printf(" | %6llu %10llu %10.1f %10.1f", (unsigned long long)n,
                   (unsigned long long)(n * jb.points), n * jb.pulse_ms / 1000.0,
                   n * jb.led_on_ms / 1000.0);
            sum_points += n * jb.points;
            sum_pulse += n * jb.pulse_ms;
            sum_led += n * jb.led_on_ms;
        }
        printf("\n");
    }
    if (fires != NULL) {
        printf("%-20s %6s %8s %9s %9s | %6s %10llu %10.1f %10.1f\n", "total", "", "", "", "",
               "", (unsigned long long)sum_points, sum_pulse / 1000.0, sum_led / 1000.0);
    }
}

static int cmd_budget(const char *path)
{
    static sched_program_t prog;
    if (!load_schedule(path, &prog)) return 1;
    printf("# budget %s\n", path);
    print_protocol_budgets(&prog);
    print_job_budgets(&prog, NULL, 0);
    return 0;
}

static void fmt_hhmm(int64_t local, char *out, size_t cap)
{
    int h, m, s;
    time_sync_localtime(local, NULL, NULL, NULL, &h, &m, &s, NULL);
    if (s != 0) snprintf(out, cap, "%02d:%02d:%02d", h, m, s);
    else        snprintf(out, cap, "%02d:%02d", h, m);
}

typedef struct {
    int64_t *t;
    size_t   n, cap;
    bool     boot_fired;
    uint32_t skipped;
} job_fires_t;

static void record(job_fires_t *jf, int64_t t)
{
    if (jf->n == jf->cap) {
        jf->cap = jf->cap == 0 ? 64 : jf->cap * 2;
        jf->t = realloc(jf->t, jf->cap * sizeof(int64_t));
        if (jf->t == NULL) { fprintf(stderr, "out of memory\n"); exit(2); }
    }
    jf->t[jf->n++] = t;
}

static void print_fires(const char *name, const job_fires_t *jf)
{
    printf("%-16s %4zu fire(s)", name, jf->n + (jf->boot_fired ? 1 : 0));
    if (jf->boot_fired) printf(" boot");
    if (jf->n > 0) {
        /* uniform grid → compact "first..last every Ns"; else list */
        bool uniform = jf->n >= 2;
        for (size_t i = 2; uniform && i < jf->n; i++) {
            if (jf->t[i] - jf->t[i - 1] != jf->t[1] - jf->t[0]) uniform = false;
        }
        char a[16], b[16];
        if (uniform && jf->n > 8) {
            fmt_hhmm(jf->t[0], a, sizeof(a));
            fmt_hhmm(jf->t[jf->n - 1], b, sizeof(b));
            printf("  %s..%s every %llds", a, b, (long long)(jf->t[1] - jf->t[0]));
        } else {
            size_t show = jf->n <= 20 ? jf->n : 20;
            for (size_t i = 0; i < show; i++) {
                fmt_hhmm(jf->t[i], a, sizeof(a));
                printf(" %s", a);
            }
            if (jf->n > show) printf(" …");
        }
    }
    if (jf->skipped > 0) printf("  [%u skipped]", jf->skipped);
    printf("\n");
}

static int cmd_simulate(const char *path, double lat, double lon,
                        int32_t tz_off_s, const char *date, int days, bool budget)
{
    int y, m, d;
    if (sscanf(date, "%d-%d-%d", &y, &m, &d) != 3 || m < 1 || m > 12 || d < 1 || d > 31) {
        fprintf(stderr, "--date must be YYYY-MM-DD\n");
        return 1;
    }
    static sched_program_t prog;
    if (!load_schedule(path, &prog)) return 1;
    time_sync_set_location(lat, lon, 0);
    time_sync_set_utc_offset_seconds(tz_off_s);

    int64_t start = time_sync_make(y, m, d, 0, 0, 0);
    int64_t end = start + (int64_t)days * 86400;

    printf("# %s %s\n", budget ? "budget" : "simulate", path);
    printf("# schema %s", SCHED_SPEC_SCHEMA_CONST);
    const char *pid = sched_pool_str(&prog, prog.id_off);
    const char *pver = sched_pool_str(&prog, prog.version_off);
    if (pid != NULL) printf("  id %s", pid);
    if (pver != NULL) printf("  version %s", pver);
    printf("\n# site %.3f N %.3f E, tz offset %+d s\n", lat, lon, tz_off_s);
    int64_t rise, set;
    if (time_sync_sun_on_date(start + 43200, TIME_SYNC_SUNRISE, &rise) == ESP_OK &&
        time_sync_sun_on_date(start + 43200, TIME_SYNC_SUNSET, &set) == ESP_OK) {
        char a[16], b[16];
        fmt_hhmm(rise, a, sizeof(a));
        fmt_hhmm(set, b, sizeof(b));
        printf("# %s: sunrise %s local, sunset %s local\n", date, a, b);
    } else {
        printf("# %s: no sunrise/sunset (polar day or night)\n", date);
    }

    static sched_due_t due;
    sched_due_init(&due, &prog, local_identity, NULL, start);
    job_fires_t *fires = calloc((size_t)prog.job_count, sizeof(job_fires_t));
    if (fires == NULL) return 2;

    /* boot firings happen at runner start (after clock trust) */
    uint32_t mask = sched_due_poll(&due, start);
    for (int j = 0; j < prog.job_count; j++) {
        if (mask & (1u << j)) fires[j].boot_fired = true;
    }
    int64_t t = start;
    while (t < end) {
        int64_t next = sched_due_next(&due, t);
        if (next < 0 || next >= end) break;
        mask = sched_due_poll(&due, next);
        if (next <= t && mask == 0) { t = next + 1; continue; } /* no progress guard */
        t = next;
        for (int j = 0; j < prog.job_count; j++) {
            if (mask & (1u << j)) record(&fires[j], next);
        }
    }
    size_t counts[SCHED_SPEC_MAX_JOBS] = { 0 };
    for (int j = 0; j < prog.job_count; j++) {
        fires[j].skipped = due.jobs[j].skipped;
        counts[j] = fires[j].n + (fires[j].boot_fired ? 1 : 0);
        if (!budget) print_fires(sched_pool_str(&prog, prog.jobs[j].name_off), &fires[j]);
        free(fires[j].t);
    }
    if (budget) {
        print_protocol_budgets(&prog);
        print_job_budgets(&prog, counts, days);
    }
    free(fires);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && strcmp(argv[1], "--check") == 0) {
        return cmd_check(argv[2]);
    }
    if (argc >= 2 && strcmp(argv[1], "--schema") == 0) {
        static char buf[8192];
        size_t n = sched_actions_dump_json(buf, sizeof(buf));
        if (n >= sizeof(buf)) {
            fprintf(stderr, "schema does not fit %zu bytes\n", sizeof(buf));
            return 2;
        }
        puts(buf);
        return 0;
    }
    if (argc == 3 && strcmp(argv[1], "--budget") == 0) {
        return cmd_budget(argv[2]);
    }
    if (argc >= 3 && (strcmp(argv[1], "--simulate") == 0 || strcmp(argv[1], "--budget") == 0)) {
        const bool budget = argv[1][2] == 'b';
        const char *file = argv[2];
        double lat = 52.173, lon = 5.819; /* firmware compiled default (NL) */
        int32_t tz = 7200;                /* CEST summer default */
        const char *date = NULL;
        int days = 1;
        for (int i = 3; i + 1 < argc; i += 2) {
            if (strcmp(argv[i], "--lat") == 0) lat = strtod(argv[i + 1], NULL);
            else if (strcmp(argv[i], "--lon") == 0) lon = strtod(argv[i + 1], NULL);
            else if (strcmp(argv[i], "--tz-offset-s") == 0) tz = (int32_t)strtol(argv[i + 1], NULL, 10);
            else if (strcmp(argv[i], "--date") == 0) date = argv[i + 1];
            else if (strcmp(argv[i], "--days") == 0) days = atoi(argv[i + 1]);
            else {
                fprintf(stderr, "unknown option %s\n", argv[i]);
                return 2;
            }
        }
        if (date == NULL || days < 1) {
            fprintf(stderr, "%s needs --date YYYY-MM-DD [--days N≥1]\n",
                    budget ? "--budget with site options" : "--simulate");
            return 2;
        }
        return cmd_simulate(file, lat, lon, tz, date, days, budget);
    }
    fprintf(stderr,
            "usage: sched_host --check <file>\n"
            "       sched_host --schema\n"
            "       sched_host --simulate <file> --date YYYY-MM-DD [--lat D] [--lon D]\n"
            "              [--tz-offset-s N] [--days N]\n"
            "       sched_host --budget <file> [--date YYYY-MM-DD [--lat D] [--lon D]\n"
            "              [--tz-offset-s N] [--days N]]\n");
    return 2;
}
