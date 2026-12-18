#include "ota_policy.h"
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include "mbedtls/base64.h"

#include "CLI.h"
#include "cli_identity.h"
#include "cli_sensors.h"
#include "cli_vin_limit.h"
#include "cli_iin_limit.h"
#include "cli_aico.h"
#include "cli_charger_redetect.h"
#include "driver/i2c.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_console.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#include "ambit_ota.h"
#include "ambit_flash.h"
#include "ambit_protocol.h"
#include "clock_trust.h"
#include "device_commands.h"
#include "device_config.h"
#include "uart_sensors.h"
#include "uart_stream_cli_support.h"
#include "uart_stream_support.h"
#include "sched_runner.h"
#include "sched_spec.h"
#include "script_update.h"
#include "sync_runner.h"
#include "event_log.h"
#include "time_sync.h"
#include "timezone.h"
#include "i2c_bus.h"
#include "mp2731.h"
#include "pcf2131tfy_rtc_api.h"
#include "sd_card.h"
#include "sd_logger.h"
#include "sd_diag.h"
#include "wifi_manager.h"
#include "usb_service.h"

#ifdef CONFIG_HEAP_TRACING_STANDALONE
#include "esp_heap_trace.h"
#endif

/* `schedule put` framing. max_cmdline_length is 512 (see cli_start), so one chunk
 * decodes to at most 384 bytes; the buffer is sized for the whole line. */
#define SCHEDULE_PUT_CHUNK_MAX 512
/* The serial path shares the parser's 16 KiB input cap: accepting more here
 * would only waste flash writes before commit rejected the file. */
#define SCHEDULE_PUT_TOTAL_MAX SCHED_YAML_MAX_FILE_BYTES

static const uint8_t CLI_I2C_SCAN_FIRST_ADDR = 0x08;
static const uint8_t CLI_I2C_SCAN_LAST_ADDR = 0x77;
static const uint8_t CLI_RTC_I2C_ADDR = (uint8_t)(0xA6 >> 1);
static const uint8_t CLI_BME280_ADDR_PRIMARY = 0x77;
static const uint8_t CLI_BME280_ADDR_SECONDARY = 0x76;
static const TickType_t CLI_I2C_SCAN_TIMEOUT_TICKS = pdMS_TO_TICKS(50);
static const TickType_t CLI_I2C_SCAN_LOCK_TIMEOUT_TICKS = pdMS_TO_TICKS(1000);

/* The diagnostic stream command stays within the REPL's 512-byte input line
 * and cannot hold a sensor channel indefinitely. A 30 s default covers normal
 * openJII traces; the explicit 120 s ceiling permits slow protocols without
 * turning a malformed request into an unbounded UART lock. */
#define CLI_UART_STREAM_REQUEST_MAX       448U
#define CLI_UART_STREAM_TIMEOUT_DEFAULT_MS 30000U
#define CLI_UART_STREAM_TIMEOUT_MIN_MS      100U
#define CLI_UART_STREAM_TIMEOUT_MAX_MS   120000U
#define CLI_UART_STREAM_SENTINEL       "7A1E3AA1"

static esp_console_repl_t *s_cli_repl = NULL;
static bool s_cli_commands_registered = false;

static esp_err_t cli_i2c_probe_locked(i2c_port_t port, uint8_t addr)
{
    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    if (cmd == NULL) {
        return ESP_ERR_NO_MEM;
    }

    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (uint8_t)((addr << 1) | I2C_MASTER_WRITE), true);
    i2c_master_stop(cmd);

    const esp_err_t err = i2c_master_cmd_begin(port, cmd, CLI_I2C_SCAN_TIMEOUT_TICKS);
    i2c_cmd_link_delete(cmd);
    return err;
}

static const char *cli_i2c_label_for_addr(uint8_t addr)
{
    switch (addr) {
        case CLI_RTC_I2C_ADDR:
            return "PCF2131 RTC";
        case CLI_BME280_ADDR_PRIMARY:
            return "BME280 candidate (primary)";
        case CLI_BME280_ADDR_SECONDARY:
            return "BME280 candidate (secondary)";
        default:
            return NULL;
    }
}

static int cli_cmd_status(int argc, char **argv)
{
    (void)argv;
    if (argc != 1) {
        printf("Usage: status\r\n");
        return 1;
    }

    bool bme_ready = false;
    bool rtc_ready = false;
    time_t rtc_time = 0;
    cmd_device_status(&bme_ready, &rtc_ready, &rtc_time);
    printf("CLI status:\r\n");
    printf(" - BME280 ready: %s\r\n", bme_ready ? "yes" : "no");
    printf(" - RTC ready: %s\r\n", rtc_ready ? "yes" : "no");

    if (rtc_ready) {
        struct tm tm_utc, tm_loc;
        char utc_s[32] = {0}, loc_s[32] = {0};
        gmtime_r(&rtc_time, &tm_utc);
        strftime(utc_s, sizeof(utc_s), "%Y-%m-%d %H:%M:%S", &tm_utc);
        printf(" - RTC (UTC): %s (%lld)\r\n", utc_s, (long long)rtc_time);

        /* Local wall clock the scheduler actually fires on: RTC (UTC) + the
         * DST-aware offset for the configured timezone (components/timezone;
         * falls back to time_sync's fixed offset when no zone is applied).
         * Format the shifted epoch with gmtime_r so the fields read as local. */
        int32_t off = timezone_utc_offset_seconds((int64_t)rtc_time);
        time_t  loc = (time_t)((int64_t)rtc_time + off);
        gmtime_r(&loc, &tm_loc);
        strftime(loc_s, sizeof(loc_s), "%Y-%m-%d %H:%M:%S", &tm_loc);
        int off_h = (int)(off / 3600);
        int off_m = (int)((off < 0 ? -off : off) % 3600) / 60;
        printf(" - RTC local: %s (UTC%+03d:%02d)\r\n", loc_s, off_h, off_m);
    }

    /* Wi-Fi connection + provisioning state. */
    bool provisioned = false;
    wifi_manager_is_provisioned(&provisioned);
    printf(" - Wi-Fi: %s (provisioned: %s)\r\n",
           wifi_manager_is_connected() ? "connected" : "disconnected",
           provisioned ? "yes" : "no");
    printf(" - Delivery: %s\r\n", device_commands_delivery_confirmed()
               ? "confirmed, accepted PUBACK within 15 min"
               : "not confirmed in the last 15 min");
    const char *clock_src = "rtc";
    bool clock_suspect = false;
    clock_trust_get_status(&clock_src, &clock_suspect);
    printf(" - Clock: source %s, suspect %s\r\n", clock_src, clock_suspect ? "yes" : "no");

    /* STA MAC — board identity (e.g. to spot a duplicate MQTT client ID). */
    const char *mac = device_commands_get_mac();
    printf(" - MAC: %s\r\n", (mac && mac[0]) ? mac : "(unavail)");

    /* Event DB + sync backlog. */
    bool    db_online = false;
    int64_t total = 0, pending = 0, next_id = 0;
    cmd_result_t dres = cmd_db_status(&db_online, &total, &pending, &next_id);
    if (dres.status == ESP_OK) {
        printf(" - DB: %s\r\n", db_online ? "online" : "offline");
        if (db_online) {
            printf("   events: %lld total, %lld pending sync, next id %lld\r\n",
                   (long long)total, (long long)pending, (long long)next_id);
        }
    } else {
        printf(" - DB: %s\r\n", dres.message);
    }

    /* SD card: archive/log/AMBIT-update roles only; schedules and the event
     * store live on internal flash, so an absent card is informational. */
    printf(" - SD card: %s\r\n",
           sdcard_is_mounted() ? "mounted (archive/logs/AMBIT OTA only)"
                               : "absent (OK — schedule and event store are internal)");

    /* Battery / input power (MP2731 charger). */
    power_reading_t pw;
    cmd_result_t pres = cmd_read_power(&pw);
    if (pres.status == ESP_OK) {
        static const char *const charge_str[] = {"idle", "pre-charge", "charging", "charged"};
        printf(" - Power: Vbat %.2f V, Vin %.2f V, Vsys %.2f V, Iin %u mA, Icharge %u mA\r\n",
               pw.battery_mv / 1000.0, pw.input_mv / 1000.0, pw.system_mv / 1000.0,
               pw.input_ma, pw.charge_ma);
        printf("   source: %s, charge: %s, publish gate: %s\r\n",
               pw.input_present ? "external" : "battery",
               charge_str[pw.charge_status & 0x03],
               device_commands_publish_power_ok() ? "OPEN" : "CLOSED");
    } else {
        /* A rejected charger frame is not a reading: show why, and the gate. */
        printf(" - Power: no valid reading (%s): %s\r\n",
               power_read_reason_name(power_read_reason_from_err(pres.status)),
               pres.message);
        printf("   publish gate: %s\r\n",
               device_commands_publish_power_ok() ? "OPEN" : "CLOSED");
    }
    printf("   gate reason: %s\r\n", device_commands_publish_gate_reason());
    return 0;
}

/* Print the current RTC time (read back through the clock port). */
static int cli_print_rtc(void)
{
    time_t now = 0;
    cmd_result_t res = cmd_read_rtc(&now);
    if (res.status != ESP_OK) {
        printf("RTC read error: %s\r\n", res.message);
    } else {
        struct tm tm_now;
        char now_s[32] = {0};
        /* RTC calendar + epoch are UTC by contract. localtime_r() made this one
         * display silently depend on the scheduler's process-global TZ rule even
         * though the sibling `status` command correctly labels/prints UTC. */
        gmtime_r(&now, &tm_now);
        strftime(now_s, sizeof(now_s), "%Y-%m-%d %H:%M:%S", &tm_now);
        printf("RTC: %s (%lld)\r\n", now_s, (long long)now);
    }

    /* Printed even when the calendar is invalid: that is when it matters.
     * PWRMNG 0b110/0b111 disable switch-over, so the calendar dies with VDD.
     * BF is cleared at init; the boot value shows a switch-over while off. */
    uint8_t c3 = 0;
    uint8_t boot_c3 = 0;
    bool boot_valid = false;
    const cmd_result_t c3_res = cmd_read_rtc_power(&c3, &boot_c3, &boot_valid);
    if (c3_res.status == ESP_OK) {
        const unsigned pwrmng = (c3 >> 5) & 0x7U;
        printf("RTC ctrl3=0x%02x pwrmng=%u switchover=%s bf=%u blf=%u\r\n",
               c3, pwrmng,
               pwrmng >= 6U ? "OFF" : pwrmng >= 3U ? "direct" : "standard",
               (c3 >> 3) & 1U, (c3 >> 2) & 1U);
    } else {
        printf("RTC ctrl3 read error: %s\r\n", esp_err_to_name(c3_res.status));
    }
    if (boot_valid) {
        printf("RTC at boot: ctrl3=0x%02x bf=%u blf=%u\r\n",
               boot_c3, (boot_c3 >> 3) & 1U, (boot_c3 >> 2) & 1U);
    }
    return res.status == ESP_OK ? 0 : 1;
}

/* Days since 1970-01-01 for a proleptic Gregorian UTC date (no TZ, no mktime). */
static int64_t cli_days_from_civil(int year, unsigned month, unsigned day)
{
    year -= month <= 2;
    const int era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yoe = (unsigned)(year - era * 400);
    const unsigned doy = (153U * (month + (month > 2 ? -3 : 9)) + 2U) / 5U + day - 1U;
    const unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return (int64_t)era * 146097LL + (int64_t)doe - 719468LL;
}

/* rtc                                  → print current time
 * rtc set <epoch_seconds>              → set from UTC epoch seconds
 * rtc set <YYYY-MM-DD> <HH:MM:SS>      → set from a UTC date + time
 * Setting clears the oscillator-stop flag, so this is how a factory-fresh RTC
 * is brought online; the system clock is re-synced immediately. */
static int cli_cmd_rtc(int argc, char **argv)
{
    if (argc == 1) {
        return cli_print_rtc();
    }

    if (strcmp(argv[1], "set") != 0) {
        printf("Usage: rtc | rtc set <epoch> | rtc set <YYYY-MM-DD> <HH:MM:SS>  (UTC, 2024-2099)\r\n");
        return 1;
    }

    int64_t epoch_utc = 0;

    if (argc == 3) {
        /* rtc set <epoch_seconds> */
        char *end = NULL;
        const long long epoch = strtoll(argv[2], &end, 10);
        if (end == argv[2] || *end != '\0' || epoch < 0) {
            printf("rtc set: invalid epoch '%s'\r\n", argv[2]);
            return 1;
        }
        epoch_utc = epoch;
    } else if (argc == 4) {
        /* rtc set <YYYY-MM-DD> <HH:MM:SS> (UTC) */
        int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
        if (sscanf(argv[2], "%d-%d-%d", &y, &mo, &d) != 3 ||
            sscanf(argv[3], "%d:%d:%d", &h, &mi, &s) < 2) {
            printf("rtc set: bad date/time; expected <YYYY-MM-DD> <HH:MM:SS>\r\n");
            return 1;
        }
        if (y < 2024 || y > 2099 || mo < 1 || mo > 12 || d < 1 || d > 31 ||
            h < 0 || h > 23 || mi < 0 || mi > 59 || s < 0 || s > 59) {
            printf("rtc set: value out of range\r\n");
            return 1;
        }
        static const uint8_t month_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        const bool leap = (y % 4 == 0) && ((y % 100 != 0) || (y % 400 == 0));
        if (d > month_days[mo - 1] + (mo == 2 && leap ? 1 : 0)) {
            printf("rtc set: no such date\r\n");
            return 1;
        }
        epoch_utc = cli_days_from_civil(y, (unsigned)mo, (unsigned)d) * 86400LL
                    + h * 3600LL + mi * 60LL + s;
    } else {
        printf("Usage: rtc set <epoch> | rtc set <YYYY-MM-DD> <HH:MM:SS>  (UTC, 2024-2099)\r\n");
        return 1;
    }

    /* Through device_commands, whose injected setter writes, verifies and
     * records the clock's trust under one RTC lock. */
    const cmd_result_t set_res = cmd_set_rtc(epoch_utc);
    if (set_res.status != ESP_OK) {
        printf("rtc set failed: %s\r\n", set_res.message);
        return 1;
    }
    printf("RTC set; ");
    return cli_print_rtc();
}

static int cli_cmd_red(int argc, char **argv)
{
    if (argc != 2) {
        printf("Usage: red <0|1>\r\n");
        return 1;
    }

    cmd_result_t res;
    if (strcmp(argv[1], "0") == 0) {
        res = cmd_set_rgb(0, 0, 0);
        if (res.status == ESP_OK) {
            printf("Red LED off\r\n");
            return 0;
        }
    } else if (strcmp(argv[1], "1") == 0) {
        res = cmd_set_rgb(5, 0, 0);
        if (res.status == ESP_OK) {
            printf("Red LED on\r\n");
            return 0;
        }
    } else {
        printf("Usage: red <0|1>\r\n");
        return 1;
    }

    printf("Status LED error: %s\r\n", res.message);
    return 1;
}

