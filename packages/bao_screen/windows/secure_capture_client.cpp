#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "secure_capture_client.h"
#include "secure_capture_broker.h"

#include <algorithm>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <utility>

namespace bao_screen {
namespace {

class ScopedHandle {
 public:
  explicit ScopedHandle(HANDLE value = nullptr) : value_(value) {}
  ~ScopedHandle() {
    if (value_ && value_ != INVALID_HANDLE_VALUE) CloseHandle(value_);
  }
  ScopedHandle(const ScopedHandle&) = delete;
  ScopedHandle& operator=(const ScopedHandle&) = delete;
  HANDLE get() const { return value_; }
  HANDLE release() { HANDLE h = value_; value_ = nullptr; return h; }
  explicit operator bool() const {
    return value_ && value_ != INVALID_HANDLE_VALUE;
  }
 private:
  HANDLE value_;
};

void SetError(std::string* error, const char* operation, DWORD code) {
  if (error) *error = std::string(operation) + "_" + std::to_string(code);
}

bool TrustedBroker(HANDLE pipe, DWORD* broker_pid, std::string* error) {
  ULONG pid = 0;
  ULONG session = 0;
  if (!GetNamedPipeServerProcessId(pipe, &pid) || !pid ||
      !GetNamedPipeServerSessionId(pipe, &session) || session != 0) {
    SetError(error, "capture_broker_identity", ERROR_ACCESS_DENIED);
    return false;
  }
  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!manager) {
    SetError(error, "capture_scm", GetLastError());
    return false;
  }
  SC_HANDLE service = OpenServiceW(manager, kSecureCaptureServiceName,
                                  SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG);
  CloseServiceHandle(manager);
  if (!service) {
    SetError(error, "capture_service", GetLastError());
    return false;
  }
  SERVICE_STATUS_PROCESS status = {};
  DWORD bytes = 0;
  bool ok = QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
      reinterpret_cast<LPBYTE>(&status), sizeof(status), &bytes) &&
      status.dwCurrentState == SERVICE_RUNNING && status.dwProcessId == pid &&
      status.dwServiceType == SERVICE_WIN32_OWN_PROCESS;
  DWORD needed = 0;
  QueryServiceConfigW(service, nullptr, 0, &needed);
  std::vector<BYTE> config_buffer(needed && needed <= 65536 ? needed : 0);
  if (config_buffer.empty()) ok = false;
  QUERY_SERVICE_CONFIGW* config = config_buffer.empty() ? nullptr :
      reinterpret_cast<QUERY_SERVICE_CONFIGW*>(config_buffer.data());
  if (ok) ok = QueryServiceConfigW(service, config, needed, &needed) != FALSE;
  CloseServiceHandle(service);
  wchar_t windows[MAX_PATH] = {};
  const UINT windows_length = GetSystemWindowsDirectoryW(windows, MAX_PATH);
  if (!windows_length || windows_length >= MAX_PATH) ok = false;
  const std::wstring executable = std::wstring(windows) + L"\\System32\\" +
      kSecureCaptureServiceDirectory + L"\\" + kSecureCaptureHelperFile;
  const std::wstring command = L"\"" + executable + L"\" --service";
  if (ok) {
    // SCM is the authority for the running service's SYSTEM account and PID.
    // A pipe name alone never establishes trust, nor do caller-supplied PIDs.
    ok = config->dwServiceType == SERVICE_WIN32_OWN_PROCESS &&
         config->lpServiceStartName &&
         (_wcsicmp(config->lpServiceStartName, L"LocalSystem") == 0 ||
          _wcsicmp(config->lpServiceStartName, L"NT AUTHORITY\\SYSTEM") == 0) &&
         config->lpBinaryPathName &&
         _wcsicmp(config->lpBinaryPathName, command.c_str()) == 0;
  }
  // An unelevated host cannot necessarily open a SYSTEM service process, even
  // for limited queries. Trust the SCM-owned PID/account/protected image path
  // above, bound to the actual pipe server, without requiring that access.
  if (!ok) {
    SetError(error, "capture_untrusted_broker", ERROR_ACCESS_DENIED);
    return false;
  }
  *broker_pid = pid;
  return true;
}

