#pragma once

#include <functional>
#include <mutex>

namespace sml {

// Decides when the game-ready event is sent. Two things must have happened,
// in either order: loader startup finished (plugins are loaded) and the
// game created its main window (its code is unpacked). Whichever call
// completes the pair runs the action, exactly once, on its own thread.
// Nobody ever waits for the other side, so the game's thread is never
// blocked by loader startup.
class ReadyGate {
public:
    explicit ReadyGate(std::function<void()> action);

    // Each returns true if this call ran the action.
    bool mark_startup_finished();
    bool mark_window_seen();

    bool startup_finished() const;
    bool fired() const;

private:
    bool mark(bool ReadyGate::*flag);

    mutable std::mutex mutex_;
    bool startup_finished_ = false;
    bool window_seen_ = false;
    bool fired_ = false;
    std::function<void()> action_;
};

} // namespace sml
