#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "secure_capture_broker.h"
#include "secure_capture_protocol.h"
#include "auto_unlock_credential.h"
#include "privacy_guard_protocol.h"

#include <aclapi.h>
#include <bcrypt.h>
#include <rpc.h>
#include <sddl.h>
#include <userenv.h>
#include <wtsapi32.h>

#include <algorithm>
#include <atomic>
#include <array>
#include <cstddef>
#include <cstring>
#include <cwchar>
#include <memory>
#include <iterator>
#include <mutex>
#include <utility>
#include <vector>

namespace bao_screen {
namespace {

constexpr wchar_t kApprovalFile[] = L"capture-authorization.bin";
constexpr DWORD kApprovalMagic = 0x31414342;
constexpr size_t kPathCapacity = 32768;
constexpr size_t kSidCapacity = 184;
constexpr ULONGLONG kPrivacyRecoveryRetryMs = 1000;
constexpr ULONGLONG kPrivacyRecoveryBackoffMs = 10000;
constexpr DWORD kPrivacyRecoveryFastAttempts = 3;

class Handle {
 public:
  explicit Handle(HANDLE value = nullptr) : value_(value) {}
  ~Handle() { reset(); }
  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;
  Handle(Handle&& other) noexcept : value_(other.release()) {}
  Handle& operator=(Handle&& other) noexcept {
    if (this != &other) reset(other.release());
    return *this;
  }
  HANDLE get() const { return value_; }
  explicit operator bool() const {
    return value_ && value_ != INVALID_HANDLE_VALUE;
  }
  HANDLE release() { HANDLE result = value_; value_ = nullptr; return result; }
  void reset(HANDLE value = nullptr) {
    if (*this) CloseHandle(value_);
    value_ = value;
  }
 private:
  HANDLE value_;
};

struct Approval {
  DWORD magic = kApprovalMagic;
  DWORD version = kSecureCaptureVersion;
  wchar_t sid[kSidCapacity] = {};
  wchar_t path[kPathCapacity] = {};
  UCHAR sha256[32] = {};
};

struct Identity {
  std::wstring sid;
  std::wstring logon_sid;
  LUID logon = {};
  DWORD session = 0;
};

struct Caller {
  DWORD pid = 0;
  Identity identity;
  Handle process;
  Handle image;
};

struct Worker {
  DWORD host_pid = 0;
  DWORD session = 0;
  std::wstring frame_pipe;
  Handle owner;
  Handle host_image;
  Handle process;
  Handle worker_image;
  Handle job;
};

struct PrivacyRecoveryBudget {
  DWORD attempts = 0;
  ULONGLONG retry_after = 0;

  bool Due(ULONGLONG now) const {
    return now >= retry_after;
  }
  ULONGLONG RetryDelayMs() const {
    return attempts < kPrivacyRecoveryFastAttempts
        ? kPrivacyRecoveryRetryMs : kPrivacyRecoveryBackoffMs;
  }
  void DeferAfterCompletion(ULONGLONG now) {
    retry_after = now + RetryDelayMs();
  }
  void StartAttempt(ULONGLONG now) {
    if (attempts < kPrivacyRecoveryFastAttempts) ++attempts;
    DeferAfterCompletion(now);
  }
};

struct PrivacyGuard {
  DWORD host_pid = 0;
  DWORD session = 0;
  std::wstring device_name;
  PrivacyRecoveryBudget recovery;
  bool owned_vdd = false;
  bool lock_on_exit = true;
  bool auto_unlock = false;
  Handle owner;
  Handle host_image;
  Handle process;
  Handle worker_image;
  Handle stop;
  Handle ready;
  Handle unlock;
  Handle mapping;
};

void ReleaseIdlePrivacyWorkerImage(PrivacyGuard* guard) {
  // The image handle prevents replacement while its worker is running. Pending
  // recovery owns the snapshot, not a worker executable that has already exited.
  if (!guard->process) guard->worker_image.reset();
}

std::atomic<bool> g_privacy_active{false};
std::mutex g_privacy_process_mutex;
HANDLE g_privacy_process = nullptr;
bool g_privacy_launch_pending = false;

void BeginPrivacyProcessLaunch() {
  std::lock_guard<std::mutex> lock(g_privacy_process_mutex);
  g_privacy_launch_pending = true;
  g_privacy_active.store(true, std::memory_order_release);
}

void EndPrivacyProcessLaunch() {
  std::lock_guard<std::mutex> lock(g_privacy_process_mutex);
  g_privacy_launch_pending = false;
}

bool TrackPrivacyProcess(HANDLE process) {
  HANDLE duplicate = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), process, GetCurrentProcess(),
                       &duplicate, SYNCHRONIZE, FALSE, 0)) {
    EndPrivacyProcessLaunch();
    return false;
  }
  std::lock_guard<std::mutex> lock(g_privacy_process_mutex);
  if (g_privacy_process) CloseHandle(g_privacy_process);
  g_privacy_process = duplicate;
  g_privacy_launch_pending = false;
  return true;
}

void ClearTrackedPrivacyProcess() {
  std::lock_guard<std::mutex> lock(g_privacy_process_mutex);
  if (g_privacy_process) CloseHandle(g_privacy_process);
  g_privacy_process = nullptr;
  g_privacy_launch_pending = false;
}

bool RefreshPrivacyActivity(bool snapshot_exists) {
  std::lock_guard<std::mutex> lock(g_privacy_process_mutex);
  if (!snapshot_exists && !g_privacy_launch_pending && g_privacy_process &&
      WaitForSingleObject(g_privacy_process, 0) == WAIT_OBJECT_0) {
    CloseHandle(g_privacy_process);
    g_privacy_process = nullptr;
    g_privacy_active.store(false, std::memory_order_release);
  }
  return g_privacy_active.load(std::memory_order_acquire) || snapshot_exists;
}

DWORD ErrorOr(DWORD fallback) {
  const DWORD error = GetLastError();
  return error == ERROR_SUCCESS ? fallback : error;
}

std::wstring ServiceDirectory() {
  wchar_t windows[MAX_PATH] = {};
  const UINT length = GetSystemWindowsDirectoryW(windows, MAX_PATH);
  if (!length || length >= MAX_PATH) return {};
  return std::wstring(windows, length) + L"\\System32\\" +
         kSecureCaptureServiceDirectory;
}

bool IsAdministrator() {
  Handle token;
  HANDLE raw = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)) return false;
  token.reset(raw);
  TOKEN_ELEVATION elevation = {};
  DWORD size = 0;
  if (!GetTokenInformation(token.get(), TokenElevation, &elevation,
                           sizeof(elevation), &size) ||
      !elevation.TokenIsElevated) {
    SetLastError(ERROR_ELEVATION_REQUIRED);
    return false;
  }
  BYTE sid[SECURITY_MAX_SID_SIZE] = {};
  DWORD sid_size = sizeof(sid);
  BOOL member = FALSE;
  if (!CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, sid, &sid_size) ||
      !CheckTokenMembership(nullptr, sid, &member) || !member) {
    SetLastError(ERROR_ACCESS_DENIED);
    return false;
  }
  return true;
}

bool IsRegularFile(HANDLE file) {
  FILE_ATTRIBUTE_TAG_INFO info = {};
  return GetFileType(file) == FILE_TYPE_DISK &&
         GetFileInformationByHandleEx(file, FileAttributeTagInfo, &info,
                                      sizeof(info)) &&
         !(info.FileAttributes &
           (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY));
}