bool ControlIo(HANDLE pipe, bool write, void* buffer, DWORD size, DWORD timeout,
               std::string* error, DWORD* io_error = nullptr) {
  if (io_error) *io_error = ERROR_SUCCESS;
  ScopedHandle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!event) {
    const DWORD code = GetLastError();
    if (io_error) *io_error = code;
    SetError(error, "capture_event", code);
    return false;
  }
  OVERLAPPED operation = {};
  operation.hEvent = event.get();
  DWORD transferred = 0;
  BOOL ok = write ? WriteFile(pipe, buffer, size, &transferred, &operation)
                  : ReadFile(pipe, buffer, size, &transferred, &operation);
  DWORD code = ok ? ERROR_SUCCESS : GetLastError();
  if (!ok && code == ERROR_IO_PENDING) {
    const DWORD wait = WaitForSingleObject(event.get(), timeout);
    if (wait != WAIT_OBJECT_0) {
      CancelIoEx(pipe, &operation);
      GetOverlappedResult(pipe, &operation, &transferred, TRUE);
      if (io_error) *io_error = ERROR_TIMEOUT;
      SetError(error, "capture_control_timeout", ERROR_TIMEOUT);
      return false;
    }
    ok = GetOverlappedResult(pipe, &operation, &transferred, FALSE);
    code = ok ? ERROR_SUCCESS : GetLastError();
  }
  if (!ok || transferred != size) {
    if (io_error) *io_error = code ? code : ERROR_INVALID_DATA;
    SetError(error, "capture_control_io", code ? code : ERROR_INVALID_DATA);
    return false;
  }
  return true;
}

bool BrokerServiceCanBecomeReady() {
  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!manager) return false;
  SC_HANDLE service = OpenServiceW(manager, kSecureCaptureServiceName,
                                  SERVICE_QUERY_STATUS);
  CloseServiceHandle(manager);
  if (!service) return false;
  SERVICE_STATUS_PROCESS status = {};
  DWORD bytes = 0;
  const bool ready = QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
      reinterpret_cast<LPBYTE>(&status), sizeof(status), &bytes) &&
      (status.dwCurrentState == SERVICE_START_PENDING ||
       status.dwCurrentState == SERVICE_RUNNING);
  CloseServiceHandle(service);
  return ready;
}

bool TransientControlPipeError(DWORD code) {
  return code == ERROR_FILE_NOT_FOUND || code == ERROR_PIPE_BUSY ||
         code == ERROR_SEM_TIMEOUT;
}

HANDLE OpenControlPipe(const wchar_t* name, DWORD ready_timeout,
                       bool (*service_can_be_ready)(), std::string* error) {
  const ULONGLONG started = GetTickCount64();
  DWORD code = ERROR_FILE_NOT_FOUND;
  const char* operation = "capture_service_unavailable";
  for (;;) {
    const ULONGLONG elapsed = GetTickCount64() - started;
    if (ready_timeout && elapsed >= ready_timeout) break;
    const DWORD wait = ready_timeout
        ? static_cast<DWORD>(std::min<ULONGLONG>(500, ready_timeout - elapsed))
        : 500;
    if (WaitNamedPipeW(name, wait)) {
      HANDLE pipe = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
          OPEN_EXISTING,
          FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
          nullptr);
      if (pipe != INVALID_HANDLE_VALUE) return pipe;
      code = GetLastError();
      operation = "capture_control_open";
    } else {
      code = GetLastError();
      operation = "capture_service_unavailable";
    }
    // A service may report RUNNING before startup recovery creates the pipe.
    // Only privacy start/inspect wait for that gap; a stopped service and
    // permanent access/path failures keep their immediate failure behavior.
    if (!ready_timeout || !TransientControlPipeError(code) ||
        !service_can_be_ready()) break;
    const ULONGLONG after_attempt = GetTickCount64() - started;
    if (after_attempt >= ready_timeout) break;
    Sleep(static_cast<DWORD>(
        std::min<ULONGLONG>(100, ready_timeout - after_attempt)));
  }
  SetError(error, operation, code);
  return INVALID_HANDLE_VALUE;
}

DWORD ControlReplyTimeout(SecureCaptureCommand command) {
  if (command == SecureCaptureCommand::kPrivacyStop) return 30000;
  if (command == SecureCaptureCommand::kPrivacyStart ||
      command == SecureCaptureCommand::kPrivacyInspect) return 15000;
  return command == SecureCaptureCommand::kStop ? 1000 : 4000;
}

