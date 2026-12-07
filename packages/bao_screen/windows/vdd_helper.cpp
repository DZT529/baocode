// Standalone privileged helper & Windows Service for managing the signed
// Virtual Display Driver (MttVDD, Root\MttVDD).
//
// Modes:
//   baocode-vdd-helper.exe --install "<driver_dir>"
//   baocode-vdd-helper.exe --uninstall
//   baocode-vdd-helper.exe --service
//   baocode-vdd-helper.exe --authorize-capture "<canonical-host-exe>"
//
// In --service mode, runs as LocalSystem Windows Service "BaoCodeVdd" and
// serves local-only commands over \\.\pipe\BaoCodeVddControl (rejecting remote
// clients). Only Root\MttVDD display nodes can be enabled/disabled, and if the
// client process that requested ENABLE exits unexpectedly, the watchdog
// automatically disables the virtual display so no ghost monitor is left behind.

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include "secure_capture_broker.h"
#include <cfgmgr32.h>
#include <newdev.h>
#include <sddl.h>
#include <setupapi.h>
#include <softpub.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <wtsapi32.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr wchar_t kServiceName[] = L"BaoCodeVdd";
constexpr wchar_t kServiceDisplayName[] = L"BaoCode Virtual Display Service";
constexpr wchar_t kServiceDescription[] =
    L"Automatically enables and disables the BaoCode virtual display when "
    L"remote screen sessions connect to a headless Windows PC.";
constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\BaoCodeVddControl";
constexpr wchar_t kVddDir[] = L"C:\\VirtualDisplayDriver";
constexpr wchar_t kVddHardwareId[] = L"Root\\MttVDD";
constexpr wchar_t kVddInfName[] = L"MttVDD.inf";
constexpr wchar_t kVddCatName[] = L"mttvdd.cat";
#ifndef BAOCODE_PRIVACY_DISPLAY_MUTEX_NAME
#define BAOCODE_PRIVACY_DISPLAY_MUTEX_NAME L"Global\\BaoCodePrivacyDisplayGuard"
#endif
constexpr wchar_t kPrivacyDisplayMutexName[] =
    BAOCODE_PRIVACY_DISPLAY_MUTEX_NAME;
constexpr wchar_t kVddMaintenanceMutexName[] =
    L"Global\\BaoCodeVddMaintenance";

// GUID_DEVCLASS_DISPLAY = {4D36E968-E325-11CE-BFC1-08002BE10318}
constexpr GUID kDisplayClassGuid = {
    0x4d36e968,
    0xe325,
    0x11ce,
    {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}};

struct VddNodeInfo {
  DEVINST dev_inst = 0;
  std::wstring instance_id;
  bool disabled = false;
  bool started = false;
};

std::mutex g_owner_mu;
std::mutex g_vdd_operation_mu;
DWORD g_owner_pid = 0;
HANDLE g_owner_proc = nullptr;
HANDLE g_owner_changed_event = nullptr;
uint64_t g_owner_generation = 0;

class ScopedNamedMutex {
 public:
  explicit ScopedNamedMutex(const wchar_t* name) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1, &descriptor,
            nullptr)) {
      return;
    }
    SECURITY_ATTRIBUTES attributes = {sizeof(attributes), descriptor, FALSE};
    HANDLE mutex = CreateMutexW(&attributes, FALSE, name);
    LocalFree(descriptor);
    if (!mutex) return;

    const DWORD wait = WaitForSingleObject(mutex, 0);
    if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) {
      mutex_ = mutex;
      return;
    }
    CloseHandle(mutex);
  }

  ScopedNamedMutex(const ScopedNamedMutex&) = delete;
  ScopedNamedMutex& operator=(const ScopedNamedMutex&) = delete;

  ~ScopedNamedMutex() {
    if (!mutex_) return;
    ReleaseMutex(mutex_);
    CloseHandle(mutex_);
  }

  explicit operator bool() const { return mutex_ != nullptr; }

 private:
  HANDLE mutex_ = nullptr;
};

class ScopedPrivacyDisplayMutex : public ScopedNamedMutex {
 public:
  ScopedPrivacyDisplayMutex() : ScopedNamedMutex(kPrivacyDisplayMutexName) {}
};

class ScopedVddMaintenanceMutex : public ScopedNamedMutex {
 public:
  ScopedVddMaintenanceMutex() : ScopedNamedMutex(kVddMaintenanceMutexName) {}
};

bool IsMttVddHardwareId(const std::wstring& id) {
  return _wcsicmp(id.c_str(), kVddHardwareId) == 0;
}

bool HasMttVddHardwareId(HDEVINFO dev_info, SP_DEVINFO_DATA* dev_data,
                         bool* matches) {
  *matches = false;
  DWORD reg_type = 0;
  DWORD needed = 0;
  if (!SetupDiGetDeviceRegistryPropertyW(dev_info, dev_data, SPDRP_HARDWAREID,
                                         &reg_type, nullptr, 0, &needed)) {
    const DWORD error = GetLastError();
    if (error == ERROR_INVALID_DATA || error == ERROR_FILE_NOT_FOUND ||
        error == ERROR_NOT_FOUND) {
      return true;
    }
    if (error != ERROR_INSUFFICIENT_BUFFER) {
      SetLastError(error);
      return false;
    }
  }
  if (needed == 0) return true;
  std::vector<wchar_t> buf(needed / sizeof(wchar_t) + 2, L'\0');
  if (!SetupDiGetDeviceRegistryPropertyW(
          dev_info, dev_data, SPDRP_HARDWAREID, &reg_type,
          reinterpret_cast<PBYTE>(buf.data()),
          static_cast<DWORD>(buf.size() * sizeof(wchar_t)), nullptr)) {
    const DWORD error = GetLastError();
    if (error == ERROR_INVALID_DATA || error == ERROR_FILE_NOT_FOUND ||
        error == ERROR_NOT_FOUND) {
      return true;
    }
    SetLastError(error);
    return false;
  }
  const wchar_t* p = buf.data();
  while (*p != L'\0') {
    std::wstring id(p);
    if (IsMttVddHardwareId(id)) {
      *matches = true;
      return true;
    }
    p += id.size() + 1;
  }
  return true;
}

