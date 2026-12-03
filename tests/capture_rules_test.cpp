#include "../src/capture_rules.h"

#include <cstdio>

namespace {

int failures = 0;

void check(bool ok, const char *what) {
  if (!ok) {
    std::printf("FAIL: %s\n", what);
    failures++;
  }
}

void focus_gate() {
  using capture_rules::FocusGate;

  FocusGate gate;
  check(!gate.update(false, 0), "starts hidden when the game is not in front");
  check(!gate.update(true, 1000), "stays hidden the moment the game comes to the front");
  check(!gate.update(true, 1399), "stays hidden before the reveal delay");
  check(gate.update(true, 1400), "shows once the game held the front for the delay");
  check(gate.update(true, 5000), "keeps showing while the game stays in front");
  check(!gate.update(false, 5001), "hides on the first tick the game leaves the front");

  // A short return to the game (alt-tab through it) must not reveal anything.
  check(!gate.update(true, 6000), "hidden right after coming back");
  check(!gate.update(false, 6200), "still hidden when leaving again within the delay");
  check(!gate.update(true, 6300), "the delay restarts on the next return");
  check(!gate.update(true, 6699), "restarted delay not elapsed");
  check(gate.update(true, 6700), "restarted delay elapsed");
}

void hook_budget() {
  using capture_rules::hook_expired;

  check(!hook_expired(false, 0, 29999, 30000), "within budget");
  check(hook_expired(false, 0, 30000, 30000), "budget spent without a hook");
  check(!hook_expired(true, 0, 90000, 30000), "a hook that succeeded once never expires");
  check(!hook_expired(false, 0, 90000, 0), "no budget means wait forever");
}

void stall_watch() {
  using capture_rules::StallWatch;
  using Action = StallWatch::Action;

  StallWatch watch;
  check(watch.update(false, false, 0) == Action::none, "nothing to watch while masked");
  check(watch.update(true, false, 1000) == Action::none, "shown, waiting for a first frame");
  check(watch.update(true, false, 3999) == Action::none, "not stalled before the delay");
  check(watch.update(true, false, 4000) == Action::stalled, "stalled once shown without a frame for the delay");
  check(watch.stalled(), "reports the stall");
  check(watch.update(true, false, 4001) == Action::none, "the stall is reported once");
  check(watch.update(true, false, 8999) == Action::none, "no retry before the retry interval");
  check(watch.update(true, false, 9000) == Action::retry, "retries the capture while stalled");
  check(watch.update(true, false, 14000) == Action::retry, "and keeps retrying");
  check(watch.update(true, true, 14100) == Action::recovered, "a frame ends the stall");
  check(!watch.stalled(), "no longer stalled");
  check(watch.update(true, true, 30000) == Action::none, "frames keep flowing");

  // Masked time never counts: the capture is stopped then, so no frame is expected.
  StallWatch masked;
  check(masked.update(true, false, 0) == Action::none, "shown");
  check(masked.update(false, false, 2500) == Action::none, "masked before the delay");
  check(masked.update(true, false, 3000) == Action::none, "shown again: the wait restarts");
  check(masked.update(true, false, 5999) == Action::none, "restarted wait not elapsed");
  check(masked.update(true, false, 6000) == Action::stalled, "restarted wait elapsed");
  check(masked.update(false, false, 7000) == Action::none, "no retry while masked");
  check(masked.update(true, false, 7100) == Action::none, "no retry right after showing again");
  check(masked.update(true, true, 7200) == Action::recovered, "showing again recreated the capture, and it works");
}

void screen_follow() {
  capture_rules::ScreenFollow follow;
  check(!follow.update(false, 0), "same screen: stays");
  check(!follow.update(true, 1000), "another screen: waits");
  check(!follow.update(true, 2999), "not before the delay");
  check(follow.update(true, 3000), "moves once the other screen held");
  check(!follow.update(true, 3100), "the move restarts the wait");

  // A display change that settles back never moves the capture.
  capture_rules::ScreenFollow flicker;
  check(!flicker.update(true, 0), "flicker starts");
  check(!flicker.update(false, 1500), "back on the captured screen");
  check(!flicker.update(true, 2000), "flicker again: the wait restarts");
  check(!flicker.update(true, 3999), "restarted wait not elapsed");
  check(flicker.update(true, 4000), "restarted wait elapsed");
}

}  // namespace

int main() {
  focus_gate();
  hook_budget();
  stall_watch();
  screen_follow();
  if (failures) {
    std::printf("%d failure(s)\n", failures);
    return 1;
  }
  std::printf("capture_rules: all passed\n");
  return 0;
}
