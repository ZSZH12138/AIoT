#pragma once
#include <cstdint>
#include <vector>

class PrechinDisplay;
bool VibrationWakeEligible();
bool RfidWakeEligible();
bool RfidGreetingPending();
bool SensorWakePending();
void InitializeVibrationReaction(PrechinDisplay* display);
void RequestVibrationReaction();
void RequestBreathReaction();
void RequestRfidReaction();
void ApplyVibrationInput(std::vector<int16_t>& data);