bool FindMttVddNodes(std::vector<VddNodeInfo>* nodes) {
  nodes->clear();
  GUID guid = kDisplayClassGuid;
  HDEVINFO dev_info = SetupDiGetClassDevsW(&guid, nullptr, nullptr, 0);
  if (dev_info == INVALID_HANDLE_VALUE) return false;

  SP_DEVINFO_DATA dev_data = {};
  dev_data.cbSize = sizeof(dev_data);
  for (DWORD idx = 0;; ++idx) {
    if (!SetupDiEnumDeviceInfo(dev_info, idx, &dev_data)) {
      const DWORD error = GetLastError();
      const BOOL destroyed = SetupDiDestroyDeviceInfoList(dev_info);
      if (error != ERROR_NO_MORE_ITEMS) {
        SetLastError(error);
        return false;
      }
      if (!destroyed) return false;
      SetLastError(ERROR_SUCCESS);
      return true;
    }

    bool matches = false;
    if (!HasMttVddHardwareId(dev_info, &dev_data, &matches)) {
      const DWORD error = GetLastError();
      SetupDiDestroyDeviceInfoList(dev_info);
      SetLastError(error);
      return false;
    }
    if (!matches) continue;

    VddNodeInfo info;
    info.dev_inst = dev_data.DevInst;

    wchar_t id_buf[512] = {};
    if (SetupDiGetDeviceInstanceIdW(dev_info, &dev_data, id_buf,
                                    static_cast<DWORD>(std::size(id_buf)),
                                    nullptr)) {
      info.instance_id = id_buf;
    }

    ULONG status = 0;
    ULONG problem = 0;
    if (CM_Get_DevNode_Status(&status, &problem, dev_data.DevInst, 0) ==
        CR_SUCCESS) {
      info.disabled = (problem == CM_PROB_DISABLED);
      info.started = (status & DN_STARTED) != 0 && !info.disabled;
    }
    nodes->push_back(std::move(info));
  }
}

bool EnableVddNode() {
  std::vector<VddNodeInfo> nodes;
  if (!FindMttVddNodes(&nodes)) return false;
  if (nodes.empty()) return false;
  // Keep only the first node enabled to avoid duplicate virtual monitors.
  CONFIGRET cr = CM_Enable_DevNode(nodes[0].dev_inst, 0);
  return cr == CR_SUCCESS;
}

bool DisableAllVddNodes() {
  std::vector<VddNodeInfo> nodes;
  if (!FindMttVddNodes(&nodes)) return false;
  if (nodes.empty()) return true;
  bool ok = true;
  for (const auto& node : nodes) {
    CONFIGRET cr = CM_Disable_DevNode(node.dev_inst, CM_DISABLE_UI_NOT_OK);
    if (cr != CR_SUCCESS) ok = false;
  }
  return ok;
}

bool VerifyAndTrustCatalogCert(const std::wstring& cat_path) {
  // 1. Verify Authenticode signature on the driver catalog via WinVerifyTrust.
  WINTRUST_FILE_INFO file_info = {};
  file_info.cbStruct = sizeof(file_info);
  file_info.pcwszFilePath = cat_path.c_str();

  WINTRUST_DATA wt_data = {};
  wt_data.cbStruct = sizeof(wt_data);
  wt_data.dwUIChoice = WTD_UI_NONE;
  wt_data.fdwRevocationChecks = WTD_REVOKE_NONE;
  wt_data.dwUnionChoice = WTD_CHOICE_FILE;
  wt_data.pFile = &file_info;
  wt_data.dwStateAction = WTD_STATEACTION_VERIFY;
  wt_data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;

  GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
  LONG trust = WinVerifyTrust(nullptr, &action, &wt_data);
  wt_data.dwStateAction = WTD_STATEACTION_CLOSE;
  WinVerifyTrust(nullptr, &action, &wt_data);
  if (trust != ERROR_SUCCESS) {
    return false;
  }

  // 2. Extract the publisher certificate and add it to TrustedPublisher so
  //    unattended PnP installation succeeds without interactive prompts.
  HCERTSTORE msg_store = nullptr;
  HCRYPTMSG crypt_msg = nullptr;
  DWORD encoding = 0;
  DWORD content_type = 0;
  DWORD format_type = 0;
  if (!CryptQueryObject(CERT_QUERY_OBJECT_FILE, cat_path.c_str(),
                        CERT_QUERY_CONTENT_FLAG_PKCS7_SIGNED_EMBED,
                        CERT_QUERY_FORMAT_FLAG_BINARY, 0, &encoding,
                        &content_type, &format_type, &msg_store, &crypt_msg,
                        nullptr)) {
    return false;
  }

  bool added = false;
  DWORD signer_size = 0;
  if (CryptMsgGetParam(crypt_msg, CMSG_SIGNER_INFO_PARAM, 0, nullptr,
                       &signer_size) &&
      signer_size > 0) {
    std::vector<BYTE> signer_buf(signer_size);
    if (CryptMsgGetParam(crypt_msg, CMSG_SIGNER_INFO_PARAM, 0,
                         signer_buf.data(), &signer_size)) {
      const auto* signer =
          reinterpret_cast<const CMSG_SIGNER_INFO*>(signer_buf.data());
      CERT_INFO cert_info = {};
      cert_info.Issuer = signer->Issuer;
      cert_info.SerialNumber = signer->SerialNumber;
      PCCERT_CONTEXT cert = CertFindCertificateInStore(
          msg_store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0,
          CERT_FIND_SUBJECT_CERT, &cert_info, nullptr);
      if (cert) {
        HCERTSTORE pub_store = CertOpenStore(
            CERT_STORE_PROV_SYSTEM_W, 0, 0,
            CERT_SYSTEM_STORE_LOCAL_MACHINE | CERT_STORE_OPEN_EXISTING_FLAG,
            L"TrustedPublisher");
        if (pub_store) {
          if (CertAddCertificateContextToStore(
                  pub_store, cert, CERT_STORE_ADD_REPLACE_EXISTING, nullptr)) {
            added = true;
          }
          CertCloseStore(pub_store, 0);
        }
        CertFreeCertificateContext(cert);
      }
    }
  }

  if (crypt_msg) CryptMsgClose(crypt_msg);
  if (msg_store) CertCloseStore(msg_store, 0);
  return added;
}

