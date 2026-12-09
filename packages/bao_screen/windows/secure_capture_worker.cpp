#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <sddl.h>
#include <wtsapi32.h>

#include "secure_capture_protocol.h"
#include "dxgi_capture.h"
#include "win_input.h"
#include "privacy_display.h"
#include "auto_unlock_credential.h"
#include "privacy_guard_protocol.h"
#include "secure_capture_broker.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <exception>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using bao_screen::SecureCaptureFrameHeader;

constexpr DWORD kDesktopAccess =
    DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_CREATEWINDOW;
// SendInput on an explicitly bound desktop also needs playback access.
// Capture threads retain the smaller access mask above.
constexpr DWORD kInputDesktopAccess = kDesktopAccess | DESKTOP_JOURNALPLAYBACK;
constexpr DWORD kPollMs = 50;
constexpr DWORD kConnectTimeoutMs = 20000;
// A reader throttled to one frame/second can still drain a full packet.
constexpr DWORD kWriteTimeoutMs = 15000;
constexpr DWORD kPipeBufferBytes = 64 * 1024;

class Handle {
 public:
  explicit Handle(HANDLE value = nullptr) : value_(value) {}
  ~Handle() { reset(); }
  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;
  HANDLE get() const { return value_; }
  explicit operator bool() const {
    return value_ && value_ != INVALID_HANDLE_VALUE;
  }
  void reset(HANDLE value = nullptr) {
    if (*this) CloseHandle(value_);
    value_ = value;
  }

 private:
  HANDLE value_;
};

class Desktop {
 public:
  Desktop() = default;
  ~Desktop() { if (value_) CloseDesktop(value_); }
  Desktop(const Desktop&) = delete;
  Desktop& operator=(const Desktop&) = delete;
  HDESK get() const { return value_; }
  void set(HDESK value) {
    if (value_) CloseDesktop(value_);
    value_ = value;
  }
  HDESK release() {
    const HDESK value = value_;
    value_ = nullptr;
    return value;
  }

 private:
  HDESK value_ = nullptr;
};

DWORD LastErrorOr(DWORD fallback) {
  const DWORD error = GetLastError();
  return error == ERROR_SUCCESS ? fallback : error;
}

struct Options {
  std::wstring pipe;
  std::wstring device;
  DWORD host_pid = 0;
  DWORD session = 0;
  DWORD max_width = 0;
  DWORD max_height = 0;
  DWORD fps = 0;
};

bool Number(const wchar_t* text, DWORD maximum, DWORD* value) {
  if (!text || !*text) return false;
  uint64_t result = 0;
  for (const wchar_t* p = text; *p; ++p) {
    if (*p < L'0' || *p > L'9') return false;
    result = result * 10 + static_cast<unsigned>(*p - L'0');
    if (result > maximum) return false;
  }
  *value = static_cast<DWORD>(result);
  return true;
}

bool FramePipeName(const std::wstring& name) {
  const std::wstring prefix = bao_screen::kSecureCaptureFramePipePrefix;
  if (name.compare(0, prefix.size(), prefix) != 0) return false;
  std::wstring guid = name.substr(prefix.size());
  if (guid.size() == 38 && guid.front() == L'{' && guid.back() == L'}') {
    guid = guid.substr(1, 36);
  }
  if (guid.size() != 36) return false;
  for (size_t i = 0; i < guid.size(); ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (guid[i] != L'-') return false;
    } else if (!((guid[i] >= L'0' && guid[i] <= L'9') ||
                 (guid[i] >= L'a' && guid[i] <= L'f') ||
                 (guid[i] >= L'A' && guid[i] <= L'F'))) {
      return false;
    }
  }
  return true;
}

bool ParseOptions(int argc, wchar_t* argv[], Options* options) {
  if (argc != 15) return false;
  unsigned seen = 0;
  for (int i = 1; i < argc; i += 2) {
    unsigned bit = 0;
    const wchar_t* value = argv[i + 1];
    if (std::wcscmp(argv[i], L"--pipe") == 0) {
      bit = 1;
      options->pipe = value;
    } else if (std::wcscmp(argv[i], L"--host-pid") == 0) {
      bit = 2;
      if (!Number(value, MAXDWORD - 1, &options->host_pid) ||
          !options->host_pid) return false;
    } else if (std::wcscmp(argv[i], L"--session") == 0) {
      bit = 4;
      if (!Number(value, MAXDWORD - 1, &options->session) ||
          !options->session) return false;
    } else if (std::wcscmp(argv[i], L"--device") == 0) {
      bit = 8;
      options->device = value;
    } else if (std::wcscmp(argv[i], L"--max-width") == 0) {
      bit = 16;
      if (!Number(value, bao_screen::kSecureCaptureMaxDimension,
                  &options->max_width)) return false;
    } else if (std::wcscmp(argv[i], L"--max-height") == 0) {
      bit = 32;
      if (!Number(value, bao_screen::kSecureCaptureMaxDimension,
                  &options->max_height)) return false;
    } else if (std::wcscmp(argv[i], L"--fps") == 0) {
      bit = 64;
      if (!Number(value, 60, &options->fps) || !options->fps) return false;
    } else {
      return false;
    }
    if ((seen & bit) != 0) return false;
    seen |= bit;
  }
  const wchar_t device_prefix[] = L"\\\\.\\DISPLAY";
  const size_t prefix_length = std::size(device_prefix) - 1;
  DWORD display_number = 0;
  return seen == 127 && FramePipeName(options->pipe) &&
         options->device.size() < 32 &&
         options->device.size() > prefix_length &&
         _wcsnicmp(options->device.c_str(), device_prefix, prefix_length) == 0 &&
         Number(options->device.c_str() + prefix_length, MAXDWORD,
                &display_number) && display_number != 0;
}

template <typename T>
DWORD TokenValue(HANDLE token, TOKEN_INFORMATION_CLASS kind, T* value) {
  DWORD needed = 0;
  if (!GetTokenInformation(token, kind, value, sizeof(T), &needed)) {
    return LastErrorOr(ERROR_INVALID_DATA);
  }
  return needed >= sizeof(T) ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}

DWORD TokenBuffer(HANDLE token, TOKEN_INFORMATION_CLASS kind,
                  std::vector<BYTE>* buffer) {
  DWORD needed = 0;
  GetTokenInformation(token, kind, nullptr, 0, &needed);
  if (!needed) return LastErrorOr(ERROR_INVALID_DATA);
  buffer->resize(needed);
  if (!GetTokenInformation(token, kind, buffer->data(), needed, &needed)) {
    return LastErrorOr(ERROR_INVALID_DATA);
  }
  return ERROR_SUCCESS;
}

DWORD ObjectName(HANDLE object, std::wstring* name) {
  DWORD needed = 0;
  GetUserObjectInformationW(object, UOI_NAME, nullptr, 0, &needed);
  if (!needed) return LastErrorOr(ERROR_INVALID_DATA);
  std::vector<wchar_t> buffer(needed / sizeof(wchar_t) + 1, L'\0');
  if (!GetUserObjectInformationW(object, UOI_NAME, buffer.data(), needed,
                                  &needed)) {
    return LastErrorOr(ERROR_INVALID_DATA);
  }
  name->assign(buffer.data());
  return name->empty() ? ERROR_INVALID_DATA : ERROR_SUCCESS;
}

template <typename T>
DWORD SessionValue(DWORD session, WTS_INFO_CLASS kind, T* value) {
  LPWSTR buffer = nullptr;
  DWORD bytes = 0;
  if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, kind,
                                    &buffer, &bytes)) {
    return LastErrorOr(ERROR_CTX_WINSTATION_ACCESS_DENIED);
  }
  const bool valid = buffer && bytes >= sizeof(T);
  if (valid) std::memcpy(value, buffer, sizeof(T));
  if (buffer) WTSFreeMemory(buffer);
  return valid ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}

DWORD ConsoleSession(DWORD session) {
  if (!session || session == MAXDWORD ||
      WTSGetActiveConsoleSessionId() != session) {
    return ERROR_CTX_WINSTATION_NOT_FOUND;
  }
  USHORT protocol = 0xffff;
  WTS_CONNECTSTATE_CLASS state = WTSDown;
  DWORD error = SessionValue(session, WTSClientProtocolType, &protocol);
  if (error != ERROR_SUCCESS) return error;
  error = SessionValue(session, WTSConnectState, &state);
  if (error != ERROR_SUCCESS) return error;
  return protocol == 0 && state == WTSActive
             ? ERROR_SUCCESS : ERROR_CTX_WINSTATION_ACCESS_DENIED;
}

DWORD ValidateWorker(DWORD session) {
  HANDLE raw_token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token)) {
    return LastErrorOr(ERROR_ACCESS_DENIED);
  }
  Handle token(raw_token);
  std::vector<BYTE> user;
  DWORD error = TokenBuffer(token.get(), TokenUser, &user);
  if (error != ERROR_SUCCESS) return error;
  if (!IsWellKnownSid(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid,
                       WinLocalSystemSid)) return ERROR_ACCESS_DENIED;
  TOKEN_TYPE type = TokenImpersonation;
  DWORD token_session = MAXDWORD;
  DWORD process_session = MAXDWORD;
  error = TokenValue(token.get(), TokenType, &type);
  if (error != ERROR_SUCCESS) return error;
  error = TokenValue(token.get(), TokenSessionId, &token_session);
  if (error != ERROR_SUCCESS) return error;
  if (!ProcessIdToSessionId(GetCurrentProcessId(), &process_session)) {
    return LastErrorOr(ERROR_ACCESS_DENIED);
  }
  if (type != TokenPrimary || token_session != session ||
      process_session != session) return ERROR_ACCESS_DENIED;
  HANDLE raw_thread_token = nullptr;
  if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &raw_thread_token)) {
    Handle thread_token(raw_thread_token);
    return ERROR_ACCESS_DENIED;
  }
  if (GetLastError() != ERROR_NO_TOKEN) return ERROR_ACCESS_DENIED;
  std::wstring station;
  error = ObjectName(GetProcessWindowStation(), &station);
  if (error != ERROR_SUCCESS) return error;
  if (_wcsicmp(station.c_str(), L"WinSta0") != 0) return ERROR_ACCESS_DENIED;
  return ConsoleSession(session);
}

