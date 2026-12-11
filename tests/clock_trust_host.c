/* Host test for components/clock_trust: the PRODUCTION clock_trust.c in one
 * translation unit with a fake NVS and a fake wall clock. Each "boot" resets
 * the RAM state the way a restart does; NVS persists. */
#define time host_time
#define settimeofday host_settimeofday

#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "../components/clock_trust/clock_trust.c"

static int s_checks, s_fails;
#define CHECK(c) do { s_checks++; if (!(c)) { s_fails++; \
    printf("FAIL %d: %s\n", __LINE__, #c); } } while (0)

/* ── fake wall clock ── */
static time_t g_now;
time_t host_time(time_t *out) { if (out) *out = g_now; return g_now; }
int host_settimeofday(const struct timeval *tv, const struct timezone *tz)
{
    (void)tz;
    g_now = tv->tv_sec;
    return 0;
}

/* ── fake FreeRTOS mutex ── */
static int g_mutex;
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return &g_mutex; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t m, TickType_t t) { (void)m; (void)t; return pdTRUE; }
BaseType_t xSemaphoreGive(SemaphoreHandle_t m) { (void)m; return pdTRUE; }

/* ── fake NVS: one namespace is all clock_trust uses ── */
static struct { char key[16]; uint32_t v; int used; } g_nvs[4];
static int g_nvs_ns_exists, g_nvs_read_fail, g_nvs_writes;
const char *esp_err_to_name(esp_err_t e) { (void)e; return "err"; }
esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out)
{
    if (strcmp(ns, CLOCK_TRUST_NVS_NS) != 0) return ESP_FAIL;
    if (g_nvs_read_fail) return ESP_FAIL;
    if (mode == NVS_READONLY && !g_nvs_ns_exists) return ESP_ERR_NVS_NOT_FOUND;
    g_nvs_ns_exists = 1;
    *out = 1;
    return ESP_OK;
}
void nvs_close(nvs_handle_t h) { (void)h; }
static int nvs_slot(const char *key)
{
    for (int i = 0; i < 4; i++) if (g_nvs[i].used && strcmp(g_nvs[i].key, key) == 0) return i;
    return -1;
}
esp_err_t nvs_get_u32(nvs_handle_t h, const char *key, uint32_t *out)
{
    (void)h;
    int i = nvs_slot(key);
    if (i < 0) return ESP_ERR_NVS_NOT_FOUND;
    *out = g_nvs[i].v;
    return ESP_OK;
}
esp_err_t nvs_set_u32(nvs_handle_t h, const char *key, uint32_t v)
{
    (void)h;
    int i = nvs_slot(key);
    for (int j = 0; i < 0 && j < 4; j++) if (!g_nvs[j].used) i = j;
    if (i < 0) return ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    snprintf(g_nvs[i].key, sizeof g_nvs[i].key, "%s", key);
    g_nvs[i].v = v;
    g_nvs[i].used = 1;
    g_nvs_writes++;
    return ESP_OK;
}
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key)
{
    (void)h;
    int i = nvs_slot(key);
    if (i < 0) return ESP_ERR_NVS_NOT_FOUND;
    g_nvs[i].used = 0;
    g_nvs_writes++;
    return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }

/* A restart: RAM state gone, NVS kept. */
static void reboot(time_t rtc_now)
{
    s_source = CLOCK_SOURCE_RTC;
    s_suspect = false;
    s_latched = false;
    s_nvs_mtx = NULL;
    g_now = rtc_now;
}

static bool suspect_now(void)
{
    const char *src = NULL;
    bool suspect = false;
    clock_trust_get_status(&src, &suspect);
    return suspect;
}

static const char *source_now(void)
{
    const char *src = NULL;
    clock_trust_get_status(&src, NULL);
    return src;
}

static void fresh_nvs(void)
{
    memset(g_nvs, 0, sizeof g_nvs);
    g_nvs_ns_exists = 0;
    g_nvs_read_fail = 0;
    g_nvs_writes = 0;
}

/* AIKO D3 unit 247, 3-7 Dec 2026: correct at setup, RTC lost while switched
 * off, floor adopted and written into the RTC, watchdog restart an hour later.
 * Before the fix the third boot reported source rtc, suspect=false. */