bool CopyDriverFiles(const std::wstring& src_dir) {
  CreateDirectoryW(kVddDir, nullptr);
  const wchar_t* files[] = {L"MttVDD.inf", L"MttVDD.dll", L"mttvdd.cat",
                            L"vdd_settings.xml"};
  for (const wchar_t* name : files) {
    std::wstring src = src_dir;
    if (!src.empty() && src.back() != L'\\' && src.back() != L'/') {
      src += L'\\';
    }
    src += name;
    std::wstring dst = std::wstring(kVddDir) + L"\\" + name;
    if (_wcsicmp(src.c_str(), dst.c_str()) == 0) continue;
    if (!CopyFileW(src.c_str(), dst.c_str(), FALSE)) {
      return false;
    }
  }
  return true;
}

bool RemoveExtraVddNodes(bool remove_all) {
  GUID guid = kDisplayClassGuid;
  HDEVINFO dev_info = SetupDiGetClassDevsW(&guid, nullptr, nullptr, 0);
  if (dev_info == INVALID_HANDLE_VALUE) return false;

  bool kept_one = false;
  bool ok = true;
  DWORD first_error = ERROR_SUCCESS;
  SP_DEVINFO_DATA dev_data = {};
  dev_data.cbSize = sizeof(dev_data);
  for (DWORD idx = 0;; ++idx) {
    if (!SetupDiEnumDeviceInfo(dev_info, idx, &dev_data)) {
      const DWORD error = GetLastError();
      if (error != ERROR_NO_MORE_ITEMS) {
        ok = false;
        first_error = error;
      }
      break;
    }
    bool matches = false;
    if (!HasMttVddHardwareId(dev_info, &dev_data, &matches)) {
      ok = false;
      if (first_error == ERROR_SUCCESS) first_error = GetLastError();
      continue;
    }
    if (!matches) continue;
    if (!remove_all && !kept_one) {
      kept_one = true;
      continue;
    }
    if (!SetupDiCallClassInstaller(DIF_REMOVE, dev_info, &dev_data)) {
      ok = false;
      if (first_error == ERROR_SUCCESS) first_error = GetLastError();
    }
  }
  if (!SetupDiDestroyDeviceInfoList(dev_info)) {
    ok = false;
    if (first_error == ERROR_SUCCESS) first_error = GetLastError();
  }
  SetLastError(first_error);
  return ok;
}

bool InstallOrUpdateVddDevice(const std::wstring& inf_path) {
  // Stage driver package in Windows Driver Store.
  wchar_t dest_inf[MAX_PATH] = {};
  if (!SetupCopyOEMInfW(inf_path.c_str(), kVddDir, SPOST_PATH, 0, dest_inf,
                        MAX_PATH, nullptr, nullptr)) {
    return false;
  }

  std::vector<VddNodeInfo> existing;
  if (!FindMttVddNodes(&existing)) return false;
  if (existing.empty()) {
    GUID guid = kDisplayClassGuid;
    HDEVINFO dev_info = SetupDiCreateDeviceInfoList(&guid, nullptr);
    if (dev_info == INVALID_HANDLE_VALUE) return false;

    SP_DEVINFO_DATA dev_data = {};
    dev_data.cbSize = sizeof(dev_data);
    bool ok = false;
    if (SetupDiCreateDeviceInfoW(dev_info, L"Display", &guid,
                                 L"Virtual Display Driver", nullptr,
                                 DICD_GENERATE_ID, &dev_data)) {
      // Multi-SZ hardware ID: "Root\MttVDD\0\0"
      std::wstring hwid(kVddHardwareId);
      hwid.push_back(L'\0');
      hwid.push_back(L'\0');
      if (SetupDiSetDeviceRegistryPropertyW(
              dev_info, &dev_data, SPDRP_HARDWAREID,
              reinterpret_cast<const BYTE*>(hwid.data()),
              static_cast<DWORD>(hwid.size() * sizeof(wchar_t))) &&
          SetupDiCallClassInstaller(DIF_REGISTERDEVICE, dev_info, &dev_data)) {
        ok = true;
      }
    }
    SetupDiDestroyDeviceInfoList(dev_info);
    if (!ok) return false;
  }

  BOOL reboot = FALSE;
  if (!UpdateDriverForPlugAndPlayDevicesW(nullptr, kVddHardwareId,
                                          inf_path.c_str(), INSTALLFLAG_FORCE,
                                          &reboot)) {
    return false;
  }

  // Deduplicate if multiple Root\MttVDD nodes somehow exist.
  return RemoveExtraVddNodes(/*remove_all=*/false);
}

std::wstring GetSelfExePath() {
  wchar_t buf[MAX_PATH] = {};
  DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  return std::wstring(buf, len);
}

bool StopServiceIfRunning(SC_HANDLE svc);

bool StopServiceAndWait(bool* was_running = nullptr) {
  if (was_running) *was_running = false;
  SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!scm) return false;

  SC_HANDLE svc = OpenServiceW(
      scm, kServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS);
  if (!svc) {
    const DWORD error = GetLastError();
    CloseServiceHandle(scm);
    if (error == ERROR_SERVICE_DOES_NOT_EXIST) return true;
    SetLastError(error);
    return false;
  }

  SERVICE_STATUS status = {};
  if (!QueryServiceStatus(svc, &status)) {
    const DWORD error = GetLastError();
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    SetLastError(error);
    return false;
  }
  if (was_running) *was_running = status.dwCurrentState != SERVICE_STOPPED;
  if (!StopServiceIfRunning(svc)) {
    const DWORD error = GetLastError();
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    SetLastError(error);
    return false;
  }
  CloseServiceHandle(svc);
  CloseServiceHandle(scm);
  return true;
}

