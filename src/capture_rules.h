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

// After a screen wakes up, desktop duplication can deliver no frame at all until the display mode changes,
// and records black without an error. A game on screen always delivers frames, so none for kStallAfterMs is a stall.
constexpr double kStallAfterMs = 3000;
constexpr double kStallRetryMs = 5000;

class StallWatch {
 public:
  enum class Action { none, stalled, retry, recovered };

  // shown: the capture is on screen (not masked). has_image: it delivered a frame since it was last shown.
  Action update(bool shown, bool has_image, double now_ms) {
    if (!shown) {
      waiting_since_ms_ = -1;
      return Action::none;
    }
    if (has_image) {
      waiting_since_ms_ = -1;
      if (stalled_) {
        stalled_ = false;
        return Action::recovered;
      }
      return Action::none;
    }
    if (waiting_since_ms_ < 0) {
      waiting_since_ms_ = now_ms;
      last_try_ms_ = now_ms;
      return Action::none;
    }
    if (!stalled_) {
      if (now_ms - waiting_since_ms_ < kStallAfterMs) {
        return Action::none;
      }
      stalled_ = true;
      last_try_ms_ = now_ms;
      return Action::stalled;
    }
    if (now_ms - last_try_ms_ < kStallRetryMs) {
      return Action::none;
    }
    last_try_ms_ = now_ms;
    return Action::retry;
  }

  bool stalled() const { return stalled_; }

 private:
  bool stalled_ = false;
  double waiting_since_ms_ = -1;
  double last_try_ms_ = 0;
};

// A screen capture follows the game to another screen, or to its screen plugged back in. Display changes flicker
// for a moment, so the capture moves only once the new screen has held for kMoveAfterMs.
constexpr double kMoveAfterMs = 2000;

class ScreenFollow {
 public:
  // elsewhere: the screen to capture is not the captured one (or the captured one is gone).
  bool update(bool elsewhere, double now_ms) {
    if (!elsewhere) {
      since_ms_ = -1;
      return false;
    }
    if (since_ms_ < 0) {
      since_ms_ = now_ms;
    }
    if (now_ms - since_ms_ < kMoveAfterMs) {
      return false;
    }
    since_ms_ = -1;
    return true;
  }

 private:
  double since_ms_ = -1;
};

}  // namespace capture_rules
