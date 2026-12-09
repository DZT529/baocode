#ifndef BAO_SCREEN_WINDOWS_AUTO_UNLOCK_CREDENTIAL_H_
#define BAO_SCREEN_WINDOWS_AUTO_UNLOCK_CREDENTIAL_H_

#include <windows.h>
#include <sddl.h>
#include <wincrypt.h>
#include <wtsapi32.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <string>
#include <vector>

namespace bao_screen {

constexpr wchar_t kAutoUnlockFileName[] = L"auto-unlock.bin";
constexpr uint32_t kAutoUnlockMagic = 0x314C5542u;
constexpr uint32_t kAutoUnlockVersion = 1u;
constexpr uint32_t kMaxAutoUnlockSecretChars = 256u;
constexpr uint32_t kMaxAutoUnlockBlobBytes = 8192u;
constexpr uint32_t kAutoUnlockFlagSkipVerify = 0x01u;

struct SecureWCharBuffer {
  std::vector<wchar_t> chars;
  ~SecureWCharBuffer() { Clear(); }
  void Clear() {
    if (!chars.empty()) {
      SecureZeroMemory(chars.data(), chars.size() * sizeof(wchar_t));
      chars.clear();
    }
  }
};

struct AutoUnlockRecordHeader {
  uint32_t magic = kAutoUnlockMagic;
  uint32_t version = kAutoUnlockVersion;
  uint32_t blob_bytes = 0;
  uint32_t flags = 0;
  wchar_t sid[184] = {};
  wchar_t username[128] = {};
  wchar_t domain[128] = {};
};

inline std::wstring BuildAutoUnlockEntropy(const std::wstring& sid) {
  return L"BaoCodeAutoUnlockV1:" + sid;
}

inline DWORD SealAutoUnlockPayload(const std::wstring& sid,
                                   const std::wstring& username,
                                   const std::wstring& domain,
                                   const wchar_t* secret,
                                   size_t secret_chars,
                                   uint32_t flags,
                                   std::vector<BYTE>* out_file_bytes) {
  if (!out_file_bytes || !secret || secret_chars == 0 ||
      secret_chars > kMaxAutoUnlockSecretChars || sid.empty() ||
      username.empty()) {
    return ERROR_INVALID_PARAMETER;
  }
  if (sid.size() >= 184 || username.size() >= 128 || domain.size() >= 128) {
    return ERROR_FILENAME_EXCED_RANGE;
  }
  out_file_bytes->clear();
  AutoUnlockRecordHeader header;
  header.flags = flags;
  wcscpy_s(header.sid, sid.c_str());
  wcscpy_s(header.username, username.c_str());
  wcscpy_s(header.domain, domain.empty() ? L"." : domain.c_str());

  std::wstring entropy_text = BuildAutoUnlockEntropy(sid);
  DATA_BLOB in_blob = {};
  in_blob.cbData = static_cast<DWORD>(secret_chars * sizeof(wchar_t));
  in_blob.pbData = reinterpret_cast<BYTE*>(const_cast<wchar_t*>(secret));
  DATA_BLOB entropy_blob = {};
  entropy_blob.cbData =
      static_cast<DWORD>(entropy_text.size() * sizeof(wchar_t));
  entropy_blob.pbData = reinterpret_cast<BYTE*>(entropy_text.data());
  DATA_BLOB out_blob = {};
  if (!CryptProtectData(&in_blob, L"BaoCodeAutoUnlock", &entropy_blob,
                        nullptr, nullptr,
                        CRYPTPROTECT_LOCAL_MACHINE | CRYPTPROTECT_UI_FORBIDDEN,
                        &out_blob)) {
    const DWORD err = GetLastError();
    return err ? err : ERROR_ENCRYPTION_FAILED;
  }
  if (!out_blob.pbData || out_blob.cbData == 0 ||
      out_blob.cbData > kMaxAutoUnlockBlobBytes) {
    if (out_blob.pbData) LocalFree(out_blob.pbData);
    return ERROR_INVALID_DATA;
  }
  header.blob_bytes = out_blob.cbData;
  out_file_bytes->resize(sizeof(header) + out_blob.cbData);
  std::memcpy(out_file_bytes->data(), &header, sizeof(header));
  std::memcpy(out_file_bytes->data() + sizeof(header), out_blob.pbData,
              out_blob.cbData);
  LocalFree(out_blob.pbData);
  return ERROR_SUCCESS;
}

inline DWORD UnsealAutoUnlockPayload(const BYTE* file_bytes,
                                     size_t file_size,
                                     const std::wstring& expected_sid,
                                     AutoUnlockRecordHeader* out_header,
                                     SecureWCharBuffer* out_secret) {
  if (!file_bytes || !out_header || !out_secret || expected_sid.empty() ||
      file_size <= sizeof(AutoUnlockRecordHeader)) {
    return ERROR_INVALID_DATA;
  }
  out_secret->Clear();
  AutoUnlockRecordHeader header;
  std::memcpy(&header, file_bytes, sizeof(header));
  if (header.magic != kAutoUnlockMagic ||
      header.version != kAutoUnlockVersion ||
      header.blob_bytes == 0 ||
      header.blob_bytes > kMaxAutoUnlockBlobBytes ||
      sizeof(header) + header.blob_bytes != file_size ||
      !wmemchr(header.sid, L'\0', std::size(header.sid)) ||
      !wmemchr(header.username, L'\0', std::size(header.username)) ||
      !wmemchr(header.domain, L'\0', std::size(header.domain)) ||
      !header.sid[0] || !header.username[0]) {
    return ERROR_INVALID_DATA;
  }
  if (_wcsicmp(header.sid, expected_sid.c_str()) != 0) {
    return ERROR_ACCESS_DENIED;
  }
  std::wstring entropy_text = BuildAutoUnlockEntropy(header.sid);
  DATA_BLOB in_blob = {};
  in_blob.cbData = header.blob_bytes;
  in_blob.pbData = const_cast<BYTE*>(file_bytes + sizeof(header));
  DATA_BLOB entropy_blob = {};
  entropy_blob.cbData =
      static_cast<DWORD>(entropy_text.size() * sizeof(wchar_t));
  entropy_blob.pbData = reinterpret_cast<BYTE*>(entropy_text.data());
  DATA_BLOB out_blob = {};
  if (!CryptUnprotectData(&in_blob, nullptr, &entropy_blob, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &out_blob)) {
    const DWORD err = GetLastError();
    return err ? err : ERROR_DECRYPTION_FAILED;
  }
  if (!out_blob.pbData || out_blob.cbData == 0 ||
      (out_blob.cbData % sizeof(wchar_t)) != 0 ||
      (out_blob.cbData / sizeof(wchar_t)) > kMaxAutoUnlockSecretChars) {
    if (out_blob.pbData) {
      SecureZeroMemory(out_blob.pbData, out_blob.cbData);
      LocalFree(out_blob.pbData);
    }
    return ERROR_INVALID_DATA;
  }
  const size_t char_count = out_blob.cbData / sizeof(wchar_t);
  out_secret->chars.resize(char_count + 1, L'\0');
  std::memcpy(out_secret->chars.data(), out_blob.pbData, out_blob.cbData);
  SecureZeroMemory(out_blob.pbData, out_blob.cbData);
  LocalFree(out_blob.pbData);
  for (size_t i = 0; i < char_count; ++i) {
    if (out_secret->chars[i] == L'\0') {
      out_secret->Clear();
      return ERROR_INVALID_DATA;
    }
  }
  *out_header = header;
  return ERROR_SUCCESS;
}

inline DWORD VerifyInteractiveCredential(const wchar_t* username,
                                         const wchar_t* domain,
                                         const wchar_t* secret) {
  if (!username || !username[0] || !secret || !secret[0]) {
    return ERROR_INVALID_PARAMETER;
  }
  const wchar_t* effective_domain = (domain && domain[0]) ? domain : L".";
  HANDLE token = nullptr;
  if (!LogonUserW(username, effective_domain, secret,
                  LOGON32_LOGON_INTERACTIVE, LOGON32_PROVIDER_DEFAULT,
                  &token)) {
    const DWORD err = GetLastError();
    return err ? err : ERROR_LOGON_FAILURE;
  }
  if (token) CloseHandle(token);
  return ERROR_SUCCESS;
}

inline bool QuerySessionAccountNames(DWORD session,
                                     std::wstring* username,
                                     std::wstring* domain) {
  if (!username || !domain) return false;
  username->clear();
  domain->clear();
  LPWSTR user_buf = nullptr;
  DWORD user_bytes = 0;
  if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session,
                                   WTSUserName, &user_buf, &user_bytes) ||
      !user_buf) {
    if (user_buf) WTSFreeMemory(user_buf);
    return false;
  }
  *username = user_buf;
  WTSFreeMemory(user_buf);
  if (username->empty()) return false;

  LPWSTR dom_buf = nullptr;
  DWORD dom_bytes = 0;
  if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session,
                                  WTSDomainName, &dom_buf, &dom_bytes) &&
      dom_buf) {
    *domain = dom_buf;
    WTSFreeMemory(dom_buf);
  }
  if (domain->empty()) *domain = L".";
  return true;
}