bool SendControl(const SecureCaptureRequest& request, SecureCaptureReply* reply,
                 DWORD* broker_pid, std::string* error,
                 const void* extra_payload = nullptr, DWORD extra_bytes = 0) {
  const bool wait_for_service =
      request.command == SecureCaptureCommand::kPrivacyStart ||
      request.command == SecureCaptureCommand::kPrivacyInspect ||
      request.command == SecureCaptureCommand::kAutoUnlockStatus ||
      request.command == SecureCaptureCommand::kAutoUnlockSet ||
      request.command == SecureCaptureCommand::kAutoUnlockClear;
  ScopedHandle pipe(OpenControlPipe(kSecureCaptureControlPipe,
      wait_for_service ? 15000 : 0, BrokerServiceCanBecomeReady, error));
  if (!pipe) return false;
  // Identification-only SQOS also prevents an impostor pipe from using our token.
  if (!TrustedBroker(pipe.get(), broker_pid, error)) return false;
  DWORD mode = PIPE_READMODE_MESSAGE;
  if (!SetNamedPipeHandleState(pipe.get(), &mode, nullptr, nullptr)) {
    SetError(error, "capture_control_mode", GetLastError()); return false;
  }
  SecureCaptureRequest copy = request;
  const DWORD timeout = ControlReplyTimeout(request.command);
  if (!ControlIo(pipe.get(), true, &copy, sizeof(copy), timeout, error))
    return false;
  if (extra_payload && extra_bytes &&
      !ControlIo(pipe.get(), true, const_cast<void*>(extra_payload),
                 extra_bytes, timeout, error))
    return false;
  if (!ControlIo(pipe.get(), false, reply, sizeof(*reply), timeout, error))
    return false;
  if (reply->magic != kSecureCaptureControlMagic ||
      reply->version != kSecureCaptureVersion) {
    SetError(error, "capture_reply", ERROR_INVALID_DATA); return false;
  }
  if (reply->error_code) {
    SetError(error, "capture_denied", reply->error_code); return false;
  }
  return true;
}

bool ValidFramePipe(const wchar_t (&name)[128]) {
  const wchar_t* end = wmemchr(name, L'\0', std::size(name));
  if (!end) return false;
  const size_t prefix = std::size(kSecureCaptureFramePipePrefix) - 1;
  if (static_cast<size_t>(end - name) != prefix + 36 ||
      wcsncmp(name, kSecureCaptureFramePipePrefix, prefix) != 0) return false;
  for (size_t i = 0; i < 36; ++i) {
    const wchar_t ch = name[prefix + i];
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (ch != L'-') return false;
    } else if (!((ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f') ||
                  (ch >= L'A' && ch <= L'F'))) return false;
  }
  return true;
}

}  // namespace

bool StartRemotePrivacy(std::wstring* device_name, std::string* error_out,
                        bool lock_on_exit, bool auto_unlock) {
  if (error_out) error_out->clear();
  if (!device_name) {
    SetError(error_out, "privacy_parameters", ERROR_INVALID_PARAMETER);
    return false;
  }
  device_name->clear();
  SecureCaptureRequest request;
  request.command = SecureCaptureCommand::kPrivacyStart;
  request.frame_rate = (lock_on_exit ? kPrivacyFlagLockOnExit : 0u) |
                       (auto_unlock ? kPrivacyFlagAutoUnlock : 0u);
  SecureCaptureReply reply;
  DWORD broker_pid = 0;
  if (!SendControl(request, &reply, &broker_pid, error_out)) {
    return false;
  }
  // Privacy replies reuse frame_pipe for the actual GDI display device name.
  const wchar_t* end = wmemchr(reply.frame_pipe, L'\0',
                               std::size(reply.frame_pipe));
  if (!end || end == reply.frame_pipe ||
      static_cast<size_t>(end - reply.frame_pipe) >=
          std::size(request.device_name)) {
    SetError(error_out, "privacy_device_reply", ERROR_INVALID_DATA);
    return false;
  }
  device_name->assign(reply.frame_pipe,
                      static_cast<size_t>(end - reply.frame_pipe));
  return true;
}

bool StopRemotePrivacy(std::string* error_out) {
  if (error_out) error_out->clear();
  SecureCaptureRequest request;
  request.command = SecureCaptureCommand::kPrivacyStop;
  SecureCaptureReply reply;
  DWORD broker_pid = 0;
  return SendControl(request, &reply, &broker_pid, error_out);
}