static int cli_cmd_read_env(int argc, char **argv)
{
    (void)argv;
    if (argc != 1) {
        printf("Usage: read_env\r\n");
        return 1;
    }

    float temp = 0, hum = 0, pres = 0;
    cmd_result_t res = cmd_read_env(&temp, &hum, &pres);
    if (res.status != ESP_OK) {
        printf("read_env failed: %s\r\n", res.message);
        return 1;
    }
    printf("T=%.2fC  H=%.1f%%  P=%.0fPa\r\n", temp, hum, pres);
    return 0;
}

/* mp2731_regs [passes] [interval_ms] [read] - raw MP2731 register dump, one line
 * per pass. Pure reads (no ADC kick, no configuration) unless `read` is given,
 * in which case each pass first runs the production power read (cmd_read_power)
 * so the dump shows exactly what that read left behind. Built for the 2026-11-13
 * frozen/all-zero charger investigation: the charger stays powered across ESP
 * resets and keeps its registers, so this is how a bench (or a field unit over
 * USB) shows whether REG03's conversion bit is stuck and whether the result
 * registers move between conversions. */
static int cli_cmd_mp2731_regs(int argc, char **argv)
{
    int passes = 1, interval_ms = 1000;
    bool do_read = false;
    if (argc >= 2 && strcmp(argv[1], "probe") == 0) {
        const int n = argc >= 3 ? atoi(argv[2]) : 5;
        for (int i = 0; i < n && i < 50; i++) {
            uint8_t first = 0;
            uint32_t done_us = 0;
            const esp_err_t err = mp2731_probe_conversion(&first, &done_us);
            if (err != ESP_OK) {
                printf("MP2731 probe err=%s\r\n", esp_err_to_name(err));
            } else if (done_us == UINT32_MAX) {
                printf("MP2731 probe first03=%02X done=never(>%ums)\r\n", first,
                       (unsigned)MP2731_ADC_TIMEOUT_MS);
            } else {
                printf("MP2731 probe first03=%02X done=%uus\r\n", first, (unsigned)done_us);
            }
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "read") == 0) {
            do_read = true;
        } else if (i == 1) {
            passes = atoi(argv[i]);
        } else if (i == 2) {
            interval_ms = atoi(argv[i]);
        }
    }
    if (passes < 1 || passes > 600 || interval_ms < 0 || interval_ms > 60000) {
        printf("Usage: mp2731_regs [passes 1-600] [interval_ms 0-60000] [read]\r\n");
        return 1;
    }
    for (int pass = 0; pass < passes; pass++) {
        if (pass > 0 && interval_ms > 0) vTaskDelay(pdMS_TO_TICKS(interval_ms));
        char verdict[64] = "";
        if (do_read) {
            power_reading_t pw;
            const cmd_result_t r = cmd_read_power(&pw);
            mp2731_frame_t f;
            (void)mp2731_last_frame(&f);
            snprintf(verdict, sizeof verdict, " read=%s conv=%s/%ums",
                     power_read_reason_name(power_read_reason_from_err(r.status)),
                     f.converted ? "done" : "none", (unsigned)f.conv_ms);
        }
        printf("MP2731 t=%lld%s",
               (long long)xTaskGetTickCount() * portTICK_PERIOD_MS, verdict);
        for (uint8_t reg = 0; reg < MP2731_REG_DUMP_COUNT; reg++) {
            uint8_t v = 0;
            if (mp2731_read_raw(reg, &v) == ESP_OK) {
                printf(" %02X=%02X", reg, v);
            } else {
                printf(" %02X=--", reg);
            }
        }
        printf("\r\n");
    }
    return 0;
}

static int cli_cmd_telemetry_preview(int argc, char **argv)
{
    (void)argv;
    if (argc != 1) { printf("Usage: telemetry_preview\r\n"); return 1; }
    char *json = NULL;
    cmd_result_t r = cmd_preview_status_json(&json);
    if (r.status != ESP_OK) { printf("telemetry_preview failed: %s\r\n", r.message); return 1; }
    printf("PREVIEW ONLY: synthetic measure_id=0; no store, publish or range acknowledgement\r\n");
    printf("%s\r\n", json);
    free(json);
    return 0;
}

static int cli_cmd_record_env(int argc, char **argv)
{
    (void)argv;
    if (argc != 1) {
        printf("Usage: record_env\r\n");
        return 1;
    }

    int64_t mid = 0;
    cmd_result_t res = cmd_record_env(&mid, NULL);
    if (res.status != ESP_OK) {
        printf("record_env failed: %s\r\n", res.message);
        return 1;
    }
    printf("%s\r\n", res.message);   /* "recorded env id=N: T=…C H=…% P=…Pa" */
    return 0;
}

static int cli_cmd_log_status(int argc, char **argv)
{
    (void)argv;
    if (argc != 1) {
        printf("Usage: log_status\r\n");
        return 1;
    }

    bool   active = false;
    size_t buffered = 0, dropped = 0, file_bytes = 0;
    sd_logger_stats(&active, &buffered, &dropped, &file_bytes);
    printf("SD log: %s\r\n", active ? "writing" : "paused (no SD?)");
    printf(" - file: /sdcard/logs/ambyte.log (%u bytes)\r\n", (unsigned)file_bytes);
    printf(" - buffered: %u bytes, dropped: %u bytes\r\n",
           (unsigned)buffered, (unsigned)dropped);
    /* Byte accounting + per-op errors: the same JSON the heartbeat carries. */
    char acct[384];
    if (sd_logger_render_json(acct, sizeof acct) > 0) printf(" - acct: %s\r\n", acct);
    return 0;
}

static int cli_cmd_i2cscan(int argc, char **argv)
{
    (void)argv;

    if (argc != 1) {
        printf("Usage: i2cscan\r\n");
        return 1;
    }

    i2c_port_t port = I2C_NUM_MAX;
    esp_err_t err = i2c_bus_get_port(&port);
    if (err != ESP_OK) {
        printf("I2C bus unavailable: %s\r\n", esp_err_to_name(err));
        return 1;
    }

    err = i2c_bus_lock(CLI_I2C_SCAN_LOCK_TIMEOUT_TICKS);
    if (err != ESP_OK) {
        printf("I2C bus lock failed: %s\r\n", esp_err_to_name(err));
        return 1;
    }

    int found_count = 0;
    bool scan_error = false;
    bool found_rtc = false;
    bool found_bme_primary = false;
    bool found_bme_secondary = false;

    printf("I2C scan results on port %d (7-bit addresses 0x%02X-0x%02X):\r\n",
           (int)port,
           CLI_I2C_SCAN_FIRST_ADDR,
           CLI_I2C_SCAN_LAST_ADDR);

    for (uint8_t addr = CLI_I2C_SCAN_FIRST_ADDR; addr <= CLI_I2C_SCAN_LAST_ADDR; ++addr) {
        const esp_err_t probe_err = cli_i2c_probe_locked(port, addr);
        if (probe_err == ESP_OK) {
            const char *label = cli_i2c_label_for_addr(addr);
            printf(" - 0x%02X", addr);
            if (label != NULL) {
                printf("  %s", label);
            }
            printf("\r\n");

            ++found_count;
            found_rtc = found_rtc || (addr == CLI_RTC_I2C_ADDR);
            found_bme_primary = found_bme_primary || (addr == CLI_BME280_ADDR_PRIMARY);
            found_bme_secondary = found_bme_secondary || (addr == CLI_BME280_ADDR_SECONDARY);
            continue;
        }

        if (probe_err != ESP_FAIL) {
            printf("Scan aborted at 0x%02X: %s\r\n", addr, esp_err_to_name(probe_err));
            scan_error = true;
            break;
        }
    }

    const esp_err_t unlock_err = i2c_bus_unlock();
    if (unlock_err != ESP_OK) {
        printf("I2C bus unlock failed: %s\r\n", esp_err_to_name(unlock_err));
        return 1;
    }

    if (scan_error) {
        return 1;
    }

    if (found_count == 0) {
        printf("No I2C devices acknowledged in the scanned range.\r\n");
    } else {
        printf("Found %d device(s).\r\n", found_count);
    }

    printf(
        "Summary: RTC=%s  0x%02X=%s  0x%02X=%s\r\n",
        found_rtc ? "yes" : "no",
        CLI_BME280_ADDR_SECONDARY,
        found_bme_secondary ? "yes" : "no",
        CLI_BME280_ADDR_PRIMARY,
        found_bme_primary ? "yes" : "no");
    return 0;
}

/* ── selftest — factory PCBA acceptance test ────────────────────────────────
 *
 *
 * One command the assembly-station host tool (flash_gui/factory_test.py)
 * drives over USB to accept a freshly assembled board. Contract with that
 * parser — hold these three lines stable across releases:
 *   SELFTEST BEGIN fw=<ver> mac=<mac>
 *   TEST <name> <PASS|FAIL> key=value ... t=<ms>ms     (one line per test)
 *   SELFTEST <PASS|FAIL> passed=<n> failed=<n> fw=<ver> mac=<mac>
 *
 * Every test prints exactly one TEST line and the suite NEVER aborts early:
 * the station needs the complete picture in one run (a board with two faults
 * must not take two test cycles to learn that). Raw measured values ride on
 * each line on purpose — the host archives them per MAC, so production-batch
 * drift (sagging Vsys, a hot BME, an RTC that barely ticks) stays findable
 * long after the boards shipped.
 *
 * Deliberately read-only towards device state: no NVS writes (same rule as
 * `wd test` — a factory command must never touch production latches), no
 * event-log records, no RTC set. A factory-fresh PCF2131 legitimately reports
 * OSF=1 until provisioning first sets the time, so OSF is reported, never
 * failed on — the tick test below is the real oscillator check. The only side
 * effect is the status LED left ON at the end, so the operator can confirm it
 * and the host tool switches it back off (`red 0`). */

/* Enough to span several littlefs cache lines without noticeably slowing the
 * station cycle; the pattern (not the size) is what catches corruption. */
#define SELFTEST_FS_PROBE_BYTES   1024U
/* Big enough that a PSRAM data/address-line fault can't hide inside one CPU
 * cache line, small enough to always fit even on a fragmented boot heap. */
#define SELFTEST_PSRAM_PROBE_BYTES (256U * 1024U)
/* N16R2 carries 2 MiB; heap_caps total comes in just under after reserved
 * regions, so gate on 1 MiB — low enough for overhead, high enough that a
 * wrongly assembled no-PSRAM module (plain N16) can never pass. */
#define SELFTEST_PSRAM_MIN_BYTES  (1024U * 1024U)

static int64_t selftest_now_ms(void)
{
    return (int64_t)xTaskGetTickCount() * portTICK_PERIOD_MS;
}

static bool selftest_identity(void)
{
    const int64_t t0 = selftest_now_ms();
    const char *mac = device_commands_get_mac();
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint32_t flash_bytes = 0;
    const esp_err_t ferr = esp_flash_get_size(NULL, &flash_bytes);

    /* MAC is the log's primary key at the station; a board that cannot state
     * it is untestable. Flash size is read from the live chip (not sdkconfig)
     * so a wrong flash part shows up here as flash_mb != 16. */
    const bool pass = (mac != NULL && mac[0] != '\0') && (ferr == ESP_OK);
    printf("TEST identity %s mac=%s chip_rev=%u cores=%u flash_mb=%u t=%lldms\r\n",
           pass ? "PASS" : "FAIL",
           (mac && mac[0]) ? mac : "unavail",
           (unsigned)chip.revision, (unsigned)chip.cores,
           (unsigned)(flash_bytes / (1024U * 1024U)),
           (long long)(selftest_now_ms() - t0));
    return pass;
}

static bool selftest_psram(void)
{
    const int64_t t0 = selftest_now_ms();
    const size_t total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    bool rw_ok = false;

    if (total > 0) {
        uint8_t *buf = heap_caps_malloc(SELFTEST_PSRAM_PROBE_BYTES, MALLOC_CAP_SPIRAM);
        if (buf != NULL) {
            /* Index-derived pattern (not a constant fill) so stuck or crossed
             * data/address lines can't echo the expected value back. */
            for (size_t i = 0; i < SELFTEST_PSRAM_PROBE_BYTES; ++i) {
                buf[i] = (uint8_t)((i * 31U) ^ (i >> 8));
            }
            rw_ok = true;
            for (size_t i = 0; i < SELFTEST_PSRAM_PROBE_BYTES; ++i) {
                if (buf[i] != (uint8_t)((i * 31U) ^ (i >> 8))) {
                    rw_ok = false;
                    break;
                }
            }
            heap_caps_free(buf);
        }
    }

    const bool pass = (total >= SELFTEST_PSRAM_MIN_BYTES) && rw_ok;
    printf("TEST psram %s size=%u rw=%s t=%lldms\r\n",
           pass ? "PASS" : "FAIL", (unsigned)total, rw_ok ? "ok" : "fail",
           (long long)(selftest_now_ms() - t0));
    return pass;
}

/* Write/readback/delete one probe file at the root of `mount`. Proves the
 * whole VFS→littlefs→flash chain, not just that the mount registered. */
static bool selftest_fs_rw(const char *mount)
{
    char path[64];
    snprintf(path, sizeof(path), "%s/selftest.tmp", mount);

    uint8_t *buf = malloc(SELFTEST_FS_PROBE_BYTES);
    if (buf == NULL) {
        return false;
    }
    for (size_t i = 0; i < SELFTEST_FS_PROBE_BYTES; ++i) {
        buf[i] = (uint8_t)(i * 131U + 7U);
    }

    bool ok = false;
    FILE *f = fopen(path, "wb");
    if (f != NULL) {
        ok = fwrite(buf, 1, SELFTEST_FS_PROBE_BYTES, f) == SELFTEST_FS_PROBE_BYTES;
        ok = (fclose(f) == 0) && ok;
    }
    if (ok) {
        ok = false;
        f = fopen(path, "rb");
        if (f != NULL) {
            uint8_t rd[64];
            size_t verified = 0;
            ok = true;
            while (verified < SELFTEST_FS_PROBE_BYTES && ok) {
                const size_t n = fread(rd, 1, sizeof(rd), f);
                if (n == 0) {
                    ok = false;
                    break;
                }
                if (memcmp(rd, buf + verified, n) != 0) {
                    ok = false;
                }
                verified += n;
            }
            ok = ok && (verified == SELFTEST_FS_PROBE_BYTES);
            fclose(f);
        }
    }
    remove(path);   /* best-effort either way; a stale probe file is harmless */
    free(buf);
    return ok;
}

