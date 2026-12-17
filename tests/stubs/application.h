#pragma once
#include "device_state.h"

class Application {
public:
    static Application& GetInstance() {
        static Application app;
        return app;
    }
    DeviceState GetDeviceState() const { return state; }
    DeviceState state = kDeviceStateIdle;
};
