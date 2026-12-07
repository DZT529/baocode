// Isolated pipe regression fixture. No service or real PnP operations.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <setupapi.h>

namespace {
HDEVINFO WINAPI TestGetClassDevsW(const GUID*, PCWSTR, HWND, DWORD);
bool g_privacy_restored = false;
int g_privacy_waits = 0;
int g_vdd_queries = 0;
}
#define SetupDiGetClassDevsW TestGetClassDevsW
#define wmain BaoCodeVddHelperEntryPointForTest
#include "../vdd_helper.cpp"
#undef wmain
#undef SetupDiGetClassDevsW

#include <cstdlib>

// The included helper's unrelated entry points are linked but never invoked.
namespace bao_screen {
DWORD AuthorizeSecureCaptureHost(const std::wstring&) {
  return ERROR_CALL_NOT_IMPLEMENTED;
}
DWORD StageSecureCaptureServiceBinaries(const std::wstring&, std::wstring*) {
  return ERROR_CALL_NOT_IMPLEMENTED;
}
void RemoveSecureCaptureServiceFiles() {}
void RunSecureCaptureBroker(HANDLE) { std::abort(); }
bool WaitForSecurePrivacyRestore() {
  ++g_privacy_waits;
  return g_privacy_restored;
}
}  // namespace bao_screen

namespace {

int g_checks = 0;
int g_failures = 0;

HDEVINFO WINAPI TestGetClassDevsW(const GUID*, PCWSTR, HWND, DWORD) {
  ++g_vdd_queries;
  SetLastError(ERROR_NO_MORE_ITEMS);
  return INVALID_HANDLE_VALUE;
}

void Check(bool condition, const char* description) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::printf("FAIL %s (error=%lu)\n", description, GetLastError());
  }
}

void Require(bool condition, const char* description) {
  if (!condition) {
    std::printf("FIXTURE_FAILED %s (error=%lu)\n", description,
                GetLastError());
    std::exit(2);
  }
}

struct TestHandle {
  HANDLE value = nullptr;
  TestHandle() = default;
  explicit TestHandle(HANDLE handle) : value(handle) {}
  TestHandle(const TestHandle&) = delete;
  TestHandle& operator=(const TestHandle&) = delete;
  ~TestHandle() { Close(); }
  void Close() {
    if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value);
    value = nullptr;
  }
};

struct TestPipe {
  TestHandle server;
  TestHandle client;
  TestHandle stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};

  TestPipe() {
    static unsigned int next_id = 0;
    const std::wstring name =
        L"\\\\.\\pipe\\BaoCodeVddRegression-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" +
        std::to_wstring(++next_id);
    server.value = CreateNamedPipeW(
        name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT |
            PIPE_REJECT_REMOTE_CLIENTS,
        1, 512, 512, 0, nullptr);
    Require(server.value != INVALID_HANDLE_VALUE && stop.value,
            "create private server and stop event");
    client.value = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                               nullptr, OPEN_EXISTING, 0, nullptr);
    Require(client.value != INVALID_HANDLE_VALUE, "connect private client");
    DWORD mode = PIPE_READMODE_MESSAGE;
    Require(SetNamedPipeHandleState(client.value, &mode, nullptr, nullptr) !=
                FALSE,
            "set client message mode");
    TestHandle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    Require(event.value != nullptr, "create connect event");
    OVERLAPPED operation = {};
    operation.hEvent = event.value;
    const BOOL connected = ConnectNamedPipe(server.value, &operation);
    Require(connected || GetLastError() == ERROR_PIPE_CONNECTED,
            "accept already connected private client");
  }
};

struct ReplyResult {
  bool written = false;
  ULONGLONG elapsed = 0;
};

void SendReply(TestPipe* pipe, std::string response, ReplyResult* result,
               HANDLE written_event = nullptr) {
  const ULONGLONG started = GetTickCount64();
  result->written = ControlPipeIo(
      pipe->server.value, pipe->stop.value, true, response.data(),
      static_cast<DWORD>(response.size()), 2000);
  if (written_event) SetEvent(written_event);
  if (result->written) {
    BYTE unused = 0;
    ControlPipeIo(pipe->server.value, pipe->stop.value, false, &unused,
                  sizeof(unused), 500);
  }
  result->elapsed = GetTickCount64() - started;
  DisconnectNamedPipe(pipe->server.value);
}

void TestDelayedReader(const std::string& expected) {
  TestPipe pipe;
  ReplyResult result;
  std::thread server(SendReply, &pipe, expected, &result, nullptr);
  Sleep(120);
  char reply[256] = {};
  DWORD read = 0;
  const BOOL received =
      ReadFile(pipe.client.value, reply, sizeof(reply), &read, nullptr);
  pipe.client.Close();
  server.join();
  Check(result.written, "ordinary response write succeeded");
  Check(received && std::string(reply, read) == expected,
        "delayed STATUS/ENABLE/DISABLE response arrived intact");
  Check(result.elapsed < 1000, "client close released server promptly");
}

