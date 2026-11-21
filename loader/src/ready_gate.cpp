#include "ready_gate.h"

#include <utility>

namespace sml {

ReadyGate::ReadyGate(std::function<void()> action) : action_(std::move(action)) {}

bool ReadyGate::mark_startup_finished() {
    return mark(&ReadyGate::startup_finished_);
}

bool ReadyGate::mark_window_seen() {
    return mark(&ReadyGate::window_seen_);
}

bool ReadyGate::startup_finished() const {
    std::lock_guard lock(mutex_);
    return startup_finished_;
}

bool ReadyGate::fired() const {
    std::lock_guard lock(mutex_);
    return fired_;
}

bool ReadyGate::mark(bool ReadyGate::*flag) {
    {
        std::lock_guard lock(mutex_);
        this->*flag = true;
        if (fired_ || !startup_finished_ || !window_seen_) {
            return false;
        }
        fired_ = true;
    }
    // Run outside the lock: the action calls into plugins.
    if (action_) {
        action_();
    }
    return true;
}

} // namespace sml