inline DWORD ReadAutoUnlockFileBytes(const std::wstring& path,
                                     std::vector<BYTE>* out_bytes) {
  if (!out_bytes) return ERROR_INVALID_PARAMETER;
  out_bytes->clear();
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                            nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    const DWORD err = GetLastError();
    return err ? err : ERROR_FILE_NOT_FOUND;
  }
  LARGE_INTEGER size = {};
  if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 ||
      size.QuadPart > static_cast<LONGLONG>(sizeof(AutoUnlockRecordHeader) +
                                            kMaxAutoUnlockBlobBytes)) {
    CloseHandle(file);
    return ERROR_INVALID_DATA;
  }
  out_bytes->resize(static_cast<size_t>(size.QuadPart));
  DWORD read = 0;
  const BOOL ok = ReadFile(file, out_bytes->data(),
                           static_cast<DWORD>(out_bytes->size()), &read,
                           nullptr);
  const DWORD err = ok ? ERROR_SUCCESS : GetLastError();
  CloseHandle(file);
  if (!ok || read != out_bytes->size()) {
    out_bytes->clear();
    return err ? err : ERROR_READ_FAULT;
  }
  return ERROR_SUCCESS;
}

}  // namespace bao_screen

#endif  // BAO_SCREEN_WINDOWS_AUTO_UNLOCK_CREDENTIAL_H_