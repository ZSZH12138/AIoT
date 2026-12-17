#include "quiet_audio.h"

#include <atomic>

#include "settings.h"

namespace {
std::atomic<bool>& QuietFlag() {
    static std::atomic<bool> quiet{Settings("screen_mcp").GetBool("quiet", true)};
    return quiet;
}
}  // namespace

bool ScreenAudioQuiet() { return QuietFlag().load(); }

void SetScreenAudioQuiet(bool quiet) {
    QuietFlag().store(quiet);
    Settings settings("screen_mcp", true);
    settings.SetBool("quiet", quiet);
}