bool DeleteStoppedService() {
  SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!scm) return false;
  SC_HANDLE svc = OpenServiceW(scm, kServiceName,
                               DELETE | SERVICE_QUERY_STATUS);
  if (!svc) {
    const DWORD error = GetLastError();
    CloseServiceHandle(scm);
    if (error == ERROR_SERVICE_DOES_NOT_EXIST) return true;
    SetLastError(error);
    return false;
  }

  SERVICE_STATUS status = {};
  if (!QueryServiceStatus(svc, &status)) {
    const DWORD error = GetLastError();
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    SetLastError(error);
    return false;
  }
  if (status.dwCurrentState != SERVICE_STOPPED) {
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    SetLastError(ERROR_BUSY);
    return false;
  }
  if (!DeleteService(svc)) {
    const DWORD error = GetLastError();
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    SetLastError(error);
    return false;
  }
  CloseServiceHandle(svc);
  CloseServiceHandle(scm);
  return true;
}

bool StopServiceIfRunning(SC_HANDLE svc) {
  if (!svc) {
    SetLastError(ERROR_INVALID_HANDLE);
    return false;
  }
  const ULONGLONG started = GetTickCount64();
  SERVICE_STATUS status = {};
  if (!QueryServiceStatus(svc, &status)) return false;
  if (status.dwCurrentState == SERVICE_STOPPED) return true;
  if (status.dwCurrentState != SERVICE_STOP_PENDING &&
      !ControlService(svc, SERVICE_CONTROL_STOP, &status)) {
    const DWORD code = GetLastError();
    if (code != ERROR_SERVICE_NOT_ACTIVE) return false;
    // The service may have stopped between the query and the stop request.
    if (!QueryServiceStatus(svc, &status)) return false;
    if (status.dwCurrentState == SERVICE_STOPPED) return true;
    SetLastError(code);
    return false;
  }
  for (;;) {
    if (!QueryServiceStatus(svc, &status)) return false;
    if (status.dwCurrentState == SERVICE_STOPPED) return true;
    const ULONGLONG elapsed = GetTickCount64() - started;
    if (elapsed >= 30000) {
      SetLastError(ERROR_TIMEOUT);
      return false;
    }
    Sleep(static_cast<DWORD>(std::min<ULONGLONG>(100, 30000 - elapsed)));
  }
}

bool StartServiceAndWait() {
  SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!scm) return false;
  SC_HANDLE svc = OpenServiceW(scm, kServiceName,
                               SERVICE_START | SERVICE_QUERY_STATUS);
  if (!svc) {
    const DWORD error = GetLastError();
    CloseServiceHandle(scm);
    if (error == ERROR_SERVICE_DOES_NOT_EXIST) return true;
    SetLastError(error);
    return false;
  }

  const ULONGLONG started = GetTickCount64();
  bool start_requested = false;
  for (;;) {
    SERVICE_STATUS status = {};
    if (!QueryServiceStatus(svc, &status)) {
      const DWORD error = GetLastError();
      CloseServiceHandle(svc);
      CloseServiceHandle(scm);
      SetLastError(error);
      return false;
    }
    if (status.dwCurrentState == SERVICE_RUNNING) {
      CloseServiceHandle(svc);
      CloseServiceHandle(scm);
      return true;
    }
    if (status.dwCurrentState == SERVICE_STOPPED && !start_requested) {
      if (StartServiceW(svc, 0, nullptr)) {
        start_requested = true;
      } else {
        const DWORD error = GetLastError();
        if (error != ERROR_SERVICE_ALREADY_RUNNING) {
          CloseServiceHandle(svc);
          CloseServiceHandle(scm);
          SetLastError(error);
          return false;
        }
        start_requested = true;
      }
      continue;
    }

    const ULONGLONG elapsed = GetTickCount64() - started;
    if (elapsed >= 30000) {
      CloseServiceHandle(svc);
      CloseServiceHandle(scm);
      SetLastError(ERROR_TIMEOUT);
      return false;
    }
    Sleep(static_cast<DWORD>(std::min<ULONGLONG>(100, 30000 - elapsed)));
  }
}

class ScopedServiceRestart {
 public:
  explicit ScopedServiceRestart(bool needed) : needed_(needed) {}
  ScopedServiceRestart(const ScopedServiceRestart&) = delete;
  ScopedServiceRestart& operator=(const ScopedServiceRestart&) = delete;

  ~ScopedServiceRestart() {
    if (needed_ && !StartServiceAndWait()) {
      fwprintf(stderr, L"Could not restore the previously running VDD service (%lu).\n",
               GetLastError());
    }
  }

