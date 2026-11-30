#pragma once

// Rules of the screen-capture fallback, free of OBS and Win32 so they can be tested on their own.
namespace capture_rules {

// After alt-tabbing back, Windows animates the game window in: the desktop would leak for a few frames.
constexpr double kRevealDelayMs = 400;

// Shows the screen only while the game holds the foreground, and only once it has held it for kRevealDelayMs.
// Leaving the game hides it at once.
class FocusGate {
 public:
  bool update(bool game_in_front, double now_ms) {
    if (!game_in_front) {
      front_since_ms_ = -1;
      shown_ = false;
    } else if (!shown_) {
      if (front_since_ms_ < 0) {
        front_since_ms_ = now_ms;
      }
      shown_ = now_ms - front_since_ms_ >= kRevealDelayMs;
    }
    return shown_;
  }

  bool shown() const { return shown_; }

 private:
  bool shown_ = false;
  double front_since_ms_ = -1;
};

// game_capture retries its hook forever; past the budget, the host stops waiting and falls back.
inline bool hook_expired(bool ever_hooked, double started_ms, double now_ms, double timeout_ms) {
  return !ever_hooked && timeout_ms > 0 && now_ms - started_ms >= timeout_ms;
}

}  // namespace capture_rules