bool CanonicalPath(HANDLE file, std::wstring* path) {
  std::vector<wchar_t> buffer(kPathCapacity);
  const DWORD length = GetFinalPathNameByHandleW(
      file, buffer.data(), static_cast<DWORD>(buffer.size()),
      FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  if (!length || length >= buffer.size()) return false;
  path->assign(buffer.data(), length);
  // Do not approve UNC paths, device paths or removable/network volumes.
  if (path->size() < 7 || path->compare(0, 4, L"\\\\?\\") != 0 ||
      (*path)[5] != L':' || (*path)[6] != L'\\') {
    SetLastError(ERROR_BAD_PATHNAME);
    return false;
  }
  const wchar_t root[] = {(*path)[4], L':', L'\\', L'\0'};
  if (GetDriveTypeW(root) != DRIVE_FIXED) {
    SetLastError(ERROR_BAD_PATHNAME);
    return false;
  }
  return true;
}

bool OpenImage(const std::wstring& path, Handle* image,
               std::wstring* canonical) {
  image->reset(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
  if (!*image) return false;
  if (!IsRegularFile(image->get()) || !CanonicalPath(image->get(), canonical)) {
    SetLastError(ERROR_BAD_EXE_FORMAT);
    return false;
  }
  return true;
}

bool Sha256(HANDLE file, UCHAR (&digest)[32]) {
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  BCRYPT_HASH_HANDLE hash = nullptr;
  if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM,
                                  nullptr, 0) < 0) {
    SetLastError(ERROR_GEN_FAILURE);
    return false;
  }
  DWORD object_size = 0;
  DWORD returned = 0;
  bool ok = BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH,
                              reinterpret_cast<PUCHAR>(&object_size),
                              sizeof(object_size), &returned, 0) >= 0;
  std::vector<UCHAR> object(ok ? object_size : 0);
  if (ok) {
    ok = BCryptCreateHash(algorithm, &hash, object.data(), object_size,
                           nullptr, 0, 0) >= 0;
  }
  LARGE_INTEGER start = {};
  if (ok) ok = SetFilePointerEx(file, start, nullptr, FILE_BEGIN) != FALSE;
  std::array<UCHAR, 65536> buffer;
  while (ok) {
    DWORD read = 0;
    if (!ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()),
                   &read, nullptr)) {
      ok = false;
      break;
    }
    if (!read) break;
    ok = BCryptHashData(hash, buffer.data(), read, 0) >= 0;
  }
  if (ok) ok = BCryptFinishHash(hash, digest, sizeof(digest), 0) >= 0;
  if (hash) BCryptDestroyHash(hash);
  BCryptCloseAlgorithmProvider(algorithm, 0);
  if (!ok) SetLastError(ERROR_CRC);
  return ok;
}

bool Protect(HANDLE object, bool directory) {
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  const wchar_t* sddl = directory
      ? L"O:BAG:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;GRGX;;;BU)"
      : L"O:BAG:SYD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;GRGX;;;BU)";
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          sddl, SDDL_REVISION_1, &descriptor, nullptr)) return false;
  PSID owner = nullptr;
  PACL dacl = nullptr;
  BOOL defaulted = FALSE;
  BOOL present = FALSE;
  bool ok = GetSecurityDescriptorOwner(descriptor, &owner, &defaulted) &&
            GetSecurityDescriptorDacl(descriptor, &present, &dacl, &defaulted);
  DWORD error = ERROR_INVALID_SECURITY_DESCR;
  if (ok) {
    error = SetSecurityInfo(object, SE_FILE_OBJECT,
        OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION |
            PROTECTED_DACL_SECURITY_INFORMATION,
        owner, nullptr, dacl, nullptr);
    ok = error == ERROR_SUCCESS;
  }
  LocalFree(descriptor);
  if (!ok) SetLastError(error);
  return ok;
}

bool EnsureServiceDirectory(std::wstring* directory) {
  *directory = ServiceDirectory();
  if (directory->empty()) return false;
  PSECURITY_DESCRIPTOR sd = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"O:BAG:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;GRGX;;;BU)",
          SDDL_REVISION_1, &sd, nullptr)) return false;
  SECURITY_ATTRIBUTES sa = {sizeof(sa), sd, FALSE};
  const BOOL created = CreateDirectoryW(directory->c_str(), &sa);
  const DWORD error = created ? ERROR_SUCCESS : GetLastError();
  LocalFree(sd);
  if (error != ERROR_SUCCESS && error != ERROR_ALREADY_EXISTS) {
    SetLastError(error);
    return false;
  }
  Handle dir(CreateFileW(directory->c_str(), READ_CONTROL | WRITE_DAC |
                         WRITE_OWNER | FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS |
                         FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  FILE_ATTRIBUTE_TAG_INFO info = {};
  if (!dir || !GetFileInformationByHandleEx(dir.get(), FileAttributeTagInfo,
                                           &info, sizeof(info)) ||
      !(info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
      (info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
    SetLastError(ERROR_ACCESS_DENIED);
    return false;
  }
  return Protect(dir.get(), true);
}

bool WriteRestrictedBlobAtomic(const std::wstring& path,
                               const BYTE* data,
                               size_t size) {
  if (!data || size == 0) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return false;
  }
  const wchar_t* kRestrictedSddl = L"O:BAG:SYD:PAI(A;;FA;;;SY)(A;;FA;;;BA)";
  PSECURITY_DESCRIPTOR sd = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          kRestrictedSddl, SDDL_REVISION_1, &sd, nullptr)) {
    return false;
  }
  SECURITY_ATTRIBUTES sa = {sizeof(sa), sd, FALSE};
  const std::wstring tmp_path = path + L".tmp";
  DeleteFileW(tmp_path.c_str());
  Handle tmp(CreateFileW(tmp_path.c_str(),
                         GENERIC_WRITE | READ_CONTROL | WRITE_DAC | WRITE_OWNER,
                         0, &sa, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                         nullptr));
  DWORD err = GetLastError();
  if (!tmp || !IsRegularFile(tmp.get())) {
    LocalFree(sd);
    if (tmp) {
      tmp.reset();
      DeleteFileW(tmp_path.c_str());
    }
    SetLastError(err ? err : ERROR_ACCESS_DENIED);
    return false;
  }
  DWORD written = 0;
  const BOOL wrote = WriteFile(tmp.get(), data, static_cast<DWORD>(size),
                               &written, nullptr) &&
                     written == size && FlushFileBuffers(tmp.get());
  err = GetLastError();
  tmp.reset();
  if (!wrote) {
    DeleteFileW(tmp_path.c_str());
    LocalFree(sd);
    SetLastError(err ? err : ERROR_WRITE_FAULT);
    return false;
  }
  if (!MoveFileExW(tmp_path.c_str(), path.c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    err = GetLastError();
    DeleteFileW(tmp_path.c_str());
    LocalFree(sd);
    SetLastError(err ? err : ERROR_ACCESS_DENIED);
    return false;
  }
  Handle final_file(CreateFileW(
      path.c_str(), READ_CONTROL | WRITE_DAC | WRITE_OWNER, FILE_SHARE_READ,
      nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (final_file) {
    PSID owner = nullptr;
    PACL dacl = nullptr;
    BOOL defaulted = FALSE, present = FALSE;
    if (GetSecurityDescriptorOwner(sd, &owner, &defaulted) &&
        GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted)) {
      SetSecurityInfo(final_file.get(), SE_FILE_OBJECT,
                      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION |
                          PROTECTED_DACL_SECURITY_INFORMATION,
                      owner, nullptr, dacl, nullptr);
    }
  }
  LocalFree(sd);
  return true;
}

bool CreateProtectedFile(const std::wstring& path, Handle* file) {
  PSECURITY_DESCRIPTOR sd = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"O:BAG:SYD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;GRGX;;;BU)",
          SDDL_REVISION_1, &sd, nullptr)) return false;
  SECURITY_ATTRIBUTES sa = {sizeof(sa), sd, FALSE};
  file->reset(CreateFileW(path.c_str(), GENERIC_WRITE | READ_CONTROL |
                          WRITE_DAC | WRITE_OWNER, 0, &sa, OPEN_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                          nullptr));
  const DWORD error = GetLastError();
  LocalFree(sd);
  if (!*file) { SetLastError(error); return false; }
  if (!IsRegularFile(file->get()) || !Protect(file->get(), false)) return false;
  LARGE_INTEGER start = {};
  return SetFilePointerEx(file->get(), start, nullptr, FILE_BEGIN) &&
         SetEndOfFile(file->get());
}