DWORD RunUserSessionLock(int argc, wchar_t* argv[]) {
  DWORD session = 0;
  if (argc != 3 || !Number(argv[2], MAXDWORD - 1, &session) || !session)
    return ERROR_INVALID_PARAMETER;
  HANDLE raw_token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token))
    return LastErrorOr(ERROR_ACCESS_DENIED);
  Handle token(raw_token);
  std::vector<BYTE> user;
  DWORD error = TokenBuffer(token.get(), TokenUser, &user);
  if (error) return error;
  if (IsWellKnownSid(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid,
                     WinLocalSystemSid)) return ERROR_ACCESS_DENIED;
  TOKEN_TYPE type = TokenImpersonation;
  DWORD token_session = MAXDWORD, process_session = MAXDWORD;
  error = TokenValue(token.get(), TokenType, &type);
  if (error) return error;
  error = TokenValue(token.get(), TokenSessionId, &token_session);
  if (error) return error;
  if (!ProcessIdToSessionId(GetCurrentProcessId(), &process_session))
    return LastErrorOr(ERROR_ACCESS_DENIED);
  if (type != TokenPrimary || token_session != session ||
      process_session != session) return ERROR_ACCESS_DENIED;
  HANDLE raw_thread_token = nullptr;
  if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &raw_thread_token)) {
    Handle thread_token(raw_thread_token);
    return ERROR_ACCESS_DENIED;
  }
  if (GetLastError() != ERROR_NO_TOKEN) return ERROR_ACCESS_DENIED;
  std::wstring station;
  error = ObjectName(GetProcessWindowStation(), &station);
  if (error) return error;
  if (_wcsicmp(station.c_str(), L"WinSta0") != 0) return ERROR_ACCESS_DENIED;
  std::wstring desktop;
  error = ObjectName(GetThreadDesktop(GetCurrentThreadId()), &desktop);
  if (error) return error;
  if (_wcsicmp(desktop.c_str(), L"Default") != 0) return ERROR_ACCESS_DENIED;
  error = ConsoleSession(session);
  if (error) return error;
  // This entry point grants no recovery/capture access. It only locks the
  // caller's own active interactive console session.
  return LockWorkStation() ? ERROR_SUCCESS : LastErrorOr(ERROR_ACCESS_DENIED);
}

DWORD CopyTokenSid(PSID sid, std::vector<BYTE>* destination) {
  if (!IsValidSid(sid)) return ERROR_INVALID_SID;
  const DWORD bytes = GetLengthSid(sid);
  destination->resize(bytes);
  if (!CopySid(bytes, destination->data(), sid)) {
    return LastErrorOr(ERROR_INVALID_SID);
  }
  return ERROR_SUCCESS;
}

struct BoundHost {
  Handle process;
  DWORD pid = 0;
  DWORD session = 0;
  ULONGLONG last_session_check = 0;
  std::vector<BYTE> user_sid;
  std::vector<BYTE> logon_sid;
  std::mutex check_mutex;

  DWORD Check() {
    std::lock_guard<std::mutex> lock(check_mutex);
    const DWORD wait = WaitForSingleObject(process.get(), 0);
    if (wait != WAIT_TIMEOUT) {
      return wait == WAIT_OBJECT_0 ? ERROR_PROCESS_ABORTED
                                  : LastErrorOr(ERROR_INVALID_HANDLE);
    }
    DWORD current_session = MAXDWORD;
    if (GetProcessId(process.get()) != pid ||
        !ProcessIdToSessionId(pid, &current_session) ||
        current_session != session ||
        WTSGetActiveConsoleSessionId() != session) return ERROR_ACCESS_DENIED;
    const ULONGLONG now = GetTickCount64();
    if (!last_session_check || now - last_session_check >= 250) {
      const DWORD error = ConsoleSession(session);
      if (error != ERROR_SUCCESS) return error;
      last_session_check = now;
    }
    return WaitForSingleObject(process.get(), 0) == WAIT_TIMEOUT
               ? ERROR_SUCCESS : ERROR_PROCESS_ABORTED;
  }

  DWORD Bind(const Options& options) {
    pid = options.host_pid;
    session = options.session;
    if (pid == GetCurrentProcessId()) return ERROR_INVALID_PARAMETER;
    // Keep this process object alive for the whole connection, not just its PID.
    process.reset(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                              FALSE, pid));
    if (!process) return LastErrorOr(ERROR_ACCESS_DENIED);
    DWORD error = Check();
    if (error != ERROR_SUCCESS) return error;
    HANDLE raw_token = nullptr;
    if (!OpenProcessToken(process.get(), TOKEN_QUERY, &raw_token)) {
      return LastErrorOr(ERROR_ACCESS_DENIED);
    }
    Handle token(raw_token);
    DWORD token_session = MAXDWORD;
    error = TokenValue(token.get(), TokenSessionId, &token_session);
    if (error != ERROR_SUCCESS) return error;
    if (token_session != session) return ERROR_ACCESS_DENIED;
    std::vector<BYTE> buffer;
    error = TokenBuffer(token.get(), TokenUser, &buffer);
    if (error != ERROR_SUCCESS) return error;
    error = CopyTokenSid(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid,
                         &user_sid);
    if (error != ERROR_SUCCESS) return error;
    error = TokenBuffer(token.get(), TokenGroups, &buffer);
    if (error != ERROR_SUCCESS) return error;
    const auto* groups = reinterpret_cast<const TOKEN_GROUPS*>(buffer.data());
    for (DWORD i = 0; i < groups->GroupCount; ++i) {
      if ((groups->Groups[i].Attributes & SE_GROUP_LOGON_ID) == SE_GROUP_LOGON_ID) {
        error = CopyTokenSid(groups->Groups[i].Sid, &logon_sid);
        if (error != ERROR_SUCCESS) return error;
        break;
      }
    }
    return Check();
  }
};

DWORD CreateFramePipe(const Options& options, const BoundHost& host,
                      Handle* pipe, bool input = false) {
  BYTE system_sid[SECURITY_MAX_SID_SIZE] = {};
  DWORD system_bytes = sizeof(system_sid);
  if (!CreateWellKnownSid(WinLocalSystemSid, nullptr, system_sid,
                           &system_bytes)) return LastErrorOr(ERROR_INVALID_SID);
  const size_t ace_base = sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD);
  const size_t acl_bytes = sizeof(ACL) + ace_base * 3 + system_bytes +
                           host.user_sid.size() + host.logon_sid.size();
  std::vector<BYTE> acl_buffer(acl_bytes);
  auto* acl = reinterpret_cast<ACL*>(acl_buffer.data());
  // FILE_GENERIC_WRITE also grants FILE_CREATE_PIPE_INSTANCE. The host only
  // needs to read replies and write request bytes on the input connection.
  const DWORD host_access = FILE_GENERIC_READ | (input ? FILE_WRITE_DATA : 0);
  if (!InitializeAcl(acl, static_cast<DWORD>(acl_bytes), ACL_REVISION) ||
      !AddAccessAllowedAceEx(acl, ACL_REVISION, 0, FILE_ALL_ACCESS, system_sid) ||
      !AddAccessAllowedAceEx(acl, ACL_REVISION, 0, host_access,
                             const_cast<BYTE*>(host.user_sid.data()))) {
    return LastErrorOr(ERROR_INVALID_ACL);
  }
  if (!host.logon_sid.empty() &&
      !AddAccessAllowedAceEx(acl, ACL_REVISION, 0, host_access,
                             const_cast<BYTE*>(host.logon_sid.data()))) {
    return LastErrorOr(ERROR_INVALID_ACL);
  }
  SECURITY_DESCRIPTOR descriptor = {};
  if (!InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) ||
      !SetSecurityDescriptorOwner(&descriptor, system_sid, FALSE) ||
      !SetSecurityDescriptorGroup(&descriptor, system_sid, FALSE) ||
      !SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE) ||
      !SetSecurityDescriptorControl(&descriptor, SE_DACL_PROTECTED,
                                     SE_DACL_PROTECTED)) {
    return LastErrorOr(ERROR_INVALID_SECURITY_DESCR);
  }
  SECURITY_ATTRIBUTES attributes = {};
  attributes.nLength = sizeof(attributes);
  attributes.lpSecurityDescriptor = &descriptor;
  attributes.bInheritHandle = FALSE;
  const std::wstring name = input
      ? options.pipe + bao_screen::kSecureInputPipeSuffix : options.pipe;
  pipe->reset(CreateNamedPipeW(
      name.c_str(), (input ? PIPE_ACCESS_DUPLEX : PIPE_ACCESS_OUTBOUND) |
                        FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
      1, kPipeBufferBytes, input ? kPipeBufferBytes : 0,
      kConnectTimeoutMs, &attributes));
  return *pipe ? ERROR_SUCCESS : LastErrorOr(ERROR_ACCESS_DENIED);
}

// Compare names on this process's validated WinSta0; the opened capture HDESK
// remains owned until its attached thread has completely exited.
DWORD InputDesktopName(std::wstring* name) {
  Desktop desktop;
  desktop.set(OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS));
  if (!desktop.get()) return LastErrorOr(ERROR_ACCESS_DENIED);
  return ObjectName(desktop.get(), name);
}

struct Frame {
  int32_t width = 0;
  int32_t height = 0;
  uint64_t tick = 0;
  std::vector<uint8_t> pixels;
};

struct CaptureResult {
  DWORD error = ERROR_SUCCESS;
  bool desktop_changed = false;
};