static bool selftest_littlefs_mount(const char *test_name, const char *mount,
                                    const char *label)
{
    const int64_t t0 = selftest_now_ms();
    size_t total = 0, used = 0;
    const bool info_ok = esp_littlefs_info(label, &total, &used) == ESP_OK;
    /* info_ok already implies the partition exists under its load-bearing
     * label AND mounted — a mis-flashed partition table dies right here. */
    const bool rw_ok = info_ok && selftest_fs_rw(mount);

    printf("TEST %s %s mounted=%d total=%u used=%u rw=%s t=%lldms\r\n",
           test_name, (info_ok && rw_ok) ? "PASS" : "FAIL",
           info_ok ? 1 : 0, (unsigned)total, (unsigned)used,
           rw_ok ? "ok" : "fail",
           (long long)(selftest_now_ms() - t0));
    return info_ok && rw_ok;
}

/* No-arg wrappers so both mounts fit the suite's function-pointer table. */
static bool selftest_littlefs_evstore(void)
{
    return selftest_littlefs_mount("evstore", EVSTORE_MOUNT, EVSTORE_PARTITION);
}

static bool selftest_littlefs_script(void)
{
    return selftest_littlefs_mount("littlefs", "/littlefs", "littlefs");
}

static bool selftest_nvs(void)
{
    const int64_t t0 = selftest_now_ms();
    nvs_stats_t st = {0};
    /* Read-only: stats prove the default NVS partition initialized without
     * writing a byte (identity/provisioning data must survive this test). */
    const bool pass = nvs_get_stats(NULL, &st) == ESP_OK;
    printf("TEST nvs %s used=%u free=%u t=%lldms\r\n",
           pass ? "PASS" : "FAIL",
           (unsigned)st.used_entries, (unsigned)st.free_entries,
           (long long)(selftest_now_ms() - t0));
    return pass;
}

static bool selftest_i2c(void)
{
    const int64_t t0 = selftest_now_ms();
    bool found_chg = false, found_rtc = false, found_bme = false;
    int extra = 0;
    bool bus_ok = false;

    i2c_port_t port = I2C_NUM_MAX;
    if (i2c_bus_get_port(&port) == ESP_OK &&
        i2c_bus_lock(CLI_I2C_SCAN_LOCK_TIMEOUT_TICKS) == ESP_OK) {
        bus_ok = true;
        for (uint8_t addr = CLI_I2C_SCAN_FIRST_ADDR; addr <= CLI_I2C_SCAN_LAST_ADDR; ++addr) {
            if (cli_i2c_probe_locked(port, addr) != ESP_OK) {
                continue;
            }
            if (addr == MP2731_I2C_ADDR) {
                found_chg = true;
            } else if (addr == CLI_RTC_I2C_ADDR) {
                found_rtc = true;
            } else if (addr == CLI_BME280_ADDR_PRIMARY ||
                       addr == CLI_BME280_ADDR_SECONDARY) {
                /* SDO strapping decides which of the two — either is fine. */
                found_bme = true;
            } else {
                /* An unknown ACK is reported, not failed: solder bridges can
                 * ghost-ACK, but so can a future board rev's new part — the
                 * station log keeps the count either way. */
                ++extra;
            }
        }
        (void)i2c_bus_unlock();
    }

    const bool pass = bus_ok && found_chg && found_rtc && found_bme;
    printf("TEST i2c %s bus=%s mp2731=%d rtc=%d bme280=%d extra=%d t=%lldms\r\n",
           pass ? "PASS" : "FAIL", bus_ok ? "ok" : "fail",
           found_chg ? 1 : 0, found_rtc ? 1 : 0, found_bme ? 1 : 0, extra,
           (long long)(selftest_now_ms() - t0));
    return pass;
}

static bool selftest_rtc(void)
{
    const int64_t t0 = selftest_now_ms();
    const bool ready = pcf2131tfy_rtc_is_ready();
    bool osf = false;
    (void)pcf2131tfy_rtc_get_oscillator_stopped(&osf);

    /* The oscillator check that matters: two reads > 1 s apart must differ.
     * A dead 32 kHz crystal passes a plain register read but never ticks. */
    time_t t1 = 0, t2 = 0;
    const bool r1 = cmd_read_rtc(&t1).status == ESP_OK;
    vTaskDelay(pdMS_TO_TICKS(1100));
    const bool r2 = cmd_read_rtc(&t2).status == ESP_OK;
    const bool tick_ok = r1 && r2 && (t2 > t1);

    const bool pass = ready && tick_ok;
    /* osf=1 also for a calendar found paused at boot (see the RTC API). */
    printf("TEST rtc %s ready=%d osf=%d tick=%s epoch=%lld t=%lldms\r\n",
           pass ? "PASS" : "FAIL", ready ? 1 : 0, osf ? 1 : 0,
           tick_ok ? "ok" : "fail", (long long)t2,
           (long long)(selftest_now_ms() - t0));
    return pass;
}

static bool selftest_power(void)
{
    const int64_t t0 = selftest_now_ms();
    power_reading_t pw = {0};
    const bool read_ok = cmd_read_power(&pw).status == ESP_OK;

    /* Vsys powers the chip that is running this test, so a sane range is a
     * hard requirement; Vbat/Vin are reported only — the station may test
     * with no battery fitted, and USB alone is a legitimate power source. */
    const bool vsys_ok = read_ok && pw.system_mv >= 2500 && pw.system_mv <= 5800;

    const bool pass = read_ok && vsys_ok;
    printf("TEST power %s read=%s vbat_mv=%u vin_mv=%u vsys_mv=%u vbus=%d t=%lldms\r\n",
           pass ? "PASS" : "FAIL", read_ok ? "ok" : "fail",
           (unsigned)pw.battery_mv, (unsigned)pw.input_mv, (unsigned)pw.system_mv,
           pw.input_present ? 1 : 0,
           (long long)(selftest_now_ms() - t0));
    return pass;
}

static bool selftest_bme280(void)
{
    const int64_t t0 = selftest_now_ms();
    float temp = 0, hum = 0, pres = 0;
    const bool read_ok = cmd_read_env(&temp, &hum, &pres).status == ESP_OK;

    /* Bounds catch a soldered-but-damaged part answering garbage: indoor
     * assembly floor conditions, generous on temperature for a board still
     * warm from reflow/handling. Pressure in Pa (cmd_read_env contract). */
    const bool sane = read_ok &&
                      temp > 5.0f && temp < 45.0f &&
                      hum >= 0.0f && hum <= 100.0f &&
                      pres > 85000.0f && pres < 110000.0f;

    const bool pass = read_ok && sane;
    printf("TEST bme280 %s read=%s temp_c=%.2f hum_pct=%.1f pres_pa=%.0f t=%lldms\r\n",
           pass ? "PASS" : "FAIL", read_ok ? "ok" : "fail",
           (double)temp, (double)hum, (double)pres,
           (long long)(selftest_now_ms() - t0));
    return pass;
}

static bool selftest_led_on(void)
{
    const int64_t t0 = selftest_now_ms();
    /* Same drive level as `red 1`. PASS here means only that the firmware
     * could command the LED; whether it actually lit is the operator's call,
     * recorded by the host tool (which also sends `red 0` afterwards). */
    const bool pass = cmd_set_rgb(5, 0, 0).status == ESP_OK;
    printf("TEST led %s state=on t=%lldms\r\n",
           pass ? "PASS" : "FAIL", (long long)(selftest_now_ms() - t0));
    return pass;
}

static int cli_cmd_selftest(int argc, char **argv)
{
    (void)argv;
    if (argc != 1) {
        printf("Usage: selftest\r\n");
        return 1;
    }

    const esp_app_desc_t *app = esp_app_get_description();
    const char *mac = device_commands_get_mac();
    printf("SELFTEST BEGIN fw=%s mac=%s\r\n",
           app->version, (mac && mac[0]) ? mac : "unavail");

    int passed = 0, failed = 0;
    /* Function-pointer table keeps the never-abort rule structural: adding a
     * test cannot accidentally early-return past the ones after it. */
    static bool (*const tests[])(void) = {
        selftest_identity,
        selftest_psram,
        selftest_littlefs_evstore,
        selftest_littlefs_script,
        selftest_nvs,
        selftest_i2c,
        selftest_rtc,
        selftest_power,
        selftest_bme280,
        selftest_led_on,   /* keep last: leaves the LED on for the operator */
    };
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        if (tests[i]()) {
            ++passed;
        } else {
            ++failed;
        }
    }

    printf("SELFTEST %s passed=%d failed=%d fw=%s mac=%s\r\n",
           failed == 0 ? "PASS" : "FAIL", passed, failed,
           app->version, (mac && mac[0]) ? mac : "unavail");
    return failed == 0 ? 0 : 1;
}

static int cli_cmd_ping_uart(int argc, char **argv)
{
    if (argc != 2) {
        printf("Usage: ping_uart <channel 0-3>\r\n");
        return 1;
    }

    int ch = atoi(argv[1]);
    if (ch < 0 || ch >= UART_SENSOR_NUM_CHANNELS) {
        printf("Channel must be 0-%d\r\n", UART_SENSOR_NUM_CHANNELS - 1);
        return 1;
    }

    bool connected = false;
    cmd_result_t res = cmd_uart_ping((uint8_t)ch, &connected);
    printf("%s\r\n", res.message);
    return (res.status == ESP_OK) ? 0 : 1;
}

static int cli_cmd_uart_status(int argc, char **argv)
{
    (void)argv;
    if (argc != 1) {
        printf("Usage: uart_status\r\n");
        return 1;
    }

    cmd_result_t res = cmd_uart_status();
    printf("%s\r\n", res.message);
    return (res.status == ESP_OK) ? 0 : 1;
}

/* uart_query <ch> <message> [timeout_ms=1000]
 *   Sends the ASCII line <message> (single token, LF-terminated) over channel
 *   <ch> and prints the reply. timeout_ms is optional and defaults to 1000.
 *   Transport-only — text queries never store (schema-v2 rule). */
static int cli_cmd_uart_query(int argc, char **argv)
{
    if (argc < 3 || argc > 4) {
        printf("Usage: uart_query <ch> <message> [timeout_ms=1000]\r\n");
        return 1;
    }

    int ch = atoi(argv[1]);
    if (ch < 0 || ch >= UART_SENSOR_NUM_CHANNELS) {
        printf("Channel must be 0-%d\r\n", UART_SENSOR_NUM_CHANNELS - 1);
        return 1;
    }

    const char *cmd = argv[2];

    /* Optional trailing timeout; default 1 s. */
    int timeout_ms = (argc == 4) ? atoi(argv[3]) : 1000;
    if (timeout_ms <= 0) {
        timeout_ms = 1000;
    }

    char   resp[256];
    size_t resp_len = 0;
    cmd_result_t res = cmd_uart_text_query((uint8_t)ch, cmd, "\n",
                                           (uint32_t)timeout_ms,
                                           resp, sizeof(resp), &resp_len);

    if (res.status == ESP_ERR_TIMEOUT) {
        printf("ch%d: timeout after %dms (no response)\r\n", ch, timeout_ms);
        return 1;
    }
    if (res.status != ESP_OK) {
        printf("ch%d: %s\r\n", ch, res.message);
        return 1;
    }
    printf("ch%d (%u bytes): %s\r\n", ch, (unsigned)resp_len, resp);
    return 0;
}

typedef struct {
    size_t offset;
} cli_uart_stream_ctx_t;

/* Emit only ASCII hex inside prefix-labelled, stdout-atomic records. The USB
 * console is configured to translate LF to CRLF, so forwarding raw stdout
 * would mutate the sensor's final newline. Hex records let a host concatenate
 * `hex=` fields and recover every original byte (including 0x0a) exactly, while
 * unrelated task logs may still appear safely between whole records. */