bool CopyProtected(const std::wstring& source, const std::wstring& destination) {
  Handle input;
  std::wstring canonical;
  if (!OpenImage(source, &input, &canonical)) return false;
  if (_wcsicmp(canonical.c_str(), (L"\\\\?\\" + destination).c_str()) == 0) {
    Handle same(CreateFileW(destination.c_str(), READ_CONTROL | WRITE_DAC |
                            WRITE_OWNER, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    return same && IsRegularFile(same.get()) && Protect(same.get(), false);
  }
  Handle output;
  if (!CreateProtectedFile(destination, &output)) return false;
  std::array<BYTE, 65536> buffer;
  for (;;) {
    DWORD read = 0;
    if (!ReadFile(input.get(), buffer.data(), static_cast<DWORD>(buffer.size()),
                   &read, nullptr)) return false;
    if (!read) break;
    DWORD written = 0;
    if (!WriteFile(output.get(), buffer.data(), read, &written, nullptr) ||
        written != read) return false;
  }
  return FlushFileBuffers(output.get()) != FALSE;
}

bool TokenData(HANDLE token, TOKEN_INFORMATION_CLASS kind,
               std::vector<BYTE>* bytes) {
  DWORD size = 0;
  GetTokenInformation(token, kind, nullptr, 0, &size);
  if (!size || size > 1024 * 1024) return false;
  bytes->resize(size);
  return GetTokenInformation(token, kind, bytes->data(), size, &size) != FALSE;
}

std::wstring SidString(PSID sid) {
  LPWSTR text = nullptr;
  if (!IsValidSid(sid) || !ConvertSidToStringSidW(sid, &text)) return {};
  const std::wstring result(text);
  LocalFree(text);
  return result;
}

bool ReadIdentity(HANDLE token, Identity* identity) {
  std::vector<BYTE> user;
  std::vector<BYTE> groups;
  TOKEN_STATISTICS statistics = {};
  DWORD size = 0;
  if (!TokenData(token, TokenUser, &user) ||
      !TokenData(token, TokenGroups, &groups) ||
      !GetTokenInformation(token, TokenStatistics, &statistics,
                            sizeof(statistics), &size) ||
      !GetTokenInformation(token, TokenSessionId, &identity->session,
                            sizeof(identity->session), &size)) return false;
  identity->sid = SidString(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid);
  identity->logon = statistics.AuthenticationId;
  const TOKEN_GROUPS* token_groups =
      reinterpret_cast<const TOKEN_GROUPS*>(groups.data());
  for (DWORD i = 0; i < token_groups->GroupCount; ++i) {
    const auto& group = token_groups->Groups[i];
    if ((group.Attributes & SE_GROUP_LOGON_ID) == SE_GROUP_LOGON_ID) {
      identity->logon_sid = SidString(group.Sid);
      break;
    }
  }
  return !identity->sid.empty() && !identity->logon_sid.empty();
}

bool SameIdentity(const Identity& a, const Identity& b) {
  return a.session == b.session && a.sid == b.sid &&
         a.logon_sid == b.logon_sid && a.logon.LowPart == b.logon.LowPart &&
         a.logon.HighPart == b.logon.HighPart;
}

bool ConsoleSid(std::wstring* sid) {
  const DWORD session = WTSGetActiveConsoleSessionId();
  if (!session || session == 0xffffffff) return false;
  HANDLE raw = nullptr;
  Handle token;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)) return false;
  token.reset(raw);
  DWORD token_session = 0;
  DWORD size = 0;
  if (!GetTokenInformation(token.get(), TokenSessionId, &token_session,
                            sizeof(token_session), &size) ||
      token_session != session) {
    SetLastError(ERROR_CTX_WINSTATION_ACCESS_DENIED);
    return false;
  }
  LPWSTR user = nullptr;
  LPWSTR domain = nullptr;
  DWORD bytes = 0;
  if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session,
                                   WTSUserName, &user, &bytes)) return false;
  const std::wstring username(user ? user : L"");
  if (user) WTSFreeMemory(user);
  if (username.empty()) { SetLastError(ERROR_NO_SUCH_LOGON_SESSION); return false; }
  if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session,
                                   WTSDomainName, &domain, &bytes)) return false;
  const std::wstring domain_name(domain ? domain : L"");
  if (domain) WTSFreeMemory(domain);
  const std::wstring account = domain_name.empty() ? username :
                              domain_name + L"\\" + username;
  DWORD sid_size = 0;
  DWORD domain_size = 0;
  SID_NAME_USE use = SidTypeUnknown;
  LookupAccountNameW(nullptr, account.c_str(), nullptr, &sid_size, nullptr,
                     &domain_size, &use);
  if (!sid_size || sid_size > SECURITY_MAX_SID_SIZE || !domain_size) return false;
  std::vector<BYTE> sid_bytes(sid_size);
  std::vector<wchar_t> domain_buffer(domain_size);
  if (!LookupAccountNameW(nullptr, account.c_str(), sid_bytes.data(), &sid_size,
                          domain_buffer.data(), &domain_size, &use) ||
      use != SidTypeUser) return false;
  *sid = SidString(sid_bytes.data());
  return !sid->empty();
}