bool GetRemoteAutoUnlockStatus(bool* configured, std::wstring* account_out,
                               std::string* error_out) {
  if (error_out) error_out->clear();
  if (!configured) {
    SetError(error_out, "auto_unlock_params", ERROR_INVALID_PARAMETER);
    return false;
  }
  *configured = false;
  if (account_out) account_out->clear();
  SecureCaptureRequest request;
  request.command = SecureCaptureCommand::kAutoUnlockStatus;
  SecureCaptureReply reply;
  DWORD broker_pid = 0;
  if (!SendControl(request, &reply, &broker_pid, error_out)) return false;
  *configured = reply.worker_pid != 0;
  if (account_out && wmemchr(reply.frame_pipe, L'\0', std::size(reply.frame_pipe))) {
    *account_out = reply.frame_pipe;
  }
  return true;
}

bool SetRemoteAutoUnlockCredential(const wchar_t* secret, size_t secret_chars,
                                   bool skip_verify, std::string* error_out) {
  if (error_out) error_out->clear();
  if (!secret || secret_chars == 0 || secret_chars > 256) {
    SetError(error_out, "auto_unlock_params", ERROR_INVALID_PARAMETER);
    return false;
  }
  SecureCaptureRequest request;
  request.command = SecureCaptureCommand::kAutoUnlockSet;
  request.max_width = static_cast<uint32_t>(secret_chars);
  request.max_height = skip_verify ? 1u : 0u;
  SecureCaptureReply reply;
  DWORD broker_pid = 0;
  return SendControl(request, &reply, &broker_pid, error_out, secret,
                     static_cast<DWORD>(secret_chars * sizeof(wchar_t)));
}

bool ClearRemoteAutoUnlockCredential(std::string* error_out) {
  if (error_out) error_out->clear();
  SecureCaptureRequest request;
  request.command = SecureCaptureCommand::kAutoUnlockClear;
  SecureCaptureReply reply;
  DWORD broker_pid = 0;
  return SendControl(request, &reply, &broker_pid, error_out);
}

bool InspectRemotePrivacy(std::wstring* status, std::string* error_out) {
  if (error_out) error_out->clear();
  if (!status) {
    SetError(error_out, "privacy_parameters", ERROR_INVALID_PARAMETER);
    return false;
  }
  status->clear();
  SecureCaptureRequest request;
  request.command = SecureCaptureCommand::kPrivacyInspect;
  SecureCaptureReply reply;
  DWORD broker_pid = 0;
  if (!SendControl(request, &reply, &broker_pid, error_out)) return false;
  const wchar_t* end = wmemchr(reply.frame_pipe, L'\0',
                               std::size(reply.frame_pipe));
  if (!end || end == reply.frame_pipe) {
    SetError(error_out, "privacy_inspect_reply", ERROR_INVALID_DATA);
    return false;
  }
  status->assign(reply.frame_pipe,
                 static_cast<size_t>(end - reply.frame_pipe));
  return true;
}

SecureCaptureClient::~SecureCaptureClient() { Stop(); }

void SecureCaptureClient::CloseInputLocked() {
  if (input_pipe_ != INVALID_HANDLE_VALUE) CloseHandle(input_pipe_);
  input_pipe_ = INVALID_HANDLE_VALUE;
  input_sequence_ = 0;
}

bool SecureCaptureClient::InputRequestLocked(SecureInputCommand command,
    const uint8_t* payload, size_t length, bool local_yielding,
    SecureInputReply* reply_out, std::string* error_out) {
  if (error_out) error_out->clear();
  SecureInputReply reply;
  auto fail = [&](DWORD code, bool transport_error) {
    reply.error_code = code;
    reply.accepted = 0;
    if (reply_out) *reply_out = reply;
    SetError(error_out, "secure_input", code);
    if (transport_error) {
      input_fault_.store(true);
      CloseInputLocked();
    }
    return false;
  };
  if (input_pipe_ == INVALID_HANDLE_VALUE)
    return fail(ERROR_NOT_READY, false);
  if (length > kSecureInputMaxPayload || (length && !payload) ||
      (command == SecureInputCommand::kInject && !length))
    return fail(ERROR_INVALID_PARAMETER, false);
  SecureInputRequest request;
  request.command = command;
  request.payload_size = static_cast<uint32_t>(length);
  request.sequence = ++input_sequence_;
  request.desktop_generation = input_generation_.load();
  request.issued_tick_ms = GetTickCount64();
  request.flags = local_yielding ? kSecureInputLocalYielding : 0;
  if (command == SecureInputCommand::kInject && !request.desktop_generation)
    return fail(ERROR_RETRY, false);
  std::vector<uint8_t> bytes(sizeof(request) + length);
  std::memcpy(bytes.data(), &request, sizeof(request));
  if (length) std::memcpy(bytes.data() + sizeof(request), payload, length);
  DWORD io_error = ERROR_SUCCESS;
  if (!ControlIo(input_pipe_, true, bytes.data(), static_cast<DWORD>(bytes.size()),
                 500, error_out, &io_error) ||
      !ControlIo(input_pipe_, false, &reply, sizeof(reply), 500, error_out, &io_error))
    return fail(io_error ? io_error : ERROR_BROKEN_PIPE, true);
  if (reply.magic != kSecureInputMagic ||
      reply.version != kSecureCaptureVersion ||
      reply.sequence != request.sequence || reply.accepted > 1 ||
      reply.sent > reply.requested || reply.reserved != 0)
    return fail(ERROR_INVALID_DATA, true);
  if (reply_out) *reply_out = reply;
  if (reply.error_code || !reply.accepted) {
    SetError(error_out, "secure_input", reply.error_code ? reply.error_code :
             ERROR_ACCESS_DENIED);
    return false;
  }
  return true;
}