DWORD CaptureError(const std::string& message) {
  const size_t position = message.find("hr=0x");
  if (position != std::string::npos) {
    const unsigned long value = std::strtoul(message.c_str() + position + 5,
                                            nullptr, 16);
    if (value != 0) return static_cast<DWORD>(value);
  }
  return ERROR_GEN_FAILURE;
}

bool FindDisplay(const std::wstring& name, bao_screen::WinDisplayInfo* result) {
  for (const auto& display : bao_screen::EnumerateDisplays(nullptr)) {
    if (_wcsicmp(display.device_name.c_str(), name.c_str()) == 0) {
      *result = display;
      return true;
    }
  }
  // DXGI may expose no outputs on the secure desktop. Only fall back to an
  // attached Win32 display with the requested stable device name.
  for (DWORD i = 0;; ++i) {
    DISPLAY_DEVICEW device = {};
    device.cb = sizeof(device);
    if (!EnumDisplayDevicesW(nullptr, i, &device, 0)) break;
    if (_wcsicmp(device.DeviceName, name.c_str()) != 0 ||
        !(device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) continue;
    DEVMODEW mode = {};
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsExW(name.c_str(), ENUM_CURRENT_SETTINGS, &mode, 0) ||
        mode.dmPelsWidth == 0 || mode.dmPelsHeight == 0 ||
        mode.dmPelsWidth > INT_MAX || mode.dmPelsHeight > INT_MAX) return false;
    result->device_name = device.DeviceName;
    result->x = mode.dmPosition.x;
    result->y = mode.dmPosition.y;
    result->width = static_cast<int32_t>(mode.dmPelsWidth);
    result->height = static_cast<int32_t>(mode.dmPelsHeight);
    result->use_gdi = true;
    return true;
  }
  return false;
}

class CaptureSession {
 public:
  explicit CaptureSession(const Options& options) : options_(options) {}
  ~CaptureSession() { StopAndJoin(); }
  CaptureSession(const CaptureSession&) = delete;
  CaptureSession& operator=(const CaptureSession&) = delete;

  DWORD Start() {
    desktop_.set(OpenInputDesktop(0, FALSE, kDesktopAccess));
    if (!desktop_.get()) return LastErrorOr(ERROR_ACCESS_DENIED);
    DWORD error = ObjectName(desktop_.get(), &name_);
    if (error != ERROR_SUCCESS) return error;
    stop_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ready_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!stop_ || !ready_) return LastErrorOr(ERROR_NOT_ENOUGH_MEMORY);
    thread_ = std::thread([this] {
      CaptureResult result;
      try {
        result = Capture();
      } catch (const std::bad_alloc&) {
        result.error = ERROR_NOT_ENOUGH_MEMORY;
      } catch (...) {
        result.error = ERROR_GEN_FAILURE;
      }
      // Capture()/DxgiCapture and its COM apartment have already been destroyed.
      std::lock_guard<std::mutex> lock(mutex_);
      result_ = result;
      finished_ = true;
      if (result.error != ERROR_SUCCESS || result.desktop_changed) {
        latest_ = Frame{};
      }
      SetEvent(ready_.get());
    });
    return ERROR_SUCCESS;
  }

  void StopAndJoin() {
    if (!thread_.joinable()) return;
    SetEvent(stop_.get());
    // Do not leave a privileged worker resident if a graphics driver hangs.
    if (WaitForSingleObject(thread_.native_handle(), 5000) != WAIT_OBJECT_0) {
      ExitProcess(ERROR_TIMEOUT);
    }
    thread_.join();
  }

  void Observe() {
    if (desktop_changed || monitor_error != ERROR_SUCCESS) return;
    std::wstring current;
    monitor_error = InputDesktopName(&current);
    if (monitor_error == ERROR_SUCCESS) {
      desktop_changed = _wcsicmp(name_.c_str(), current.c_str()) != 0;
    }
    if (desktop_changed || monitor_error != ERROR_SUCCESS) SetEvent(stop_.get());
  }

  CaptureResult Take(Frame* frame, bool* finished) {
    std::lock_guard<std::mutex> lock(mutex_);
    *frame = std::move(latest_);
    latest_ = Frame{};
    *finished = finished_;
    ResetEvent(ready_.get());
    return result_;
  }

  HANDLE ready() const { return ready_.get(); }
  const std::wstring& desktop_name() const { return name_; }
  bool desktop_changed = false;
  DWORD monitor_error = ERROR_SUCCESS;

 private:
  CaptureResult CheckDesktop() const {
    std::wstring current;
    const DWORD error = InputDesktopName(&current);
    return {error, error == ERROR_SUCCESS &&
                       _wcsicmp(name_.c_str(), current.c_str()) != 0};
  }

  CaptureResult Capture() {
    // This fresh thread owns no windows/hooks/COM/D3D objects before attaching.
    if (!SetThreadDesktop(desktop_.get())) {
      return {LastErrorOr(ERROR_ACCESS_DENIED), false};
    }
    struct Apartment {
      HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
      ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
    } apartment;
    if (FAILED(apartment.result)) {
      return {static_cast<DWORD>(apartment.result), false};
    }
    bao_screen::DxgiCapture capture;
    bao_screen::WinDisplayInfo display;
    if (!FindDisplay(options_.device, &display)) {
      return {ERROR_NOT_FOUND, false};
    }
    const int32_t max_width = static_cast<int32_t>(
        options_.max_width ? options_.max_width
                           : bao_screen::kSecureCaptureMaxDimension);
    const int32_t max_height = static_cast<int32_t>(
        options_.max_height ? options_.max_height
                            : bao_screen::kSecureCaptureMaxDimension);
    std::string message;
    if (!capture.Initialize(display, max_width, max_height, false, &message)) {
      std::fprintf(stderr, "secure capture initialization: %s\n", message.c_str());
      return {CaptureError(message), false};
    }
    const int32_t width = capture.output_width();
    const int32_t height = capture.output_height();
    if (width < 2 || height < 2 || (width & 1) || (height & 1) ||
        width > max_width || height > max_height) {
      return {ERROR_INVALID_DATA, false};
    }
    const size_t expected = static_cast<size_t>(width) * height * 3 / 2;
    if (expected > bao_screen::kSecureCaptureMaxPayload) {
      return {ERROR_INVALID_DATA, false};
    }
    std::vector<uint8_t> nv12;
    std::vector<uint8_t> previous;
    ULONGLONG next_tick = GetTickCount64();
    ULONGLONG last_frame_tick = 0;
    DWORD fraction = 0;
    while (WaitForSingleObject(stop_.get(), 0) == WAIT_TIMEOUT) {
      const ULONGLONG now = GetTickCount64();
      if (now < next_tick) {
        const DWORD delay = static_cast<DWORD>(
            std::min<ULONGLONG>(kPollMs, next_tick - now));
        if (WaitForSingleObject(stop_.get(), delay) != WAIT_TIMEOUT) break;
        continue;
      }
      CaptureResult state = CheckDesktop();
      if (state.error != ERROR_SUCCESS || state.desktop_changed) return state;
      bool updated = false;
      bool access_lost = false;
      message.clear();
      const bool ok = capture.AcquireFrameNV12(0, &nv12, &updated,
                                               &access_lost, &message);
      const uint64_t tick = GetTickCount64();
      state = CheckDesktop();
      if (state.error != ERROR_SUCCESS || state.desktop_changed) return state;
      if (!ok) {
        std::fprintf(stderr, "secure capture acquisition: %s\n", message.c_str());
        return {access_lost ? ERROR_RETRY : CaptureError(message), false};
      }
      next_tick = tick + 1000 / options_.fps;
      fraction += 1000 % options_.fps;
      if (fraction >= options_.fps) {
        ++next_tick;
        fraction -= options_.fps;
      }
      // A static desktop still needs a liveness frame for privacy's bounded
      // failure recovery. Only publish after acquisition and desktop checks.
      const bool heartbeat = !previous.empty() && tick - last_frame_tick >= 2000;
      if (!updated) {
        if (!heartbeat) continue;
        nv12 = previous;
      }
      if (nv12.size() != expected) return {ERROR_INVALID_DATA, false};
      if (nv12 == previous && !heartbeat) continue;
      previous = nv12;
      last_frame_tick = tick;
      Frame frame;
      frame.width = width;
      frame.height = height;
      frame.tick = tick;
      frame.pixels.swap(nv12);
      {
        // Exactly one pending frame: replace an unsent frame instead of queueing.
        std::lock_guard<std::mutex> lock(mutex_);
        latest_ = std::move(frame);
        SetEvent(ready_.get());
      }
    }
    capture.Shutdown();
    return {};
  }

  const Options& options_;
  Desktop desktop_;
  Handle stop_;
  Handle ready_;
  std::thread thread_;
  std::wstring name_;
  std::mutex mutex_;
  Frame latest_;
  CaptureResult result_;
  bool finished_ = false;
};

class FramePipe {
 public:
  FramePipe(HANDLE pipe, BoundHost& host) : pipe_(pipe), host_(host) {}

  DWORD Initialize() {
    event_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    return event_ ? ERROR_SUCCESS : LastErrorOr(ERROR_NOT_ENOUGH_MEMORY);
  }

  DWORD Connect() {
    const ULONGLONG deadline = GetTickCount64() + kConnectTimeoutMs;
    while (GetTickCount64() < deadline) {
      DWORD error = host_.Check();
      if (error != ERROR_SUCCESS) return error;
      OVERLAPPED operation = {};
      operation.hEvent = event_.get();
      ResetEvent(event_.get());
      if (!ConnectNamedPipe(pipe_, &operation)) {
        error = GetLastError();
        if (error == ERROR_IO_PENDING) {
          DWORD transferred = 0;
          error = WaitPending(&operation, deadline, nullptr, &transferred);
        } else if (error == ERROR_PIPE_CONNECTED) {
          error = ERROR_SUCCESS;
        }
        if (error != ERROR_SUCCESS) return error;
      }
      ULONG client_pid = 0;
      ULONG client_session = MAXDWORD;
      if (GetNamedPipeClientProcessId(pipe_, &client_pid) &&
          GetNamedPipeClientSessionId(pipe_, &client_session) &&
          client_pid == host_.pid && client_session == host_.session &&
          host_.Check() == ERROR_SUCCESS) return ERROR_SUCCESS;
      // Even another process with the same user/logon SID gets no bytes.
      DisconnectNamedPipe(pipe_);
    }
    return ERROR_TIMEOUT;
  }