 private:
  bool needed_;
};
bool InstallAndStartService() {
  const std::wstring self_exe = GetSelfExePath();
  if (self_exe.empty()) return false;

  SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
  if (!scm) return false;

  SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_ALL_ACCESS);
  if (svc) {
    SERVICE_STATUS current_status = {};
    if (!QueryServiceStatus(svc, &current_status)) {
      const DWORD code = GetLastError();
      CloseServiceHandle(svc);
      CloseServiceHandle(scm);
      SetLastError(code);
      return false;
    }
    if (current_status.dwCurrentState != SERVICE_STOPPED) {
      CloseServiceHandle(svc);
      CloseServiceHandle(scm);
      SetLastError(ERROR_BUSY);
      return false;
    }
  } else {
    const DWORD code = GetLastError();
    if (code != ERROR_SERVICE_DOES_NOT_EXIST) {
      CloseServiceHandle(scm);
      SetLastError(code);
      return false;
    }
  }

  // A SYSTEM service never executes binaries from an ordinary user's folder.
  // The adjacent worker and helper must both stage successfully; no fallback.
  std::wstring service_exe;
  const DWORD stage_error = bao_screen::StageSecureCaptureServiceBinaries(
      self_exe, &service_exe);
  if (stage_error != ERROR_SUCCESS) {
    if (svc) CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    SetLastError(stage_error);
    return false;
  }
  const std::wstring bin_path = L"\"" + service_exe + L"\" --service";

  if (svc) {
    if (!ChangeServiceConfigW(svc, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
                              SERVICE_ERROR_NORMAL, bin_path.c_str(), nullptr,
                              nullptr, nullptr, L"LocalSystem", nullptr,
                              kServiceDisplayName)) {
      CloseServiceHandle(svc);
      CloseServiceHandle(scm);
      return false;
    }
  } else {
    svc = CreateServiceW(scm, kServiceName, kServiceDisplayName,
                         SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                         SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                         bin_path.c_str(), nullptr, nullptr, nullptr,
                         L"LocalSystem", nullptr);
  }

  if (!svc) {
    CloseServiceHandle(scm);
    return false;
  }

  SERVICE_DESCRIPTIONW desc = {};
  desc.lpDescription = const_cast<LPWSTR>(kServiceDescription);
  ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);

  // Start the service cleanly with the newly staged binary.
  SERVICE_STATUS status = {};
  bool running = QueryServiceStatus(svc, &status) &&
                 status.dwCurrentState == SERVICE_RUNNING;
  if (!running) {
    if (StartServiceW(svc, 0, nullptr) ||
        GetLastError() == ERROR_SERVICE_ALREADY_RUNNING) {
      for (int i = 0; i < 40; ++i) {
        if (QueryServiceStatus(svc, &status) &&
            status.dwCurrentState == SERVICE_RUNNING) {
          running = true;
          break;
        }
        Sleep(100);
      }
    }
  }

  CloseServiceHandle(svc);
  CloseServiceHandle(scm);
  return running;
}

int RunInstall(const std::wstring& src_dir) {
  ScopedVddMaintenanceMutex maintenance_lock;
  if (!maintenance_lock) {
    fwprintf(stderr,
             L"Install stopped: another VDD maintenance operation is active.\n");
    return 16;
  }

  std::wstring cat_path = src_dir;
  if (!cat_path.empty() && cat_path.back() != L'\\' &&
      cat_path.back() != L'/') {
    cat_path += L'\\';
  }
  cat_path += kVddCatName;

  // Validate/trust the package while serialized against privacy transitions.
  // Release the privacy mutex before stopping the service: its shutdown
  // watchdog also needs that mutex to finish owner cleanup.
  {
    ScopedPrivacyDisplayMutex privacy_lock;
    if (!privacy_lock) {
      fwprintf(stderr, L"Install stopped: privacy display operation is busy.\n");
      return 14;
    }
    if (bao_screen::IsSecurePrivacyRestorePending()) {
      fwprintf(stderr, L"Install stopped: privacy display recovery is pending.\n");
      return 15;
    }
    if (!VerifyAndTrustCatalogCert(cat_path)) {
      return 10;
    }
  }

  // The service must stop before driver files or the VDD node are changed.
  // Stop it without the privacy mutex so its watchdog can acquire that mutex.
  bool service_was_running = false;
  const bool service_stopped = StopServiceAndWait(&service_was_running);
  ScopedServiceRestart restore_service(service_was_running);
  if (!service_stopped) {
    fwprintf(stderr, L"Install stopped: VDD service did not stop cleanly (%lu).\n",
             GetLastError());
    return 13;
  }
  ScopedPrivacyDisplayMutex install_lock;
  if (!install_lock) {
    fwprintf(stderr, L"Install stopped: privacy display operation is busy.\n");
    return 14;
  }
  if (bao_screen::IsSecurePrivacyRestorePending()) {
    fwprintf(stderr, L"Install stopped: privacy display recovery is pending.\n");
    return 15;
  }
  // Disable any running instance before overwriting driver files.
  std::vector<VddNodeInfo> nodes;
  if (!FindMttVddNodes(&nodes)) return 12;
  if (!nodes.empty()) {
    if (!DisableAllVddNodes()) return 12;
    Sleep(300);
  }
  if (!CopyDriverFiles(src_dir)) {
    return 11;
  }
  const std::wstring inf_path = std::wstring(kVddDir) + L"\\" + kVddInfName;
  if (!InstallOrUpdateVddDevice(inf_path)) {
    return 12;
  }
  // Start disabled by default so physical-display users never get a ghost
  // secondary monitor; BaoCode enables it on demand when 0 displays exist.
  if (!DisableAllVddNodes()) return 12;

  if (!InstallAndStartService()) {
    return 13;
  }
  return 0;
}

int RunUninstall() {
  ScopedVddMaintenanceMutex maintenance_lock;
  if (!maintenance_lock) {
    fwprintf(stderr, L"Uninstall stopped: another VDD maintenance operation is active.\n");
    return 28;
  }

  if (bao_screen::IsSecurePrivacyRestorePending()) {
    fwprintf(stderr, L"Uninstall stopped: privacy display recovery is pending.\n");
    return 27;
  }
  // Stop and wait before taking the privacy mutex. The service shutdown path
  // runs the owner watchdog, which uses that mutex to finish display cleanup.
  bool service_was_running = false;
  const bool service_stopped = StopServiceAndWait(&service_was_running);
  ScopedServiceRestart restore_service(service_was_running);
  if (!service_stopped) {
    fwprintf(stderr, L"Uninstall stopped: VDD service did not stop cleanly (%lu).\n",
             GetLastError());
    return 20;
  }
  ScopedPrivacyDisplayMutex privacy_lock;
  if (!privacy_lock) {
    fwprintf(stderr, L"Uninstall stopped: privacy display operation is busy.\n");
    return 26;
  }
  if (bao_screen::IsSecurePrivacyRestorePending()) {
    fwprintf(stderr, L"Uninstall stopped: privacy display recovery is pending.\n");
    return 27;
  }
  if (!DeleteStoppedService()) {
    fwprintf(stderr, L"Uninstall stopped: stopped VDD service could not be removed (%lu).\n",
             GetLastError());
    return 20;
  }
  if (!DisableAllVddNodes()) {
    fwprintf(stderr, L"Uninstall stopped: virtual display could not be disabled (%lu).\n",
             GetLastError());
    return 21;
  }
  if (!RemoveExtraVddNodes(/*remove_all=*/true)) {
    fwprintf(stderr, L"Uninstall stopped: virtual display device removal failed (%lu).\n",
             GetLastError());
    return 22;
  }
  if (!bao_screen::RemoveSecureCaptureServiceFiles()) {
    fwprintf(stderr, L"Uninstall stopped: privacy recovery files must be preserved (%lu).\n",
             GetLastError());
    return 23;
  }

  const wchar_t* files[] = {L"MttVDD.inf", L"MttVDD.dll", L"mttvdd.cat",
                            L"vdd_settings.xml", L"baocode-vdd-helper.exe"};
  for (const wchar_t* name : files) {
    std::wstring p = std::wstring(kVddDir) + L"\\" + name;
    if (!DeleteFileW(p.c_str())) {
      const DWORD error = GetLastError();
      if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
        fwprintf(stderr, L"Uninstall stopped: could not remove %s (%lu).\n",
                 name, error);
        SetLastError(error);
        return 24;
      }
    }
  }
  if (!RemoveDirectoryW(kVddDir)) {
    const DWORD error = GetLastError();
    if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
      fwprintf(stderr, L"Uninstall incomplete: driver folder could not be removed (%lu).\n",
               error);
      SetLastError(error);
      return 25;
    }
  }
  return 0;
}