bool LoadApproval(Approval* approval) {
  const std::wstring directory = ServiceDirectory();
  if (directory.empty()) return false;
  Handle file(CreateFileW((directory + L"\\" + kApprovalFile).c_str(),
      GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
      FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (!file || !IsRegularFile(file.get())) return false;
  LARGE_INTEGER size = {};
  DWORD read = 0;
  if (!GetFileSizeEx(file.get(), &size) || size.QuadPart != sizeof(*approval) ||
      !ReadFile(file.get(), approval, sizeof(*approval), &read, nullptr) ||
      read != sizeof(*approval) || approval->magic != kApprovalMagic ||
      approval->version != kSecureCaptureVersion ||
      !wmemchr(approval->sid, L'\0', kSidCapacity) ||
      !wmemchr(approval->path, L'\0', kPathCapacity) ||
      !approval->sid[0] || !approval->path[0]) return false;
  PSID sid = nullptr;
  if (!ConvertStringSidToSidW(approval->sid, &sid)) return false;
  const bool valid = IsValidSid(sid) != FALSE;
  LocalFree(sid);
  return valid;
}

bool GetApprovalStamp(const wchar_t* file, FILETIME* stamp) {
  HANDLE raw = CreateFileW(file, FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (raw == INVALID_HANDLE_VALUE) return false;
  BY_HANDLE_FILE_INFORMATION info = {};
  const bool ok = GetFileInformationByHandle(raw, &info) != 0;
  CloseHandle(raw);
  if (!ok) return false;
  *stamp = info.ftLastWriteTime;
  return true;
}

// Re-read the approval when its file changed (e.g. after --authorize-capture)
// so a re-authorisation takes effect without restarting the service.
bool ReloadApprovalIfChanged(Approval* approval, FILETIME* loaded_stamp) {
  const std::wstring directory = ServiceDirectory();
  if (directory.empty()) return false;
  FILETIME stamp = {};
  if (!GetApprovalStamp((directory + L"\\" + kApprovalFile).c_str(), &stamp))
    return false;
  if (CompareFileTime(&stamp, loaded_stamp) == 0) return false;
  auto next = std::make_unique<Approval>();
  if (!LoadApproval(next.get())) return false;  // partial write: retry later
  *approval = *next;
  *loaded_stamp = stamp;
  return true;
}

void LogCaptureDenial(const wchar_t* reason) {
  static ULONGLONG last_log = 0;
  const ULONGLONG now = GetTickCount64();
  if (last_log && now - last_log < 30000) return;
  last_log = now;
  wchar_t message[256] = {};
  swprintf_s(message,
      L"BaoCode secure capture request denied: %s "
      L"(after an update run baocode-vdd-helper --authorize-capture)",
      reason);
  OutputDebugStringW(message);
  HANDLE log = RegisterEventSourceW(nullptr, L"BaoCodePrivacy");
  if (!log) return;
  const wchar_t* strings[] = {message};
  ReportEventW(log, EVENTLOG_ERROR_TYPE, 0, 1004, nullptr, 1, 0,
               strings, nullptr);
  DeregisterEventSource(log);
}

bool EnablePrivilege(const wchar_t* name) {
  HANDLE raw = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY,
                         &raw)) return false;
  Handle token(raw);
  TOKEN_PRIVILEGES privileges = {};
  privileges.PrivilegeCount = 1;
  if (!LookupPrivilegeValueW(nullptr, name, &privileges.Privileges[0].Luid))
    return false;
  privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
  SetLastError(ERROR_SUCCESS);
  return AdjustTokenPrivileges(token.get(), FALSE, &privileges, 0, nullptr,
                                nullptr) && GetLastError() == ERROR_SUCCESS;
}

DWORD AuthenticateCaller(HANDLE pipe, const Approval& approval, Caller* caller,
                         const wchar_t** deny_reason = nullptr) {
  ULONG pid = 0;
  ULONG pipe_session = 0;
  const DWORD console = WTSGetActiveConsoleSessionId();
  if (!console || console == 0xffffffff ||
      !GetNamedPipeClientProcessId(pipe, &pid) || !pid ||
      !GetNamedPipeClientSessionId(pipe, &pipe_session) ||
      pipe_session != console) {
    if (deny_reason) *deny_reason = L"pipe-session";
    return ERROR_ACCESS_DENIED;
  }
  caller->pid = pid;
  caller->process.reset(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION |
                                    SYNCHRONIZE, FALSE, pid));
  if (!caller->process ||
      WaitForSingleObject(caller->process.get(), 0) != WAIT_TIMEOUT) {
    if (deny_reason) *deny_reason = L"open-process";
    return ERROR_ACCESS_DENIED;
  }
  HANDLE raw = nullptr;
  if (!OpenProcessToken(caller->process.get(), TOKEN_QUERY, &raw)) {
    if (deny_reason) *deny_reason = L"open-process-token";
    return ERROR_ACCESS_DENIED;
  }
  Handle token(raw);
  if (!ReadIdentity(token.get(), &caller->identity) ||
      caller->identity.session != console ||
      caller->identity.sid != approval.sid) {
    if (deny_reason) *deny_reason = L"caller-identity";
    return ERROR_ACCESS_DENIED;
  }

  // Bind the last pipe message to the same process token and interactive logon.
  if (!ImpersonateNamedPipeClient(pipe)) {
    if (deny_reason) *deny_reason = L"impersonate";
    return ERROR_ACCESS_DENIED;
  }
  raw = nullptr;
  const BOOL opened = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &raw);
  const BOOL reverted = RevertToSelf();
  Handle peer_token(raw);
  if (!reverted) {
    // Never reuse a service thread whose caller impersonation could not end.
    ExitProcess(ERROR_ACCESS_DENIED);
  }
  Identity peer;
  if (!opened || !ReadIdentity(peer_token.get(), &peer) ||
      !SameIdentity(peer, caller->identity)) {
    if (deny_reason) *deny_reason = L"peer-identity";
    return ERROR_ACCESS_DENIED;
  }
  raw = nullptr;
  if (!WTSQueryUserToken(console, &raw)) {
    if (deny_reason) *deny_reason = L"wts-user-token";
    return ERROR_ACCESS_DENIED;
  }
  Handle console_token(raw);
  Identity console_identity;
  if (!ReadIdentity(console_token.get(), &console_identity) ||
      !SameIdentity(console_identity, caller->identity)) {
    if (deny_reason) *deny_reason = L"console-identity";
    return ERROR_ACCESS_DENIED;
  }

  std::vector<wchar_t> path(kPathCapacity);
  DWORD length = static_cast<DWORD>(path.size());
  if (!QueryFullProcessImageNameW(caller->process.get(), 0, path.data(), &length)) {
    if (deny_reason) *deny_reason = L"query-image-name";
    return ERROR_ACCESS_DENIED;
  }
  std::wstring canonical;
  if (!OpenImage(std::wstring(path.data(), length), &caller->image, &canonical)) {
    if (deny_reason) *deny_reason = L"open-image";
    return ERROR_ACCESS_DENIED;
  }
  if (_wcsicmp(canonical.c_str(), approval.path) != 0) {
    if (deny_reason) *deny_reason = L"path-mismatch";
    return ERROR_ACCESS_DENIED;
  }
  UCHAR digest[32] = {};
  if (!Sha256(caller->image.get(), digest)) {
    if (deny_reason) *deny_reason = L"hash-read";
    return ERROR_ACCESS_DENIED;
  }
  if (std::memcmp(digest, approval.sha256, sizeof(digest)) != 0) {
    if (deny_reason) *deny_reason = L"hash-mismatch (baocode.exe changed; re-authorize)";
    return ERROR_ACCESS_DENIED;
  }
  if (WaitForSingleObject(caller->process.get(), 0) != WAIT_TIMEOUT) {
    if (deny_reason) *deny_reason = L"process-exited";
    return ERROR_ACCESS_DENIED;
  }
  return ERROR_SUCCESS;
}

void StopWorker(Worker* worker) {
  if (worker->job) TerminateJobObject(worker->job.get(), ERROR_CANCELLED);
  if (worker->process) WaitForSingleObject(worker->process.get(), 1000);
  worker->job.reset();
  worker->process.reset();
  worker->worker_image.reset();
  worker->host_image.reset();
  worker->owner.reset();
}

void PruneWorkers(std::vector<Worker>* workers) {
  const DWORD console = WTSGetActiveConsoleSessionId();
  for (auto it = workers->begin(); it != workers->end();) {
    if (it->session != console ||
        WaitForSingleObject(it->owner.get(), 0) != WAIT_TIMEOUT ||
        WaitForSingleObject(it->process.get(), 0) != WAIT_TIMEOUT) {
      StopWorker(&*it);
      it = workers->erase(it);
    } else {
      ++it;
    }
  }
}

bool ValidRequest(const SecureCaptureRequest& request) {
  if (request.magic != kSecureCaptureControlMagic ||
      request.version != kSecureCaptureVersion ||
      (request.command != SecureCaptureCommand::kStart &&
       request.command != SecureCaptureCommand::kStop &&
       request.command != SecureCaptureCommand::kPrivacyStart &&
       request.command != SecureCaptureCommand::kPrivacyStop &&
       request.command != SecureCaptureCommand::kPrivacyInspect &&
       request.command != SecureCaptureCommand::kAutoUnlockStatus &&
       request.command != SecureCaptureCommand::kAutoUnlockSet &&
       request.command != SecureCaptureCommand::kAutoUnlockClear)) return false;
  if (request.command == SecureCaptureCommand::kAutoUnlockSet) {
    return request.max_width >= 1 &&
           request.max_width <= kMaxAutoUnlockSecretChars &&
           request.max_height <= 1;
  }
  if (request.command != SecureCaptureCommand::kStart) return true;
  if (request.max_width > kSecureCaptureMaxDimension ||
      request.max_height > kSecureCaptureMaxDimension ||
      (request.max_width && (request.max_width & 1)) ||
      (request.max_height && (request.max_height & 1)) ||
      request.frame_rate < 1 || request.frame_rate > 60 ||
      !wmemchr(request.device_name, L'\0', std::size(request.device_name)))
    return false;
  if (!request.device_name[0]) return true;
  constexpr wchar_t prefix[] = L"\\\\.\\DISPLAY";
  if (wcsncmp(request.device_name, prefix, std::size(prefix) - 1) != 0)
    return false;
  const wchar_t* digit = request.device_name + std::size(prefix) - 1;
  if (!*digit) return false;
  for (; *digit; ++digit) if (*digit < L'0' || *digit > L'9') return false;
  return true;
}