bool SecureCaptureClient::input_ready() {
  // The input handle is installed during Start and only touched while holding
  // input_mutex_. This keeps the capture thread's readiness check race-free
  // with the input method-channel call.
  std::lock_guard<std::mutex> lock(input_mutex_);
  return input_pipe_ != INVALID_HANDLE_VALUE && !input_fault_.load();
}

bool SecureCaptureClient::InjectInput(const uint8_t* payload, size_t length,
    bool local_yielding, SecureInputReply* reply, std::string* error_out) {
  std::lock_guard<std::mutex> lock(input_mutex_);
  // The worker can switch desktops between the first secure frame and the
  // input request. In that window it deliberately returns ERROR_RETRY so the
  // caller does not inject into a stale desktop. Retry only that explicit
  // transition result; transport failures must surface immediately so the
  // capture loop can restart the worker.
  constexpr ULONGLONG kTransitionRetryBudgetMs = 300;
  constexpr DWORD kTransitionRetryDelayMs = 25;
  const ULONGLONG retry_deadline =
      GetTickCount64() + kTransitionRetryBudgetMs;
  SecureInputReply last_reply;
  std::string last_error;
  for (;;) {
    last_reply = {};
    last_error.clear();
    const bool ok = InputRequestLocked(SecureInputCommand::kInject, payload,
                                       length, local_yielding, &last_reply,
                                       &last_error);
    const bool retryable_transition =
        last_reply.error_code == ERROR_RETRY && last_reply.requested == 0 &&
        last_reply.sent == 0 &&
        (last_reply.stage == SecureInputStage::kNone ||
         last_reply.stage == SecureInputStage::kGeneration ||
         last_reply.stage == SecureInputStage::kVerifyDesktop);
    if (ok || !retryable_transition) {
      if (reply) *reply = last_reply;
      if (error_out) *error_out = last_error;
      return ok;
    }
    const ULONGLONG now = GetTickCount64();
    if (now >= retry_deadline) {
      if (reply) *reply = last_reply;
      if (error_out) *error_out = last_error;
      return false;
    }
    const DWORD remaining = static_cast<DWORD>(retry_deadline - now);
    Sleep(std::min<DWORD>(kTransitionRetryDelayMs, remaining));
  }
}

bool SecureCaptureClient::InspectInput(SecureInputDiagnostics* diagnostics,
                                     std::string* error_out) {
  std::lock_guard<std::mutex> lock(input_mutex_);
  SecureInputReply reply;
  const bool ok = InputRequestLocked(SecureInputCommand::kInspect, nullptr, 0,
                                    false, &reply, error_out);
  if (diagnostics) *diagnostics = reply.diagnostics;
  return ok;
}

bool SecureCaptureClient::ReleaseInput(std::string* error_out) {
  std::lock_guard<std::mutex> lock(input_mutex_);
  return InputRequestLocked(SecureInputCommand::kReleaseAll, nullptr, 0, false,
                            nullptr, error_out);
}

