#pragma once
#include <cstdint>

using TickType_t = uint32_t;
using TaskHandle_t = void*;
constexpr TickType_t portMAX_DELAY = UINT32_MAX;
constexpr int pdPASS = 1;
constexpr int pdTRUE = 1;
constexpr TickType_t pdMS_TO_TICKS(unsigned ms) { return ms / 10; }
