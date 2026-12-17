#pragma once

#include <cstdint>
#include <cstring>

namespace rfid_detail {

struct Tag {
    uint8_t id[10]{};
    uint8_t len = 0;
};

enum class Event { None, Wake, Suppressed, Removed };

class PresentationGate {
public:
    // A busy presentation is consumed, even if the card stays through the next idle period.
    // Only clean no-response polls count as removal. RF errors are not proof of removal.
    Event Observe(int result, const Tag& tag, bool eligible) {
        if (result == 0) {
            candidate_ = {};
            if (present_ && ++absent_ >= 6) {
                *this = {};
                return Event::Removed;
            }
            return Event::None;
        }
        absent_ = 0;
        if (result < 0 || (tag.len != 4 && tag.len != 7 && tag.len != 10)) {
            candidate_ = {};
            if (present_ && !eligible)
                blocked_ = true;
            return Event::None;
        }
        present_ = true;
        if (consumed_)
            return Event::None;
        blocked_ |= !eligible;
        if (tag.len != candidate_.len || std::memcmp(tag.id, candidate_.id, tag.len) != 0) {
            candidate_ = tag;
            return Event::None;
        }
        consumed_ = true;
        candidate_ = {};
        return blocked_ ? Event::Suppressed : Event::Wake;
    }

private:
    Tag candidate_{};
    unsigned absent_ = 0;
    bool present_ = false;
    bool consumed_ = false;
    bool blocked_ = false;
};

}  // namespace rfid_detail