  DWORD Send(const SecureCaptureFrameHeader& header,
             const std::vector<uint8_t>* payload, CaptureSession* capture) {
    if (capture) {
      capture->Observe();
      if (capture->monitor_error != ERROR_SUCCESS) {
        return capture->monitor_error;
      }
      // Nothing has been written yet: discard this old-desktop packet and let
      // the owner join/restart the capture thread before the next packet.
      if (capture->desktop_changed) return ERROR_SUCCESS;
    }
    const ULONGLONG deadline = GetTickCount64() + kWriteTimeoutMs;
    DWORD error = WriteBytes(reinterpret_cast<const BYTE*>(&header),
                             sizeof(header), deadline, capture);
    if (error == ERROR_SUCCESS && payload && !payload->empty()) {
      error = WriteBytes(payload->data(), payload->size(), deadline, capture);
    }
    return error;
  }

 private:
  void CancelPending(OVERLAPPED* operation) {
    CancelIoEx(pipe_, operation);
    // Keep OVERLAPPED and its buffer alive until cancellation completes.
    // A broken kernel/driver must not turn this cleanup into an unlimited wait.
    if (WaitForSingleObject(event_.get(), 2000) != WAIT_OBJECT_0) {
      ExitProcess(ERROR_OPERATION_ABORTED);
    }
    DWORD ignored = 0;
    GetOverlappedResult(pipe_, operation, &ignored, FALSE);
  }

  DWORD WaitPending(OVERLAPPED* operation, ULONGLONG deadline,
                    CaptureSession* capture, DWORD* transferred) {
    DWORD error = ERROR_SUCCESS;
    for (;;) {
      error = host_.Check();
      if (error != ERROR_SUCCESS) break;
      if (capture) capture->Observe();
      const ULONGLONG now = GetTickCount64();
      if (now >= deadline) {
        error = ERROR_TIMEOUT;
        break;
      }
      const DWORD delay = static_cast<DWORD>(
          std::min<ULONGLONG>(kPollMs, deadline - now));
      const HANDLE handles[] = {host_.process.get(), event_.get()};
      const DWORD wait = WaitForMultipleObjects(2, handles, FALSE, delay);
      if (wait == WAIT_OBJECT_0 + 1) {
        return GetOverlappedResult(pipe_, operation, transferred, FALSE)
                   ? ERROR_SUCCESS : LastErrorOr(ERROR_BROKEN_PIPE);
      }
      if (wait == WAIT_OBJECT_0) {
        error = ERROR_PROCESS_ABORTED;
        break;
      }
      if (wait != WAIT_TIMEOUT) {
        error = LastErrorOr(ERROR_INVALID_HANDLE);
        break;
      }
    }
    CancelPending(operation);
    return error;
  }

  DWORD WriteBytes(const BYTE* bytes, size_t count, ULONGLONG deadline,
                   CaptureSession* capture) {
    size_t offset = 0;
    while (offset < count) {
      const DWORD live = host_.Check();
      if (live != ERROR_SUCCESS) return live;
      if (capture) capture->Observe();
      if (GetTickCount64() >= deadline) return ERROR_TIMEOUT;
      const DWORD chunk = static_cast<DWORD>(
          std::min<size_t>(kPipeBufferBytes, count - offset));
      OVERLAPPED operation = {};
      operation.hEvent = event_.get();
      ResetEvent(event_.get());
      DWORD transferred = 0;
      if (!WriteFile(pipe_, bytes + offset, chunk, &transferred, &operation)) {
        const DWORD error = GetLastError();
        if (error != ERROR_IO_PENDING) return error;
        const DWORD result = WaitPending(&operation, deadline, capture,
                                          &transferred);
        if (result != ERROR_SUCCESS) return result;
      }
      if (transferred == 0 || transferred > chunk) return ERROR_BROKEN_PIPE;
      offset += transferred;
    }
    return ERROR_SUCCESS;
  }

  HANDLE pipe_;
  BoundHost& host_;
  Handle event_;
};

class InputSession {
 public:
  InputSession(const Options& options, BoundHost& host)
      : options_(options), host_(host) {}
  ~InputSession() { StopAndJoin(); }
  InputSession(const InputSession&) = delete;
  InputSession& operator=(const InputSession&) = delete;