DWORD LaunchWorker(Caller* caller, const SecureCaptureRequest& request,
                   Worker* worker, SecureCaptureReply* reply) {
  const std::wstring directory = ServiceDirectory();
  if (directory.empty()) return ERROR_PATH_NOT_FOUND;
  wchar_t module[MAX_PATH] = {};
  const DWORD module_length = GetModuleFileNameW(nullptr, module, MAX_PATH);
  if (!module_length || module_length >= MAX_PATH ||
      _wcsicmp(module, (directory + L"\\" + kSecureCaptureHelperFile).c_str()) != 0)
    return ERROR_ACCESS_DENIED;
  const std::wstring executable = directory + L"\\" + kSecureCaptureWorkerFile;
  std::wstring canonical;
  if (!OpenImage(executable, &worker->worker_image, &canonical))
    return ErrorOr(ERROR_FILE_NOT_FOUND);
  if (_wcsicmp(canonical.c_str(), (L"\\\\?\\" + executable).c_str()) != 0)
    return ERROR_ACCESS_DENIED;

  UUID uuid = {};
  const RPC_STATUS uuid_status = UuidCreate(&uuid);
  if (uuid_status != RPC_S_OK && uuid_status != RPC_S_UUID_LOCAL_ONLY)
    return ERROR_GEN_FAILURE;
  RPC_WSTR uuid_text = nullptr;
  if (UuidToStringW(&uuid, &uuid_text) != RPC_S_OK) return ERROR_GEN_FAILURE;
  worker->frame_pipe = std::wstring(kSecureCaptureFramePipePrefix) +
                       reinterpret_cast<wchar_t*>(uuid_text);
  RpcStringFreeW(&uuid_text);
  const std::wstring command = L"\"" + executable + L"\" --pipe \"" +
      worker->frame_pipe + L"\" --host-pid " + std::to_wstring(caller->pid) +
      L" --session " + std::to_wstring(caller->identity.session) +
      L" --device \"" + request.device_name + L"\" --max-width " +
      std::to_wstring(request.max_width) + L" --max-height " +
      std::to_wstring(request.max_height) + L" --fps " +
      std::to_wstring(request.frame_rate);

  HANDLE raw = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE,
                         &raw)) return ErrorOr(ERROR_ACCESS_DENIED);
  Handle system_token(raw);
  std::vector<BYTE> user;
  if (!TokenData(system_token.get(), TokenUser, &user) ||
      !IsWellKnownSid(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid,
                       WinLocalSystemSid)) return ERROR_ACCESS_DENIED;
  raw = nullptr;
  if (!DuplicateTokenEx(system_token.get(), TOKEN_ALL_ACCESS, nullptr,
                         SecurityImpersonation, TokenPrimary, &raw))
    return ErrorOr(ERROR_ACCESS_DENIED);
  Handle primary(raw);
  DWORD session = caller->identity.session;
  if (!SetTokenInformation(primary.get(), TokenSessionId, &session,
                            sizeof(session))) return ErrorOr(ERROR_ACCESS_DENIED);
  worker->job.reset(CreateJobObjectW(nullptr, nullptr));
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
                                          JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
  if (!worker->job || !SetInformationJobObject(worker->job.get(),
      JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
    return ErrorOr(ERROR_ACCESS_DENIED);
  LPVOID environment = nullptr;
  if (!CreateEnvironmentBlock(&environment, primary.get(), FALSE))
    return ErrorOr(ERROR_ENVVAR_NOT_FOUND);
  STARTUPINFOW startup = {};
  startup.cb = sizeof(startup);
  wchar_t desktop[] = L"winsta0\\default";
  startup.lpDesktop = desktop;
  PROCESS_INFORMATION process = {};
  std::vector<wchar_t> mutable_command(command.begin(), command.end());
  mutable_command.push_back(L'\0');
  const BOOL created = CreateProcessAsUserW(primary.get(), executable.c_str(),
      mutable_command.data(), nullptr, nullptr, FALSE,
      CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW,
      environment, directory.c_str(), &startup, &process);
  const DWORD create_error = created ? ERROR_SUCCESS : GetLastError();
  DestroyEnvironmentBlock(environment);
  if (!created) return create_error;
  worker->process.reset(process.hProcess);
  Handle thread(process.hThread);
  if (!AssignProcessToJobObject(worker->job.get(), worker->process.get())) {
    const DWORD error = ErrorOr(ERROR_ACCESS_DENIED);
    // This exact handle came from our suspended CreateProcessAsUser call.
    TerminateProcess(worker->process.get(), error);
    WaitForSingleObject(worker->process.get(), 1000);
    return error;
  }
  if (WTSGetActiveConsoleSessionId() != session ||
      WaitForSingleObject(caller->process.get(), 0) != WAIT_TIMEOUT)
    return ERROR_NO_SUCH_LOGON_SESSION;
  if (ResumeThread(thread.get()) == static_cast<DWORD>(-1))
    return ErrorOr(ERROR_GEN_FAILURE);
  worker->host_pid = caller->pid;
  worker->session = session;
  worker->owner = std::move(caller->process);
  worker->host_image = std::move(caller->image);
  reply->worker_pid = process.dwProcessId;
  wcscpy_s(reply->frame_pipe, worker->frame_pipe.c_str());
  return ERROR_SUCCESS;
}

bool ReadPrivacyState(const PrivacyGuard& guard, PrivacyGuardState* state) {
  if (!guard.mapping) return false;
  const void* view = MapViewOfFile(guard.mapping.get(), FILE_MAP_READ, 0, 0,
                                  sizeof(*state));
  if (!view) return false;
  std::memcpy(state, view, sizeof(*state));
  UnmapViewOfFile(view);
  return state->magic == kPrivacyStateMagic;
}

DWORD LaunchPrivacy(Caller* caller, PrivacyGuard* guard, bool recovery,
                    bool owned_vdd = false, bool inspect = false) {
  const std::wstring directory = ServiceDirectory();
  if (directory.empty()) return ERROR_PATH_NOT_FOUND;
  wchar_t module[MAX_PATH] = {};
  const DWORD length = GetModuleFileNameW(nullptr, module, MAX_PATH);
  if (!length || length >= MAX_PATH ||
      _wcsicmp(module, (directory + L"\\" + kSecureCaptureHelperFile).c_str()))
    return ERROR_ACCESS_DENIED;
  const std::wstring executable = directory + L"\\" + kSecureCaptureWorkerFile;
  std::wstring canonical;
  if (!OpenImage(executable, &guard->worker_image, &canonical))
    return ErrorOr(ERROR_FILE_NOT_FOUND);
  if (_wcsicmp(canonical.c_str(), (L"\\\\?\\" + executable).c_str()))
    return ERROR_ACCESS_DENIED;
  UUID uuid = {};
  const RPC_STATUS status = UuidCreate(&uuid);
  if (status != RPC_S_OK && status != RPC_S_UUID_LOCAL_ONLY)
    return ERROR_GEN_FAILURE;
  RPC_WSTR uuid_text = nullptr;
  if (UuidToStringW(&uuid, &uuid_text) != RPC_S_OK) return ERROR_GEN_FAILURE;
  const std::wstring name = std::wstring(kPrivacyObjectPrefix) +
                           reinterpret_cast<wchar_t*>(uuid_text);
  RpcStringFreeW(&uuid_text);
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
      L"D:P(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1, &descriptor, nullptr))
    return ErrorOr(ERROR_ACCESS_DENIED);
  SECURITY_ATTRIBUTES attributes = {sizeof(attributes), descriptor, FALSE};
  guard->stop.reset(CreateEventW(&attributes, TRUE, FALSE,
                                 (name + L"-stop").c_str()));
  guard->ready.reset(CreateEventW(&attributes, TRUE, FALSE,
                                  (name + L"-ready").c_str()));
  guard->unlock.reset(CreateEventW(&attributes, FALSE, FALSE,
                                   (name + L"-unlock").c_str()));
  guard->mapping.reset(CreateFileMappingW(INVALID_HANDLE_VALUE, &attributes,
      PAGE_READWRITE, 0, sizeof(PrivacyGuardState), (name + L"-state").c_str()));
  const DWORD objects_error = ErrorOr(ERROR_ACCESS_DENIED);
  LocalFree(descriptor);
  if (!guard->stop || !guard->ready || !guard->unlock || !guard->mapping)
    return objects_error;
  auto* state = static_cast<PrivacyGuardState*>(MapViewOfFile(
      guard->mapping.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
      sizeof(PrivacyGuardState)));
  if (!state) return ErrorOr(ERROR_NOT_ENOUGH_MEMORY);
  PrivacyGuardState initial;
  initial.session = caller->identity.session;
  initial.broker_pid = GetCurrentProcessId();
  initial.host_pid = recovery || inspect ? 0 : caller->pid;
  initial.enabled_vdd = owned_vdd ? 1u : 0u;
  initial.lock_on_exit = guard->lock_on_exit ? 1u : 0u;
  initial.auto_unlock =
      (!recovery && !inspect && guard->auto_unlock) ? 1u : 0u;
  std::memcpy(state, &initial, sizeof(initial));
  UnmapViewOfFile(state);
  const std::wstring command = L"\"" + executable + L"\" " +
      (inspect ? L"--privacy-inspect" :
       (recovery ? L"--privacy-recover" : L"--privacy-guard")) + L" \"" +
      name + L"\" --session " + std::to_wstring(initial.session) +
      L" --broker-pid " + std::to_wstring(initial.broker_pid) + L" " +
      std::to_wstring(initial.host_pid);
  HANDLE raw = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &raw))
    return ErrorOr(ERROR_ACCESS_DENIED);
  Handle token(raw);
  raw = nullptr;
  if (!DuplicateTokenEx(token.get(), TOKEN_ALL_ACCESS, nullptr,
                        SecurityImpersonation, TokenPrimary, &raw))
    return ErrorOr(ERROR_ACCESS_DENIED);
  Handle primary(raw);
  DWORD session = initial.session;
  if (!SetTokenInformation(primary.get(), TokenSessionId, &session,
                            sizeof(session))) return ErrorOr(ERROR_ACCESS_DENIED);
  LPVOID environment = nullptr;
  if (!CreateEnvironmentBlock(&environment, primary.get(), FALSE))
    return ErrorOr(ERROR_ENVVAR_NOT_FOUND);
  STARTUPINFOW startup = {};
  startup.cb = sizeof(startup);
  wchar_t desktop[] = L"winsta0\\default";
  startup.lpDesktop = desktop;
  PROCESS_INFORMATION process = {};
  std::vector<wchar_t> mutable_command(command.begin(), command.end());
  mutable_command.push_back(L'\0');
  if (!inspect) BeginPrivacyProcessLaunch();
  const BOOL created = CreateProcessAsUserW(primary.get(), executable.c_str(),
      mutable_command.data(), nullptr, nullptr, FALSE,
      CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW, environment,
      directory.c_str(), &startup, &process);
  const DWORD create_error = created ? ERROR_SUCCESS : GetLastError();
  DestroyEnvironmentBlock(environment);
  if (!created) {
    if (!inspect) EndPrivacyProcessLaunch();
    return create_error;
  }
  CloseHandle(process.hThread);
  guard->process.reset(process.hProcess);
  guard->host_pid = initial.host_pid;
  guard->session = initial.session;
  guard->owner = std::move(caller->process);
  guard->host_image = std::move(caller->image);
  if (!inspect && !TrackPrivacyProcess(guard->process.get())) {
    SetEvent(guard->stop.get());
    return ErrorOr(ERROR_NOT_ENOUGH_MEMORY);
  }
  HANDLE waits[] = {guard->ready.get(), guard->process.get()};
  const DWORD wait = WaitForMultipleObjects(2, waits, FALSE, 12000);
  PrivacyGuardState result;
  if (wait != WAIT_OBJECT_0 || !ReadPrivacyState(*guard, &result)) {
    SetEvent(guard->stop.get());
    return wait == WAIT_TIMEOUT ? ERROR_TIMEOUT : ERROR_PROCESS_ABORTED;
  }
  guard->owned_vdd = result.enabled_vdd != 0;
  if (result.error) return result.error;
  if (inspect) {
    if (!wmemchr(result.diagnostics, L'\0', std::size(result.diagnostics)))
      return ERROR_INVALID_DATA;
    guard->device_name = result.diagnostics;
  } else if (!recovery) {
    if (!wmemchr(result.device_name, L'\0', std::size(result.device_name)) ||
        !result.device_name[0]) return ERROR_INVALID_DATA;
    guard->device_name = result.device_name;
  }
  return ERROR_SUCCESS;
}