// ============================================================================
// Windows Service implementation (--service)
// ============================================================================

SERVICE_STATUS_HANDLE g_status_handle = nullptr;
SERVICE_STATUS g_service_status = {};
HANDLE g_stop_event = nullptr;

void ReportServiceState(DWORD state, DWORD exit_code = NO_ERROR,
                        DWORD wait_hint = 0) {
  if (!g_status_handle) return;
  g_service_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
  g_service_status.dwCurrentState = state;
  g_service_status.dwWin32ExitCode = exit_code;
  g_service_status.dwWaitHint = wait_hint;
  g_service_status.dwControlsAccepted =
      (state == SERVICE_RUNNING)
          ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN)
          : 0;
  SetServiceStatus(g_status_handle, &g_service_status);
}

void ClearOwnerLocked() {
  g_owner_pid = 0;
  if (g_owner_proc) {
    CloseHandle(g_owner_proc);
    g_owner_proc = nullptr;
  }
  ++g_owner_generation;
}

bool SetOwnerPid(DWORD pid) {
  std::lock_guard<std::mutex> lk(g_owner_mu);
  ClearOwnerLocked();
  bool ok = true;
  if (pid != 0) {
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (h) {
      g_owner_pid = pid;
      g_owner_proc = h;
      ++g_owner_generation;
    } else {
      ok = false;
    }
  }
  if (g_owner_changed_event) {
    SetEvent(g_owner_changed_event);
  }
  return ok;
}

bool TryCleanupOwnedVdd(uint64_t generation) {
  ScopedPrivacyDisplayMutex privacy_lock;
  if (!privacy_lock || bao_screen::IsSecurePrivacyRestorePending())
    return false;

  // Serialize device transitions with pipe ENABLE/DISABLE requests. A new
  // owner that arrived while privacy recovery was pending must not be disabled
  // by cleanup for the previous owner's process.
  std::lock_guard<std::mutex> operation_lock(g_vdd_operation_mu);
  if (bao_screen::IsSecurePrivacyRestorePending()) return false;
  {
    std::lock_guard<std::mutex> owner_lock(g_owner_mu);
    if (g_owner_generation != generation || g_owner_pid == 0) return true;
  }
  if (!DisableAllVddNodes()) return false;
  {
    std::lock_guard<std::mutex> owner_lock(g_owner_mu);
    if (g_owner_generation == generation && g_owner_pid != 0) {
      ClearOwnerLocked();
      if (g_owner_changed_event) SetEvent(g_owner_changed_event);
    }
  }
  return true;
}

bool TryCleanupCurrentOwnedVdd() {
  // During service shutdown, block new ENABLE requests while checking the
  // current owner and completing restoration. The captured owner can change
  // after the watchdog first wakes on the stop event.
  ScopedPrivacyDisplayMutex privacy_lock;
  if (!privacy_lock || bao_screen::IsSecurePrivacyRestorePending())
    return false;
  std::lock_guard<std::mutex> operation_lock(g_vdd_operation_mu);
  if (bao_screen::IsSecurePrivacyRestorePending()) return false;
  uint64_t generation = 0;
  {
    std::lock_guard<std::mutex> owner_lock(g_owner_mu);
    if (g_owner_pid == 0) return true;
    generation = g_owner_generation;
  }
  if (!DisableAllVddNodes()) return false;
  {
    std::lock_guard<std::mutex> owner_lock(g_owner_mu);
    if (g_owner_generation == generation && g_owner_pid != 0) {
      ClearOwnerLocked();
      if (g_owner_changed_event) SetEvent(g_owner_changed_event);
    }
  }
  return true;
}

void OwnerWatchdogLoop() {
  while (true) {
    HANDLE proc = nullptr;
    bool has_owner = false;
    uint64_t owner_generation = 0;
    {
      std::lock_guard<std::mutex> lk(g_owner_mu);
      has_owner = g_owner_pid != 0;
      owner_generation = g_owner_generation;
      if (g_owner_proc) {
        DuplicateHandle(GetCurrentProcess(), g_owner_proc, GetCurrentProcess(),
                        &proc, SYNCHRONIZE, FALSE, 0);
      }
    }

    HANDLE handles[3] = {g_stop_event, g_owner_changed_event, proc};
    DWORD count = proc ? 3 : 2;
    // If duplicating the owner handle failed, retry periodically instead of
    // sleeping forever with an enabled VDD that no longer has a watchdog.
    DWORD wr = WaitForMultipleObjects(count, handles, FALSE,
                                      has_owner && !proc ? 1000 : INFINITE);
    if (proc) CloseHandle(proc);

    if (wr == WAIT_OBJECT_0) {
      // Keep the service alive until recovery succeeds so owner state and its
      // retry path cannot disappear while the virtual display is still on.
      while (!TryCleanupCurrentOwnedVdd()) Sleep(1000);
      break;
    }
    if (wr == WAIT_OBJECT_0 + 1) {
      // Owner changed; loop to wait on new handle.
      continue;
    }
    if (proc && wr == WAIT_OBJECT_0 + 2) {
      // The client process that enabled the virtual display exited or crashed.
      while (!TryCleanupOwnedVdd(owner_generation)) {
        HANDLE retry_handles[2] = {g_stop_event, g_owner_changed_event};
        const DWORD retry = WaitForMultipleObjects(
            2, retry_handles, FALSE, 1000);
        if (retry != WAIT_TIMEOUT) break;
      }
    }
  }
}

