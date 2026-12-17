#include "rfid_policy.h"

#include <cstdio>
#include <string>

using namespace rfid_detail;

namespace {
const Tag white{{1, 2, 3, 4}, 4};
const Tag blue{{1, 2, 3, 5}, 4};
const Tag seven{{1, 2, 3, 4, 5, 6, 7}, 7};
const Tag ten{{1, 2, 3, 4, 5, 6, 7, 8, 9, 10}, 10};
const Tag malformed{{1}, 11};
int failed = 0;
int tested = 0;

// W/B: two cards, lowercase: busy, .: no response, !: protocol error,
// ?: invalid UID length, x: protocol error while busy, 7/0: longer UID cards.
void Run(const char* name, const std::string& scans, const char* expected) {
    PresentationGate gate;
    std::string events;
    for (char ch : scans) {
        int result = ch == '.' ? 0 : (ch == '!' || ch == 'x') ? -1 : 1;
        const bool eligible = ch != 'w' && ch != 'b' && ch != 'x';
        const Tag& tag = ch == 'B' || ch == 'b' ? blue
                         : ch == '7'            ? seven
                         : ch == '0'            ? ten
                         : ch == '?'            ? malformed
                                                : white;
        switch (gate.Observe(result, tag, eligible)) {
            case Event::None:
                break;
            case Event::Wake:
                events += 'W';
                break;
            case Event::Removed:
                events += 'R';
                break;
            case Event::Suppressed:
                events += 'S';
                break;
        }
    }
    ++tested;
    if (events != expected) {
        ++failed;
        std::printf("FAIL %s: events=%s, expected=%s\n", name, events.c_str(), expected);
    } else {
        std::printf("PASS %s\n", name);
    }
}
}  // namespace

int main() {
    Run("idle empty reader", std::string(200, '.'), "");
    Run("one valid frame cannot wake", "W", "");
    Run("two matching reads", "WW", "W");
    Run("present throughout a full conversation",
        "WW" + std::string(100, 'w') + std::string(200, 'W'), "W");
    Run("five no-responses are insufficient", "WW.....WW", "W");
    Run("six no-responses release once", "WW............", "WR");
    Run("same card again", "WW......WW", "WRW");
    Run("new card after removal", "WW......BB", "WRW");
    Run("UID swap without clearing", "WWBBBBBBBB", "W");
    Run("alternating cards cannot confirm", "WBWBWBW", "");
    Run("new UID requires both its own frames", "WBB", "W");
    Run("busy until idle cannot replay", "wwWWWW", "S");
    Run("busy before confirmation", "wWW", "S");
    Run("busy during confirmation", "WwWW", "S");
    Run("busy frame with reader error", "WxWW", "S");
    Run("busy card removed then new card wakes", "ww......BB", "SRW");
    Run("busy while a confirmed card stays", "WWwwWWWW", "W");
    Run("protocol error interrupts confirmation", "W!W", "");
    Run("temporary field loss interrupts confirmation", "W.W", "");
    Run("no-response after errors starts new streak", "WW.....!.....WW", "W");
    Run("reader errors alone never remove", "WW" + std::string(50, '!') + "WW", "W");
    Run("invalid UID length skipped", "???WW", "W");
    Run("malformed UID breaks confirmation", "W?W", "");
    Run("7-byte and 10-byte UIDs", "77......00", "WRW");
    Run("UID length must match too", "W707W", "");
    std::printf("RFID policy: %d passed, %d failed\n", tested - failed, failed);
    return failed ? 1 : 0;
}