bool HasPrivacySnapshot() {
  const std::wstring directory = ServiceDirectory();
  return !directory.empty() && GetFileAttributesW((directory +
      L"\\privacy-display-state.bin").c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool PrivacyRecoveryDue(const PrivacyGuard& guard, bool pending,
                        ULONGLONG now) {
  return pending && !guard.process && guard.recovery.Due(now);
}

bool HasPrivacyRecoveryWork(const PrivacyGuard& guard) {
  return HasPrivacySnapshot() || guard.owned_vdd;
}

void LogPrivacyRecovery(const wchar_t* stage, const wchar_t* trigger,
                        const PrivacyGuard& guard, DWORD error,
                        DWORD restore_error, DWORD exit_code) {
  wchar_t message[384] = {};
  swprintf_s(message,
      L"BaoCode privacy broker: stage=%s trigger=%s attempt=%lu "
      L"restore_error=%lu exit=%lu error=%lu pid=%lu host_pid=%lu",
      stage, trigger, guard.recovery.attempts, restore_error, exit_code,
      error, guard.process ? GetProcessId(guard.process.get()) : 0,
      guard.host_pid);
  OutputDebugStringW(message);
  HANDLE log = RegisterEventSourceW(nullptr, L"BaoCodePrivacy");
  if (!log) return;
  const wchar_t* strings[] = {message};
  const WORD type = error || restore_error ||
      (exit_code != ERROR_SUCCESS && exit_code != STILL_ACTIVE)
      ? EVENTLOG_ERROR_TYPE : EVENTLOG_INFORMATION_TYPE;
  ReportEventW(log, type, 0, 1002, nullptr, 1, 0, strings, nullptr);
  DeregisterEventSource(log);
}

DWORD FinishPrivacy(PrivacyGuard* guard, bool retry_recovery = false,
                    const wchar_t* trigger = L"automatic") {
  DWORD error = ERROR_SUCCESS;
  PrivacyGuardState previous;
  if (ReadPrivacyState(*guard, &previous))
    guard->owned_vdd = previous.enabled_vdd != 0;
  if (retry_recovery) guard->recovery = {};
  if (guard->process) {
    SetEvent(guard->stop.get());
    if (WaitForSingleObject(guard->process.get(), 12000) != WAIT_OBJECT_0) {
      PrivacyGuardState state;
      const DWORD restore_error = ReadPrivacyState(*guard, &state)
          ? state.restore_error : ERROR_INVALID_DATA;
      LogPrivacyRecovery(L"guard-wait", trigger, *guard, ERROR_TIMEOUT,
                          restore_error, STILL_ACTIVE);
      return ERROR_TIMEOUT;
    }
    PrivacyGuardState state;
    const bool have_state = ReadPrivacyState(*guard, &state);
    if (have_state) guard->owned_vdd = state.enabled_vdd != 0;
    if (!GetExitCodeProcess(guard->process.get(), &error))
      error = ErrorOr(ERROR_PROCESS_ABORTED);
    LogPrivacyRecovery(L"guard-exit", trigger, *guard, error,
                        have_state ? state.restore_error : ERROR_INVALID_DATA,
                        error);
    guard->process.reset();
    ReleaseIdlePrivacyWorkerImage(guard);
    if (HasPrivacyRecoveryWork(*guard))
      guard->recovery.DeferAfterCompletion(GetTickCount64());
  }
  // A separate process recovers the flushed snapshot even if the guard itself
  // crashed. Keep retrying pending state at a bounded rate until it succeeds.
  if (PrivacyRecoveryDue(*guard, HasPrivacyRecoveryWork(*guard),
                         GetTickCount64())) {
    Caller recovery;
    recovery.identity.session = WTSGetActiveConsoleSessionId();
    PrivacyGuard replacement;
    replacement.recovery = guard->recovery;
    replacement.recovery.StartAttempt(GetTickCount64());
    replacement.owned_vdd = guard->owned_vdd;
    replacement.lock_on_exit = guard->lock_on_exit;
    error = LaunchPrivacy(&recovery, &replacement, true,
                           replacement.owned_vdd);
    if (!error && WaitForSingleObject(replacement.process.get(), 1000) !=
                   WAIT_OBJECT_0) error = ERROR_TIMEOUT;
    // Launch can fail before creating a process. Preserve its attempt count and
    // ownership too, and leave a full delay after this operation completes.
    replacement.recovery.DeferAfterCompletion(GetTickCount64());
    PrivacyGuardState state;
    const bool have_state = ReadPrivacyState(replacement, &state);
    if (have_state) replacement.owned_vdd = state.enabled_vdd != 0;
    DWORD exit_code = STILL_ACTIVE;
    if (replacement.process &&
        !GetExitCodeProcess(replacement.process.get(), &exit_code))
      exit_code = ErrorOr(ERROR_PROCESS_ABORTED);
    LogPrivacyRecovery(L"recovery-launch", trigger, replacement, error,
                        have_state ? state.restore_error : ERROR_INVALID_DATA,
                        exit_code);
    *guard = std::move(replacement);
  }
  // LaunchPrivacy can open the image and then fail before creating a process.
  ReleaseIdlePrivacyWorkerImage(guard);
  if (!HasPrivacyRecoveryWork(*guard)) {
    g_privacy_active.store(false, std::memory_order_release);
    ClearTrackedPrivacyProcess();
    *guard = PrivacyGuard();
  } else {
    g_privacy_active.store(true, std::memory_order_release);
    if (!error) error = ERROR_BUSY;
  }
  return error;
}

bool PipeIo(HANDLE pipe, HANDLE stop, bool write, void* data, DWORD size,
            DWORD timeout) {
  Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!event) return false;
  OVERLAPPED operation = {};
  operation.hEvent = event.get();
  DWORD transferred = 0;
  BOOL ok = write ? WriteFile(pipe, data, size, &transferred, &operation)
                  : ReadFile(pipe, data, size, &transferred, &operation);
  if (!ok && GetLastError() == ERROR_IO_PENDING) {
    HANDLE waits[] = {stop, event.get()};
    if (WaitForMultipleObjects(2, waits, FALSE, timeout) != WAIT_OBJECT_0 + 1) {
      CancelIoEx(pipe, &operation);
      GetOverlappedResult(pipe, &operation, &transferred, TRUE);
      return false;
    }
    ok = GetOverlappedResult(pipe, &operation, &transferred, FALSE);
  }
  return ok && transferred == size;
}

bool Accept(HANDLE pipe, HANDLE stop, std::vector<Worker>* workers,
            PrivacyGuard* privacy) {
  Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!event) return false;
  OVERLAPPED operation = {};
  operation.hEvent = event.get();
  if (ConnectNamedPipe(pipe, &operation)) return true;
  const DWORD error = GetLastError();
  if (error == ERROR_PIPE_CONNECTED) return true;
  if (error != ERROR_IO_PENDING) return false;
  HANDLE waits[] = {stop, event.get()};
  for (;;) {
    PruneWorkers(workers);
    if ((privacy->process &&
         WaitForSingleObject(privacy->process.get(), 0) == WAIT_OBJECT_0) ||
        PrivacyRecoveryDue(*privacy, HasPrivacyRecoveryWork(*privacy),
                           GetTickCount64()))
      FinishPrivacy(privacy, false, L"accept-maintenance");
    const DWORD wait = WaitForMultipleObjects(2, waits, FALSE, 250);
    if (wait == WAIT_OBJECT_0 + 1) {
      DWORD unused = 0;
      return GetOverlappedResult(pipe, &operation, &unused, FALSE) != FALSE;
    }
    if (wait != WAIT_TIMEOUT) {
      CancelIoEx(pipe, &operation);
      DWORD unused = 0;
      GetOverlappedResult(pipe, &operation, &unused, TRUE);
      return false;
    }
  }
}

}  // namespace

