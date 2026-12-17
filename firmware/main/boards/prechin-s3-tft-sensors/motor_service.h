#pragma once

#include <string>

// GPIO10 drives the board's ULN2003 IN1, never the motor directly.
// Runs ramp from 0 to at most 40% PWM in 300 ms; duration includes the ramp.
// State reports commanded duty, not measured motor current or speed.
void InitializeMotorService();
std::string RunMotor(int duration_ms);
std::string StopMotor();
std::string GetMotorStateJson();
bool MotorSuppressesVibration();
