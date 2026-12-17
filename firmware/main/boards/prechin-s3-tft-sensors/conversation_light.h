#pragma once

#include "device_state.h"

namespace conversation_light {
enum class Wake { Normal, Startled, Arrival, Departure };

void Initialize();
// The saved RFID mode is independent of temporary red, off and test colors.
bool IsVip();
void LeaveVip();
void OnState(DeviceState old, DeviceState next, Wake wake);
void StartTest();
bool UpdateTest();
void PrintMode();
void PrintStatus();
}  // namespace conversation_light
