// Private local pipes only: no service mutation, capture, or display changes.
// Including the client exercises its private connection policy directly.
#include "../secure_capture_client.cpp"

#include <cstdlib>
#include <iostream>
#include <thread>

namespace {
int service_queries = 0;

bool RunningService() {
  ++service_queries;
  return true;
}

bool StoppedService() {
  ++service_queries;
  return false;
}

bool StoppingService() {
  return ++service_queries < 2;
}

void Check(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    std::exit(1);
  }
}

std::wstring PipeName(const wchar_t* suffix) {
  return L"\\\\.\\pipe\\BaoCodePrivacyClientTest-" +
      std::to_wstring(GetCurrentProcessId()) + L"-" +
      std::to_wstring(GetTickCount64()) + L"-" + suffix;
}

HANDLE CreateTestPipe(const std::wstring& name) {
  return CreateNamedPipeW(name.c_str(),
      PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT |
          PIPE_REJECT_REMOTE_CLIENTS,
      1, 512, 512, 0, nullptr);
}
}  // namespace

int main() {
  using namespace bao_screen;
  Check(TransientControlPipeError(ERROR_FILE_NOT_FOUND) &&
        TransientControlPipeError(ERROR_PIPE_BUSY) &&
        TransientControlPipeError(ERROR_SEM_TIMEOUT), "startup transient errors");
  Check(!TransientControlPipeError(ERROR_ACCESS_DENIED) &&
        !TransientControlPipeError(ERROR_INVALID_NAME) &&
        !TransientControlPipeError(ERROR_BROKEN_PIPE), "permanent errors fail immediately");
  Check(ControlReplyTimeout(SecureCaptureCommand::kPrivacyStop) == 30000 &&
        ControlReplyTimeout(SecureCaptureCommand::kPrivacyStart) == 15000 &&
        ControlReplyTimeout(SecureCaptureCommand::kPrivacyInspect) == 15000 &&
        ControlReplyTimeout(SecureCaptureCommand::kStop) == 1000 &&
        ControlReplyTimeout(SecureCaptureCommand::kStart) == 4000,
        "command reply budgets");

  std::string error;
  const std::wstring delayed_name = PipeName(L"delayed");
  HANDLE delayed_server = INVALID_HANDLE_VALUE;
  service_queries = 0;
  std::thread server([&] {
    Sleep(250);
    delayed_server = CreateTestPipe(delayed_name);
  });
  ULONGLONG started = GetTickCount64();
  ScopedHandle delayed(OpenControlPipe(delayed_name.c_str(), 2000,
                                      RunningService, &error));
  const ULONGLONG delayed_elapsed = GetTickCount64() - started;
  server.join();
  ScopedHandle server_handle(delayed_server);
  Check(!!delayed && !!server_handle && service_queries > 0 &&
        delayed_elapsed >= 200 && delayed_elapsed < 3000,
        "connects when a real local pipe appears after service readiness");

  const std::wstring missing_name = PipeName(L"missing");
  service_queries = 0;
  started = GetTickCount64();
  ScopedHandle stopped(OpenControlPipe(missing_name.c_str(), 15000,
                                      StoppedService, &error));
  Check(!stopped && service_queries == 1 && GetTickCount64() - started < 1000,
        "stopped or absent service does not wait for the startup budget");

  service_queries = 0;
  started = GetTickCount64();
  ScopedHandle expired(OpenControlPipe(missing_name.c_str(), 250,
                                      RunningService, &error));
  const ULONGLONG expired_elapsed = GetTickCount64() - started;
  Check(!expired && service_queries > 0 && expired_elapsed >= 200 &&
        expired_elapsed < 2000 && !error.empty(), "missing pipe wait is bounded");

  service_queries = 0;
  started = GetTickCount64();
  ScopedHandle stopping(OpenControlPipe(missing_name.c_str(), 15000,
                                       StoppingService, &error));
  Check(!stopping && service_queries == 2 && GetTickCount64() - started < 2000,
        "startup wait aborts when service begins stopping");

  service_queries = 0;
  started = GetTickCount64();
  ScopedHandle ordinary(OpenControlPipe(missing_name.c_str(), 0,
                                       RunningService, &error));
  Check(!ordinary && service_queries == 0 && GetTickCount64() - started < 1000,
        "ordinary control commands keep the original connection behavior");

  const std::wstring busy_name = PipeName(L"busy");
  ScopedHandle busy_server(CreateTestPipe(busy_name));
  ScopedHandle occupied(CreateFileW(busy_name.c_str(),
      GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
      FILE_FLAG_OVERLAPPED, nullptr));
  Check(!!busy_server && !!occupied, "private busy pipe fixture");
  service_queries = 0;
  started = GetTickCount64();
  ScopedHandle busy(OpenControlPipe(busy_name.c_str(), 200,
                                   RunningService, &error));
  const ULONGLONG busy_elapsed = GetTickCount64() - started;
  Check(!busy && service_queries > 0 && busy_elapsed >= 150 &&
        busy_elapsed < 2000, "busy real pipe remains within the wait budget");

  std::cout << "privacy_client_wait_test=pass;checks=10\n";
  return 0;
}
