#ifndef BAO_SCREEN_WINDOWS_SECURE_CAPTURE_BROKER_H_
#define BAO_SCREEN_WINDOWS_SECURE_CAPTURE_BROKER_H_

#include <windows.h>
#include <string>

namespace bao_screen {

inline constexpr wchar_t kSecureCaptureServiceName[] = L"BaoCodeVdd";
inline constexpr wchar_t kSecureCaptureServiceDirectory[] = L"BaoCodeSecureCapture";
inline constexpr wchar_t kSecureCaptureHelperFile[] = L"baocode-vdd-helper.exe";
inline constexpr wchar_t kSecureCaptureWorkerFile[] =
    L"baocode-secure-capture-worker.exe";

// Both entry points require an elevated administrator. No elevation is attempted.
DWORD AuthorizeSecureCaptureHost(const std::wstring& host_exe);
DWORD StageSecureCaptureServiceBinaries(const std::wstring& source_helper,
                                        std::wstring* staged_helper);
bool RemoveSecureCaptureServiceFiles();

// Owns its pipe and all processes it creates until stop_event is signalled.
void RunSecureCaptureBroker(HANDLE stop_event);
// A nonblocking state check for callers that already own the shared privacy
// display mutex. It must not wait for the worker that owns that mutex.
bool IsSecurePrivacyRestorePending();
// The legacy VDD owner watchdog must not remove the display before the
// independent privacy guard restores the physical monitor paths.
bool WaitForSecurePrivacyRestore();

}  // namespace bao_screen
#endif  // BAO_SCREEN_WINDOWS_SECURE_CAPTURE_BROKER_H_