  DWORD Start() {
    DWORD error = CreateFramePipe(options_, host_, &pipe_, true);
    if (error != ERROR_SUCCESS) return error;
    stop_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    event_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!stop_ || !event_) return LastErrorOr(ERROR_NOT_ENOUGH_MEMORY);
    try {
      thread_ = std::thread([this] {
        const HDESK original = GetThreadDesktop(GetCurrentThreadId());
        try {
          Serve();
        } catch (...) {
          // No request content is ever logged, including on failure.
        }
        // A disconnect can coincide with a desktop switch. Rebind before the
        // final release so held input is not discarded on the stale desktop.
        ObserveDesktop();
        Release();
        if (release_pending_) {
          ObserveDesktop();
          Release();
        }
        // The owning thread has no windows or hooks. Keep desktop_ alive until
        // after join even if restoring the borrowed original desktop fails.
        if (original) SetThreadDesktop(original);
        DisconnectNamedPipe(pipe_.get());
      });
    } catch (...) {
      return ERROR_NOT_ENOUGH_MEMORY;
    }
    return ERROR_SUCCESS;
  }

  void PublishDesktop(uint64_t generation, const std::wstring& name) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    state_.generation = generation;
    state_.started = GetTickCount64();
    state_.name = name;
  }

  void ClearDesktop() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    state_ = DesktopState{};
  }

  void StopAndJoin() {
    if (!thread_.joinable()) return;
    SetEvent(stop_.get());
    if (WaitForSingleObject(thread_.native_handle(), 5000) != WAIT_OBJECT_0) {
      ExitProcess(ERROR_TIMEOUT);
    }
    thread_.join();
  }

 private:
  struct DesktopState {
    uint64_t generation = 0;
    ULONGLONG started = 0;
    std::wstring name;
  };

  DesktopState State() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return state_;
  }

  void Release() {
    injector_.ReleaseHeldButtons();
    release_pending_ = injector_.LastResult().error != ERROR_SUCCESS;
  }

  DWORD ObserveDesktop(bao_screen::SecureInputStage* stage = nullptr) {
    const DesktopState state = State();
    Desktop current;
    if (stage) *stage = bao_screen::SecureInputStage::kOpenDesktop;
    SetLastError(ERROR_SUCCESS);
    current.set(OpenInputDesktop(0, FALSE, kInputDesktopAccess));
    std::wstring name;
    if (current.get() && stage)
      *stage = bao_screen::SecureInputStage::kDesktopName;
    DWORD error = current.get() ? ObjectName(current.get(), &name)
                               : LastErrorOr(ERROR_ACCESS_DENIED);
    if (error != ERROR_SUCCESS) {
      Release();
      bound_generation_ = 0;
      return error;
    }
    const bool changed = !desktop_.get() ||
        _wcsicmp(bound_name_.c_str(), name.c_str()) != 0;
    if (changed || bound_generation_ != state.generation || release_pending_) {
      Release();
      bound_generation_ = 0;
      if (changed) {
        if (stage) *stage = bao_screen::SecureInputStage::kSetDesktop;
        if (!SetThreadDesktop(current.get())) {
          return LastErrorOr(ERROR_ACCESS_DENIED);
        }
        // Close the old handle only after the thread is attached elsewhere.
        desktop_.set(current.release());
        bound_name_ = name;
        displays_.clear();
      }
      if (stage) *stage = bao_screen::SecureInputStage::kRelease;
      if (release_pending_) Release();
      if (release_pending_) return injector_.LastResult().error;
    }
    if (stage) *stage = bao_screen::SecureInputStage::kGeneration;
    if (state.generation == 0 ||
        _wcsicmp(state.name.c_str(), name.c_str()) != 0) return ERROR_RETRY;
    bound_generation_ = state.generation;
    return ERROR_SUCCESS;
  }

  bool LoadDisplay() {
    if (!displays_.empty()) return true;
    // Use Win32 only: this thread must remain free of windows and hooks so it
    // can attach to the next input desktop without retaining graphics objects.
    DEVMODEW mode = {};
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsExW(options_.device.c_str(), ENUM_CURRENT_SETTINGS,
                                &mode, 0) ||
        mode.dmPelsWidth == 0 || mode.dmPelsHeight == 0 ||
        mode.dmPelsWidth > INT_MAX || mode.dmPelsHeight > INT_MAX) return false;
    bao_screen::WinDisplayInfo display;
    display.device_name = options_.device;
    display.x = mode.dmPosition.x;
    display.y = mode.dmPosition.y;
    display.width = static_cast<int32_t>(mode.dmPelsWidth);
    display.height = static_cast<int32_t>(mode.dmPelsHeight);
    display.primary = true;
    display.active = true;
    displays_.push_back(std::move(display));
    return true;
  }

  void CancelPending(OVERLAPPED* operation) {
    CancelIoEx(pipe_.get(), operation);
    if (WaitForSingleObject(event_.get(), 2000) != WAIT_OBJECT_0) {
      ExitProcess(ERROR_OPERATION_ABORTED);
    }
    DWORD ignored = 0;
    GetOverlappedResult(pipe_.get(), operation, &ignored, FALSE);
  }

  DWORD WaitPending(OVERLAPPED* operation, ULONGLONG deadline,
                    DWORD* transferred) {
    DWORD error = ERROR_SUCCESS;
    for (;;) {
      error = host_.Check();
      if (error != ERROR_SUCCESS) break;
      if (WaitForSingleObject(stop_.get(), 0) != WAIT_TIMEOUT) {
        error = ERROR_OPERATION_ABORTED;
        break;
      }
      ObserveDesktop();
      const ULONGLONG now = GetTickCount64();
      if (deadline && now >= deadline) {
        error = ERROR_TIMEOUT;
        break;
      }
      const DWORD delay = deadline ? static_cast<DWORD>(
          std::min<ULONGLONG>(kPollMs, deadline - now)) : kPollMs;
      const HANDLE handles[] = {stop_.get(), host_.process.get(), event_.get()};
      const DWORD wait = WaitForMultipleObjects(3, handles, FALSE, delay);
      if (wait == WAIT_OBJECT_0 + 2) {
        return GetOverlappedResult(pipe_.get(), operation, transferred, FALSE)
                   ? ERROR_SUCCESS : LastErrorOr(ERROR_BROKEN_PIPE);
      }
      if (wait == WAIT_OBJECT_0 || wait == WAIT_OBJECT_0 + 1) {
        error = wait == WAIT_OBJECT_0 ? ERROR_OPERATION_ABORTED
                                      : ERROR_PROCESS_ABORTED;
        break;
      }
      if (wait != WAIT_TIMEOUT) {
        error = LastErrorOr(ERROR_INVALID_HANDLE);
        break;
      }
    }
    CancelPending(operation);
    return error;
  }

  DWORD Connect() {
    const ULONGLONG deadline = GetTickCount64() + kConnectTimeoutMs;
    while (GetTickCount64() < deadline) {
      DWORD error = host_.Check();
      if (error != ERROR_SUCCESS) return error;
      OVERLAPPED operation = {};
      operation.hEvent = event_.get();
      ResetEvent(event_.get());
      if (!ConnectNamedPipe(pipe_.get(), &operation)) {
        error = GetLastError();
        if (error == ERROR_IO_PENDING) {
          DWORD transferred = 0;
          error = WaitPending(&operation, deadline, &transferred);
        } else if (error == ERROR_PIPE_CONNECTED) {
          error = ERROR_SUCCESS;
        }
        if (error != ERROR_SUCCESS) return error;
      }
      ULONG pid = 0;
      ULONG session = MAXDWORD;
      if (GetNamedPipeClientProcessId(pipe_.get(), &pid) &&
          GetNamedPipeClientSessionId(pipe_.get(), &session) &&
          pid == host_.pid && session == host_.session &&
          host_.Check() == ERROR_SUCCESS) return ERROR_SUCCESS;
      DisconnectNamedPipe(pipe_.get());
    }
    return ERROR_TIMEOUT;
  }

  DWORD Bytes(BYTE* bytes, size_t count, bool write, ULONGLONG deadline) {
    size_t offset = 0;
    while (offset < count) {
      DWORD error = host_.Check();
      if (error != ERROR_SUCCESS) return error;
      if (WaitForSingleObject(stop_.get(), 0) != WAIT_TIMEOUT) {
        return ERROR_OPERATION_ABORTED;
      }
      if (deadline && GetTickCount64() >= deadline) return ERROR_TIMEOUT;
      const DWORD chunk = static_cast<DWORD>(
          std::min<size_t>(kPipeBufferBytes, count - offset));
      OVERLAPPED operation = {};
      operation.hEvent = event_.get();
      ResetEvent(event_.get());
      DWORD transferred = 0;
      const BOOL complete = write
          ? WriteFile(pipe_.get(), bytes + offset, chunk, &transferred, &operation)
          : ReadFile(pipe_.get(), bytes + offset, chunk, &transferred, &operation);
      if (!complete) {
        error = GetLastError();
        if (error != ERROR_IO_PENDING) return error;
        error = WaitPending(&operation, deadline, &transferred);
        if (error != ERROR_SUCCESS) return error;
      }
      if (!transferred || transferred > chunk) return ERROR_BROKEN_PIPE;
      offset += transferred;
      // Idle reads can wait indefinitely. A partially supplied request cannot.
      if (!deadline) deadline = GetTickCount64() + 1000;
    }
    return ERROR_SUCCESS;
  }

  static bool ValidPayload(const std::vector<uint8_t>& payload) {
    if (payload.empty()) return false;
    const size_t size = payload.size();
    const auto finite = [&](size_t offset) {
      float value = 0;
      std::memcpy(&value, payload.data() + offset, sizeof(value));
      return std::isfinite(value);
    };
    switch (payload[0]) {
      case 1:
      case 2:
        return size == 11 && finite(3) && finite(7);
      case 3:
        return size == 13 && payload[3] <= 2 && payload[4] <= 1 &&
               finite(5) && finite(9);
      case 4:
        return (size == 11 && finite(3) && finite(7)) ||
               (size == 9 && finite(1) && finite(5));
      case 5:
        return size == 7 && payload[5] <= 1;
      case 6:
        return size >= 3 && size == 3 + static_cast<size_t>(
            payload[1] | (static_cast<uint16_t>(payload[2]) << 8));
      case 7:
        return size == 2;
      default:
        return false;
    }
  }

  void Inspect(bao_screen::SecureInputDiagnostics* result) {
    result->thread_id = GetCurrentThreadId();
    HANDLE raw = nullptr;
    if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &raw)) {
      result->has_thread_token = 1;
    } else if (GetLastError() != ERROR_NO_TOKEN ||
               !OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)) {
      result->token_error = LastErrorOr(ERROR_ACCESS_DENIED);
    }
    Handle token(raw);
    if (token) {
      DWORD bytes = 0;
      GetTokenInformation(token.get(), TokenIntegrityLevel, nullptr, 0, &bytes);
      std::vector<BYTE> buffer(bytes);
      if (bytes && GetTokenInformation(token.get(), TokenIntegrityLevel,
                                      buffer.data(), bytes, &bytes)) {
        const auto label = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buffer.data());
        if (IsValidSid(label->Label.Sid)) {
          const UCHAR count = *GetSidSubAuthorityCount(label->Label.Sid);
          if (count) result->integrity_rid =
              *GetSidSubAuthority(label->Label.Sid, count - 1);
        }
      } else {
        result->token_error = LastErrorOr(ERROR_INVALID_DATA);
      }
      DWORD value = 0;
      const DWORD ui_error = TokenValue(token.get(), TokenUIAccess, &value);
      if (ui_error) result->token_error = ui_error;
      else result->ui_access = value;
      const DWORD session_error = TokenValue(token.get(), TokenSessionId, &value);
      if (session_error) result->token_error = session_error;
      else result->session_id = value;
      result->restricted = IsTokenRestricted(token.get()) ? 1 : 0;
    }
    const HDESK desktop = GetThreadDesktop(GetCurrentThreadId());
    BOOL input = FALSE;
    DWORD bytes = 0;
    if (!GetUserObjectInformationW(desktop, UOI_IO, &input, sizeof(input), &bytes))
      result->desktop_error = LastErrorOr(ERROR_ACCESS_DENIED);
    else result->desktop_is_input = input ? 1 : 0;
    USEROBJECTFLAGS flags = {};
    const HWINSTA station = GetProcessWindowStation();
    if (!GetUserObjectInformationW(station, UOI_FLAGS, &flags, sizeof(flags), &bytes))
      result->station_error = LastErrorOr(ERROR_ACCESS_DENIED);
    else result->station_flags = flags.dwFlags;
    // NtQueryObject is diagnostic only. Its absence never blocks input.
    struct ObjectBasicInformation {
      ULONG attributes;
      ACCESS_MASK granted_access;
      ULONG handle_count;
      ULONG pointer_count;
      ULONG reserved[10];
    };
    using QueryObject = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    const auto query = reinterpret_cast<QueryObject>(GetProcAddress(
        GetModuleHandleW(L"ntdll.dll"), "NtQueryObject"));
    auto access = [&](HANDLE handle, uint32_t* mask, int32_t* status) {
      *status = static_cast<int32_t>(0xC0000002u);
      if (!query) return;
      ObjectBasicInformation info = {};
      ULONG length = 0;
      *status = query(handle, 0, &info, sizeof(info), &length);
      if (*status >= 0) *mask = info.granted_access;
    };
    access(desktop, &result->desktop_access, &result->desktop_query_status);
    access(station, &result->station_access, &result->station_query_status);
  }

  void Apply(const bao_screen::SecureInputRequest& request,
             const std::vector<uint8_t>& payload,
             bao_screen::SecureInputReply* reply) {
    const DWORD desktop_error = ObserveDesktop(&reply->stage);
    if (request.command == bao_screen::SecureInputCommand::kInspect) {
      Inspect(&reply->diagnostics);
      reply->error_code = desktop_error;
      reply->accepted = desktop_error == ERROR_SUCCESS ? 1 : 0;
      return;
    }
    if (request.command == bao_screen::SecureInputCommand::kReleaseAll) {
      reply->stage = bao_screen::SecureInputStage::kRelease;
      Release();
      const auto result = injector_.LastResult();
      reply->requested = result.requested;
      reply->sent = result.sent;
      reply->error_code = result.error;
      reply->accepted = result.error == ERROR_SUCCESS ? 1 : 0;
      return;
    }
    if (!ValidPayload(payload)) {
      reply->stage = bao_screen::SecureInputStage::kPayload;
      reply->error_code = ERROR_INVALID_DATA;
      return;
    }
    if (desktop_error != ERROR_SUCCESS) {
      reply->error_code = desktop_error;
      return;
    }
    reply->stage = bao_screen::SecureInputStage::kLoadDisplay;
    SetLastError(ERROR_SUCCESS);
    if (!LoadDisplay()) {
      reply->error_code = LastErrorOr(ERROR_NOT_FOUND);
      return;
    }
    // No pipe I/O is performed under this short state lock. Publishing a new
    // generation cannot race a final old-generation SendInput call.
    std::lock_guard<std::mutex> lock(state_mutex_);
    reply->stage = bao_screen::SecureInputStage::kGeneration;
    const ULONGLONG now = GetTickCount64();
    if (state_.generation == 0 || request.desktop_generation != state_.generation ||
        bound_generation_ != state_.generation ||
        request.issued_tick_ms < state_.started ||
        request.issued_tick_ms > now || now - request.issued_tick_ms > 1000) {
      reply->error_code = ERROR_RETRY;
      return;
    }
    std::wstring current;
    reply->stage = bao_screen::SecureInputStage::kVerifyDesktop;
    const DWORD error = InputDesktopName(&current);
    if (error != ERROR_SUCCESS ||
        _wcsicmp(state_.name.c_str(), current.c_str()) != 0) {
      Release();
      bound_generation_ = 0;
      reply->error_code = error == ERROR_SUCCESS ? ERROR_RETRY : error;
      return;
    }
    const bool accepted = injector_.Inject(
        payload.data(), payload.size(), displays_,
        (request.flags & bao_screen::kSecureInputLocalYielding) != 0,
        /*map_to_single_secure_display=*/true);
    const auto result = injector_.LastResult();
    reply->stage = result.stage == bao_screen::InputInjectionStage::kGetCursorPos
        ? bao_screen::SecureInputStage::kGetCursorPos
        : result.stage == bao_screen::InputInjectionStage::kSendInput
            ? bao_screen::SecureInputStage::kSendInput
            : bao_screen::SecureInputStage::kInject;
    reply->requested = result.requested;
    reply->sent = result.sent;
    reply->accepted = accepted ? 1 : 0;
    reply->error_code = result.error;
    if (!accepted && reply->error_code == ERROR_SUCCESS) {
      reply->error_code = ERROR_GEN_FAILURE;
    }
  }

  void Serve() {
    if (Connect() != ERROR_SUCCESS) return;
    uint64_t sequence = 0;
    for (;;) {
      bao_screen::SecureInputRequest request;
      if (Bytes(reinterpret_cast<BYTE*>(&request), sizeof(request), false, 0) !=
          ERROR_SUCCESS) return;
      bao_screen::SecureInputReply reply;
      reply.sequence = request.sequence;
      const bool release =
          request.command == bao_screen::SecureInputCommand::kReleaseAll;
      const bool inspect =
          request.command == bao_screen::SecureInputCommand::kInspect;
      const bool valid_header = request.magic == bao_screen::kSecureInputMagic &&
          request.version == bao_screen::kSecureCaptureVersion &&
          request.reserved == 0 && request.sequence > sequence &&
          (request.flags & ~bao_screen::kSecureInputLocalYielding) == 0 &&
          request.payload_size <= bao_screen::kSecureInputMaxPayload &&
          (((release || inspect) && request.payload_size == 0 && request.flags == 0) ||
           (request.command == bao_screen::SecureInputCommand::kInject &&
            request.payload_size != 0));
      if (valid_header) {
        sequence = request.sequence;
        std::vector<uint8_t> payload(request.payload_size);
        if (!payload.empty() &&
            Bytes(payload.data(), payload.size(), false, GetTickCount64() + 1000)
                != ERROR_SUCCESS) return;
        Apply(request, payload, &reply);
      } else {
        reply.error_code = ERROR_INVALID_DATA;
      }
      reply.desktop_generation = State().generation;
      if (Bytes(reinterpret_cast<BYTE*>(&reply), sizeof(reply), true,
                 GetTickCount64() + 1000) != ERROR_SUCCESS || !valid_header) return;
    }
  }

  const Options& options_;
  BoundHost& host_;
  Handle pipe_;
  Handle stop_;
  Handle event_;
  std::thread thread_;
  std::mutex state_mutex_;
  DesktopState state_;
  // Everything below is used exclusively by the input thread, then destroyed
  // after that thread has been joined.
  Desktop desktop_;
  std::wstring bound_name_;
  uint64_t bound_generation_ = 0;
  bool release_pending_ = false;
  bao_screen::WinInputInjector injector_;
  std::vector<bao_screen::WinDisplayInfo> displays_;
};