// If the BaoCode client is running inside a disconnected RDP session (e.g. the
// user closed their RDP window on a headless PC), enabling the virtual display
// attaches the monitor to the console session while the user's session stays
// detached. Reattach that disconnected session to the console when no other
// user is logged in on the console.
void ReattachDisconnectedSessionToConsole(DWORD client_pid) {
  if (client_pid == 0) return;

  DWORD client_session = 0;
  if (!ProcessIdToSessionId(client_pid, &client_session) ||
      client_session == 0) {
    return;
  }

  LPWSTR state_buf = nullptr;
  DWORD state_bytes = 0;
  if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, client_session,
                                   WTSConnectState, &state_buf, &state_bytes) ||
      !state_buf || state_bytes < sizeof(WTS_CONNECTSTATE_CLASS)) {
    if (state_buf) WTSFreeMemory(state_buf);
    return;
  }
  const auto state =
      *reinterpret_cast<const WTS_CONNECTSTATE_CLASS*>(state_buf);
  WTSFreeMemory(state_buf);
  if (state != WTSDisconnected) return;

  const DWORD console_session = WTSGetActiveConsoleSessionId();
  if (console_session == 0xFFFFFFFF || console_session == client_session) {
    return;
  }

  // Never evict another logged-in user from the active console.
  LPWSTR user_buf = nullptr;
  DWORD user_bytes = 0;
  if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, console_session,
                                  WTSUserName, &user_buf, &user_bytes) &&
      user_buf) {
    const bool console_occupied = (user_buf[0] != L'\0');
    WTSFreeMemory(user_buf);
    if (console_occupied) return;
  }

  // Wait briefly for the newly enabled MttVDD node to finish starting before
  // switching the session onto console.
  Sleep(250);
  wchar_t empty_pw[1] = {L'\0'};
  WTSConnectSessionW(client_session, console_session, empty_pw, TRUE);
}

std::string HandlePipeCommand(const std::string& cmd, DWORD client_pid) {
  if (cmd == "STATUS") {
    std::vector<VddNodeInfo> nodes;
    if (!FindMttVddNodes(&nodes)) return "ERR status_query_failed\n";
    const bool installed = !nodes.empty();
    const bool enabled = installed && !nodes[0].disabled;
    const bool started = installed && nodes[0].started;
    return std::string("OK installed=") + (installed ? "1" : "0") +
           " enabled=" + (enabled ? "1" : "0") +
           " started=" + (started ? "1" : "0") + "\n";
  }
  if (cmd == "ENABLE") {
    ScopedPrivacyDisplayMutex privacy_lock;
    if (!privacy_lock) return "ERR privacy_display_busy\n";
    if (bao_screen::IsSecurePrivacyRestorePending())
      return "ERR privacy_recovery_pending\n";
    std::lock_guard<std::mutex> operation_lock(g_vdd_operation_mu);
    if (bao_screen::IsSecurePrivacyRestorePending())
      return "ERR privacy_recovery_pending\n";
    if (EnableVddNode()) {
      if (!SetOwnerPid(client_pid)) {
        DisableAllVddNodes();
        return "ERR owner_watch_failed\n";
      }
      ReattachDisconnectedSessionToConsole(client_pid);
      return "OK enabled=1\n";
    }
    return "ERR enable_failed\n";
  }
  if (cmd == "DISABLE") {
    ScopedPrivacyDisplayMutex privacy_lock;
    if (!privacy_lock) return "ERR privacy_display_busy\n";
    if (bao_screen::IsSecurePrivacyRestorePending()) {
      return "ERR privacy_recovery_pending\n";
    }
    std::lock_guard<std::mutex> operation_lock(g_vdd_operation_mu);
    if (bao_screen::IsSecurePrivacyRestorePending()) {
      return "ERR privacy_recovery_pending\n";
    }
    if (DisableAllVddNodes()) {
      SetOwnerPid(0);
      return "OK enabled=0\n";
    }
    return "ERR disable_failed\n";
  }
  return "ERR unknown_command\n";
}

DWORD WINAPI ServiceCtrlHandler(DWORD ctrl, DWORD /*event_type*/,
                                LPVOID /*event_data*/, LPVOID /*ctx*/) {
  if (ctrl == SERVICE_CONTROL_STOP || ctrl == SERVICE_CONTROL_SHUTDOWN) {
    ReportServiceState(SERVICE_STOP_PENDING, NO_ERROR, 3000);
    if (g_stop_event) SetEvent(g_stop_event);
    return NO_ERROR;
  }
  return ERROR_CALL_NOT_IMPLEMENTED;
}

bool ControlPipeIo(HANDLE pipe, HANDLE stop_event, bool write, void* data,
                   DWORD size, DWORD timeout) {
  if (WaitForSingleObject(stop_event, 0) == WAIT_OBJECT_0) return false;
  HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!event) return false;
  OVERLAPPED operation = {};
  operation.hEvent = event;
  DWORD transferred = 0;
  BOOL ok = write ? WriteFile(pipe, data, size, &transferred, &operation)
                  : ReadFile(pipe, data, size, &transferred, &operation);
  if (!ok && GetLastError() == ERROR_IO_PENDING) {
    HANDLE waits[] = {stop_event, event};
    if (WaitForMultipleObjects(2, waits, FALSE, timeout) != WAIT_OBJECT_0 + 1) {
      CancelIoEx(pipe, &operation);
      GetOverlappedResult(pipe, &operation, &transferred, TRUE);
      CloseHandle(event);
      return false;
    }
    ok = GetOverlappedResult(pipe, &operation, &transferred, FALSE);
  }
  CloseHandle(event);
  return ok && transferred == size;
}