bool WaitForSecurePrivacyRestore() {
  const ULONGLONG deadline = GetTickCount64() + 15000;
  while (IsSecurePrivacyRestorePending() && GetTickCount64() < deadline)
    Sleep(50);
  return !IsSecurePrivacyRestorePending();
}

bool IsSecurePrivacyRestorePending() {
  return RefreshPrivacyActivity(HasPrivacySnapshot());
}

DWORD AuthorizeSecureCaptureHost(const std::wstring& host_exe) {
  if (!IsAdministrator()) return ErrorOr(ERROR_ELEVATION_REQUIRED);
  auto approval = std::make_unique<Approval>();
  Handle image;
  std::wstring canonical;
  std::wstring sid;
  if (!OpenImage(host_exe, &image, &canonical) ||
      canonical.size() < 4 ||
      _wcsicmp(canonical.c_str() + canonical.size() - 4, L".exe") != 0)
    return ErrorOr(ERROR_BAD_EXE_FORMAT);
  if (!ConsoleSid(&sid)) return ErrorOr(ERROR_NO_SUCH_LOGON_SESSION);
  if (sid.size() >= std::size(approval->sid) ||
      canonical.size() >= std::size(approval->path)) return ERROR_FILENAME_EXCED_RANGE;
  wcscpy_s(approval->sid, sid.c_str());
  wcscpy_s(approval->path, canonical.c_str());
  if (!Sha256(image.get(), approval->sha256)) return ErrorOr(ERROR_CRC);
  std::wstring directory;
  if (!EnsureServiceDirectory(&directory)) return ErrorOr(ERROR_ACCESS_DENIED);
  Handle file;
  if (!CreateProtectedFile(directory + L"\\" + kApprovalFile, &file))
    return ErrorOr(ERROR_ACCESS_DENIED);
  DWORD written = 0;
  if (!WriteFile(file.get(), approval.get(), sizeof(*approval), &written,
                   nullptr) || written != sizeof(*approval) ||
      !FlushFileBuffers(file.get())) return ErrorOr(ERROR_WRITE_FAULT);
  return ERROR_SUCCESS;
}

DWORD StageSecureCaptureServiceBinaries(const std::wstring& source_helper,
                                        std::wstring* staged_helper) {
  if (!staged_helper) return ERROR_INVALID_PARAMETER;
  if (!IsAdministrator()) return ErrorOr(ERROR_ELEVATION_REQUIRED);
  const size_t slash = source_helper.find_last_of(L"\\/");
  if (slash == std::wstring::npos) return ERROR_BAD_PATHNAME;
  const std::wstring source_worker = source_helper.substr(0, slash + 1) +
                                     kSecureCaptureWorkerFile;
  std::wstring directory;
  if (!EnsureServiceDirectory(&directory)) return ErrorOr(ERROR_ACCESS_DENIED);
  const std::wstring destination = directory + L"\\" + kSecureCaptureHelperFile;
  if (!CopyProtected(source_worker, directory + L"\\" + kSecureCaptureWorkerFile) ||
      !CopyProtected(source_helper, destination)) return ErrorOr(ERROR_WRITE_FAULT);
  *staged_helper = destination;
  return ERROR_SUCCESS;
}

bool RemoveSecureCaptureServiceFiles() {
  if (!IsAdministrator()) {
    SetLastError(ERROR_ACCESS_DENIED);
    return false;
  }
  const std::wstring directory = ServiceDirectory();
  if (directory.empty()) {
    SetLastError(ERROR_PATH_NOT_FOUND);
    return false;
  }
  const DWORD directory_attributes = GetFileAttributesW(directory.c_str());
  if (directory_attributes == INVALID_FILE_ATTRIBUTES) {
    const DWORD error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return true;
    SetLastError(error);
    return false;
  }
  if (HasPrivacySnapshot()) {
    SetLastError(ERROR_BUSY);
    return false;
  }
  for (const wchar_t* name : {kApprovalFile, kAutoUnlockFileName,
                              kSecureCaptureWorkerFile,
                              kSecureCaptureHelperFile}) {
    if (!DeleteFileW((directory + L"\\" + name).c_str())) {
      const DWORD error = GetLastError();
      if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
        SetLastError(error);
        return false;
      }
    }
  }
  if (!RemoveDirectoryW(directory.c_str())) {
    const DWORD error = GetLastError();
    if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
      SetLastError(error);
      return false;
    }
  }
  return true;
}