static esp_err_t cli_uart_stream_write(const uint8_t *data, size_t len, void *opaque)
{
    if ((data == NULL && len != 0) || len > UART_STREAM_CHUNK_MAX ||
            opaque == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    cli_uart_stream_ctx_t *ctx = (cli_uart_stream_ctx_t *)opaque;
    char encoded[UART_STREAM_CHUNK_MAX * 2U + 1U];
    if (!uart_stream_hex_encode(data, len, encoded, sizeof(encoded))) {
        return ESP_ERR_INVALID_ARG;
    }

    bool failed = false;
    flockfile(stdout);
    if (printf("UART_STREAM_DATA offset=%u hex=", (unsigned)ctx->offset) < 0 ||
            fwrite(encoded, 1, len * 2U, stdout) != len * 2U ||
            printf("\r\n") < 0 || fflush(stdout) != 0) {
        failed = true;
    }
    funlockfile(stdout);
    if (failed) {
        return ESP_FAIL;
    }

    ctx->offset += len;
    return ESP_OK;
}

static bool cli_parse_u32_range(const char *text, uint32_t min, uint32_t max,
                                uint32_t *out)
{
    if (text == NULL || text[0] == '\0' || out == NULL) {
        return false;
    }
    errno = 0;
    char *end = NULL;
    unsigned long value = strtoul(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || value < min || value > max) {
        return false;
    }
    *out = (uint32_t)value;
    return true;
}

/* uart_stream_query <ch> <compact_json> [timeout_ms=30000]
 *
 * A non-storing diagnostic bridge for responses larger than uart_query's
 * compatibility-frozen 256-byte buffer. The payload is streamed as ordered
 * hex records between BEGIN and END/ERROR records; concatenate each `hex=`
 * value by offset to recover the sensor bytes exactly. */
static int cli_cmd_uart_stream_query(int argc, char **argv)
{
    if (argc < 3 || argc > 4) {
        printf("Usage: uart_stream_query <ch> <compact_json> [timeout_ms=30000]\r\n");
        return 1;
    }

    uint32_t channel = 0;
    if (!cli_parse_u32_range(argv[1], 0, UART_SENSOR_NUM_CHANNELS - 1U, &channel)) {
        printf("Channel must be 0-%d\r\n", UART_SENSOR_NUM_CHANNELS - 1);
        return 1;
    }
    if (!uart_stream_json_request_valid(argv[2], CLI_UART_STREAM_REQUEST_MAX)) {
        printf("Request must be one bracketed JSON argument (max %u bytes, no CR/LF)\r\n",
               (unsigned)CLI_UART_STREAM_REQUEST_MAX);
        return 1;
    }

    uint32_t timeout_ms = CLI_UART_STREAM_TIMEOUT_DEFAULT_MS;
    if (argc == 4 && !cli_parse_u32_range(argv[3],
                                          CLI_UART_STREAM_TIMEOUT_MIN_MS,
                                          CLI_UART_STREAM_TIMEOUT_MAX_MS,
                                          &timeout_ms)) {
        printf("Timeout must be %u-%u ms\r\n",
               (unsigned)CLI_UART_STREAM_TIMEOUT_MIN_MS,
               (unsigned)CLI_UART_STREAM_TIMEOUT_MAX_MS);
        return 1;
    }

    cli_uart_stream_ctx_t ctx = {0};
    size_t response_bytes = 0;
    flockfile(stdout);
    printf("UART_STREAM_BEGIN ch=%u timeout_ms=%u encoding=hex sentinel=%s\r\n",
           (unsigned)channel, (unsigned)timeout_ms, CLI_UART_STREAM_SENTINEL);
    fflush(stdout);
    funlockfile(stdout);

    cmd_result_t result = cmd_uart_stream_query((uint8_t)channel, argv[2],
                                                 CLI_UART_STREAM_SENTINEL,
                                                 timeout_ms,
                                                 cli_uart_stream_write, &ctx,
                                                 &response_bytes);

    flockfile(stdout);
    if (result.status == ESP_OK) {
        printf("UART_STREAM_END ch=%u bytes=%u\r\n",
               (unsigned)channel, (unsigned)response_bytes);
    } else {
        printf("UART_STREAM_ERROR ch=%u bytes=%u status=%s detail=%s\r\n",
               (unsigned)channel, (unsigned)response_bytes,
               esp_err_to_name(result.status), result.message);
    }
    fflush(stdout);
    funlockfile(stdout);
    return (result.status == ESP_OK) ? 0 : 1;
}

static int cli_cmd_ambit_temp(int argc, char **argv)
{
    if (argc != 2) {
        printf("Usage: ambit_temp <channel 0-3>\r\n");
        return 1;
    }
    int ch = atoi(argv[1]);
    if (ch < 0 || ch >= UART_SENSOR_NUM_CHANNELS) {
        printf("Channel must be 0-%d\r\n", UART_SENSOR_NUM_CHANNELS - 1);
        return 1;
    }
    float leaf = 0, chip = 0;
    cmd_result_t res = cmd_ambit_get_temp((uint8_t)ch, &leaf, &chip);
    if (res.status != ESP_OK) {
        printf("Error: %s\r\n", res.message);
        return 1;
    }
    printf("AMBIT%d leaf=%.1fC  chip=%.1fC\r\n", ch + 1, leaf, chip);
    return 0;
}

static int cli_cmd_ambit_spec(int argc, char **argv)
{
    if (argc != 2) {
        printf("Usage: ambit_spec <channel 0-3>\r\n");
        return 1;
    }
    int ch = atoi(argv[1]);
    if (ch < 0 || ch >= UART_SENSOR_NUM_CHANNELS) {
        printf("Channel must be 0-%d\r\n", UART_SENSOR_NUM_CHANNELS - 1);
        return 1;
    }
    uint16_t spec[10] = {0};
    float par = 0;
    cmd_result_t res = cmd_ambit_get_spec((uint8_t)ch, spec, &par);
    if (res.status != ESP_OK) {
        printf("Error: %s\r\n", res.message);
        return 1;
    }
    printf("AMBIT%d spectrum:", ch + 1);
    for (int i = 0; i < 10; i++) printf(" %u", spec[i]);
    printf("  PAR=%.2f\r\n", par);
    return 0;
}

/* cmd 35 bench readout: everything on the wire, decoded, so a bench operator
 * can recompute tier 1 by hand (raw / (gain * tint)) and compare with chan[]. */
static int cli_cmd_ambit_spec_raw(int argc, char **argv)
{
    if (argc != 2) {
        printf("Usage: ambit_spec_raw <channel 0-3>\r\n");
        return 1;
    }
    int ch = atoi(argv[1]);
    if (ch < 0 || ch >= UART_SENSOR_NUM_CHANNELS) {
        printf("Channel must be 0-%d\r\n", UART_SENSOR_NUM_CHANNELS - 1);
        return 1;
    }
    ambit_spec_raw_t f;
    cmd_result_t res = cmd_ambit_get_spec_raw((uint8_t)ch, &f);
    if (res.status != ESP_OK) {
        printf("Error: %s\r\n", res.message);
        return 1;
    }
    /* gain ordinal n = 0.5 * 2^n; dividing by the ordinal itself is the
     * classic mistake (divide by zero at 0.5x, only right at ordinal 2). */
    const float g_lo = 0.5f * (float)(1UL << (f.gain_low  > 10 ? 10 : f.gain_low));
    const float g_hi = 0.5f * (float)(1UL << (f.gain_high > 10 ? 10 : f.gain_high));
    printf("AMBIT%d spectrum raw (cmd 35, format %u)\r\n", ch + 1, f.format);
    printf("  exposure: atime=%u astep=%u tint=%.3f ms gain_low=%u (x%.1f) gain_high=%u (x%.1f)\r\n",
           f.atime, f.astep, (double)ambit_spec_tint_ms(f.atime, f.astep),
           f.gain_low, (double)g_lo, f.gain_high, (double)g_hi);
    printf("  flags=0x%04x sat=%u clip=%u asat=%u fault=%u | par_weight_fit=%u tier3_stored=%u\r\n",
           f.flags,
           !!(f.flags & AMBIT_SPEC_RAW_FLAG_SATURATED), !!(f.flags & AMBIT_SPEC_RAW_FLAG_CLIPPED),
           !!(f.flags & AMBIT_SPEC_RAW_FLAG_ANALOG_SAT), !!(f.flags & AMBIT_SPEC_RAW_FLAG_FAULT),
           !!(f.flags & AMBIT_SPEC_RAW_FLAG_PAR_FIT), !!(f.flags & AMBIT_SPEC_RAW_FLAG_TIER3_STORED));
    printf("  sat_mask=0x%03x clip_mask=0x%03x\r\n", f.sat_mask, f.clip_mask);
    printf("  raw (F1..F8,NIR,Clr):");
    for (int i = 0; i < AMBIT_SPEC_RAW_CHANNELS; i++) printf(" %u", f.raw[i]);
    printf("\r\n  cal:");
    for (int i = 0; i < AMBIT_SPEC_RAW_CHANNELS; i++) printf(" %.4g", (double)f.chan[i]);
    printf("\r\n  PAR=%.2f (tier 3)  par_tier2=%.5g\r\n", (double)f.par, (double)f.par_tier2);
    return 0;
}

static int cli_cmd_ambit_info(int argc, char **argv)
{
    if (argc != 3) {
        printf("Usage: ambit_info <channel 0-3> <1=cal|2=fw|3=meta>\r\n");
        return 1;
    }
    int ch = atoi(argv[1]);
    int type = atoi(argv[2]);
    if (ch < 0 || ch >= UART_SENSOR_NUM_CHANNELS || type < 1 || type > 3) {
        printf("Channel 0-%d, type 1-3\r\n", UART_SENSOR_NUM_CHANNELS - 1);
        return 1;
    }
    uint8_t buf[256];
    size_t len = 0;
    cmd_result_t res = cmd_ambit_get_info((uint8_t)ch, (uint8_t)type,
                                           buf, sizeof(buf), &len);
    if (res.status != ESP_OK) {
        printf("Error: %s\r\n", res.message);
        return 1;
    }
    printf("AMBIT%d info(%d): %u bytes\r\n", ch + 1, type, (unsigned)len);
    if (type == AMBIT_INFO_CALIBRATION && len >= sizeof(ambit_calibration_t)) {
        const ambit_calibration_t *cal = (const ambit_calibration_t *)buf;
        printf("  Name:       %.20s\r\n", cal->ambit_name);
        printf("  Actinic:    %.4f\r\n", cal->actinic_coef);
        printf("  Spec coef:  %.4f\r\n", cal->spec_coef);
        printf("  Emissivity: %.4f\r\n", cal->mlx_emissivity);
        printf("  Sun coef:   %.4f\r\n", cal->sun_coef);
        printf("  Temp off/slope: %.2f / %.2f\r\n", cal->temp_offset, cal->temp_slope);
        printf("  ADPD offsets: %lu %lu %lu %lu %lu %lu\r\n",
               (unsigned long)cal->adpd[0], (unsigned long)cal->adpd[1],
               (unsigned long)cal->adpd[2], (unsigned long)cal->adpd[3],
               (unsigned long)cal->adpd[4], (unsigned long)cal->adpd[5]);
    }
    if (type == AMBIT_INFO_FW && len >= sizeof(ambit_fw_info_t)) {
        const ambit_fw_info_t *fw = (const ambit_fw_info_t *)buf;
        printf("  FW version: %u.%u.%u\r\n", fw->major, fw->minor, fw->batch);
        printf("  MAC:        %016llX\r\n", (unsigned long long)fw->mac);
        printf("  Build date: %.12s\r\n", fw->fw_date);
        printf("  Flash size: %lu\r\n", (unsigned long)fw->size);
    }
    if (type == AMBIT_INFO_METADATA && len >= sizeof(ambit_metadata_t)) {
        const ambit_metadata_t *meta = (const ambit_metadata_t *)buf;
        printf("  GPS:  lon=%.6f  lat=%.6f\r\n", meta->lon, meta->lat);
        printf("  Alt:  %.1f m  (acc=%.1f  vacc=%.1f)\r\n",
               meta->alt, meta->acc, meta->vacc);
        printf("  Time: %lu\r\n", (unsigned long)meta->time);
        printf("  Info: %.60s%s\r\n", meta->info1,
               strlen(meta->info1) > 60 ? "..." : "");
        printf("  EOF:  %u\r\n", meta->eof_mark);
    }
    return 0;
}

static int cli_cmd_ambit_blink(int argc, char **argv)
{
    if (argc != 4) {
        printf("Usage: ambit_blink <channel 0-3> <ambit_id 0-3> <intensity 5-253>\r\n");
        return 1;
    }
    int ch = atoi(argv[1]);
    int id = atoi(argv[2]);
    int intensity = atoi(argv[3]);
    if (ch < 0 || ch >= UART_SENSOR_NUM_CHANNELS) {
        printf("Channel must be 0-%d\r\n", UART_SENSOR_NUM_CHANNELS - 1);
        return 1;
    }
    cmd_result_t res = cmd_ambit_blink((uint8_t)ch, (uint8_t)id, (uint8_t)intensity);
    printf("%s\r\n", res.message);
    return (res.status == ESP_OK) ? 0 : 1;
}

static int cli_cmd_wifi_reset(int argc, char **argv)
{
    (void)argc; (void)argv;
    printf("Clearing Wi-Fi credentials and provisioning state...\r\n");
    wifi_manager_clear_provisioning();  /* does not return — calls esp_restart() */
    return 0;
}

/* wifi_join <ssid> <password> — switch to a different AP at runtime (bench /
 * field-service use). esp_wifi persists the config, so it survives reboots. */
static int cli_cmd_wifi_join(int argc, char **argv)
{
    if (argc != 3) {
        printf("Usage: wifi_join <ssid> <password>\r\n");
        return 1;
    }
    esp_err_t err = wifi_manager_connect(argv[1], argv[2]);
    printf("wifi_join \"%s\": %s\r\n", argv[1], wifi_manager_err_to_name(err));
    if (err == WIFI_MANAGER_ERR_AUTH_REJECTED) {
        /* The credentials are saved and still being retried in the background;
         * a transient rejection (AP holding a stale association) heals on its
         * own, a wrong password needs another wifi_join. */
        printf("  AP rejected the credentials (auth/handshake failure) — likely a wrong "
               "password; still retrying on backoff, re-run wifi_join to correct it\r\n");
    } else if (err == WIFI_MANAGER_ERR_DRIVER_UNRESOLVED) {
        printf("  the Wi-Fi driver never reported an earlier attempt's outcome - not "
               "retrying; reboot to recover\r\n");
    } else if (err == WIFI_MANAGER_ERR_NOT_RETRYING) {
        printf("  attempt failed and no retry could be scheduled - re-run wifi_join "
               "(or reboot)\r\n");
    }
    return (err == ESP_OK) ? 0 : 1;
}

/* PWM <duty 0-100> [freq_hz=10000] [enable 0|1=1]
 *   Drives a PWM on GPIO4 via LEDC. duty accepts floats (e.g. 37.5). freq
 *   defaults to 10000 Hz. enable defaults to 1; pass 0 to stop output. */
static int cli_cmd_pwm(int argc, char **argv)
{
    if (argc < 2) {
        printf("Usage: PWM <duty 0-100> [freq_hz=10000] [enable 0|1=1]\r\n");
        return 1;
    }

    float duty = strtof(argv[1], NULL);
    if (duty < 0.0f || duty > 100.0f) {
        printf("duty must be 0..100\r\n");
        return 1;
    }

    uint32_t freq = 10000;
    if (argc >= 3) {
        long f = strtol(argv[2], NULL, 10);
        if (f <= 0) {
            printf("freq must be > 0\r\n");
            return 1;
        }
        freq = (uint32_t)f;
    }

    bool enable = (argc >= 4) ? (atoi(argv[3]) != 0) : true;

    cmd_result_t res = cmd_pwm(duty, freq, enable);
    printf("%s\r\n", res.message);
    return (res.status == ESP_OK) ? 0 : 1;
}

/* inflight                → print the MQTT publish window + oldest slot
 * inflight stall          → inject a fake stale slot + kick the sync runner; the
 *                           reaper should clear it within one drain cycle. This
 *                           validates the lost-PUBACK wedge fix without having to
 *                           engineer a real dropped ack. */
static int cli_cmd_inflight(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "stall") == 0) {
        device_commands_inject_stale_inflight();
        sync_runner_notify();   /* wake a drain so the reaper runs now */
        printf("injected stale in-flight slot; kicked sync runner.\r\n"
               "watch for 'reaped stale in-flight publish', then run 'inflight' "
               "again — it should read idle.\r\n");
        return 0;
    }
    if (argc >= 2) {
        printf("Usage: inflight [stall]\r\n");
        return 1;
    }

    int     msg_id = -1;
    int64_t measure_id = -1, age_ms = 0;
    size_t slots = 0, bytes = 0;
    device_commands_inflight_status(&msg_id, &measure_id, &age_ms);
    device_commands_window_status(&slots, &bytes);
    if (slots == 0) {
        printf("in-flight: idle (window 0/%u slots, 0/%u bytes)\r\n",
               (unsigned)PUBLISH_WINDOW_SLOTS, (unsigned)PUBLISH_WINDOW_BYTES);
    } else {
        printf("in-flight: window %u/%u slots, %u/%u bytes; oldest msg_id=%d measure_id=%lld age=%lld ms\r\n",
               (unsigned)slots, (unsigned)PUBLISH_WINDOW_SLOTS,
               (unsigned)bytes, (unsigned)PUBLISH_WINDOW_BYTES,
               msg_id, (long long)measure_id, (long long)age_ms);
    }
    return 0;
}

/* netwd        → print the connectivity/liveness watchdog inputs + verdict
 * netwd test   → force an immediate zero-timeout evaluation; if publishing is
 *                allowed with pending work, the device REBOOTS now (validates the
 *                watchdog without waiting for the real 1 h timeout). */
