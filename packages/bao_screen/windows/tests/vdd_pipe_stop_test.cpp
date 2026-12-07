// Isolated pipe regression fixture. No service or real PnP operations.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <setupapi.h>

namespace {
HDEVINFO WINAPI TestGetClassDevsW(const GUID*, PCWSTR, HWND, DWORD);
BOOL WINAPI TestEnumDeviceInfo(HDEVINFO, DWORD, PSP_DEVINFO_DATA);
BOOL WINAPI TestGetDeviceRegistryPropertyW(HDEVINFO, PSP_DEVINFO_DATA, DWORD,
                                           PDWORD, PBYTE, DWORD, PDWORD);
BOOL WINAPI TestDestroyDeviceInfoList(HDEVINFO);
BOOL WINAPI TestCallClassInstaller(DI_FUNCTION, HDEVINFO, PSP_DEVINFO_DATA);
bool g_privacy_pending = false;
int g_privacy_state_queries = 0;
int g_vdd_queries = 0;
enum class TestDeviceMode {
  kCreateFailure,
  kEmpty,
  kEnumFailure,
  kOneNode,
  kRemoveFailure,
  kEnumFailureAfterNode,
};
TestDeviceMode g_device_mode = TestDeviceMode::kEmpty;
int g_remove_calls = 0;
HANDLE g_test_privacy_mutex = nullptr;
void Require(bool condition, const char* description);
}
#define BAOCODE_PRIVACY_DISPLAY_MUTEX_NAME \
  L"Local\\BaoCodePrivacyDisplayGuard-vdd_pipe_stop_test"
#define SetupDiGetClassDevsW TestGetClassDevsW
#define SetupDiEnumDeviceInfo TestEnumDeviceInfo
#define SetupDiGetDeviceRegistryPropertyW TestGetDeviceRegistryPropertyW
#define SetupDiDestroyDeviceInfoList TestDestroyDeviceInfoList
#define SetupDiCallClassInstaller TestCallClassInstaller
#define wmain BaoCodeVddHelperEntryPointForTest
#include "../vdd_helper.cpp"
#undef wmain
#undef SetupDiCallClassInstaller
#undef SetupDiDestroyDeviceInfoList
#undef SetupDiGetDeviceRegistryPropertyW
#undef SetupDiEnumDeviceInfo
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
bool RemoveSecureCaptureServiceFiles() { return true; }
void RunSecureCaptureBroker(HANDLE) { std::abort(); }
bool WaitForSecurePrivacyRestore() {
  return !g_privacy_pending;
}
bool IsSecurePrivacyRestorePending() {
  ++g_privacy_state_queries;
  return g_privacy_pending;
}
}  // namespace bao_screen