void SecureCaptureClient::CloseFrameLocked() {
  if (frame_pipe_ != INVALID_HANDLE_VALUE) {
    if (read_pending_) {
      CancelIoEx(frame_pipe_, &read_operation_);
      DWORD ignored = 0;
      GetOverlappedResult(frame_pipe_, &read_operation_, &ignored, TRUE);
    }
    CloseHandle(frame_pipe_);
    frame_pipe_ = INVALID_HANDLE_VALUE;
  }
  if (read_event_) { CloseHandle(read_event_); read_event_ = nullptr; }
  read_operation_ = {};
  read_pending_ = false;
  reading_payload_ = false;
  header_bytes_ = 0;
  payload_bytes_ = 0;
  read_header_ = {};
  pending_frame_.clear();
  width_ = 0;
  height_ = 0;
  desktop_generation_ = 0;
  input_generation_.store(0);
  last_sequence_ = 0;
}

void SecureCaptureClient::Stop() {
  {
    std::lock_guard<std::mutex> lock(input_mutex_);
    if (input_pipe_ != INVALID_HANDLE_VALUE) {
      // Release acknowledged input before the broker can terminate the worker.
      InputRequestLocked(SecureInputCommand::kReleaseAll, nullptr, 0, false,
                         nullptr, nullptr);
      CloseInputLocked();
    }
  }
  bool send_stop = false;
  HANDLE worker_handle = nullptr;
  {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    send_stop = worker_pid_ != 0;
    if (send_stop) worker_handle = OpenProcess(SYNCHRONIZE, FALSE, worker_pid_);
    CloseFrameLocked();
    worker_pid_ = 0;
  }
  // Closing the frame stream lets the worker unwind and release input even if
  // a broken input pipe prevented the explicit ReleaseAll acknowledgement.
  ScopedHandle worker(worker_handle);
  if (worker) WaitForSingleObject(worker.get(), 2000);
  else if (send_stop) Sleep(2000);  // SYSTEM process DACL may deny SYNCHRONIZE.
  if (send_stop) {
    SecureCaptureRequest request;
    request.command = SecureCaptureCommand::kStop;
    SecureCaptureReply reply;
    DWORD broker_pid = 0;
    SendControl(request, &reply, &broker_pid, nullptr);
  }
}