DWORD SendError(FramePipe& pipe, DWORD error, uint64_t* sequence,
                 uint64_t generation) {
  SecureCaptureFrameHeader header;
  header.flags = bao_screen::kSecureFrameError;
  header.error_code = error;
  header.sequence = ++*sequence;
  header.desktop_generation = generation;
  header.capture_tick_ms = GetTickCount64();
  return pipe.Send(header, nullptr, nullptr);
}

DWORD Run(const Options& options) {
  DWORD error = ValidateWorker(options.session);
  if (error != ERROR_SUCCESS) return error;
  BoundHost host;
  error = host.Bind(options);
  if (error != ERROR_SUCCESS) return error;
  Handle pipe_handle;
  error = CreateFramePipe(options, host, &pipe_handle);
  if (error != ERROR_SUCCESS) return error;
  FramePipe pipe(pipe_handle.get(), host);
  error = pipe.Initialize();
  if (error != ERROR_SUCCESS) return error;
  error = pipe.Connect();
  if (error != ERROR_SUCCESS) return error;
  InputSession input(options, host);
  // Capture remains available if the independent input endpoint cannot start.
  // The host reports the failed input handshake and keeps control disabled.
  input.Start();
  uint64_t sequence = 0;
  uint64_t generation = 0;
  unsigned capture_failures = 0;
  for (;;) {
    error = host.Check();
    if (error != ERROR_SUCCESS) return error;
    CaptureSession capture(options);
    struct ActiveDesktop {
      InputSession& input;
      ~ActiveDesktop() { input.ClearDesktop(); }
    } active_desktop{input};
    error = capture.Start();
    if (error != ERROR_SUCCESS) {
      SendError(pipe, error, &sequence, generation);
      return error;
    }
    ++generation;
    input.PublishDesktop(generation, capture.desktop_name());
    const auto stop_capture = [&] {
      input.ClearDesktop();
      capture.StopAndJoin();
    };
    bool first_frame = true;
    bool restart = false;
    for (;;) {
      error = host.Check();
      if (error != ERROR_SUCCESS) return error;
      capture.Observe();
      if (capture.desktop_changed) {
        restart = true;
        break;
      }
      if (capture.monitor_error != ERROR_SUCCESS) {
        error = capture.monitor_error;
        stop_capture();
        SendError(pipe, error, &sequence, generation);
        return error;
      }
      Frame frame;
      bool finished = false;
      const CaptureResult result = capture.Take(&frame, &finished);
      if (result.desktop_changed) {
        restart = true;
        break;
      }
      if (result.error != ERROR_SUCCESS) {
        stop_capture();
        if (result.error == ERROR_RETRY && ++capture_failures <= 3) {
          // Access loss may precede the input-desktop notification. Recreate
          // only on a new thread, with no cached frames from the failed one.
          const DWORD wait = WaitForSingleObject(host.process.get(), 100);
          if (wait != WAIT_TIMEOUT) return ERROR_PROCESS_ABORTED;
          restart = true;
          break;
        }
        error = SendError(pipe, result.error, &sequence, generation);
        if (error != ERROR_SUCCESS) return error;
        return result.error;
      }
      if (!frame.pixels.empty()) {
        capture.Observe();
        if (capture.desktop_changed) {
          restart = true;
          break;
        }
        if (capture.monitor_error != ERROR_SUCCESS) continue;
        SecureCaptureFrameHeader header;
        header.flags = first_frame ? bao_screen::kSecureFrameDesktopChanged : 0;
        header.width = frame.width;
        header.height = frame.height;
        header.payload_size = static_cast<uint32_t>(frame.pixels.size());
        header.sequence = ++sequence;
        header.desktop_generation = generation;
        header.capture_tick_ms = frame.tick;
        // Once a packet starts, finish that packet to preserve byte framing.
        // Observe() stops capture immediately on a switch; no later frame from
        // that desktop is sent, and the old thread is joined before restarting.
        error = pipe.Send(header, &frame.pixels, &capture);
        if (error != ERROR_SUCCESS) return error;
        first_frame = false;
        capture_failures = 0;
      }
      if (finished) {
        stop_capture();
        error = ERROR_OPERATION_ABORTED;
        SendError(pipe, error, &sequence, generation);
        return error;
      }
      const HANDLE handles[] = {host.process.get(), capture.ready()};
      const DWORD wait = WaitForMultipleObjects(2, handles, FALSE, kPollMs);
      if (wait == WAIT_OBJECT_0) return ERROR_PROCESS_ABORTED;
      if (wait != WAIT_OBJECT_0 + 1 && wait != WAIT_TIMEOUT) {
        return LastErrorOr(ERROR_INVALID_HANDLE);
      }
    }
    stop_capture();
    if (!restart) return ERROR_OPERATION_ABORTED;
  }
}

// A privacy guard deliberately runs outside the capture worker's kill-on-close
// job. Capture restarts must never destroy the process holding recovery state.
DWORD InspectPrivacy(std::wstring* result) {
  return bao_screen::PrivacyDisplay::InspectStatus(result);
}

bool IsSessionCurrentlyLocked(DWORD session) {
  if (!session || session == MAXDWORD) return false;
  LPWSTR buffer = nullptr;
  DWORD bytes = 0;
  if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session,
                                   WTSSessionInfoEx, &buffer, &bytes) ||
      !buffer) {
    if (buffer) WTSFreeMemory(buffer);
    return false;
  }
  bool locked = false;
  if (bytes >= sizeof(WTSINFOEXW)) {
    const auto* info = reinterpret_cast<const WTSINFOEXW*>(buffer);
    if (info->Level == 1) {
      locked = (info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_LOCK);
    }
  }
  WTSFreeMemory(buffer);
  return locked;
}