static int cli_cmd_netwd(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "test") == 0) {
        printf("connectivity watchdog: forcing a zero-timeout evaluation.\r\n"
               "if publishing is allowed with pending work, the device REBOOTS now.\r\n");
        sync_runner_watchdog_test();
        return 0;
    }
    if (argc >= 2) {
        printf("Usage: netwd [test]\r\n");
        return 1;
    }

    bool    allowed = false, clock_ok = false;
    int64_t pending = 0, since = 0, timeout = 0;
    bool would = sync_runner_watchdog_status(&allowed, &clock_ok, &pending, &since, &timeout);
    printf("connectivity watchdog:\r\n");
    printf(" - power gate open (watchdog ignores the measurement window): %s\r\n",
           allowed ? "yes" : "no");
    printf(" - clock valid: %s\r\n", clock_ok ? "yes" : "no");
    printf(" - pending events: %lld\r\n", (long long)pending);
    printf(" - since last PUBACK: %lld ms (reboot timeout %lld ms)\r\n",
           (long long)since, (long long)timeout);
    printf(" - would reboot now: %s\r\n", would ? "YES" : "no");
    return 0;
}

/* evlog              → print the event-log cursor + pending backlog
 * evlog rewind       → rewind the cursor to the OLDEST file the queue can still
 *                      read (flash or a spooled SD copy) and kick a drain
 * evlog rewind <seq> → rewind to ev-<seq>.log so that record and all newer ones
 *                      revert to PENDING and re-publish. There is no per-record
 *                      state in the .log files — a record is PENDING iff it sits
 *                      at/after the NVS read cursor — so this is how you force
 *                      re-delivery without editing the SD files. At-least-once:
 *                      already-delivered records are re-sent and deduped
 *                      downstream on measure_id. */
static int cli_cmd_evlog(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "rewind") == 0) {
        uint32_t seq = 0;                       /* 0 = oldest file present (everything) */
        if (argc >= 3) {
            char *end = NULL;
            unsigned long v = strtoul(argv[2], &end, 10);
            if (end == argv[2] || *end != '\0' || v == 0 || v > 0xFFFFFFFFUL) {
                printf("Usage: evlog rewind [<seq>]   (seq = the ev-<seq>.log file number, >= 1)\r\n");
                return 1;
            }
            seq = (uint32_t)v;
        }
        device_commands_abort_inflight();        /* free the MQTT slot so the drain re-publishes now */
        uint32_t new_seq = 0;
        int64_t  pending = 0;
        esp_err_t err = event_log_rewind(seq, &new_seq, &pending);
        if (err != ESP_OK) {
            printf("evlog rewind failed: %s\r\n", esp_err_to_name(err));
            return 1;
        }
        sync_runner_notify();                    /* wake a drain immediately */
        printf("cursor rewound to ev-%06u.log — %lld record(s) pending; draining now.\r\n",
               (unsigned)new_seq, (long long)pending);
        return 0;
    }
    if (argc >= 2) {
        printf("Usage: evlog [rewind [<seq>]]\r\n");
        return 1;
    }

    uint32_t rd_seq = 0, rd_off = 0, tail_seq = 0;
    event_log_cursor_info(&rd_seq, &rd_off, &tail_seq);
    evlog_health_t h;
    if (event_log_health(&h) != ESP_OK) {
        printf("evlog: health unavailable (store not initialised or lock busy)\r\n");
        return 1;
    }
    /* Both surfaces render through the production helpers (evq_render.c /
     * payload_v3.c) the host tests exercise — never a hand-rolled subset here.
     * The renderer refuses rather than truncates; say so instead of printing a
     * clipped status. */
    static char text[1536];                     /* worst case (every counter INT64_MIN) ≈ 1.1 KiB */
    if (evq_render_health_text(&h, text, sizeof text) < 0) {
        printf("evlog: status rendering exceeded %u B — refusing to print a truncated status\r\n",
               (unsigned)sizeof text);
        return 1;
    }
    printf("%s", text);
    printf("  cursor_off=%u\r\n", (unsigned)rd_off);
    /* Retained SD-fault / refusal attribution (RTC + NVS, never the SD):
     * exact=false means a power-on broke continuity and the counts are a floor. */
    /* Transient heap, not a static: a worst-case render is ~1.6 KiB and the
     * command is rare (no resident DRAM cost). */
    char *diag = malloc(2048);
    sd_diag_block_t db;
    sd_diag_get(&db);
    if (diag != NULL && sd_diag_render_json(&db, diag, 2048) >= 0) printf("  sd_diag=%s\r\n", diag);
    else printf("  sd_diag=unavailable\r\n");
    free(diag);
    return 0;
}

static int cli_cmd_reboot(int argc, char **argv)
{
    (void)argc; (void)argv;
    printf("Rebooting...\r\n");
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(100)); /* let the message flush before reset */
    esp_restart();
    return 0; /* not reached */
}

/* sync [sun | loc <lat> <lon> [tz] | interval <s> [phase] | clock <hh> <mm> |
 *       weekly <d,d,…> <hh> <mm> | sunrise|sunset [offset_s]]
 * Computes scheduling triggers against the RTC (see components/time_sync). */
static int cli_cmd_sync(int argc, char **argv)
{
    time_t now_t = 0;
    cmd_read_rtc(&now_t);                        /* UTC — RTC holds UTC by design */
    /* Localize like the schedule runner does, so `sync` previews match what jobs
     * actually fire on (DST-correct via the applied timezone). */
    const int64_t now = timezone_localize((int64_t)now_t);

    const char *sub = (argc >= 2) ? argv[1] : "sun";

    if (strcmp(sub, "sun") == 0) {
        int y, mo, d, h, mi, s, wd;
        time_sync_localtime(now, &y, &mo, &d, &h, &mi, &s, &wd);
        double lat, lon; int tz;
        time_sync_get_location(&lat, &lon, &tz);
        char srs[8] = "--:--", sss[8] = "--:--";
        int64_t u; int hh, mm;
        if (time_sync_sun_on_date(now, TIME_SYNC_SUNRISE, &u) == ESP_OK) {
            time_sync_localtime(u, NULL, NULL, NULL, &hh, &mm, NULL, NULL);
            snprintf(srs, sizeof(srs), "%02d:%02d", hh, mm);
        }
        if (time_sync_sun_on_date(now, TIME_SYNC_SUNSET, &u) == ESP_OK) {
            time_sync_localtime(u, NULL, NULL, NULL, &hh, &mm, NULL, NULL);
            snprintf(sss, sizeof(sss), "%02d:%02d", hh, mm);
        }
        printf("local now: %04d-%02d-%02d %02d:%02d:%02d (wday %d)\r\n", y, mo, d, h, mi, s, wd);
        printf("loc: lat=%.4f lon=%.4f tz=%+d\r\n", lat, lon, tz);
        printf("sunrise %s  sunset %s  (local time)\r\n", srs, sss);
        return 0;
    }

    if (strcmp(sub, "loc") == 0) {
        if (argc >= 4) {
            char *lat_end = NULL, *lon_end = NULL;
            double lat = strtod(argv[2], &lat_end);
            double lon = strtod(argv[3], &lon_end);
            if (lat_end == argv[2] || *lat_end != '\0' ||
                lon_end == argv[3] || *lon_end != '\0' ||
                !isfinite(lat) || !isfinite(lon) ||
                lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) {
                printf("Usage: sync loc <lat -90..90> <lon -180..180> [tz]\r\n");
                return 1;
            }
            esp_err_t err = device_config_set_location(lat, lon, NULL);
            if (err != ESP_OK) {
                printf("location persist failed: %s\r\n", esp_err_to_name(err));
                return 1;
            }
            if (argc >= 5) {
                int tz = atoi(argv[4]);
                printf("timezone offset is runtime-only; use `cfg set timezone <IANA-name>` "
                       "to persist it\r\n");
                time_sync_set_location(lat, lon, tz);
            } else {
                time_sync_set_position(lat, lon);
            }
        }
        double lat, lon; int tz;
        char deployment[64] = "";
        time_sync_get_location(&lat, &lon, &tz);
        (void)device_config_get_deployment(deployment, sizeof(deployment));
        printf("loc: lat=%.4f lon=%.4f tz=%+d deployment=%s\r\n",
               lat, lon, tz, deployment[0] ? deployment : "-");
        return 0;
    }

    int64_t secs = -1;
    if (strcmp(sub, "interval") == 0 && argc >= 3) {
        secs = time_sync_until_interval(now, atoll(argv[2]), (argc >= 4) ? atoll(argv[3]) : 0);
    } else if (strcmp(sub, "clock") == 0 && argc >= 4) {
        secs = time_sync_until_clock(now, atoi(argv[2]), atoi(argv[3]), 0);
    } else if (strcmp(sub, "weekly") == 0 && argc >= 5) {
        uint8_t mask = 0;
        char buf[64], *save = NULL;
        strncpy(buf, argv[2], sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';
        for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            int b = time_sync_day_bit(tok);
            if (b >= 0) mask |= (uint8_t)(1u << b);
        }
        secs = time_sync_until_weekly(now, mask, atoi(argv[3]), atoi(argv[4]));
    } else if (strcmp(sub, "sunrise") == 0 || strcmp(sub, "sunset") == 0) {
        int ev = (strcmp(sub, "sunset") == 0) ? TIME_SYNC_SUNSET : TIME_SYNC_SUNRISE;
        secs = time_sync_until_sun(now, ev, (argc >= 3) ? atoll(argv[2]) : 0);
    } else {
        printf("Usage: sync [sun | loc <lat> <lon> [tz] | interval <s> [phase] | "
               "clock <hh> <mm> | weekly <d,d> <hh> <mm> | sunrise|sunset [offset_s]]\r\n");
        return 1;
    }

    if (secs < 0) {
        printf("no trigger (bad args, or polar day/night)\r\n");
        return 1;
    }
    int y, mo, d, h, mi, s, wd;
    time_sync_localtime(now + secs, &y, &mo, &d, &h, &mi, &s, &wd);
    printf("next in %llds  -> %04d-%02d-%02d %02d:%02d:%02d\r\n",
           (long long)secs, y, mo, d, h, mi, s);
    return 0;
}

#ifdef CONFIG_HEAP_TRACING_STANDALONE
/* Diagnostic: standalone heap-leak tracing. `heaptrace start` → run a few minutes
 * while the leak accumulates → `heaptrace dump` prints every allocation made since
 * start that is still un-freed, with the allocating call stack. addr2line the
 * call-stack PCs against firmware.elf to find the leaking function. The ring is
 * static .bss so it doesn't compete with the heap under test. */
#define CLI_HEAP_TRACE_RECORDS 300
static heap_trace_record_t s_heap_trace_buf[CLI_HEAP_TRACE_RECORDS];
static bool s_heap_trace_inited = false;

static int cli_cmd_heaptrace(int argc, char **argv)
{
    if (argc < 2) {
        printf("Usage: heaptrace <start|stop|dump>\r\n");
        return 1;
    }
    if (!s_heap_trace_inited) {
        esp_err_t e = heap_trace_init_standalone(s_heap_trace_buf, CLI_HEAP_TRACE_RECORDS);
        if (e != ESP_OK) {
            printf("heaptrace: init failed: %s\r\n", esp_err_to_name(e));
            return 1;
        }
        s_heap_trace_inited = true;
    }
    if (strcmp(argv[1], "start") == 0) {
        esp_err_t e = heap_trace_start(HEAP_TRACE_LEAKS);
        printf("heaptrace start: %s (ring=%d records). Let the leak run, then 'heaptrace dump'.\r\n",
               esp_err_to_name(e), CLI_HEAP_TRACE_RECORDS);
    } else if (strcmp(argv[1], "stop") == 0) {
        printf("heaptrace stop: %s\r\n", esp_err_to_name(heap_trace_stop()));
    } else if (strcmp(argv[1], "dump") == 0) {
        heap_trace_dump();   /* prints un-freed allocations + call stacks to console */
    } else {
        printf("Usage: heaptrace <start|stop|dump>\r\n");
        return 1;
    }
    return 0;
}
#endif /* CONFIG_HEAP_TRACING_STANDALONE */

/* ── OTA dual-slot / rollback validation (OTA Stage 1 HW test) ────────────
 * Temporary bench tooling to prove the dual-OTA partition table + rollback
 * end-to-end with no server: clone the running image into the other slot,
 * switch boot, and exercise the PENDING_VERIFY → commit/rollback transitions.
 * Reusable as Stage-3 confidence; remove or keep as a diagnostic. */

static const char *cli_ota_state_str(esp_ota_img_states_t st)
{
    switch (st) {
        case ESP_OTA_IMG_NEW:            return "NEW";
        case ESP_OTA_IMG_PENDING_VERIFY: return "PENDING_VERIFY";
        case ESP_OTA_IMG_VALID:          return "VALID";
        case ESP_OTA_IMG_INVALID:        return "INVALID";
        case ESP_OTA_IMG_ABORTED:        return "ABORTED";
        default:                         return "UNDEFINED";
    }
}

static int cli_cmd_ota_status(int argc, char **argv)
{
    (void)argc; (void)argv;
    const esp_partition_t *run  = esp_ota_get_running_partition();
    const esp_partition_t *boot = esp_ota_get_boot_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
    if (run) esp_ota_get_state_partition(run, &st);

    printf("running: %-7s @ 0x%06lx (%lu KB)  state=%s\r\n",
           run ? run->label : "?", run ? (unsigned long)run->address : 0UL,
           run ? (unsigned long)(run->size / 1024) : 0UL, cli_ota_state_str(st));
    if (boot) printf("boot:    %-7s @ 0x%06lx\r\n", boot->label, (unsigned long)boot->address);
    if (next) printf("next:    %-7s @ 0x%06lx  (ota_selftest clone target)\r\n",
                     next->label, (unsigned long)next->address);
    ota_policy_print(stdout);
    return 0;
}

static int cli_cmd_ota_selftest(int argc, char **argv)
{
    (void)argc; (void)argv;
    const esp_partition_t *run  = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    if (run == NULL || next == NULL || run == next) {
        printf("ota_selftest: need two OTA slots (run=%s next=%s) — single-OTA layout?\r\n",
               run ? run->label : "?", next ? next->label : "?");
        return 1;
    }
    printf("cloning %s (0x%06lx) -> %s (0x%06lx), %lu KB ...\r\n",
           run->label, (unsigned long)run->address, next->label,
           (unsigned long)next->address, (unsigned long)(run->size / 1024));

    esp_ota_handle_t h = 0;
    esp_err_t err = esp_ota_begin(next, run->size, &h);
    if (err != ESP_OK) { printf("ota_begin: %s\r\n", esp_err_to_name(err)); return 1; }

    const size_t CHUNK = 4096;
    uint8_t *buf = malloc(CHUNK);
    if (buf == NULL) { esp_ota_abort(h); printf("oom\r\n"); return 1; }
    size_t off = 0;
    while (off < run->size) {
        size_t n = (run->size - off < CHUNK) ? (run->size - off) : CHUNK;
        err = esp_partition_read(run, off, buf, n);
        if (err != ESP_OK) break;
        err = esp_ota_write(h, buf, n);
        if (err != ESP_OK) break;
        off += n;
    }
    free(buf);
    if (err != ESP_OK) {
        esp_ota_abort(h);
        printf("clone failed @ %u B: %s\r\n", (unsigned)off, esp_err_to_name(err));
        return 1;
    }
    if ((err = esp_ota_end(h)) != ESP_OK) {
        printf("ota_end (image validate): %s\r\n", esp_err_to_name(err));
        return 1;
    }
    char policy_reason[64];
    if ((err = ota_image_admit(next, run->size, policy_reason, sizeof policy_reason)) != ESP_OK) {
        bool saved = ota_refusal_save("ota_selftest", "clone", policy_reason);
        printf("OTA policy: %s%s\r\n", saved ? "" : "refusal_persist_failed: ", policy_reason);
        return 1;
    }
    if ((err = esp_ota_set_boot_partition(next)) != ESP_OK) {
        printf("set_boot: %s\r\n", esp_err_to_name(err));
        return 1;
    }
    printf("OK: %s set as boot. `reboot` -> boots it in PENDING_VERIFY.\r\n", next->label);
    printf("  commit: `ota_mark_valid` (then it stays).\r\n");
    printf("  rollback: `reboot` again WITHOUT mark_valid -> reverts to %s.\r\n", run->label);
    return 0;
}