bool SecureCaptureClient::Start(const WinDisplayInfo& display, int32_t max_width,
                                int32_t max_height, std::string* error_out) {
  Stop();
  input_fault_.store(false);
  if (error_out) error_out->clear();
  if (max_width < 0 || max_height < 0 ||
      max_width > static_cast<int32_t>(kSecureCaptureMaxDimension) ||
      max_height > static_cast<int32_t>(kSecureCaptureMaxDimension) ||
      max_width == 1 || max_height == 1 ||
      display.device_name.size() >= std::size(SecureCaptureRequest{}.device_name)) {
    SetError(error_out, "capture_parameters", ERROR_INVALID_PARAMETER);
    return false;
  }
  SecureCaptureRequest request;
  request.max_width = static_cast<uint32_t>(max_width & ~1);
  request.max_height = static_cast<uint32_t>(max_height & ~1);
  request.frame_rate = 60;
  wcscpy_s(request.device_name, display.device_name.c_str());
  SecureCaptureReply reply;
  DWORD broker_pid = 0;
  if (!SendControl(request, &reply, &broker_pid, error_out)) {
    if (broker_pid) {
      SecureCaptureRequest stop;
      stop.command = SecureCaptureCommand::kStop;
      SecureCaptureReply ignored;
      SendControl(stop, &ignored, &broker_pid, nullptr);
    }
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    // Remember the successful START even if its frame-pipe handshake later fails.
    worker_pid_ = reply.worker_pid;
    configured_max_width_ = request.max_width;
    configured_max_height_ = request.max_height;
  }
  auto failed = [&]() { Stop(); return false; };
  if (!reply.worker_pid || reply.worker_pid == broker_pid ||
      reply.worker_pid == GetCurrentProcessId() || !ValidFramePipe(reply.frame_pipe)) {
    // A malformed successful START still belongs only to this host's STOP scope.
    SecureCaptureRequest stop;
    stop.command = SecureCaptureCommand::kStop;
    SecureCaptureReply ignored;
    SendControl(stop, &ignored, &broker_pid, nullptr);
    SetError(error_out, "capture_worker_reply", ERROR_INVALID_DATA);
    return failed();
  }
  HANDLE pipe = INVALID_HANDLE_VALUE;
  const ULONGLONG deadline = GetTickCount64() + 2500;
  do {
    pipe = CreateFileW(reply.frame_pipe, GENERIC_READ, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
        nullptr);
    if (pipe != INVALID_HANDLE_VALUE) break;
    const DWORD code = GetLastError();
    if (code != ERROR_FILE_NOT_FOUND && code != ERROR_PIPE_BUSY) {
      SetError(error_out, "capture_frame_open", code); return failed();
    }
    if (GetTickCount64() >= deadline) break;
    if (!WaitNamedPipeW(reply.frame_pipe, 50) && GetLastError() == ERROR_FILE_NOT_FOUND)
      Sleep(10);
  } while (GetTickCount64() < deadline);
  ScopedHandle opened(pipe);
  if (!opened) {
    SetError(error_out, "capture_frame_timeout", ERROR_TIMEOUT); return failed();
  }
  ULONG actual_pid = 0;
  ULONG actual_session = 0;
  DWORD own_session = 0;
  if (!GetNamedPipeServerProcessId(opened.get(), &actual_pid) ||
      actual_pid != reply.worker_pid ||
      !GetNamedPipeServerSessionId(opened.get(), &actual_session) ||
      !ProcessIdToSessionId(GetCurrentProcessId(), &own_session) ||
      actual_session != own_session) {
    SetError(error_out, "capture_worker_identity", ERROR_ACCESS_DENIED);
    return failed();
  }
  // Byte mode accepts both byte pipes and message pipes without losing fragments.
  DWORD mode = PIPE_READMODE_BYTE;
  // A read-only client may lack FILE_WRITE_ATTRIBUTES; byte mode is the default.
  (void)SetNamedPipeHandleState(opened.get(), &mode, nullptr, nullptr);
  ScopedHandle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!event) { SetError(error_out, "capture_frame_event", GetLastError()); return failed(); }
  const std::wstring input_name = std::wstring(reply.frame_pipe) + kSecureInputPipeSuffix;
  const ULONGLONG input_deadline = GetTickCount64() + 2500;
  do {
    // FILE_GENERIC_WRITE would also grant FILE_CREATE_PIPE_INSTANCE.
    HANDLE handle = CreateFileW(input_name.c_str(), GENERIC_READ | FILE_WRITE_DATA,
        0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
        nullptr);
    if (handle != INVALID_HANDLE_VALUE) {
      std::lock_guard<std::mutex> lock(input_mutex_);
      input_pipe_ = handle;
      break;
    }
    const DWORD code = GetLastError();
    if (code != ERROR_FILE_NOT_FOUND && code != ERROR_PIPE_BUSY) {
      SetError(error_out, "capture_input_open", code); break;
    }
    WaitNamedPipeW(input_name.c_str(), 50);
  } while (GetTickCount64() < input_deadline);
  {
    std::lock_guard<std::mutex> lock(input_mutex_);
    ULONG input_pid = 0;
    ULONG input_session = MAXDWORD;
    if (input_pipe_ == INVALID_HANDLE_VALUE ||
        !GetNamedPipeServerProcessId(input_pipe_, &input_pid) ||
        !GetNamedPipeServerSessionId(input_pipe_, &input_session) ||
        input_pid != reply.worker_pid || input_session != own_session) {
      CloseInputLocked();
      SetError(error_out, "capture_input_identity", ERROR_ACCESS_DENIED);
    }
  }
  // Video remains usable if the separate input handshake is unavailable.
  {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    frame_pipe_ = opened.release();
    read_event_ = event.release();
    read_operation_ = {};
    read_operation_.hEvent = read_event_;
    width_ = 0;
    height_ = 0;
  }
  return true;
}