static void test_floor_written_to_rtc_stays_suspect(void)
{
    fresh_nvs();
    const time_t setup = 1796570668; /* 2026-12-03T14:24:28Z */
    bool adopted = false;
    time_t floor = 0;

    reboot(setup);
    CHECK(clock_trust_boot_guard(false, &adopted, &floor) == ESP_OK);
    CHECK(!adopted);
    CHECK(!suspect_now());
    clock_trust_note_sntp();
    CHECK(clock_trust_set_hwm_authoritative(setup) == ESP_OK);

    /* Installed next day: OSF set, flash_time (older) filled in, floor wins. */
    reboot(setup - 86400 * 20);
    CHECK(clock_trust_boot_guard(true, &adopted, &floor) == ESP_OK);
    CHECK(adopted);
    CHECK(floor == setup);
    CHECK(suspect_now());
    CHECK(strcmp(source_now(), "hwm") == 0);

    /* Watchdog restart: the RTC now ticks on from the floor and reads valid. */
    reboot(setup + 3600);
    CHECK(clock_trust_boot_guard(false, &adopted, &floor) == ESP_OK);
    CHECK(!adopted);
    CHECK(suspect_now());

    /* Further offline restarts stay suspect and write nothing. */
    int writes = g_nvs_writes;
    reboot(setup + 7200);
    CHECK(clock_trust_boot_guard(false, &adopted, &floor) == ESP_OK);
    CHECK(suspect_now());
    CHECK(g_nvs_writes == writes);

    /* Internet time arrives: this boot keeps its evidence, the next is clean. */
    clock_trust_note_sntp();
    CHECK(strcmp(source_now(), "sntp") == 0);
    CHECK(suspect_now());
    reboot(setup + 3 * 86400);
    CHECK(clock_trust_boot_guard(false, &adopted, &floor) == ESP_OK);
    CHECK(!suspect_now());

    /* Hourly SNTP on a clean unit never touches the latch. */
    writes = g_nvs_writes;
    clock_trust_note_sntp();
    clock_trust_note_sntp();
    CHECK(g_nvs_writes == writes);
}

/* A factory-fresh or long-unpowered RTC filled from flash_time, with no floor
 * to adopt, is a guess too. */
static void test_invalid_rtc_without_floor_latches(void)
{
    fresh_nvs();
    bool adopted = false;
    time_t floor = 0;
    reboot(1796000000);
    CHECK(clock_trust_boot_guard(true, &adopted, &floor) == ESP_OK);
    CHECK(!adopted);
    CHECK(suspect_now());
    reboot(1796003600);
    CHECK(clock_trust_boot_guard(false, &adopted, &floor) == ESP_OK);
    CHECK(suspect_now());
}

/* `rtc set` / MQTT set_time from the flash GUI is verification. */
static void test_operator_set_clears_latch(void)
{
    fresh_nvs();
    bool adopted = false;
    time_t floor = 0;
    reboot(1796000000);
    CHECK(clock_trust_boot_guard(true, &adopted, &floor) == ESP_OK);
    clock_trust_note_rtc();
    reboot(1796003600);
    CHECK(clock_trust_boot_guard(false, &adopted, &floor) == ESP_OK);
    CHECK(!suspect_now());
}

static void test_unreadable_latch_is_suspect(void)
{
    fresh_nvs();
    bool adopted = false;
    time_t floor = 0;
    g_nvs_read_fail = 1;
    reboot(1796000000);
    (void)clock_trust_boot_guard(false, &adopted, &floor);
    CHECK(suspect_now());
}

int main(void)
{
    test_floor_written_to_rtc_stays_suspect();
    test_invalid_rtc_without_floor_latches();
    test_operator_set_clears_latch();
    test_unreadable_latch_is_suspect();
    if (s_fails != 0) {
        printf("CLOCK_TRUST_HOST_FAIL %d/%d checks failed\n", s_fails, s_checks);
        return 1;
    }
    printf("CLOCK_TRUST_HOST_OK %d checks\n", s_checks);
    return 0;
}
