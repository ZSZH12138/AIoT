#pragma once
#include "esp_err.h"
using shutdown_handler_t = void (*)();
esp_err_t esp_register_shutdown_handler(shutdown_handler_t handler);
esp_err_t esp_unregister_shutdown_handler(shutdown_handler_t handler);