bool SecureCaptureClient::AcquireFrameNV12(uint32_t timeout_ms,
    std::vector<uint8_t>* out_nv12, bool* had_update, bool* desktop_changed,
    std::string* error_out) {
  if (had_update) *had_update = false;
  if (desktop_changed) *desktop_changed = false;
  if (error_out) error_out->clear();
  if (!out_nv12 || !had_update || !desktop_changed) {
    SetError(error_out, "capture_frame_arguments", ERROR_INVALID_PARAMETER);
    return false;
  }
  std::lock_guard<std::mutex> lock(frame_mutex_);
  auto fail = [&](const char* operation, DWORD code) {
    SetError(error_out, operation, code);
    CloseFrameLocked();
    return false;
  };
  if (frame_pipe_ == INVALID_HANDLE_VALUE)
    return fail("capture_frame_closed", ERROR_INVALID_HANDLE);
  if (input_fault_.load()) return fail("capture_input_lost", ERROR_BROKEN_PIPE);
  // A single acquisition never holds Stop's mutex for an unbounded caller timeout.
  const ULONGLONG deadline = GetTickCount64() + std::min<uint32_t>(timeout_ms, 250);
  for (;;) {
    if (!reading_payload_ && header_bytes_ == sizeof(read_header_)) {
      const auto& header = read_header_;
      if (header.magic != kSecureCaptureFrameMagic ||
          header.version != kSecureCaptureVersion ||
          header.header_size != sizeof(header) ||
          (header.flags & ~(kSecureFrameDesktopChanged | kSecureFrameError)))
        return fail("capture_frame_header", ERROR_INVALID_DATA);
      if ((header.flags & kSecureFrameError) || header.error_code)
        return fail("capture_worker_error", header.error_code ? header.error_code : ERROR_GEN_FAILURE);
      if (header.width <= 0 || header.height <= 0 ||
          (header.width & 1) || (header.height & 1) ||
          header.width > static_cast<int32_t>(kSecureCaptureMaxDimension) ||
          header.height > static_cast<int32_t>(kSecureCaptureMaxDimension) ||
          (configured_max_width_ && static_cast<uint32_t>(header.width) > configured_max_width_) ||
          (configured_max_height_ && static_cast<uint32_t>(header.height) > configured_max_height_))
        return fail("capture_frame_dimensions", ERROR_INVALID_DATA);
      const uint64_t expected = static_cast<uint64_t>(header.width) *
                                static_cast<uint64_t>(header.height) * 3 / 2;
      if (!header.payload_size || header.payload_size != expected ||
          header.payload_size > kSecureCaptureMaxPayload ||
          header.sequence <= last_sequence_ ||
          header.desktop_generation < desktop_generation_ ||
          (last_sequence_ && (header.width != width_ || header.height != height_) &&
           header.desktop_generation == desktop_generation_))
        return fail("capture_frame_layout", ERROR_INVALID_DATA);
      pending_frame_.resize(header.payload_size);
      payload_bytes_ = 0;
      reading_payload_ = true;
    }
    if (reading_payload_ && payload_bytes_ == pending_frame_.size()) {
      *desktop_changed = !last_sequence_ ||
          read_header_.desktop_generation != desktop_generation_ ||
          (read_header_.flags & kSecureFrameDesktopChanged) != 0;
      width_ = read_header_.width;
      height_ = read_header_.height;
      desktop_generation_ = read_header_.desktop_generation;
      input_generation_.store(desktop_generation_);
      last_sequence_ = read_header_.sequence;
      out_nv12->swap(pending_frame_);
      pending_frame_.clear();
      *had_update = true;
      read_header_ = {};
      header_bytes_ = 0;
      payload_bytes_ = 0;
      reading_payload_ = false;
      return true;
    }
    DWORD transferred = 0;
    BOOL ok = FALSE;
    DWORD code = ERROR_SUCCESS;
    if (!read_pending_) {
      read_operation_ = {};
      read_operation_.hEvent = read_event_;
      ResetEvent(read_event_);
      BYTE* destination = reading_payload_ ? pending_frame_.data() + payload_bytes_ :
          reinterpret_cast<BYTE*>(&read_header_) + header_bytes_;
      const size_t remaining = reading_payload_ ? pending_frame_.size() - payload_bytes_ :
                                                  sizeof(read_header_) - header_bytes_;
      ok = ReadFile(frame_pipe_, destination, static_cast<DWORD>(remaining),
                     &transferred, &read_operation_);
      code = ok ? ERROR_SUCCESS : GetLastError();
      if (!ok && code == ERROR_IO_PENDING) read_pending_ = true;
    }
    if (read_pending_) {
      const ULONGLONG now = GetTickCount64();
      const DWORD remaining = now < deadline ? static_cast<DWORD>(deadline - now) : 0;
      const DWORD wait = WaitForSingleObject(read_event_, remaining);
      // Keep the OVERLAPPED, destination and byte counts alive across timeouts.
      if (wait == WAIT_TIMEOUT) return true;
      if (wait != WAIT_OBJECT_0) return fail("capture_frame_wait", GetLastError());
      ok = GetOverlappedResult(frame_pipe_, &read_operation_, &transferred, FALSE);
      code = ok ? ERROR_SUCCESS : GetLastError();
      read_pending_ = false;
    }
    if ((!ok && code != ERROR_MORE_DATA) || !transferred)
      return fail("capture_frame_read", code ? code : ERROR_BROKEN_PIPE);
    if (reading_payload_) payload_bytes_ += transferred;
    else header_bytes_ += transferred;
  }
}

}  // namespace bao_screen
