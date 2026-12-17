#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
void StartMusicStream(std::function<void(std::vector<int16_t>&)> output);
bool HandleMusicLine(const std::string& line);
bool MusicStreamActive();
void StopMusicStream(const char* reason);