bool QueryConsoleUserSidString(DWORD session, std::wstring* sid_out) {
  if (!sid_out) return false;
  sid_out->clear();
  HANDLE raw_token = nullptr;
  if (!WTSQueryUserToken(session, &raw_token)) return false;
  Handle user_token(raw_token);
  std::vector<BYTE> user_buf;
  if (TokenBuffer(user_token.get(), TokenUser, &user_buf) != ERROR_SUCCESS ||
      user_buf.size() < sizeof(TOKEN_USER)) {
    return false;
  }
  const auto* tu = reinterpret_cast<const TOKEN_USER*>(user_buf.data());
  LPWSTR sid_str = nullptr;
  if (!ConvertSidToStringSidW(tu->User.Sid, &sid_str) || !sid_str) return false;
  *sid_out = sid_str;
  LocalFree(sid_str);
  return !sid_out->empty();
}

void TryAutoUnlockPrivacySession(DWORD session,
                                 const std::wstring& service_dir,
                                 HANDLE stop_event,
                                 HANDLE host_process,
                                 HANDLE broker_process,
                                 BoundHost* host) {
  if (!IsSessionCurrentlyLocked(session)) return;
  std::wstring expected_sid;
  if (!QueryConsoleUserSidString(session, &expected_sid)) return;
  std::vector<BYTE> file_bytes;
  if (bao_screen::ReadAutoUnlockFileBytes(
          service_dir + L"\\" + bao_screen::kAutoUnlockFileName,
          &file_bytes) != ERROR_SUCCESS) {
    return;
  }
  bao_screen::AutoUnlockRecordHeader header;
  bao_screen::SecureWCharBuffer secret;
  if (bao_screen::UnsealAutoUnlockPayload(
          file_bytes.data(), file_bytes.size(), expected_sid, &header,
          &secret) != ERROR_SUCCESS) {
    return;
  }
  if ((header.flags & bao_screen::kAutoUnlockFlagSkipVerify) == 0) {
    if (bao_screen::VerifyInteractiveCredential(
            header.username, header.domain, secret.chars.data()) !=
        ERROR_SUCCESS) {
      secret.Clear();
      return;
    }
  }

  std::thread worker([&]() {
    auto aborted = [&](DWORD wait_ms) -> bool {
      HANDLE handles[] = {stop_event, host_process, broker_process};
      if (WaitForMultipleObjects(3, handles, FALSE, wait_ms) != WAIT_TIMEOUT)
        return true;
      return host && host->Check() != ERROR_SUCCESS;
    };
    auto send_vk_tap = [](WORD vk) {
      INPUT inputs[2] = {};
      inputs[0].type = INPUT_KEYBOARD;
      inputs[0].ki.wVk = vk;
      inputs[0].ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
      inputs[0].ki.dwExtraInfo =
          static_cast<ULONG_PTR>(bao_screen::kBaoInjectExtraInfo);
      inputs[1] = inputs[0];
      inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
      SendInput(2, inputs, sizeof(INPUT));
    };

    Desktop attached;
    auto bind_current_input_desktop = [&](std::wstring* out_name) -> bool {
      HDESK raw = OpenInputDesktop(0, FALSE, kInputDesktopAccess);
      if (!raw) return false;
      std::wstring name;
      if (ObjectName(raw, &name) != ERROR_SUCCESS ||
          !SetThreadDesktop(raw)) {
        CloseDesktop(raw);
        return false;
      }
      attached.set(raw);
      if (out_name) *out_name = std::move(name);
      return true;
    };

    std::wstring desk;
    if (InputDesktopName(&desk) != ERROR_SUCCESS) return;
    if (_wcsicmp(desk.c_str(), L"Winlogon") != 0 &&
        IsSessionCurrentlyLocked(session)) {
      if (bind_current_input_desktop(&desk)) {
        send_vk_tap(VK_SPACE);
      }
      const ULONGLONG curtain_started = GetTickCount64();
      bool sent_fallback = false;
      while (GetTickCount64() - curtain_started < 3000) {
        if (aborted(80)) return;
        if (!IsSessionCurrentlyLocked(session)) return;
        if (InputDesktopName(&desk) == ERROR_SUCCESS &&
            _wcsicmp(desk.c_str(), L"Winlogon") == 0) {
          break;
        }
        if (!sent_fallback && GetTickCount64() - curtain_started >= 1200) {
          sent_fallback = true;
          if (bind_current_input_desktop(&desk)) send_vk_tap(VK_RETURN);
        }
      }
    }

    if (!IsSessionCurrentlyLocked(session)) return;
    if (InputDesktopName(&desk) != ERROR_SUCCESS ||
        _wcsicmp(desk.c_str(), L"Winlogon") != 0) {
      return;
    }
    if (!bind_current_input_desktop(&desk) ||
        _wcsicmp(desk.c_str(), L"Winlogon") != 0) {
      return;
    }
    if (aborted(450)) return;
    if (!IsSessionCurrentlyLocked(session) ||
        InputDesktopName(&desk) != ERROR_SUCCESS ||
        _wcsicmp(desk.c_str(), L"Winlogon") != 0) {
      return;
    }

    // Release any stuck modifier keys and clear any stray character.
    {
      const WORD mods[] = {VK_LSHIFT, VK_RSHIFT, VK_LCONTROL,
                           VK_RCONTROL, VK_LMENU, VK_RMENU};
      INPUT mod_ups[6] = {};
      for (size_t m = 0; m < 6; ++m) {
        mod_ups[m].type = INPUT_KEYBOARD;
        mod_ups[m].ki.wVk = mods[m];
        mod_ups[m].ki.dwFlags = KEYEVENTF_KEYUP |
            ((mods[m] == VK_RCONTROL || mods[m] == VK_RMENU)
                 ? KEYEVENTF_EXTENDEDKEY
                 : 0);
        mod_ups[m].ki.dwExtraInfo =
            static_cast<ULONG_PTR>(bao_screen::kBaoInjectExtraInfo);
      }
      SendInput(6, mod_ups, sizeof(INPUT));

      INPUT clear_inputs[4] = {};
      clear_inputs[0].type = INPUT_KEYBOARD;
      clear_inputs[0].ki.wVk = VK_CONTROL;
      clear_inputs[0].ki.dwExtraInfo =
          static_cast<ULONG_PTR>(bao_screen::kBaoInjectExtraInfo);
      clear_inputs[1].type = INPUT_KEYBOARD;
      clear_inputs[1].ki.wVk = 'A';
      clear_inputs[1].ki.dwExtraInfo =
          static_cast<ULONG_PTR>(bao_screen::kBaoInjectExtraInfo);
      clear_inputs[2] = clear_inputs[1];
      clear_inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
      clear_inputs[3] = clear_inputs[0];
      clear_inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
      SendInput(4, clear_inputs, sizeof(INPUT));
      send_vk_tap(VK_BACK);
    }
    if (aborted(40)) return;
    if (!IsSessionCurrentlyLocked(session) ||
        InputDesktopName(&desk) != ERROR_SUCCESS ||
        _wcsicmp(desk.c_str(), L"Winlogon") != 0) {
      return;
    }

    std::vector<INPUT> chars;
    for (size_t i = 0; i < secret.chars.size() && secret.chars[i] != L'\0'; ++i) {
      INPUT down = {};
      down.type = INPUT_KEYBOARD;
      down.ki.wScan = static_cast<WORD>(secret.chars[i]);
      down.ki.dwFlags = KEYEVENTF_UNICODE;
      down.ki.dwExtraInfo =
          static_cast<ULONG_PTR>(bao_screen::kBaoInjectExtraInfo);
      INPUT up = down;
      up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
      chars.push_back(down);
      chars.push_back(up);
    }
    secret.Clear();
    if (!chars.empty()) {
      SendInput(static_cast<UINT>(chars.size()), chars.data(), sizeof(INPUT));
      SecureZeroMemory(chars.data(), chars.size() * sizeof(INPUT));
    }

    const DWORD post_type_wait =
        (header.flags & bao_screen::kAutoUnlockFlagSkipVerify) ? 250u : 35u;
    if (aborted(post_type_wait)) return;
    if (IsSessionCurrentlyLocked(session) &&
        InputDesktopName(&desk) == ERROR_SUCCESS &&
        _wcsicmp(desk.c_str(), L"Winlogon") == 0) {
      send_vk_tap(VK_RETURN);
    }
    const ULONGLONG unlock_deadline = GetTickCount64() + 3500;
    while (GetTickCount64() < unlock_deadline && IsSessionCurrentlyLocked(session)) {
      if (aborted(100)) return;
    }
  });
  worker.join();
  secret.Clear();
}

