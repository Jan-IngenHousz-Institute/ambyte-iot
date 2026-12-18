#pragma once
#include "freertos/FreeRTOS.h"
typedef int *SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateMutex(void);
BaseType_t xSemaphoreTake(SemaphoreHandle_t m, TickType_t t);
BaseType_t xSemaphoreGive(SemaphoreHandle_t m);