void RunSecureCaptureBroker(HANDLE stop_event) {
  if (!EnablePrivilege(SE_TCB_NAME) || !EnablePrivilege(SE_ASSIGNPRIMARYTOKEN_NAME) ||
      !EnablePrivilege(SE_INCREASE_QUOTA_NAME)) return;
  PrivacyGuard privacy;
  if (HasPrivacySnapshot()) {
    g_privacy_active = true;
    FinishPrivacy(&privacy, true, L"service-start");
  }
  auto approval = std::make_unique<Approval>();
  if (!LoadApproval(approval.get())) return;
  FILETIME approval_stamp = {};
  GetApprovalStamp((ServiceDirectory() + L"\\" + kApprovalFile).c_str(),
                   &approval_stamp);
  const std::wstring sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;" +
                            std::wstring(approval->sid) + L")";
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(),
        SDDL_REVISION_1, &descriptor, nullptr)) return;
  SECURITY_ATTRIBUTES attributes = {sizeof(attributes), descriptor, FALSE};
  Handle pipe(CreateNamedPipeW(kSecureCaptureControlPipe,
      PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT |
          PIPE_REJECT_REMOTE_CLIENTS,
      1, sizeof(SecureCaptureReply), 1024, 0, &attributes));
  LocalFree(descriptor);
  if (!pipe) return;
  std::vector<Worker> workers;
  while (WaitForSingleObject(stop_event, 0) == WAIT_TIMEOUT) {
    ReloadApprovalIfChanged(approval.get(), &approval_stamp);
    if (!Accept(pipe.get(), stop_event, &workers, &privacy)) break;
    SecureCaptureRequest request;
    SecureCaptureReply reply;
    if (PipeIo(pipe.get(), stop_event, false, &request, sizeof(request), 2000)) {
      Caller caller;
      const wchar_t* deny_reason = nullptr;
      reply.error_code = AuthenticateCaller(pipe.get(), *approval, &caller,
                                            &deny_reason);
      if (deny_reason) LogCaptureDenial(deny_reason);
      if (!reply.error_code && !ValidRequest(request))
        reply.error_code = ERROR_INVALID_PARAMETER;
      if (!reply.error_code) {
        PruneWorkers(&workers);
        if (request.command == SecureCaptureCommand::kAutoUnlockStatus) {
          const std::wstring dir = ServiceDirectory();
          std::vector<BYTE> raw_file;
          AutoUnlockRecordHeader hdr;
          SecureWCharBuffer secret;
          if (!dir.empty() &&
              ReadAutoUnlockFileBytes(dir + L"\\" + kAutoUnlockFileName, &raw_file) == ERROR_SUCCESS &&
              UnsealAutoUnlockPayload(raw_file.data(), raw_file.size(), caller.identity.sid, &hdr, &secret) == ERROR_SUCCESS) {
            secret.Clear();
            reply.worker_pid = 1u;
            std::wstring acct = (hdr.domain[0] && wcscmp(hdr.domain, L".") != 0)
                ? (std::wstring(hdr.domain) + L"\\" + hdr.username)
                : (std::wstring(L".\\") + hdr.username);
            if (acct.size() < std::size(reply.frame_pipe))
              wcscpy_s(reply.frame_pipe, acct.c_str());
          } else {
            reply.worker_pid = 0u;
          }
        } else if (request.command == SecureCaptureCommand::kAutoUnlockClear) {
          const std::wstring dir = ServiceDirectory();
          if (dir.empty()) {
            reply.error_code = ERROR_PATH_NOT_FOUND;
          } else if (!DeleteFileW((dir + L"\\" + kAutoUnlockFileName).c_str())) {
            const DWORD del_err = GetLastError();
            if (del_err != ERROR_FILE_NOT_FOUND && del_err != ERROR_PATH_NOT_FOUND)
              reply.error_code = del_err;
          }
        } else if (request.command == SecureCaptureCommand::kAutoUnlockSet) {
          SecureWCharBuffer secret;
          secret.chars.resize(static_cast<size_t>(request.max_width) + 1, L'\0');
          const DWORD secret_bytes =
              static_cast<DWORD>(request.max_width * sizeof(wchar_t));
          if (!PipeIo(pipe.get(), stop_event, false, secret.chars.data(),
                      secret_bytes, 2000)) {
            reply.error_code = ERROR_INVALID_DATA;
          } else {
            std::wstring username, domain;
            if (!QuerySessionAccountNames(caller.identity.session, &username, &domain)) {
              reply.error_code = ERROR_NO_SUCH_LOGON_SESSION;
            } else {
              const uint32_t flags =
                  request.max_height != 0 ? kAutoUnlockFlagSkipVerify : 0u;
              if ((flags & kAutoUnlockFlagSkipVerify) == 0) {
                reply.error_code = VerifyInteractiveCredential(
                    username.c_str(), domain.c_str(), secret.chars.data());
              }
              std::vector<BYTE> sealed;
              if (!reply.error_code) {
                reply.error_code = SealAutoUnlockPayload(
                    caller.identity.sid, username, domain, secret.chars.data(),
                    request.max_width, flags, &sealed);
              }
              secret.Clear();
              if (!reply.error_code) {
                std::wstring dir;
                if (!EnsureServiceDirectory(&dir) ||
                    !WriteRestrictedBlobAtomic(
                        dir + L"\\" + kAutoUnlockFileName, sealed.data(),
                        sealed.size())) {
                  reply.error_code = ErrorOr(ERROR_ACCESS_DENIED);
                }
              }
            }
          }
          secret.Clear();
        } else if (request.command == SecureCaptureCommand::kPrivacyInspect) {
          PrivacyGuard inspection;
          reply.error_code = LaunchPrivacy(&caller, &inspection, false, false, true);
          if (!reply.error_code)
            wcscpy_s(reply.frame_pipe, inspection.device_name.c_str());
        } else if (request.command == SecureCaptureCommand::kPrivacyStart) {
          if (!privacy.process && HasPrivacyRecoveryWork(privacy)) {
            FinishPrivacy(&privacy, true, L"pre-start-recovery");
          }
          if (privacy.process || HasPrivacyRecoveryWork(privacy)) {
            if (privacy.host_pid != caller.pid || privacy.device_name.empty() ||
                !privacy.process ||
                WaitForSingleObject(privacy.process.get(), 0) != WAIT_TIMEOUT) {
              reply.error_code = ERROR_BUSY;
            } else if ((request.frame_rate & kPrivacyFlagAutoUnlock) != 0 &&
                       privacy.unlock) {
              SetEvent(privacy.unlock.get());
            }
          } else {
            privacy.lock_on_exit = (request.frame_rate & kPrivacyFlagLockOnExit) != 0;
            privacy.auto_unlock = (request.frame_rate & kPrivacyFlagAutoUnlock) != 0;
            reply.error_code = LaunchPrivacy(&caller, &privacy, false);
            if (reply.error_code)
              FinishPrivacy(&privacy, true, L"start-failed");
          }
          if (!reply.error_code) {
            reply.worker_pid = GetProcessId(privacy.process.get());
            wcscpy_s(reply.frame_pipe, privacy.device_name.c_str());
          }
        } else if (request.command == SecureCaptureCommand::kPrivacyStop) {
          reply.error_code = privacy.host_pid && privacy.host_pid != caller.pid
              ? ERROR_ACCESS_DENIED
              : FinishPrivacy(&privacy, true, L"explicit-stop");
        } else {
          if (g_privacy_active && request.command == SecureCaptureCommand::kStart &&
              (privacy.host_pid != caller.pid || privacy.device_name.empty() ||
               _wcsicmp(request.device_name, privacy.device_name.c_str()) != 0))
            reply.error_code = ERROR_ACCESS_DENIED;
          if (!reply.error_code) {
            for (auto it = workers.begin(); it != workers.end();) {
              if (it->host_pid == caller.pid) {
                StopWorker(&*it);
                it = workers.erase(it);
              } else { ++it; }
            }
            if (request.command == SecureCaptureCommand::kStart) {
              Worker worker;
              reply.error_code = LaunchWorker(&caller, request, &worker, &reply);
              if (!reply.error_code) workers.push_back(std::move(worker));
              else StopWorker(&worker);
            }
          }
        }
      }
      const bool replied = PipeIo(pipe.get(), stop_event, true, &reply,
                                   sizeof(reply), 1000);
      if (replied) {
        // Let the client consume the reply and close. Never FlushFileBuffers on
        // an untrusted pipe: it waits indefinitely for the reader to drain it.
        BYTE unused = 0;
        PipeIo(pipe.get(), stop_event, false, &unused, sizeof(unused), 500);
      }
      if (!replied && !reply.error_code &&
          request.command == SecureCaptureCommand::kStart) {
        for (auto it = workers.begin(); it != workers.end();) {
          if (it->host_pid == caller.pid) {
            StopWorker(&*it);
            it = workers.erase(it);
          } else { ++it; }
        }
      }
      if (!replied && !reply.error_code &&
          request.command == SecureCaptureCommand::kPrivacyStart)
        FinishPrivacy(&privacy, true, L"start-reply-failed");
    }
    DisconnectNamedPipe(pipe.get());
    PruneWorkers(&workers);
  }
  for (auto& worker : workers) StopWorker(&worker);
  FinishPrivacy(&privacy, true, L"broker-stop");
}

}  // namespace bao_screen