namespace {

int g_checks = 0;
int g_failures = 0;

HDEVINFO WINAPI TestGetClassDevsW(const GUID*, PCWSTR, HWND, DWORD) {
  ++g_vdd_queries;
  if (g_device_mode == TestDeviceMode::kCreateFailure) {
    SetLastError(ERROR_ACCESS_DENIED);
    return INVALID_HANDLE_VALUE;
  }
  SetLastError(ERROR_SUCCESS);
  return reinterpret_cast<HDEVINFO>(static_cast<uintptr_t>(1));
}

BOOL WINAPI TestEnumDeviceInfo(HDEVINFO, DWORD index, PSP_DEVINFO_DATA data) {
  if ((g_device_mode == TestDeviceMode::kOneNode ||
       g_device_mode == TestDeviceMode::kRemoveFailure ||
       g_device_mode == TestDeviceMode::kEnumFailureAfterNode) &&
      index == 0) {
    data->DevInst = static_cast<DEVINST>(42);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
  }
  if (g_device_mode == TestDeviceMode::kEnumFailure ||
      (g_device_mode == TestDeviceMode::kEnumFailureAfterNode && index > 0)) {
    SetLastError(ERROR_ACCESS_DENIED);
  } else {
    SetLastError(ERROR_NO_MORE_ITEMS);
  }
  return FALSE;
}

BOOL WINAPI TestGetDeviceRegistryPropertyW(HDEVINFO, PSP_DEVINFO_DATA,
                                           DWORD property, PDWORD reg_type,
                                           PBYTE buffer, DWORD size,
                                           PDWORD required) {
  Require(property == SPDRP_HARDWAREID,
          "query only the hardware ID in the device fixture");
  static const wchar_t hardware_id[] = L"Root\\MttVDD\0";
  const DWORD bytes = sizeof(hardware_id);
  if (reg_type) *reg_type = REG_MULTI_SZ;
  if (required) *required = bytes;
  if (!buffer || size < bytes) {
    SetLastError(ERROR_INSUFFICIENT_BUFFER);
    return FALSE;
  }
  std::memcpy(buffer, hardware_id, bytes);
  SetLastError(ERROR_SUCCESS);
  return TRUE;
}

BOOL WINAPI TestDestroyDeviceInfoList(HDEVINFO) {
  SetLastError(ERROR_SUCCESS);
  return TRUE;
}

BOOL WINAPI TestCallClassInstaller(DI_FUNCTION function, HDEVINFO,
                                   PSP_DEVINFO_DATA) {
  Require(function == DIF_REMOVE, "only remove calls use the fixture");
  ++g_remove_calls;
  if (g_device_mode == TestDeviceMode::kRemoveFailure) {
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
  }
  SetLastError(ERROR_SUCCESS);
  return TRUE;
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
  g_privacy_pending = true;
  g_privacy_state_queries = 0;
  g_vdd_queries = 0;
  Check(HandlePipeCommand("DISABLE", owner) ==
            "ERR privacy_recovery_pending\n",
        "pending recovery rejects disable explicitly");
  Check(g_privacy_state_queries == 1 && g_vdd_queries == 0,
        "pending recovery never queries or disables display devices");
  Check(g_owner_pid == owner && g_owner_proc == previous_owner,
        "pending recovery preserves owner and its process handle");
  g_privacy_pending = false;
  SetOwnerPid(0);
}

void TestOwnerCleanupKeepsRetryStateUntilRecovery() {
  const DWORD owner = GetCurrentProcessId();
  Require(SetOwnerPid(owner), "watch current process for VDD cleanup");
  uint64_t generation = 0;
  HANDLE previous_owner = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_owner_mu);
    generation = g_owner_generation;
    previous_owner = g_owner_proc;
  }
  g_device_mode = TestDeviceMode::kEmpty;
  g_privacy_pending = true;
  g_vdd_queries = 0;
  Check(!TryCleanupOwnedVdd(generation),
        "privacy recovery failure keeps VDD cleanup pending");
  Check(!TryCleanupCurrentOwnedVdd(),
        "service stop also preserves owner when recovery is pending");
  Check(g_owner_pid == owner && g_owner_proc == previous_owner,
        "failed recovery preserves owner retry state");
  Check(g_vdd_queries == 0,
        "pending recovery never enumerates devices during watchdog cleanup");

  g_privacy_pending = false;
  Check(TryCleanupOwnedVdd(generation),
        "successful recovery completes VDD cleanup");
  Check(g_owner_pid == 0 && g_owner_proc == nullptr,
        "owner clears only after display cleanup succeeds");
}

void TestHardwareIdMustMatchExactly() {
  Check(IsMttVddHardwareId(L"Root\\MttVDD"),
        "recognize the exact MTT VDD hardware ID");
  Check(IsMttVddHardwareId(L"root\\mttvdd"),
        "hardware ID comparison ignores case");
  Check(!IsMttVddHardwareId(L"Root\\MttVDDBackup"),
        "reject hardware ID suffix matches");
  Check(!IsMttVddHardwareId(L"Vendor\\Root\\MttVDD"),
        "reject hardware ID prefix matches");
}

void TestStopKeepsRetryingUntilOwnerCleanupSucceeds() {
  const DWORD owner = GetCurrentProcessId();
  g_owner_changed_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  Require(g_owner_changed_event != nullptr,
          "create owner-change event for watchdog fixture");
  Require(SetOwnerPid(owner), "watch current process during service stop");
  g_stop_event = CreateEventW(nullptr, TRUE, TRUE, nullptr);
  Require(g_stop_event != nullptr, "create already-signalled stop event");
  g_privacy_pending = true;
  std::thread watchdog(OwnerWatchdogLoop);
  Sleep(3500);
  g_privacy_pending = false;
  watchdog.join();
  Check(g_owner_pid == 0 && g_owner_proc == nullptr,
        "service stop waits for cleanup before releasing owner state");
  CloseHandle(g_stop_event);
  g_stop_event = nullptr;
  CloseHandle(g_owner_changed_event);
  g_owner_changed_event = nullptr;
}

