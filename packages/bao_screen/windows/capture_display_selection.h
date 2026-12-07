#ifndef BAO_SCREEN_WINDOWS_CAPTURE_DISPLAY_SELECTION_H_
#define BAO_SCREEN_WINDOWS_CAPTURE_DISPLAY_SELECTION_H_

#include <cwchar>

#include "dxgi_capture.h"

namespace bao_screen {

inline bool IsCaptureDisplaySelectable(
    const WinDisplayInfo& display, bool privacy_active,
    const std::wstring& privacy_device_name) {
  return !privacy_active ||
      (!privacy_device_name.empty() &&
       _wcsicmp(display.device_name.c_str(), privacy_device_name.c_str()) == 0);
}

inline const WinDisplayInfo* SelectCaptureDisplay(
    const std::vector<WinDisplayInfo>& displays, int32_t requested_display_id,
    bool privacy_active, const std::wstring& privacy_device_name) {
  if (privacy_active) {
    for (const auto& display : displays) {
      if (IsCaptureDisplaySelectable(display, true, privacy_device_name)) {
        return &display;
      }
    }
    return nullptr;
  }
  if (requested_display_id != 0) {
    for (const auto& display : displays) {
      if (display.id == requested_display_id) return &display;
    }
    // A stale selection must fail instead of silently capturing another screen.
    return nullptr;
  }
  for (const auto& display : displays) {
    if (display.active) return &display;
  }
  return displays.empty() ? nullptr : &displays.front();
}

inline const WinDisplayInfo* SelectInputDisplay(
    const std::vector<WinDisplayInfo>& displays, int32_t requested_display_id,
    bool map_to_single_secure_display = false) {
  // The secure input worker is bound to one named desktop output, while wire
  // IDs come from the host's ordinary display enumeration. Map that endpoint's
  // remote ID to its sole authorized output without relaxing normal sessions.
  if (map_to_single_secure_display && displays.size() == 1) {
    return &displays.front();
  }
  if (requested_display_id != 0) {
    for (const auto& display : displays) {
      if (display.id == requested_display_id) return &display;
    }
    return nullptr;
  }
  for (const auto& display : displays) {
    if (display.active) return &display;
  }
  for (const auto& display : displays) {
    if (display.primary) return &display;
  }
  return displays.empty() ? nullptr : &displays.front();
}

}  // namespace bao_screen

#endif  // BAO_SCREEN_WINDOWS_CAPTURE_DISPLAY_SELECTION_H_
