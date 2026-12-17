#pragma once

#include <functional>
#include <string>

// Board-owned lifetime service. Wake callbacks always run on Application's task.
void StartSensorService(std::function<void()> on_wake, std::function<bool()> eligible,
                        std::function<void()> on_breath_wake);
std::string GetSensorStateJson();
std::string GetEnvironmentReadingJson();
void SetSensorDiagnostics(bool enabled);
bool SensorDiagnostics();
