/* Exercise the runner's actual source selection and CLI validation. The
 * pure lifecycle harness does not link sched_runner_start. As in the
 * identity host tests, include the production unit and discard unused
 * hardware paths. Task creation stops at the startup gate. */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "freertos/task.h"
#include "esp_log.h"

static const char *fixture;
static unsigned warnings;
static char warning[256];

static void capture_warning(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(warning, sizeof warning, fmt, ap);
    va_end(ap);
    warnings++;
}

static FILE *open_fixture(const char *path, const char *mode)
{
    (void)path;
    return fopen(fixture, mode);
}

#undef ESP_LOGW
#define ESP_LOGW(tag, ...) capture_warning(__VA_ARGS__)
#define xTaskCreatePinnedToCore(fn, name, stack, arg, prio, handle, core) ((void)(handle), pdPASS)
#define fopen open_fixture
#include "../components/sched_runner/sched_runner.c"
#undef fopen

void identity_host_enter(portMUX_TYPE *mux) { (void)mux; }
void identity_host_exit(portMUX_TYPE *mux) { (void)mux; }
SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t *storage) { return storage; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t sem, TickType_t ticks)
{ (void)sem; (void)ticks; return 0; }
BaseType_t xSemaphoreGive(SemaphoreHandle_t sem) { (void)sem; return 1; }
void sched_runner_bind_actions(void) {}
size_t esp_get_free_heap_size(void) { return 80000; }
esp_err_t ambit_trace_reserve(void) { return ESP_OK; }
const char *esp_err_to_name(esp_err_t e) { (void)e; return "error"; }
esp_err_t device_config_get_location(double *lat, double *lon, char *dep, size_t len)
{ (void)dep; (void)len; *lat = 52; *lon = 5; return ESP_OK; }
int mbedtls_sha256(const unsigned char *buf, size_t n, unsigned char out[32], int is224)
{ (void)buf; (void)n; (void)is224; memset(out, 0, 32); return 0; }

int main(int argc, char **argv)
{
    assert(argc == 2);
    fixture = argv[1];
    char err[160];
    assert(sched_runner_validate_file("staged", err, sizeof err) == ESP_FAIL);
    assert(strstr(err, "per trace"));
    assert(sched_runner_start() == ESP_OK);
    sched_source_t source;
    sched_runner_source(&source);
    assert(source.kind == SCHED_SOURCE_INSTALLED && !source.reason[0]);
    assert(warnings == 1 && strstr(warning, "4:5:") && strstr(warning, "per trace"));
    assert(s_prog.protocols[0].segments[0].pulses == 1500);
    assert(sched_find_job(&s_prog, "unlit") != NULL);
    return 0;
}