static int cli_cmd_ota_mark_valid(int argc, char **argv)
{
    (void)argc; (void)argv;
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    printf("mark_app_valid_cancel_rollback: %s\r\n", esp_err_to_name(err));
    return (err == ESP_OK) ? 0 : 1;
}

/* Stream a new AMBIT (C3) firmware image over UART. Non-blocking: queues the
 * request and the ambit_ota worker downloads to SD, suspends measurement+MQTT, streams,
 * and the sensor reboots into the new slot. Watch the log for progress. Use
 * `ambit_info <ch> 2` before/after to read the version. */
static int cli_cmd_ambit_ota(int argc, char **argv)
{
    if (argc != 3) {
        printf("Usage: ambit_ota <channel 0-3 | all> <firmware-url>\r\n");
        printf("  'all' = every present channel (sequential). URL must be a direct .bin\r\n");
        printf("  (raw.githubusercontent.com/...), not a /blob//tree/ page. Suspends measurement+MQTT.\r\n");
        return 1;
    }
    uint8_t ch;
    if (strcmp(argv[1], "all") == 0) {
        ch = AMBIT_OTA_CH_ALL;
    } else {
        int c = atoi(argv[1]);
        if (c < 0 || c >= UART_SENSOR_NUM_CHANNELS) {
            printf("Channel 0-%d or 'all'\r\n", UART_SENSOR_NUM_CHANNELS - 1);
            return 1;
        }
        ch = (uint8_t)c;
    }
    esp_err_t err = ambit_ota_request(ch, argv[2], NULL /* CLI: no dedupe id */,
                                      false /* local request: no fleet spread */);
    if (err != ESP_OK) {
        printf("ambit_ota: could not queue (%s)\r\n", esp_err_to_name(err));
        return 1;
    }
    printf("AMBIT OTA queued (%s) — watch the log; the sensor reboots on success.\r\n",
           (ch == AMBIT_OTA_CH_ALL) ? "all" : argv[1]);
    return 0;
}

/* Phase-1 bench test for the host-driven AMBIT flasher: drive an AMBIT into the
 * ESP32-C3 ROM serial download mode (`enter`) or reset it back to its app
 * (`run`) using the ambyte reset/boot lines. After `enter` the chip STAYS in
 * download mode — verify with esptool on the FFC tap:
 *   esptool --chip esp32c3 --port <COM> --before no_reset --after no_reset chip_id
 * Stop the schedule first (`schedule stop`) so the shared UART bus is free. */
static int cli_cmd_ambit_dl(int argc, char **argv)
{
    if (argc != 3 ||
        (strcmp(argv[2], "enter") != 0 && strcmp(argv[2], "run") != 0)) {
        printf("Usage: ambit_dl <0-3> <enter|run>\r\n");
        return 1;
    }
    int ch = atoi(argv[1]);
    if (ch < 0 || ch >= UART_SENSOR_NUM_CHANNELS) {
        printf("Channel must be 0-%d\r\n", UART_SENSOR_NUM_CHANNELS - 1);
        return 1;
    }
    esp_err_t err = uart_sensors_flash_session_begin((uint8_t)ch, 2000);
    if (err != ESP_OK) {
        printf("bus busy (%s) — try `schedule stop` first\r\n", esp_err_to_name(err));
        return 1;
    }
    if (strcmp(argv[2], "enter") == 0) {
        err = uart_sensors_enter_download((uint8_t)ch);
        printf("ch%d enter_download: %s — chip should be in ROM download mode; "
               "connect esptool on the FFC tap\r\n", ch, esp_err_to_name(err));
    } else {
        err = uart_sensors_run_app((uint8_t)ch);
        printf("ch%d run_app: %s — chip reset into its application\r\n",
               ch, esp_err_to_name(err));
    }
    uart_sensors_flash_session_end((uint8_t)ch);
    return (err == ESP_OK) ? 0 : 1;
}

/* Strict "<0-3>" channel parse: no trailing junk ("0all"), no bare words —
 * atoi("ALL") would silently become channel 0 and, for ambit_flash, start an
 * unintended ROM flash of channel 0. */
static bool cli_parse_channel(const char *s, int *ch)
{
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (end == s || *end != '\0' || v < 0 || v >= UART_SENSOR_NUM_CHANNELS) {
        return false;
    }
    *ch = (int)v;
    return true;
}

/* Host-driven ROM flasher probe: force the AMBIT on <ch> into ESP32-C3 ROM
 * download mode over the FFC, connect via esp-serial-flasher, read chip + MAC,
 * then reset it back to its app. No PC/tap needed — the ambyte is the flasher.
 * Stop the schedule first (`schedule stop`) so the shared UART bus is free. NOTE: the reset
 * strap is shared, so a probe hard-resets ALL FOUR AMBITs. */
static int cli_cmd_ambit_probe(int argc, char **argv)
{
    if (argc != 2) {
        printf("Usage: ambit_probe <0-3|all>   (stop schedule first: `schedule stop`)\r\n");
        return 1;
    }
    int from, to;
    if (strcmp(argv[1], "all") == 0) {
        from = 0;
        to   = UART_SENSOR_NUM_CHANNELS;
    } else {
        if (!cli_parse_channel(argv[1], &from)) {
            printf("Channel must be 0-%d or 'all'\r\n", UART_SENSOR_NUM_CHANNELS - 1);
            return 1;
        }
        to = from + 1;
    }
    sensor_inventory_veto_begin();
    int failures = 0;
    for (int ch = from; ch < to; ch++) {
        ambit_flash_probe_result_t r;
        esp_err_t err = ambit_flash_probe((uint8_t)ch, &r);
        if (err == ESP_OK && r.connected) {
            printf("ch%d: AMBIT ROM OK — chip=%d MAC=%02x:%02x:%02x:%02x:%02x:%02x\r\n",
                   ch, r.chip, r.mac[0], r.mac[1], r.mac[2], r.mac[3], r.mac[4], r.mac[5]);
        } else {
            printf("ch%d: no ROM response (%s) — check wiring / that schedule is stopped\r\n",
                   ch, esp_err_to_name(err));
            failures++;
        }
    }
    sensor_inventory_veto_end();
    return (failures == 0) ? 0 : 1;
}

/* Full ROM flash of an AMBIT from an SD firmware folder (bootloader/partitions/
 * boot_app0/app.bin). Works on bare / bricked / any-firmware units. Preserves NVS
 * calibration (0x9000 untouched). Stop the schedule first (`schedule stop`); confirm afterward
 * with `ambit_versions`. */
static int cli_cmd_ambit_flash(int argc, char **argv)
{
    if (argc < 3 || argc > 4) {
        printf("Usage: ambit_flash <0-3|all> <version|/sdcard/dir> [baud=460800]\r\n");
        printf("  version X  => /sdcard/ambit_fw/X/{bootloader,partitions,boot_app0,app}.bin\r\n");
        printf("  all        => queue a background sweep of every ROM-answering channel\r\n");
        printf("                (version form only; watch the log, confirm with ambit_versions)\r\n");
        printf("  ambit_flash all <version> https://.../manifest.json\r\n");
        printf("                => download + SHA-256-verify that release into /sdcard/ambit_fw/<version>\r\n");
        printf("                   first, then sweep (same path as the MQTT manifest_url)\r\n");
        printf("  Writes the 4 code regions over the C3 ROM; preserves NVS. Stop schedule first.\r\n");
        return 1;
    }
    if (strcmp(argv[1], "all") == 0) {
        if (argv[2][0] == '/') {
            printf("'all' takes a version (e.g. 1.0.0), not a directory\r\n");
            return 1;
        }
        const char *manifest_url = (argc == 4 && strncmp(argv[3], "https://", 8) == 0) ? argv[3] : NULL;
        if (argc == 4 && manifest_url == NULL) {
            /* Don't silently drop it — the single-channel form honours baud. */
            printf("'all' does not take a baud (the sweep uses the 460800 default);\r\n"
                   "  use the single-channel form to override the link speed.\r\n");
            return 1;
        }
        /* Run on the ambit_ota worker (same path as the MQTT trigger): quiesces
         * measurement + MQTT itself and sweeps every channel whose ROM answers — a 4-
         * channel sweep can take minutes, too long to block the console. NULL id:
         * operator-initiated, never deduped. */
        esp_err_t err = ambit_ota_request_flash(AMBIT_OTA_CH_ALL, argv[2], NULL, manifest_url);
        if (err != ESP_OK) {
            printf("queue failed: %s%s\r\n", esp_err_to_name(err),
                   (err == ESP_ERR_INVALID_ARG) ? " (version must be <major>.<minor>.<batch>)" :
                   (err == ESP_ERR_NO_MEM)      ? " (an AMBIT op is already running)" : "");
            return 1;
        }
        if (manifest_url != NULL) printf("queued: fetch %s first\r\n", manifest_url);
        printf("queued: flash all ROM-answering channels from /sdcard/ambit_fw/%s\r\n"
               "  (~10-60 s per channel; measurement+MQTT pause during the sweep)\r\n"
               "  watch the log; confirm afterward with `ambit_versions`.\r\n", argv[2]);
        return 0;
    }
    int ch;
    if (!cli_parse_channel(argv[1], &ch)) {
        printf("Channel must be 0-%d or 'all'\r\n", UART_SENSOR_NUM_CHANNELS - 1);
        return 1;
    }
    char dir[160];
    if (argv[2][0] == '/') {
        snprintf(dir, sizeof dir, "%s", argv[2]);
    } else {
        snprintf(dir, sizeof dir, "/sdcard/ambit_fw/%s", argv[2]);
    }
    uint32_t baud = (argc == 4) ? (uint32_t)strtoul(argv[3], NULL, 10) : 0;

    printf("Flashing AMBIT ch%d from %s (this takes ~10-60 s)...\r\n", ch, dir);
    ambit_flash_image_result_t r;
    esp_err_t e = ambit_flash_image((uint8_t)ch, dir, baud, &r);
    if (e == ESP_OK) {
        printf("ch%d: FLASH OK — %d regions, %u bytes; AMBIT reset into new app.\r\n"
               "  Confirm with `ambit_versions`.\r\n",
               ch, r.regions_written, (unsigned)r.total_bytes);
    } else {
        printf("ch%d: FLASH FAILED (%s) after %d region(s) — see log\r\n",
               ch, esp_err_to_name(e), r.regions_written);
    }
    return (e == ESP_OK) ? 0 : 1;
}

/* Detect + report AMBIT firmware drift vs the SD target image (no flashing). Finds
 * the highest /sdcard/ambit_fw/<major.minor.batch>/ with the 4 region files and
 * compares each present AMBIT's running version to it. Read-only; safe while measuring. */
static int cli_cmd_ambit_check(int argc, char **argv)
{
    (void)argv;
    if (argc != 1) {
        printf("Usage: ambit_check\r\n");
        return 1;
    }
    int m = ambit_flash_check();
    if (m < 0) {
        printf("No SD target image — put the build in "
               "/sdcard/ambit_fw/<major.minor.batch>/ (4 region files).\r\n");
    } else if (m == 0) {
        printf("All present AMBITs match the SD target.\r\n");
    } else {
        printf("%d channel(s) differ from the SD target — see the log for the "
               "ambit_flash command(s) to run.\r\n", m);
    }
    return 0;
}

/* Operator control of the declarative schedule runner. `status` shows source,
 * SHA and per-job counters; install and serial staging both feed the same
 * compile/checksum/atomic-swap tail in script_update. */
