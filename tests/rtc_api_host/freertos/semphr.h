#pragma once
#include "freertos/FreeRTOS.h"
/* Recursive mutex with an owner, so a test can act as a second task: a take
 * by another task while the lock is held times out instead of blocking. */
typedef struct fake_mutex { int owner; int depth; } *SemaphoreHandle_t;
#ifdef __cplusplus
extern "C" {
#endif
SemaphoreHandle_t xSemaphoreCreateRecursiveMutex(void);
BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t m, TickType_t wait);
BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t m);
#ifdef __cplusplus
}
#endif
