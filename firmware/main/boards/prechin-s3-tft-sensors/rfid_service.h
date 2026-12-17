#pragma once

#include <functional>

// Poll the RC522 independently. Dispatch a confirmed presentation on Application's task.
void StartRfidService(std::function<void()> on_wake, std::function<bool()> eligible);