static int cli_cmd_schedule(int argc, char **argv)
{
    if (argc < 2) {
        printf("Usage: schedule <status|run <job>|start|stop|reload|actions|validate|"
               "release|install|begin|put|commit|abort>\r\n");
        return 1;
    }
    if (strcmp(argv[1], "status") == 0) {
        sched_source_t src;
        sched_runner_source(&src);
        static const char *const k_kind[] = {
            "NONE", "INSTALLED", "EMBEDDED_DEFAULT", "EMBEDDED_FALLBACK",
        };
        printf("schedule: %s  source=%s\r\n",
               sched_runner_is_running() ? "RUNNING" : "stopped",
               k_kind[src.kind & 3]);
        if (src.sha256[0]) printf("  sha256=%s\r\n", src.sha256);
        if (src.reason[0]) printf("  fallback reason: %s\r\n", src.reason);
        const int n = sched_runner_job_count();
        if (n == 0) {
            printf("  no program loaded yet\r\n");
            return 0;
        }
        sched_header_t hdr;
        if (sched_runner_header(&hdr) == ESP_OK) {
            printf("  id=%s version=%s workbook=%s name=%s\r\n",
                   hdr.id, hdr.version, hdr.workbook, hdr.name);
        }
        printf("  %-16s %-20s %6s %5s %5s %6s %8s\r\n",
               "job", "next due (UTC)", "runs", "fail", "skip", "streak", "last ms");
        for (int i = 0; i < n; i++) {
            sched_job_status_t js;
            if (sched_runner_job_status(i, &js) != ESP_OK) continue;
            char due[24] = "-";
            if (js.boot_pending) {
                snprintf(due, sizeof due, "now (boot)");
            } else if (js.next_due_utc >= 0) {
                time_t t = (time_t)js.next_due_utc;
                struct tm tm_utc;
                gmtime_r(&t, &tm_utc);
                strftime(due, sizeof due, "%Y-%m-%d %H:%M:%S", &tm_utc);
            }
            char skipped[16];
            snprintf(skipped, sizeof skipped,
                     js.stats.skipped_saturated ? ">=%lu" : "%lu",
                     (unsigned long)js.stats.skipped);
            printf("  %-16s %-20s %6lu %5lu %5s %6lu %8lu\r\n",
                   js.name, due,
                   (unsigned long)js.stats.runs, (unsigned long)js.stats.failures,
                   skipped, (unsigned long)js.stats.fail_streak,
                   (unsigned long)js.stats.last_duration_ms);
        }
        return 0;
    }
    if (strcmp(argv[1], "run") == 0) {
        if (argc != 3) {
            printf("Usage: schedule run <job>\r\n");
            return 1;
        }
        esp_err_t err = sched_runner_dispatch(argv[2]);
        if (err == ESP_ERR_NOT_FOUND)     printf("unknown job '%s'\r\n", argv[2]);
        else if (err == ESP_ERR_NO_MEM)   printf("dispatch queue full\r\n");
        else if (err == ESP_ERR_INVALID_STATE) printf("schedule runner not running\r\n");
        else                              printf("dispatched %s\r\n", argv[2]);
        return err == ESP_OK ? 0 : 1;
    }
    if (strcmp(argv[1], "start") == 0) {
        esp_err_t err = sched_runner_start();
        if (err == ESP_ERR_INVALID_STATE) printf("already running\r\n");
        else if (err != ESP_OK)           printf("start failed: %s\r\n", esp_err_to_name(err));
        else                              printf("started (loads /littlefs/schedule.yaml or the embedded default)\r\n");
        return (err == ESP_OK || err == ESP_ERR_INVALID_STATE) ? 0 : 1;
    }
    if (strcmp(argv[1], "stop") == 0) {
        esp_err_t err = sched_runner_stop(10000); /* includes AMBIT reset/boot */
        if (err == ESP_ERR_TIMEOUT) {
            printf("stop still in progress (UART or AMBIT cleanup) — it will exit when cleanup completes\r\n");
        } else {
            printf("%s\r\n", sched_runner_is_running() ? "stop signaled" : "stopped");
        }
        return 0;
    }
    if (strcmp(argv[1], "reload") == 0) {
        esp_err_t err = sched_runner_stop(10000); /* includes AMBIT reset/boot */
        if (err == ESP_ERR_TIMEOUT) {
            printf("stop timed out (UART or AMBIT cleanup) — retry when cleanup completes\r\n");
            return 1;
        }
        err = sched_runner_start();
        if (err != ESP_OK) {
            printf("reload: start failed: %s\r\n", esp_err_to_name(err));
            return 1;
        }
        printf("reloaded\r\n");
        return 0;
    }
    if (strcmp(argv[1], "actions") == 0) {
        /* Two-pass sizing: the dump reports the would-be length. */
        size_t need = sched_actions_dump_json(NULL, 0);
        char *json = malloc(need + 1);
        if (json == NULL) {
            printf("out of memory (%u B)\r\n", (unsigned)(need + 1));
            return 1;
        }
        sched_actions_dump_json(json, need + 1);
        printf("%s\r\n", json);
        free(json);
        return 0;
    }
    if (strcmp(argv[1], "validate") == 0) {
        /* Compile-check the staged file exactly as a reload would see it;
         * the running program is untouched. */
        char err[160];
        esp_err_t r = sched_runner_validate_file(SCRIPT_UPDATE_STAGING_PATH,
                                                 err, sizeof err);
        if (r == ESP_OK) {
            printf("schedule.yaml.new: valid\r\n");
            return 0;
        }
        printf("schedule.yaml.new: %s\r\n", err);
        return 1;
    }
    if (strcmp(argv[1], "release") == 0) {
        script_identity_t identity;
        esp_err_t err = script_update_get_identity(&identity);
        if (err != ESP_OK) {
            printf("schedule release unavailable: %s\r\n", esp_err_to_name(err));
            return 1;
        }
        printf("schedule release: sha256=%s version=%s built_against_fw=%s "
               "installed_on_fw=%s verified=%s running=%s\r\n",
               identity.sha256,
               identity.version[0] ? identity.version : "-",
               identity.built_against_fw[0] ? identity.built_against_fw : "-",
               identity.installed_on_fw[0] ? identity.installed_on_fw : "-",
               identity.release_metadata_verified ? "true" : "false",
               sched_runner_is_running() ? "true" : "false");
        return 0;
    }
    if (strcmp(argv[1], "install") == 0) {
        if (argc != 7) {
            printf("Usage: schedule install <https-url> <sha256> <id> "
                   "<script-version> <built-against-fw>\r\n");
            return 1;
        }
        if (strncmp(argv[2], "https://", 8) != 0 || strlen(argv[3]) != 64) {
            printf("schedule install requires an HTTPS URL and 64-digit SHA-256\r\n");
            return 1;
        }
        for (size_t i = 0; i < 64; i++) {
            if (!isxdigit((unsigned char)argv[3][i])) {
                printf("schedule install SHA-256 must be hexadecimal\r\n");
                return 1;
            }
        }
        /* The GUI stays attached to verify identity, so restart the runner in
         * place instead of rebooting and forcing another USB enumeration. */
        esp_err_t err = script_update_url_request_immediate(
            argv[2], argv[3], argv[4], false, argv[5], argv[6]);
        if (err != ESP_OK) {
            printf("schedule install queue failed: %s\r\n", esp_err_to_name(err));
            return 1;
        }
        printf("schedule install queued: id=%s\r\n", argv[4]);
        return 0;
    }
    /* Serial push deliberately keeps no open handle or process state between
     * commands. The staged file itself is the authoritative byte count. */
    if (strcmp(argv[1], "begin") == 0) {
        FILE *f = fopen(SCRIPT_UPDATE_STAGING_PATH, "wb");
        bool ok = f != NULL;
        if (ok) fclose(f);
        if (!ok) {
            printf("schedule begin: cannot open %s\r\n", SCRIPT_UPDATE_STAGING_PATH);
            return 1;
        }
        printf("schedule begin: ready\r\n");
        return 0;
    }
    if (strcmp(argv[1], "put") == 0) {
        if (argc != 3) {
            printf("Usage: schedule put <base64-chunk>\r\n");
            return 1;
        }
        unsigned char raw[SCHEDULE_PUT_CHUNK_MAX];
        size_t olen = 0;
        if (mbedtls_base64_decode(raw, sizeof raw, &olen,
                                  (const unsigned char *)argv[2],
                                  strlen(argv[2])) != 0) {
            printf("schedule put: invalid base64\r\n");
            return 1;
        }
        struct stat st;
        if (stat(SCRIPT_UPDATE_STAGING_PATH, &st) != 0) {
            printf("schedule put: no staged file, run `schedule begin` first\r\n");
            return 1;
        }
        long before = (long)st.st_size;
        if ((size_t)before + olen > SCHEDULE_PUT_TOTAL_MAX) {
            printf("schedule put: refusing to exceed %u bytes\r\n",
                   (unsigned)SCHEDULE_PUT_TOTAL_MAX);
            return 1;
        }
        FILE *f = fopen(SCRIPT_UPDATE_STAGING_PATH, "ab");
        bool ok = f != NULL && fwrite(raw, 1, olen, f) == olen;
        if (f != NULL) {
            if (fflush(f) != 0) ok = false;
            fclose(f);
        }
        long after = ok && stat(SCRIPT_UPDATE_STAGING_PATH, &st) == 0
                     ? (long)st.st_size : -1;
        if (!ok || after != before + (long)olen) {
            printf("schedule put: write failed\r\n");
            return 1;
        }
        printf("schedule put: %ld bytes\r\n", after);
        return 0;
    }
    if (strcmp(argv[1], "commit") == 0) {
        if (argc != 6) {
            printf("Usage: schedule commit <sha256> <id> <script-version> "
                   "<built-against-fw>\r\n");
            return 1;
        }
        if (strlen(argv[2]) != 64) {
            printf("schedule commit requires a 64-digit SHA-256\r\n");
            return 1;
        }
        for (size_t i = 0; i < 64; i++) {
            if (!isxdigit((unsigned char)argv[2][i])) {
                printf("schedule commit SHA-256 must be hexadecimal\r\n");
                return 1;
            }
        }
        esp_err_t err = script_update_local_request(argv[2], argv[3], false,
                                                    argv[4], argv[5]);
        if (err != ESP_OK) {
            printf("schedule commit queue failed: %s\r\n", esp_err_to_name(err));
            return 1;
        }
        printf("schedule commit queued: id=%s\r\n", argv[3]);
        return 0;
    }
    if (strcmp(argv[1], "abort") == 0) {
        (void)remove(SCRIPT_UPDATE_STAGING_PATH);
        printf("schedule abort: discarded\r\n");
        return 0;
    }
    printf("unknown subcommand '%s' (status|run|start|stop|reload|actions|validate|"
           "release|install|begin|put|commit|abort)\r\n",
           argv[1]);
    return 1;
}

/* Print the firmware version of every present AMBIT (cmd 33/2) — the fleet
 * staleness view. Synchronous (console task); the MQTT `ambit_versions` command
 * does the same sweep on the worker and publishes a JSON report. */
static int cli_cmd_ambit_versions(int argc, char **argv)
{
    (void)argc; (void)argv;
    sensor_inventory_veto_begin();
    printf("AMBIT firmware versions:\r\n");
    for (uint8_t c = 0; c < UART_SENSOR_NUM_CHANNELS; c++) {
        bool connected = false;
        cmd_result_t pr = cmd_uart_ping(c, &connected);
        if (pr.status != ESP_OK || !connected) {
            printf("  AMBIT%u: absent\r\n", c + 1);
            continue;
        }
        uint8_t buf[64];
        size_t  len = 0;
        cmd_result_t r = cmd_ambit_get_info(c, AMBIT_INFO_FW, buf, sizeof(buf), &len);
        if (r.status == ESP_OK && len >= sizeof(ambit_fw_info_t)) {
            const ambit_fw_info_t *fw = (const ambit_fw_info_t *)buf;
            printf("  AMBIT%u: v%u.%u.%u  (built %.12s)\r\n",
                   c + 1, fw->major, fw->minor, fw->batch, fw->fw_date);
        } else {
            printf("  AMBIT%u: present, no version (%s)\r\n", c + 1, esp_err_to_name(r.status));
        }
    }
    sensor_inventory_veto_end();
    return 0;
}

/* device_config (NVS namespace "device_cfg") get/set over the console. All keys
 * here are string-valued with matching get(char*,size_t)/set(const char*) pairs;
 * flash_time/heartbeat_s are omitted (no string setter). Values are read once at
 * boot in app_main, so a `cfg set` takes effect on the next reboot. */
typedef esp_err_t (*cfg_get_fn)(char *buf, size_t len);
typedef esp_err_t (*cfg_set_fn)(const char *val);

typedef struct {
    const char *key;
    cfg_get_fn  get;
    cfg_set_fn  set;
} cfg_entry_t;

static const cfg_entry_t s_cfg_table[] = {
    { "mqtt_uri",         device_config_get_mqtt_uri,         device_config_set_mqtt_uri },
    { "mqtt_client_id",   device_config_get_mqtt_client_id,   device_config_set_mqtt_client_id },
    { "mqtt_topic_root",  device_config_get_mqtt_topic_root,  device_config_set_mqtt_topic_root },
    { "command_topic",    device_config_get_command_topic,    device_config_set_command_topic },
    { "status_topic",     device_config_get_status_topic,     device_config_set_status_topic },
    { "device_id",        device_config_get_device_id,        device_config_set_device_id },
    { "protocol_id",      device_config_get_protocol_id,      device_config_set_protocol_id },
    { "device_name",      device_config_get_device_name,      device_config_set_device_name },
    { "device_version",   device_config_get_device_version,   device_config_set_device_version },
    { "device_firmware",  device_config_get_device_firmware,  device_config_set_device_firmware },
    { "firmware_version", device_config_get_firmware_version, device_config_set_firmware_version },
    { "timezone",         device_config_get_timezone,         device_config_set_timezone },
    { "publish_gzip",     device_config_get_publish_gzip,     device_config_set_publish_gzip },
};

static const cfg_entry_t *cfg_find(const char *key)
{
    for (size_t i = 0; i < sizeof(s_cfg_table) / sizeof(s_cfg_table[0]); ++i) {
        if (strcmp(s_cfg_table[i].key, key) == 0) {
            return &s_cfg_table[i];
        }
    }
    return NULL;
}

static int cli_cmd_cfg(int argc, char **argv)
{
    const size_t n = sizeof(s_cfg_table) / sizeof(s_cfg_table[0]);
    char buf[320];   /* covers the longest value (topics are char[288] at boot) */

    /* cfg  — dump every key/value */
    if (argc == 1) {
        for (size_t i = 0; i < n; ++i) {
            if (s_cfg_table[i].get(buf, sizeof(buf)) == ESP_OK) {
                printf("  %-16s = %s\r\n", s_cfg_table[i].key, buf);
            } else {
                printf("  %-16s = (unset)\r\n", s_cfg_table[i].key);
            }
        }
        return 0;
    }

    /* cfg get <key> */
    if (argc == 3 && strcmp(argv[1], "get") == 0) {
        const cfg_entry_t *e = cfg_find(argv[2]);
        if (e == NULL) {
            printf("cfg: unknown key '%s'\r\n", argv[2]);
            return 1;
        }
        const esp_err_t err = e->get(buf, sizeof(buf));
        if (err == ESP_OK) {
            printf("%s = %s\r\n", e->key, buf);
        } else {
            printf("%s = (unset: %s)\r\n", e->key, esp_err_to_name(err));
        }
        return 0;
    }

    /* cfg set <key> <value> */
    if (argc == 4 && strcmp(argv[1], "set") == 0) {
        const cfg_entry_t *e = cfg_find(argv[2]);
        if (e == NULL) {
            printf("cfg: unknown key '%s'\r\n", argv[2]);
            return 1;
        }
        const esp_err_t err = e->set(argv[3]);
        if (err != ESP_OK) {
            printf("cfg set %s failed: %s\r\n", e->key, esp_err_to_name(err));
            return 1;
        }
        printf("cfg set %s = %s  (reboot to apply)\r\n", e->key, argv[3]);
        return 0;
    }

    printf("Usage: cfg | cfg get <key> | cfg set <key> <value>\r\n");
    printf("Keys:");
    for (size_t i = 0; i < n; ++i) {
        printf(" %s", s_cfg_table[i].key);
    }
    printf("\r\n");
    return 1;
}

