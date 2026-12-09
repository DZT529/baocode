#ifndef BAO_SCREEN_WINDOWS_PRIVACY_GUARD_PROTOCOL_H_
#define BAO_SCREEN_WINDOWS_PRIVACY_GUARD_PROTOCOL_H_

#include <windows.h>
#include <cstdint>

namespace bao_screen {

constexpr wchar_t kPrivacyObjectPrefix[] = L"Global\\BaoCodePrivacy-";
constexpr uint32_t kPrivacyStateMagic = 0x31505242;

// Private SYSTEM/Administrators-only mapping, created by the authenticated
// broker. The guard publishes the result before setting the ready event.
struct PrivacyGuardState {
  uint32_t magic = kPrivacyStateMagic;
  uint32_t session = 0;
  uint32_t broker_pid = 0;
  uint32_t host_pid = 0;
  uint32_t error = ERROR_IO_PENDING;
  uint32_t restore_error = ERROR_IO_PENDING;
  uint32_t enabled_vdd = 0;
  uint32_t lock_on_exit = 1;
  uint32_t auto_unlock = 0;
  wchar_t device_name[32] = {};
  wchar_t diagnostics[128] = {};
};

}  // namespace bao_screen
#endif  // BAO_SCREEN_WINDOWS_PRIVACY_GUARD_PROTOCOL_H_