void TestPrivacyMutexBusyRejectsDeviceCommand() {
  const DWORD owner = GetCurrentProcessId();
  Require(SetOwnerPid(owner), "assign owner before privacy mutex busy check");
  TestHandle ready(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  TestHandle release(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  Require(ready.value && release.value, "create mutex fixture events");
  std::atomic<DWORD> mutex_wait{WAIT_FAILED};
  std::thread holder([&]() {
    mutex_wait.store(WaitForSingleObject(g_test_privacy_mutex, 0));
    SetEvent(ready.value);
    if (mutex_wait.load() == WAIT_OBJECT_0) {
      WaitForSingleObject(release.value, 2000);
      ReleaseMutex(g_test_privacy_mutex);
    }
  });
  Require(WaitForSingleObject(ready.value, 1000) == WAIT_OBJECT_0 &&
              mutex_wait.load() == WAIT_OBJECT_0,
          "another thread owns the shared privacy mutex");
  const int queries_before = g_vdd_queries;
  const int state_queries_before = g_privacy_state_queries;
  const ULONGLONG started = GetTickCount64();
  const std::string response = HandlePipeCommand("DISABLE", owner);
  const ULONGLONG elapsed = GetTickCount64() - started;
  Check(response == "ERR privacy_display_busy\n",
        "busy privacy mutex rejects device transition");
  Check(HandlePipeCommand("ENABLE", owner) ==
            "ERR privacy_display_busy\n",
        "busy privacy mutex rejects ENABLE before touching the device");
  uint64_t owner_generation = 0;
  {
    std::lock_guard<std::mutex> lock(g_owner_mu);
    owner_generation = g_owner_generation;
  }
  Check(!TryCleanupOwnedVdd(owner_generation),
        "busy privacy mutex defers watchdog cleanup for retry");
  Check(elapsed < 100,
        "busy privacy mutex rejects without blocking pipe service");
  Check(g_vdd_queries == queries_before &&
            g_privacy_state_queries == state_queries_before,
        "busy privacy mutex is checked before recovery or device state");
  Check(g_owner_pid == owner,
        "busy privacy mutex preserves watchdog owner state");
  SetEvent(release.value);
  holder.join();
  SetOwnerPid(0);
}

void TestDeviceEnumerationResultsArePropagated() {
  g_device_mode = TestDeviceMode::kEmpty;
  Check(HandlePipeCommand("STATUS", 0) ==
            "OK installed=0 enabled=0 started=0\n",
        "successful empty device enumeration reports no installed VDD");
  Check(DisableAllVddNodes(),
        "successful empty device enumeration permits no-op disable");

  g_device_mode = TestDeviceMode::kCreateFailure;
  Check(HandlePipeCommand("STATUS", 0) == "ERR status_query_failed\n",
        "device set creation failure propagates through STATUS");
  Check(!DisableAllVddNodes(),
        "device set creation failure does not report successful disable");

  g_device_mode = TestDeviceMode::kEnumFailure;
  Check(HandlePipeCommand("STATUS", 0) == "ERR status_query_failed\n",
        "unexpected enumeration failure differs from an empty device list");
  Check(!DisableAllVddNodes(),
        "unexpected enumeration failure does not report successful disable");

  const DWORD owner = GetCurrentProcessId();
  Require(SetOwnerPid(owner), "assign owner before enumeration failure");
  HANDLE previous_owner = g_owner_proc;
  Check(HandlePipeCommand("DISABLE", owner) == "ERR disable_failed\n",
        "DISABLE reports enumeration failure");
  Check(g_owner_pid == owner && g_owner_proc == previous_owner,
        "enumeration failure preserves owner retry state");
  g_device_mode = TestDeviceMode::kEmpty;
  Check(HandlePipeCommand("DISABLE", owner) == "OK enabled=0\n",
        "successful empty enumeration completes disable");
  Check(g_owner_pid == 0 && g_owner_proc == nullptr,
        "owner clears after successful empty enumeration");
}

void TestDeviceRemovalFailuresArePropagated() {
  g_device_mode = TestDeviceMode::kEmpty;
  Check(RemoveExtraVddNodes(true),
        "successful empty enumeration permits no-op removal");

  g_device_mode = TestDeviceMode::kEnumFailure;
  Check(!RemoveExtraVddNodes(true),
        "unexpected enumeration termination fails removal");

  g_device_mode = TestDeviceMode::kEnumFailureAfterNode;
  Check(!RemoveExtraVddNodes(true),
        "enumeration failure after a matching node fails removal");

  g_device_mode = TestDeviceMode::kRemoveFailure;
  g_remove_calls = 0;
  Check(!RemoveExtraVddNodes(true),
        "DIF_REMOVE failure propagates to the installer");
  Check(g_remove_calls == 1,
        "DIF_REMOVE fixture observed the requested node removal");
  g_device_mode = TestDeviceMode::kEmpty;
}

}  // namespace

int wmain() {
  g_test_privacy_mutex = CreateMutexW(
      nullptr, FALSE, kPrivacyDisplayMutexName);
  Require(g_test_privacy_mutex != nullptr,
          "create isolated privacy mutex before guarded commands");
  TestHardwareIdMustMatchExactly();
  TestDeviceEnumerationResultsArePropagated();
  TestDeviceRemovalFailuresArePropagated();
  TestOwnerCleanupKeepsRetryStateUntilRecovery();
  TestStopKeepsRetryingUntilOwnerCleanupSucceeds();
  TestPendingPrivacyRejectsDisable();
  TestPrivacyMutexBusyRejectsDeviceCommand();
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
  CloseHandle(g_test_privacy_mutex);
  return g_failures ? 1 : 0;
}
