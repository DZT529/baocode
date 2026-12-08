#ifndef BAO_SCREEN_WINDOWS_PRIVACY_WINDOWS_H_
#define BAO_SCREEN_WINDOWS_PRIVACY_WINDOWS_H_

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

namespace bao_screen {

constexpr uint32_t kMaxPrivacyWindows = 4096;

// Fixed-size persisted record. The enclosing snapshot supplies the version,
// checksum and session ID. All reserved bytes must be zero.
#pragma pack(push, 4)
struct WindowPlacementRecord {
  uint64_t window;
  uint32_t process_id;
  uint32_t reserved;
  uint64_t process_creation_time;
  WINDOWPLACEMENT placement;
  RECT normal_screen_rect;
  RECT screen_rect;
};
#pragma pack(pop)
static_assert(sizeof(WINDOWPLACEMENT) == 44, "Persisted Windows ABI");
static_assert(sizeof(WindowPlacementRecord) == 100, "Persisted placement ABI");
static_assert(offsetof(WindowPlacementRecord, placement) == 24, "Placement offset");
static_assert(offsetof(WindowPlacementRecord, normal_screen_rect) == 68,
              "Normal rectangle offset");
static_assert(offsetof(WindowPlacementRecord, screen_rect) == 84, "Rectangle offset");
static_assert(std::is_trivially_copyable<WindowPlacementRecord>::value,
              "Records must not own process-local resources");

struct PrivacyWindowRestoreSummary {
  uint32_t restored = 0;
  uint32_t moved_new = 0;
  uint32_t skipped = 0;
  uint32_t failed = 0;
  DWORD first_error = ERROR_SUCCESS;
};

// Uses a fresh thread explicitly bound to WinSta0\default in the active console
// session, with per-monitor-v2 DPI awareness. Never binds the input desktop.
DWORD SnapshotPrivacyWindows(std::vector<WindowPlacementRecord>* records);

// Call after restoring the local display topology and removing Mtt active paths.
// Hidden/closed/tool/cloaked windows are never shown. Visible owned dialogs are
// included only with an eligible same-process/session visible owner chain, and
// are placed after their owners. Async placements share a one-second readback
// settle budget; only verified stable placements count as restored.
// Errors for individual windows are collected in summary and do not stop others.
DWORD RestorePrivacyWindows(const std::vector<WindowPlacementRecord>& records,
                            PrivacyWindowRestoreSummary* summary,
                            bool session_locked = false);

}  // namespace bao_screen

#endif  // BAO_SCREEN_WINDOWS_PRIVACY_WINDOWS_H_