void WINAPI ServiceMain(DWORD /*argc*/, LPWSTR* /*argv*/) {
  g_status_handle =
      RegisterServiceCtrlHandlerExW(kServiceName, ServiceCtrlHandler, nullptr);
  if (!g_status_handle) return;

  ReportServiceState(SERVICE_START_PENDING, NO_ERROR, 3000);

  g_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  g_owner_changed_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!g_stop_event || !g_owner_changed_event) {
    ReportServiceState(SERVICE_STOPPED, GetLastError());
    return;
  }

  // Allow local authenticated users (AU), LocalSystem (SY), and local
  // Administrators (BA) to talk to the control pipe; reject remote clients.
  SECURITY_ATTRIBUTES sa = {};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = FALSE;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"D:(A;;GRGW;;;AU)(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1,
          &sa.lpSecurityDescriptor, nullptr)) {
    ReportServiceState(SERVICE_STOPPED, GetLastError());
    return;
  }

  std::thread watchdog(OwnerWatchdogLoop);
  std::thread capture_broker(bao_screen::RunSecureCaptureBroker, g_stop_event);
  ReportServiceState(SERVICE_RUNNING);

  while (WaitForSingleObject(g_stop_event, 0) != WAIT_OBJECT_0) {
    HANDLE pipe = CreateNamedPipeW(
        kPipeName, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT |
            PIPE_REJECT_REMOTE_CLIENTS,
        PIPE_UNLIMITED_INSTANCES, 512, 512, 0, &sa);
    if (pipe == INVALID_HANDLE_VALUE) {
      Sleep(200);
      continue;
    }

    OVERLAPPED ov = {};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    BOOL connected = ConnectNamedPipe(pipe, &ov);
    bool ready = false;
    if (connected) {
      ready = true;
    } else {
      DWORD err = GetLastError();
      if (err == ERROR_PIPE_CONNECTED) {
        ready = true;
      } else if (err == ERROR_IO_PENDING) {
        HANDLE waits[2] = {g_stop_event, ov.hEvent};
        DWORD wr = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
        if (wr == WAIT_OBJECT_0 + 1) {
          DWORD dummy = 0;
          ready = GetOverlappedResult(pipe, &ov, &dummy, FALSE) != FALSE;
        } else {
          CancelIoEx(pipe, &ov);
        }
      }
    }
    if (ov.hEvent) CloseHandle(ov.hEvent);

    if (ready) {
      DWORD client_pid = 0;
      GetNamedPipeClientProcessId(pipe, &client_pid);

      char req[128] = {};
      DWORD read_bytes = 0;
      OVERLAPPED rov = {};
      rov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      BOOL ok = ReadFile(pipe, req, sizeof(req) - 1, &read_bytes, &rov);
      if (!ok && GetLastError() == ERROR_IO_PENDING) {
        HANDLE waits[2] = {g_stop_event, rov.hEvent};
        if (WaitForMultipleObjects(2, waits, FALSE, 2000) ==
            WAIT_OBJECT_0 + 1) {
          ok = GetOverlappedResult(pipe, &rov, &read_bytes, FALSE);
        } else {
          CancelIoEx(pipe, &rov);
        }
      }
      if (rov.hEvent) CloseHandle(rov.hEvent);

      if (ok && read_bytes > 0) {
        std::string cmd(req, read_bytes);
        while (!cmd.empty() && (cmd.back() == '\r' || cmd.back() == '\n' ||
                                cmd.back() == ' ')) {
          cmd.pop_back();
        }
        std::string resp = HandlePipeCommand(cmd, client_pid);
        if (ControlPipeIo(pipe, g_stop_event, true, resp.data(),
                          static_cast<DWORD>(resp.size()), 2000)) {
          // Let the client read its reply and close, with a bounded wait that
          // service Stop can interrupt. Flushing would wait forever for a
          // connected client that does not read its reply.
          BYTE unused = 0;
          ControlPipeIo(pipe, g_stop_event, false, &unused, sizeof(unused), 500);
        }
      }
      DisconnectNamedPipe(pipe);
    }
    CloseHandle(pipe);
  }

  if (capture_broker.joinable()) capture_broker.join();
  if (watchdog.joinable()) watchdog.join();
  LocalFree(sa.lpSecurityDescriptor);
  CloseHandle(g_owner_changed_event);
  CloseHandle(g_stop_event);
  g_owner_changed_event = nullptr;
  g_stop_event = nullptr;
  ReportServiceState(SERVICE_STOPPED);
}

int RunService() {
  SERVICE_TABLE_ENTRYW table[] = {
      {const_cast<LPWSTR>(kServiceName), ServiceMain},
      {nullptr, nullptr},
  };
  return StartServiceCtrlDispatcherW(table) ? 0 : 1;
}

}  // namespace

int wmain(int argc, wchar_t* argv[]) {
  if (argc >= 2) {
    std::wstring mode(argv[1]);
    if (mode == L"--service") {
      return RunService();
    }
    if (mode == L"--install" && argc >= 3) {
      return RunInstall(argv[2]);
    }
    if (mode == L"--uninstall") {
      return RunUninstall();
    }
    if (mode == L"--authorize-capture" && argc == 3) {
      const DWORD error = bao_screen::AuthorizeSecureCaptureHost(argv[2]);
      if (error != ERROR_SUCCESS) {
        fwprintf(stderr, L"Secure capture authorization failed: %lu\n", error);
        return 30;
      }
      if (!InstallAndStartService()) {
        fwprintf(stderr, L"Secure capture service installation failed: %lu\n",
                 GetLastError());
        return 31;
      }
      return 0;
    }
  }
  return 2;
}