void TestUnreadReply() {
  TestPipe pipe;
  ReplyResult result;
  std::thread server(SendReply, &pipe, "OK installed=1 enabled=1 started=1\n",
                      &result, nullptr);
  server.join();
  Check(result.written, "unread response initially fit pipe buffer");
  Check(result.elapsed >= 350 && result.elapsed < 1500,
        "unread response wait ended at bounded close timeout");
  std::printf("unread_close_ms=%llu\n", result.elapsed);
}

void TestStopDuringClose() {
  TestPipe pipe;
  TestHandle written(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  Require(written.value != nullptr, "create written event");
  ReplyResult result;
  std::thread server(SendReply, &pipe, "OK enabled=0\n", &result,
                      written.value);
  const DWORD phase = WaitForSingleObject(written.value, 1000);
  Sleep(30);
  const ULONGLONG stopped = GetTickCount64();
  SetEvent(pipe.stop.value);
  server.join();
  const ULONGLONG latency = GetTickCount64() - stopped;
  Check(phase == WAIT_OBJECT_0 && result.written,
        "stop fixture reached unread reply close wait");
  Check(latency < 500, "service stop interrupted unread reply close wait");
  std::printf("stop_close_ms=%llu\n", latency);
}

void TestBlockedWrite(bool stop_early) {
  TestPipe pipe;
  TestHandle started(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  Require(started.value != nullptr, "create started event");
  std::string response(1024 * 1024, 'x');
  bool completed = true;
  ULONGLONG elapsed = 0;
  std::thread server([&]() {
    const ULONGLONG began = GetTickCount64();
    SetEvent(started.value);
    completed = ControlPipeIo(
        pipe.server.value, pipe.stop.value, true, response.data(),
        static_cast<DWORD>(response.size()), stop_early ? 2000 : 120);
    elapsed = GetTickCount64() - began;
    DisconnectNamedPipe(pipe.server.value);
  });
  const DWORD phase = WaitForSingleObject(started.value, 1000);
  if (stop_early) {
    Sleep(30);
    SetEvent(pipe.stop.value);
  }
  server.join();
  Check(phase == WAIT_OBJECT_0 && !completed,
        "unread oversized write cancelled without completing");
  Check(stop_early ? elapsed < 500 : elapsed >= 80 && elapsed < 1000,
        stop_early ? "service stop interrupted pending reply write"
                   : "pending reply write respected its timeout");
  std::printf("%s_ms=%llu\n", stop_early ? "stop_write" : "timeout_write",
              elapsed);
}

void TestStoppedOrClosedClient() {
  TestPipe stopped_pipe;
  SetEvent(stopped_pipe.stop.value);
  char reply[] = "OK\n";
  const ULONGLONG started = GetTickCount64();
  Check(!ControlPipeIo(stopped_pipe.server.value, stopped_pipe.stop.value, true,
                       reply, sizeof(reply) - 1, 2000),
        "already signalled stop skips new reply");
  Check(GetTickCount64() - started < 100,
        "already signalled stop returns promptly");
  TestPipe closed_pipe;
  closed_pipe.client.Close();
  Check(!ControlPipeIo(closed_pipe.server.value, closed_pipe.stop.value, true,
                       reply, sizeof(reply) - 1, 2000),
        "closed client returns failure without blocking");
}

void TestPendingPrivacyRejectsDisable() {
  const DWORD owner = GetCurrentProcessId();
  SetOwnerPid(owner);
  Require(g_owner_pid == owner && g_owner_proc,
          "create harmless current-process VDD owner");
  const HANDLE previous_owner = g_owner_proc;
  g_privacy_restored = false;
  g_privacy_waits = 0;
  g_vdd_queries = 0;
  Check(HandlePipeCommand("DISABLE", owner) ==
            "ERR privacy_recovery_pending\n",
        "pending recovery rejects legacy disable explicitly");
  Check(g_privacy_waits == 1 && g_vdd_queries == 0,
        "pending recovery never queries or disables display devices");
  Check(g_owner_pid == owner && g_owner_proc == previous_owner,
        "pending recovery preserves owner and its process handle");
  SetOwnerPid(0);
}

}  // namespace

int wmain() {
  TestPendingPrivacyRejectsDisable();
  TestDelayedReader("OK installed=1 enabled=1 started=1\n");
  TestDelayedReader("OK enabled=1\n");
  TestDelayedReader("OK enabled=0\n");
  TestUnreadReply();
  TestStopDuringClose();
  TestBlockedWrite(true);
  TestBlockedWrite(false);
  TestStoppedOrClosedClient();
  std::printf("vdd_pipe_stop_test=%s;checks=%d;failures=%d\n",
              g_failures ? "fail" : "pass", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
