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

}  // namespace

int main() {
  focus_gate();
  hook_budget();
  if (failures) {
    std::printf("%d failure(s)\n", failures);
    return 1;
  }
  std::printf("capture_rules: all passed\n");
  return 0;
}
