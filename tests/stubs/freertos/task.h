#pragma once
#include "FreeRTOS.h"

int xTaskCreate(void (*entry)(void*), const char* name, unsigned stack, void* context,
                unsigned priority, TaskHandle_t* task);
int xTaskNotifyGive(TaskHandle_t task);
uint32_t ulTaskNotifyTake(int clear, TickType_t wait);
