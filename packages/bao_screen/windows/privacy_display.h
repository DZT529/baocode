#ifndef BAO_SCREEN_WINDOWS_PRIVACY_DISPLAY_H_
#define BAO_SCREEN_WINDOWS_PRIVACY_DISPLAY_H_

#include <windows.h>

#include <cstdint>
#include <string>

namespace bao_screen {

struct PrivacyDisplayInfo {
  std::wstring device_name;
  int32_t width = 0;
  int32_t height = 0;
  int32_t x = 0;
  int32_t y = 0;
};

// Runs only in the active console session, with permission to open its input
// desktop. Every operation uses a fresh thread and leaves the caller's desktop
// unchanged. Begin enables the signed Root\\MttVDD device after saving recovery
// state. The idle topology excludes this privacy display, even if it was active
// before the first privacy connection; the driver remains installed.
// Both its adapter hardware ID and its MONITOR\\MTT1337 target ID must match.
// The privacy desktop uses the saved physical primary source dimensions,
// including portrait layouts. Unsupported sizes fail and roll back; a lower
// driver mode is never silently accepted.
//
// Recovery state is created exclusively (never overwritten) at
// %SystemRoot%\\System32\\BaoCodeSecureCapture\\privacy-display-state.bin.
// The existing service directory must be a protected, non-reparse directory;
// mutation requires LocalSystem or an elevated administrator. The state file
// has a protected SYSTEM/Administrators-only DACL and is flushed before apply.
// Version 2 is a fixed little-endian header (magic, version, header size,
// native path/mode sizes, flags, session ID, path/mode counts, payload bytes,
// checksum and window layout sizes) followed by native path/mode arrays and
// fixed window placement records. Version 1 topology files remain readable.
// Counts, sizes, checksum and mode indices are
// validated before restore; native structure-size mismatches are rejected.
// Restore and failed-Begin rollback save the idle display configuration; privacy
// mode remains temporary. Successful restore rechecks each target's resolution,
// source pixel format, desktop position (including the primary at the origin),
// rotation, scaling, scan-line ordering, and any explicitly saved refresh rate
// after window restoration before removing the file. Failed restore preserves
// recovery state.
// Destruction of an active instance requests a locked restore; a failed locked
// restore is never followed by an unlocked destructor fallback.
class PrivacyDisplay {
 public:
  PrivacyDisplay() = default;
  ~PrivacyDisplay();
  PrivacyDisplay(const PrivacyDisplay&) = delete;
  PrivacyDisplay& operator=(const PrivacyDisplay&) = delete;

  // [owned_vdd_state] may point to the broker's shared guard state. It is set
  // as soon as Begin itself enables the device, so recovery can clean it up
  // even if the worker exits before normal shutdown.
  DWORD Begin(PrivacyDisplayInfo* info, uint32_t* owned_vdd_state = nullptr);
  DWORD Restore(bool lock_session);
  static DWORD Recover(bool lock_session);
  // Exact Root\\MttVDD PnP node only; never touches another virtual adapter.
  // The caller owns a newly enabled node only when *changed is true, and must
  // restore topology successfully before disabling that owned node.
  static DWORD IsMttVddEnabled(bool* enabled);
  static DWORD SetMttVddEnabled(bool enabled, bool* changed);
  // Read-only JSON topology/identity diagnostics; never saves or applies state.
  static DWORD Inspect(std::string* json);
  // Compact SYSTEM diagnostics, including the expected idle target fingerprint.
  static DWORD InspectStatus(std::wstring* status);

 private:
  bool active_ = false;
};

}  // namespace bao_screen

#endif  // BAO_SCREEN_WINDOWS_PRIVACY_DISPLAY_H_