DWORD RunPrivacyGuard(int argc, wchar_t* argv[]) {
  const bool recovery = argc > 1 &&
      std::wcscmp(argv[1], L"--privacy-recover") == 0;
  const bool inspect = argc > 1 &&
      std::wcscmp(argv[1], L"--privacy-inspect") == 0;
  if (argc != 8 || (!recovery && !inspect &&
      std::wcscmp(argv[1], L"--privacy-guard") != 0) ||
      std::wcscmp(argv[3], L"--session") != 0 ||
      std::wcscmp(argv[5], L"--broker-pid") != 0)
    return ERROR_INVALID_PARAMETER;
  const std::wstring name = argv[2];
  const std::wstring prefix = bao_screen::kPrivacyObjectPrefix;
  if (name.size() != prefix.size() + 36 ||
      name.compare(0, prefix.size(), prefix) != 0)
    return ERROR_INVALID_NAME;
  for (size_t i = prefix.size(); i < name.size(); ++i) {
    const size_t offset = i - prefix.size();
    const wchar_t ch = name[i];
    if (offset == 8 || offset == 13 || offset == 18 || offset == 23) {
      if (ch != L'-') return ERROR_INVALID_NAME;
    } else if (!((ch >= L'0' && ch <= L'9') ||
                 (ch >= L'a' && ch <= L'f') ||
                 (ch >= L'A' && ch <= L'F'))) return ERROR_INVALID_NAME;
  }
  DWORD session = 0;
  DWORD broker_pid = 0;
  DWORD host_pid = 0;
  if (!Number(argv[4], MAXDWORD - 1, &session) || !session ||
      !Number(argv[6], MAXDWORD - 1, &broker_pid) || !broker_pid ||
      !Number(argv[7], MAXDWORD - 1, &host_pid) ||
      (!recovery && !inspect && !host_pid))
    return ERROR_INVALID_PARAMETER;
  DWORD error = ValidateWorker(session);
  if (error) return error;
  Handle broker(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                            FALSE, broker_pid));
  if (!broker || WaitForSingleObject(broker.get(), 0) != WAIT_TIMEOUT)
    return ERROR_ACCESS_DENIED;
  wchar_t windows[MAX_PATH] = {};
  wchar_t image[MAX_PATH] = {};
  DWORD image_size = MAX_PATH;
  const UINT windows_size = GetSystemWindowsDirectoryW(windows, MAX_PATH);
  if (!windows_size || windows_size >= MAX_PATH ||
      !QueryFullProcessImageNameW(broker.get(), 0, image, &image_size) ||
      _wcsicmp(image, (std::wstring(windows) + L"\\System32\\" +
          bao_screen::kSecureCaptureServiceDirectory + L"\\" +
          bao_screen::kSecureCaptureHelperFile).c_str()) != 0)
    return ERROR_ACCESS_DENIED;
  HANDLE raw_token = nullptr;
  if (!OpenProcessToken(broker.get(), TOKEN_QUERY, &raw_token))
    return ERROR_ACCESS_DENIED;
  Handle broker_token(raw_token);
  std::vector<BYTE> broker_user;
  error = TokenBuffer(broker_token.get(), TokenUser, &broker_user);
  if (error || !IsWellKnownSid(
      reinterpret_cast<TOKEN_USER*>(broker_user.data())->User.Sid,
      WinLocalSystemSid)) return ERROR_ACCESS_DENIED;
  Handle stop(OpenEventW(SYNCHRONIZE, FALSE, (name + L"-stop").c_str()));
  Handle ready(OpenEventW(EVENT_MODIFY_STATE, FALSE,
                          (name + L"-ready").c_str()));
  Handle unlock_evt(OpenEventW(SYNCHRONIZE, FALSE,
                               (name + L"-unlock").c_str()));
  Handle mapping(OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE,
                                  (name + L"-state").c_str()));
  if (!stop || !ready || !mapping) return ERROR_ACCESS_DENIED;
  auto* state = static_cast<bao_screen::PrivacyGuardState*>(MapViewOfFile(
      mapping.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
      sizeof(bao_screen::PrivacyGuardState)));
  if (!state) return LastErrorOr(ERROR_INVALID_DATA);
  if (state->magic != bao_screen::kPrivacyStateMagic ||
      state->session != session || state->broker_pid != broker_pid ||
      state->host_pid != host_pid) {
    UnmapViewOfFile(state);
    return ERROR_ACCESS_DENIED;
  }
  if (inspect) {
    std::wstring status;
    error = InspectPrivacy(&status);
    if (!error) wcscpy_s(state->diagnostics, status.c_str());
    state->error = error;
    MemoryBarrier();
    SetEvent(ready.get());
    UnmapViewOfFile(state);
    return error;
  }
  // A restarted broker can launch recovery while the previous guard is still
  // reacting to its broker's death. Serialize these processes, not just threads.
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
      L"D:P(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1, &descriptor, nullptr)) {
    UnmapViewOfFile(state);
    return ERROR_ACCESS_DENIED;
  }
  SECURITY_ATTRIBUTES attributes = {sizeof(attributes), descriptor, FALSE};
  Handle mutex(CreateMutexW(&attributes, FALSE,
                            L"Global\\BaoCodePrivacyDisplayGuard"));
  LocalFree(descriptor);
  const DWORD mutex_wait = mutex
      ? WaitForSingleObject(mutex.get(), 12000) : WAIT_FAILED;
  if (mutex_wait != WAIT_OBJECT_0 && mutex_wait != WAIT_ABANDONED) {
    state->error = mutex_wait == WAIT_TIMEOUT ? ERROR_BUSY : ERROR_ACCESS_DENIED;
    state->restore_error = state->error;
    SetEvent(ready.get());
    error = state->error;
    UnmapViewOfFile(state);
    return error;
  }
  struct MutexOwner {
    HANDLE value;
    ~MutexOwner() { ReleaseMutex(value); }
  } mutex_owner{mutex.get()};
  bao_screen::PrivacyDisplay display;
  BoundHost host;
  bool enabled = state->enabled_vdd != 0;
  const bool lock_session = state->lock_on_exit != 0;
  if (recovery) {
    error = bao_screen::PrivacyDisplay::Recover(lock_session);
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
      error = ERROR_SUCCESS;
  } else {
    Options options;
    options.host_pid = host_pid;
    options.session = session;
    error = host.Bind(options);
    if (!error && WaitForSingleObject(stop.get(), 0) != WAIT_TIMEOUT)
      error = ERROR_CANCELLED;
    bao_screen::PrivacyDisplayInfo info;
    if (!error) error = display.Begin(&info, &state->enabled_vdd);
    enabled = state->enabled_vdd != 0;
    if (!error) wcscpy_s(state->device_name, info.device_name.c_str());
    state->error = error;
    const bool want_auto_unlock = !error && state->auto_unlock != 0;
    MemoryBarrier();
    SetEvent(ready.get());
    if (!error) {
      wchar_t self_path[MAX_PATH] = {};
      std::wstring svc_dir;
      const DWORD len = GetModuleFileNameW(nullptr, self_path, MAX_PATH);
      if (len > 0 && len < MAX_PATH) {
        svc_dir.assign(self_path, len);
        const size_t slash = svc_dir.find_last_of(L"\\/");
        if (slash != std::wstring::npos) svc_dir.resize(slash);
      }
      Handle local_abort(CreateEventW(nullptr, TRUE, FALSE, nullptr));
      std::atomic<bool> unlock_running{false};
      std::thread unlock_bg;
      auto start_async_unlock = [&]() {
        if (svc_dir.empty() || !local_abort || unlock_running.load()) return;
        if (unlock_bg.joinable()) unlock_bg.join();
        unlock_running.store(true);
        const HANDLE abort_h = local_abort.get();
        const HANDLE host_h = host.process.get();
        const HANDLE broker_h = broker.get();
        unlock_bg = std::thread([session, svc_dir, abort_h, host_h, broker_h,
                                 &unlock_running]() {
          TryAutoUnlockPrivacySession(session, svc_dir, abort_h, host_h,
                                      broker_h, nullptr);
          unlock_running.store(false);
        });
      };
      if (want_auto_unlock) start_async_unlock();

      HANDLE waits[4] = {stop.get(), host.process.get(), broker.get(),
                         unlock_evt.get()};
      const DWORD wait_count = unlock_evt ? 4u : 3u;
      for (;;) {
        const DWORD w = WaitForMultipleObjects(wait_count, waits, FALSE, 500);
        if (w == WAIT_TIMEOUT) {
          if (host.Check() != ERROR_SUCCESS) break;
          continue;
        }
        if (unlock_evt && w == WAIT_OBJECT_0 + 3) {
          if (host.Check() != ERROR_SUCCESS) break;
          start_async_unlock();
          continue;
        }
        break;
      }
      if (local_abort) SetEvent(local_abort.get());
      if (unlock_bg.joinable()) unlock_bg.join();
      error = display.Restore(lock_session);
    } else {
      // Begin rolls back on failure. Recover also handles a retained snapshot
      // when that rollback failed, before any owned VDD is disabled.
      const DWORD restored = bao_screen::PrivacyDisplay::Recover(lock_session);
      if (restored != ERROR_FILE_NOT_FOUND && restored != ERROR_PATH_NOT_FOUND)
        error = restored;
      else error = ERROR_SUCCESS;
    }
  }
  if (!error && enabled) {
    bool changed = false;
    error = bao_screen::PrivacyDisplay::SetMttVddEnabled(false, &changed);
    if (!error) {
      state->enabled_vdd = 0;
      MemoryBarrier();
    }
  }
  state->restore_error = error;
  if (recovery) {
    state->error = error;
    MemoryBarrier();
    SetEvent(ready.get());
  }
  UnmapViewOfFile(state);
  return error;
}

}  // namespace

int wmain(int argc, wchar_t* argv[]) {
  if (argc > 1 && std::wcscmp(argv[1], L"--lock-session") == 0)
    return static_cast<int>(RunUserSessionLock(argc, argv));
  if (argc > 1 && (std::wcscmp(argv[1], L"--privacy-guard") == 0 ||
                   std::wcscmp(argv[1], L"--privacy-recover") == 0 ||
                   std::wcscmp(argv[1], L"--privacy-inspect") == 0)) {
    return static_cast<int>(RunPrivacyGuard(argc, argv));
  }
  Options options;
  if (!ParseOptions(argc, argv, &options)) {
    std::fputs("Usage: baocode-secure-capture-worker --pipe <frame-prefix+GUID> "
               "--host-pid <pid> --session <id> --device <\\\\.\\DISPLAYn> "
               "--max-width <0..8192> --max-height <0..8192> --fps <1..60>\n",
               stderr);
    return ERROR_INVALID_PARAMETER;
  }
  DWORD error = ERROR_SUCCESS;
  try {
    error = Run(options);
  } catch (const std::bad_alloc&) {
    error = ERROR_NOT_ENOUGH_MEMORY;
  } catch (const std::exception& exception) {
    std::fprintf(stderr, "secure capture worker: %s\n", exception.what());
    error = ERROR_GEN_FAILURE;
  } catch (...) {
    error = ERROR_GEN_FAILURE;
  }
  if (error != ERROR_SUCCESS) {
    std::fprintf(stderr, "secure capture worker error=%lu\n",
                 static_cast<unsigned long>(error));
  }
  return static_cast<int>(error);
}
