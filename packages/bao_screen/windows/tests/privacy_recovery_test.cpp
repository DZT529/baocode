// Pure recovery scheduling checks. Including the broker keeps its policy private;
// these tests do not start services, query/apply displays, or read recovery files.
#include "../secure_capture_broker.cpp"

#include <cstdlib>
#include <iostream>

namespace {
void Check(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    std::exit(1);
  }
}
}  // namespace

int main() {
  using namespace bao_screen;
  PrivacyGuard guard;
  Check(!PrivacyRecoveryDue(guard, false, 100), "no pending snapshot");
  Check(PrivacyRecoveryDue(guard, true, 100),
        "pending snapshot without a process must recover");

  guard.process.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  Check(!!guard.process, "test event creation");
  Check(!PrivacyRecoveryDue(guard, true, 100),
        "a live guard must not be replaced");
  SetEvent(guard.process.get());
  Check(!PrivacyRecoveryDue(guard, true, 100),
        "an exited process must be consumed before replacement");
  guard.process.reset();

  guard.owned_vdd = true;
  guard.recovery.StartAttempt(100);
  Check(!PrivacyRecoveryDue(guard, true, 1099), "first retry delay");
  Check(PrivacyRecoveryDue(guard, true, 1100), "first retry becomes due");

  PrivacyGuard replacement;
  replacement.recovery = guard.recovery;
  replacement.owned_vdd = guard.owned_vdd;
  replacement.recovery.StartAttempt(1100);
  replacement.recovery.retry_after = 5200;  // A failed launch took time.
  guard = std::move(replacement);  // No process was created by the failed launch.
  Check(guard.recovery.attempts == 2 && guard.owned_vdd,
        "failed replacement retains budget and VDD ownership");
  Check(!PrivacyRecoveryDue(guard, true, 5199),
        "delay survives a failed launch without a process");
  Check(PrivacyRecoveryDue(guard, true, 5200),
        "pending snapshot retries after a failed launch");

  guard.recovery.StartAttempt(5200);
  Check(!PrivacyRecoveryDue(guard, true, 1000000),
        "automatic recovery stops after three attempts");
  guard.recovery = {};  // Explicit Stop starts a new budget.
  Check(PrivacyRecoveryDue(guard, true, 1000000),
        "explicit stop permits a fresh recovery budget");
  guard = PrivacyGuard();  // Completed recovery clears pending ownership/budget.
  Check(!guard.owned_vdd && guard.recovery.attempts == 0 &&
            !PrivacyRecoveryDue(guard, false, 1000000),
        "successful recovery clears the budget and ownership");
  std::cout << "privacy_recovery_test=pass\n";
  return 0;
}