static esp_err_t cli_register_commands(void)
{
    if (s_cli_commands_registered) {
        return ESP_OK;
    }

    static const esp_console_cmd_t identity_cmd = {
        .command = "identity",
        .help = "read gateway identity and maintenance contract v1 as one JSON line",
        .func = cli_cmd_identity,
    };
    const esp_console_cmd_t sensors_cmd = {
        .command = "sensors", .help = "read cached attachment observations as one JSON line",
        .func = cli_cmd_sensors,
    };
    esp_err_t sensors_err = esp_console_cmd_register(&sensors_cmd);
    if (sensors_err != ESP_OK) return sensors_err;
#if CONFIG_AMBYTE_SENSOR_RECOVERY_HIL
    const esp_console_cmd_t recovery_hil_cmd = {
        .command = "sensors_recovery_hil", .help = "BENCH ONLY: force one acquisition-owned completion proof block",
        .func = cli_cmd_sensor_recovery_hil,
    };
    esp_err_t recovery_err = esp_console_cmd_register(&recovery_hil_cmd);
    if (recovery_err != ESP_OK) return recovery_err;
#endif
    esp_err_t identity_err = esp_console_cmd_register(&identity_cmd);
    if (identity_err != ESP_OK) {
        return identity_err;
    }

    static const esp_console_cmd_t service_cmd = {
        .command = "svc", .help = "enter framed USB maintenance service (no arguments)",
        .func = usb_service_command,
    };
    esp_err_t service_err = esp_console_cmd_register(&service_cmd);
    if (service_err != ESP_OK) return service_err;

    static const esp_console_cmd_t status_cmd = {
        .command = "status",
        .help = "print peripheral readiness and current RTC time",
        .func = cli_cmd_status,
    };
    static const esp_console_cmd_t telemetry_preview_cmd = {
        .command = "telemetry_preview",
        .help = "print canonical telemetry locally; no store/publish/range reset",
        .func = cli_cmd_telemetry_preview,
    };
    static const esp_console_cmd_t rtc_cmd = {
        .command = "rtc",
        .help = "rtc | rtc set <epoch> | rtc set <YYYY-MM-DD> <HH:MM:SS> (UTC, 2024-2099)",
        .func = cli_cmd_rtc,
    };
    static const esp_console_cmd_t vin_limit_cmd = {
        .command = "vin_limit",
        .help = "vin_limit | vin_limit set <mV>  read/set charger input voltage limit (3700..15200, step 100)",
        .func = cli_cmd_vin_limit,
    };
    static const esp_console_cmd_t iin_limit_cmd = {
        .command = "iin_limit",
        .help = "iin_limit | iin_limit set <mA>  read/set charger input current limit REGISTER (100..3250, step 50; ILIM pin may cap lower)",
        .func = cli_cmd_iin_limit,
    };
    static const esp_console_cmd_t aico_cmd = {
        .command = "aico",
        .help = "aico | aico on | aico off | aico reset  charger AICO (REG02 bit 0, RAM only); reset = rewrite REG00 now so AICO re-learns",
        .func = cli_cmd_aico,
    };
    static const esp_console_cmd_t charger_redetect_cmd = {
        .command = "charger_redetect",
        .help = "charger_redetect [bg_en|dpdm] | charger_redetect auto [on|off]  re-run charger input detection (REG09 BG_EN pulse / REG0B DP/DM) with before/after registers; auto = RAM-only automatic re-detect switch",
        .func = cli_cmd_charger_redetect,
    };
    static const esp_console_cmd_t cfg_cmd = {
        .command = "cfg",
        .help = "cfg | cfg get <key> | cfg set <key> <value>  read/write device_cfg NVS (reboot to apply)",
        .func = cli_cmd_cfg,
    };
    static const esp_console_cmd_t red_cmd = {
        .command = "red",
        .help = "red <0|1>  turn red LED off/on",
        .func = cli_cmd_red,
    };
    static const esp_console_cmd_t read_env_cmd = {
        .command = "read_env",
        .help = "read BME280 temperature, humidity, pressure",
        .func = cli_cmd_read_env,
    };
    static const esp_console_cmd_t record_env_cmd = {
        .command = "record_env",
        .help = "read BME280 and store one T/H/P event in the DB",
        .func = cli_cmd_record_env,
    };
    static const esp_console_cmd_t log_status_cmd = {
        .command = "log_status",
        .help = "show SD log writer state (file size, buffered/dropped bytes)",
        .func = cli_cmd_log_status,
    };
    static const esp_console_cmd_t i2cscan_cmd = {
        .command = "i2cscan",
        .help = "scan the shared I2C bus for responding 7-bit addresses",
        .func = cli_cmd_i2cscan,
    };
    static const esp_console_cmd_t mp2731_regs_cmd = {
        .command = "mp2731_regs",
        .help = "mp2731_regs [passes] [interval_ms] [read] | probe [n]  raw MP2731 register "
                "dump (read = run the power read before each pass; probe = time one "
                "conversion by polling REG03)",
        .func = cli_cmd_mp2731_regs,
    };
    static const esp_console_cmd_t selftest_cmd = {
        .command = "selftest",
        .help = "factory PCBA test: TEST lines + SELFTEST verdict; leaves LED on (red 0 to clear)",
        .func = cli_cmd_selftest,
    };
    static const esp_console_cmd_t ping_uart_cmd = {
        .command = "ping_uart",
        .help    = "ping_uart <0-3>  check if AMBIT sensor on channel is connected",
        .func    = cli_cmd_ping_uart,
    };
    static const esp_console_cmd_t uart_status_cmd = {
        .command = "uart_status",
        .help    = "show connection state of all 4 UART sensor channels",
        .func    = cli_cmd_uart_status,
    };
    static const esp_console_cmd_t uart_query_cmd = {
        .command = "uart_query",
        .help    = "uart_query <ch> <message> [timeout_ms=1000]  ASCII line query (LF-terminated, never stores)",
        .func    = cli_cmd_uart_query,
    };
    static const esp_console_cmd_t uart_stream_query_cmd = {
        .command = "uart_stream_query",
        .help    = "uart_stream_query <ch> <compact_json> [timeout_ms=30000]  stream exact response as offset hex records (never stores)",
        .func    = cli_cmd_uart_stream_query,
    };
    static const esp_console_cmd_t ambit_temp_cmd = {
        .command = "ambit_temp",
        .help    = "ambit_temp <0-3>  read leaf+chip temperature from AMBIT sensor",
        .func    = cli_cmd_ambit_temp,
    };
    static const esp_console_cmd_t ambit_spec_cmd = {
        .command = "ambit_spec",
        .help    = "ambit_spec <0-3>  read spectrum + PAR from AMBIT sensor",
        .func    = cli_cmd_ambit_spec,
    };
    static const esp_console_cmd_t ambit_spec_raw_cmd = {
        .command = "ambit_spec_raw",
        .help    = "ambit_spec_raw <0-3>  read raw counts + exposure + 3-tier PAR (AMBIT cmd 35, fw >= 1.2.0)",
        .func    = cli_cmd_ambit_spec_raw,
    };
    static const esp_console_cmd_t ambit_info_cmd = {
        .command = "ambit_info",
        .help    = "ambit_info <0-3> <1=cal|2=fw|3=meta>  read sensor info",
        .func    = cli_cmd_ambit_info,
    };
    static const esp_console_cmd_t ambit_blink_cmd = {
        .command = "ambit_blink",
        .help    = "ambit_blink <0-3> <id> <brightness>  blink AMBIT LED",
        .func    = cli_cmd_ambit_blink,
    };
    static const esp_console_cmd_t ambit_ota_cmd = {
        .command = "ambit_ota",
        .help    = "ambit_ota <0-3|all> <url>  stream a new AMBIT firmware image over UART (OTA)",
        .func    = cli_cmd_ambit_ota,
    };
    static const esp_console_cmd_t ambit_versions_cmd = {
        .command = "ambit_versions",
        .help    = "ambit_versions  print every present AMBIT's firmware version",
        .func    = cli_cmd_ambit_versions,
    };
    static const esp_console_cmd_t ambit_dl_cmd = {
        .command = "ambit_dl",
        .help    = "ambit_dl <0-3> <enter|run>  force AMBIT into ROM download mode / back to app (flasher bench test)",
        .func    = cli_cmd_ambit_dl,
    };
    static const esp_console_cmd_t ambit_probe_cmd = {
        .command = "ambit_probe",
        .help    = "ambit_probe <0-3|all>  enter ROM download + connect via esp-serial-flasher, read chip+MAC (stop schedule first)",
        .func    = cli_cmd_ambit_probe,
    };
    static const esp_console_cmd_t ambit_flash_cmd = {
        .command = "ambit_flash",
        .help    = "ambit_flash <0-3|all> <version|/sdcard/dir> [baud|https://…/manifest.json (all)]  full ROM flash from SD (4 regions, preserves NVS; stop schedule first)",
        .func    = cli_cmd_ambit_flash,
    };
    static const esp_console_cmd_t ambit_check_cmd = {
        .command = "ambit_check",
        .help    = "ambit_check  report each AMBIT's version vs the SD target /sdcard/ambit_fw/<M.m.b> (no flashing)",
        .func    = cli_cmd_ambit_check,
    };
    static const esp_console_cmd_t schedule_cmd = {
        .command = "schedule",
        .help    = "schedule status|run|start|stop|reload|actions|validate|release|install|begin|put|commit|abort",
        .func    = cli_cmd_schedule,
    };
    static const esp_console_cmd_t wifi_reset_cmd = {
        .command = "wifi_reset",
        .help    = "clear Wi-Fi credentials + provisioning flag and reboot",
        .func    = cli_cmd_wifi_reset,
    };
    static const esp_console_cmd_t wifi_join_cmd = {
        .command = "wifi_join",
        .help    = "wifi_join <ssid> <password>  switch AP at runtime (persists)",
        .func    = cli_cmd_wifi_join,
    };
    static const esp_console_cmd_t pwm_cmd = {
        .command = "PWM",
        .help    = "PWM <duty 0-100> [freq_hz=10000] [enable 0|1=1]  drive PWM on GPIO4",
        .func    = cli_cmd_pwm,
    };
    static const esp_console_cmd_t sync_cmd = {
        .command = "sync",
        .help    = "sync [sun|loc|interval|clock|weekly|sunrise|sunset …]  RTC scheduling triggers",
        .func    = cli_cmd_sync,
    };
    static const esp_console_cmd_t reboot_cmd = {
        .command = "reboot",
        .help    = "restart the device",
        .func    = cli_cmd_reboot,
    };
    static const esp_console_cmd_t inflight_cmd = {
        .command = "inflight",
        .help    = "inflight | inflight stall  show/exercise the MQTT in-flight publish slot",
        .func    = cli_cmd_inflight,
    };
    static const esp_console_cmd_t netwd_cmd = {
        .command = "netwd",
        .help    = "netwd | netwd test  show/force the connectivity watchdog (test reboots)",
        .func    = cli_cmd_netwd,
    };
    static const esp_console_cmd_t evlog_cmd = {
        .command = "evlog",
        .help    = "evlog | evlog rewind [<seq>]  show cursor / re-queue records to PENDING",
        .func    = cli_cmd_evlog,
    };
    static const esp_console_cmd_t ota_status_cmd = {
        .command = "ota_status",
        .help    = "show running/boot/next OTA partition + rollback state",
        .func    = cli_cmd_ota_status,
    };
    static const esp_console_cmd_t ota_selftest_cmd = {
        .command = "ota_selftest",
        .help    = "clone running image to the other slot + set boot (OTA Stage-1 test)",
        .func    = cli_cmd_ota_selftest,
    };
    static const esp_console_cmd_t ota_mark_valid_cmd = {
        .command = "ota_mark_valid",
        .help    = "esp_ota_mark_app_valid_cancel_rollback() — commit a PENDING_VERIFY image",
        .func    = cli_cmd_ota_mark_valid,
    };
#ifdef CONFIG_HEAP_TRACING_STANDALONE
    static const esp_console_cmd_t heaptrace_cmd = {
        .command = "heaptrace",
        .help    = "heaptrace <start|stop|dump>  diagnostic heap-leak trace",
        .func    = cli_cmd_heaptrace,
    };
#endif

    esp_err_t err = esp_console_cmd_register(&status_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&rtc_cmd);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_console_cmd_register(&vin_limit_cmd);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_console_cmd_register(&iin_limit_cmd);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_console_cmd_register(&aico_cmd);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_console_cmd_register(&charger_redetect_cmd);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_console_cmd_register(&cfg_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&telemetry_preview_cmd);
    if (err != ESP_OK) return err;

    err = esp_console_cmd_register(&red_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&read_env_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&record_env_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&log_status_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&i2cscan_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&mp2731_regs_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&selftest_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&ping_uart_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&uart_status_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&uart_query_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&uart_stream_query_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&ambit_temp_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&ambit_spec_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&ambit_spec_raw_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&ambit_info_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&ambit_blink_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&ambit_ota_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&ambit_versions_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&ambit_dl_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&ambit_probe_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&ambit_flash_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&ambit_check_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&schedule_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&wifi_reset_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&wifi_join_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&pwm_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&sync_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&reboot_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&inflight_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&netwd_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&evlog_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&ota_status_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&ota_selftest_cmd);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_console_cmd_register(&ota_mark_valid_cmd);
    if (err != ESP_OK) {
        return err;
    }

#ifdef CONFIG_HEAP_TRACING_STANDALONE
    err = esp_console_cmd_register(&heaptrace_cmd);
    if (err != ESP_OK) {
        return err;
    }
#endif

    s_cli_commands_registered = true;
    return ESP_OK;
}

static void cli_reset_after_failure(void)
{
    (void)esp_console_deinit();
    s_cli_commands_registered = false;
    s_cli_repl = NULL;
}

static esp_err_t cli_create_repl(const esp_console_repl_config_t *repl_config)
{
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    esp_console_dev_usb_serial_jtag_config_t usb_serial_jtag_config =
        ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    return esp_console_new_repl_usb_serial_jtag(&usb_serial_jtag_config, repl_config, &s_cli_repl);
#elif CONFIG_ESP_CONSOLE_USB_CDC
    esp_console_dev_usb_cdc_config_t usb_cdc_config = ESP_CONSOLE_DEV_CDC_CONFIG_DEFAULT();
    return esp_console_new_repl_usb_cdc(&usb_cdc_config, repl_config, &s_cli_repl);
#elif CONFIG_ESP_CONSOLE_UART_DEFAULT || CONFIG_ESP_CONSOLE_UART_CUSTOM
    esp_console_dev_uart_config_t uart_config = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    return esp_console_new_repl_uart(&uart_config, repl_config, &s_cli_repl);
#else
    (void)repl_config;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t cli_start(void)
{
    if (s_cli_repl != NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_config.prompt = "ambyte> ";
    repl_config.max_cmdline_length = 512;
    /* The IDF default (2) parks the console below every worker on the chip
     * (sync_runner 3, ambit_ota 4, esp-mqtt 5) — under boot/publish load the
     * prompt starved. 6 keeps typing responsive above all of those while
     * staying below the schedule runner (10), whose measurement timing must
     * not be preempted by console echo. */
    repl_config.task_priority = 6;
    /* Keep the pre-removal 12 KiB stack until the inline recovery commands
     * (ambit_flash, selftest, schedule validate/put) have measured high-water
     * margins. Avoid trading a small unmeasured saving for a field panic. */
    repl_config.task_stack_size = 12288;

    esp_err_t err = cli_create_repl(&repl_config);
    if (err != ESP_OK) {
        s_cli_repl = NULL;
        return err;
    }

    err = cli_register_commands();
    if (err != ESP_OK) {
        cli_reset_after_failure();
        return err;
    }

    err = esp_console_start_repl(s_cli_repl);
    if (err != ESP_OK) {
        cli_reset_after_failure();
        return err;
    }

    return ESP_OK;
}
