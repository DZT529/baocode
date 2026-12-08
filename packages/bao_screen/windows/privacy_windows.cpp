#ifndef UNICODE
#define UNICODE
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "privacy_windows.h"

#include <dwmapi.h>

#include <algorithm>
#include <limits>
#include <new>
#include <system_error>
#include <thread>

namespace bao_screen {
namespace {
constexpr size_t kMaxWindows = kMaxPrivacyWindows;

DWORD PlacementError(DWORD fallback = ERROR_GEN_FAILURE) {
  const DWORD error = GetLastError();
  return error ? error : fallback;
}

bool ValidRect(const RECT& rect) {
  // Limits prevent malformed persisted coordinates overflowing Win32 arithmetic.
  constexpr LONG limit = 1000000;
  return rect.left >= -limit && rect.top >= -limit && rect.right <= limit &&
         rect.bottom <= limit && rect.left < rect.right && rect.top < rect.bottom;
}

bool ValidRecord(const WindowPlacementRecord& record) {
  const UINT show = record.placement.showCmd;
  return record.window && record.process_id && record.process_creation_time &&
         !record.reserved && record.placement.length == sizeof(WINDOWPLACEMENT) &&
         (show == SW_SHOWNORMAL || show == SW_SHOWMINIMIZED ||
          show == SW_SHOWMAXIMIZED) &&
         !(record.placement.flags & ~(WPF_SETMINPOSITION |
             WPF_RESTORETOMAXIMIZED | WPF_ASYNCWINDOWPLACEMENT)) &&
         ValidRect(record.normal_screen_rect);
}

bool ReadIdentity(HWND window, DWORD session, DWORD* pid, uint64_t* creation) {
  if (!GetWindowThreadProcessId(window, pid) || !*pid) return false;
  DWORD process_session = 0;
  if (!ProcessIdToSessionId(*pid, &process_session) || process_session != session)
    return false;
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, *pid);
  if (!process) return false;
  FILETIME created = {}, exited = {}, kernel = {}, user = {};
  const BOOL success = GetProcessTimes(process, &created, &exited, &kernel, &user);
  CloseHandle(process);
  if (!success) return false;
  *creation = (static_cast<uint64_t>(created.dwHighDateTime) << 32) |
              created.dwLowDateTime;
  return *creation != 0;
}

bool VisibleApplicationWindow(HWND window) {
  if (!IsWindow(window) || !IsWindowVisible(window) ||
      window == GetDesktopWindow() || window == GetShellWindow() ||
      GetAncestor(window, GA_ROOT) != window)
    return false;
  const auto style = static_cast<DWORD>(GetWindowLongPtrW(window, GWL_STYLE));
  const auto extended = static_cast<DWORD>(GetWindowLongPtrW(window, GWL_EXSTYLE));
  if ((style & WS_CHILD) || (extended & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)))
    return false;
  wchar_t class_name[128] = {};
  if (!GetClassNameW(window, class_name, ARRAYSIZE(class_name))) return false;
  if (!wcscmp(class_name, L"Progman") || !wcscmp(class_name, L"WorkerW") ||
      !wcscmp(class_name, L"Shell_TrayWnd") ||
      !wcscmp(class_name, L"Shell_SecondaryTrayWnd")) return false;
  DWORD cloaked = 0;
  return SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED,
                                       &cloaked, sizeof(cloaked))) && !cloaked;
}

bool OrdinaryVisibleWindow(HWND window) {
  return VisibleApplicationWindow(window) && !GetWindow(window, GW_OWNER);
}

// An owned dialog is safe only while its entire visible owner chain belongs to
// the same process/session and ends at an ordinary application window.
bool EligibleWindow(HWND window, DWORD session, DWORD* pid, uint64_t* creation) {
  if (!VisibleApplicationWindow(window) ||
      !ReadIdentity(window, session, pid, creation)) return false;
  HWND owner = GetWindow(window, GW_OWNER);
  for (unsigned depth = 0; owner && depth < 64; ++depth) {
    DWORD owner_pid = 0;
    uint64_t owner_creation = 0;
    if (!VisibleApplicationWindow(owner) ||
        !ReadIdentity(owner, session, &owner_pid, &owner_creation) ||
        owner_pid != *pid || owner_creation != *creation) return false;
    HWND next = GetWindow(owner, GW_OWNER);
    if (!next) return OrdinaryVisibleWindow(owner);
    owner = next;
  }
  return !owner;
}

unsigned OwnerDepth(HWND window) {
  unsigned depth = 0;
  while ((window = GetWindow(window, GW_OWNER)) && depth < 64) ++depth;
  return depth;
}

RECT WorkspaceToScreen(RECT rect, const MONITORINFO& monitor) {
  OffsetRect(&rect, monitor.rcWork.left - monitor.rcMonitor.left,
             monitor.rcWork.top - monitor.rcMonitor.top);
  return rect;
}

RECT ScreenToWorkspace(RECT rect, const MONITORINFO& monitor) {
  OffsetRect(&rect, monitor.rcMonitor.left - monitor.rcWork.left,
             monitor.rcMonitor.top - monitor.rcWork.top);
  return rect;
}

bool ReadWindowRecord(HWND window, DWORD session, WindowPlacementRecord* record) {
  WindowPlacementRecord result = {};
  result.window = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(window));
  DWORD pid = 0;
  if (!EligibleWindow(window, session, &pid,
                    &result.process_creation_time)) return false;
  result.process_id = pid;
  result.placement.length = sizeof(result.placement);
  MONITORINFO monitor = {};
  monitor.cbSize = sizeof(monitor);
  if (!GetWindowPlacement(window, &result.placement) ||
      !GetWindowRect(window, &result.screen_rect) ||
      !GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST),
                       &monitor)) return false;
  result.normal_screen_rect = WorkspaceToScreen(result.placement.rcNormalPosition,
                                                monitor);
  if (!ValidRecord(result)) return false;
  *record = result;
  return true;
}

bool SameWindow(HWND window, DWORD session, const WindowPlacementRecord& record) {
  DWORD pid = 0;
  uint64_t creation = 0;
  return EligibleWindow(window, session, &pid, &creation) &&
         pid == record.process_id && creation == record.process_creation_time;
}

struct WindowList {
  std::vector<HWND> windows;
  DWORD error = ERROR_SUCCESS;
};

BOOL CALLBACK CollectWindow(HWND window, LPARAM parameter) {
  auto* list = reinterpret_cast<WindowList*>(parameter);
  if (list->windows.size() == kMaxWindows) {
    list->error = ERROR_TOO_MANY_OPEN_FILES;
    return FALSE;
  }
  try { list->windows.push_back(window); }
  catch (const std::bad_alloc&) { list->error = ERROR_NOT_ENOUGH_MEMORY; return FALSE; }
  return TRUE;
}

struct MonitorList {
  std::vector<MONITORINFO> monitors;
  DWORD error = ERROR_SUCCESS;
};

BOOL CALLBACK CollectMonitor(HMONITOR handle, HDC, LPRECT, LPARAM parameter) {
  auto* list = reinterpret_cast<MonitorList*>(parameter);
  MONITORINFO monitor = {};
  monitor.cbSize = sizeof(monitor);
  if (!GetMonitorInfoW(handle, &monitor) || !ValidRect(monitor.rcWork)) {
    list->error = PlacementError();
    return FALSE;
  }
  try { list->monitors.push_back(monitor); }
  catch (const std::bad_alloc&) { list->error = ERROR_NOT_ENOUGH_MEMORY; return FALSE; }
  return TRUE;
}

bool IntersectsWorkarea(const RECT& rect, const std::vector<MONITORINFO>& monitors) {
  for (const auto& monitor : monitors) {
    RECT intersection = {};
    if (IntersectRect(&intersection, &rect, &monitor.rcWork)) return true;
  }
  return false;
}

const MONITORINFO& PrimaryMonitor(const std::vector<MONITORINFO>& monitors) {
  for (const auto& monitor : monitors)
    if (monitor.dwFlags & MONITORINFOF_PRIMARY) return monitor;
  return monitors.front();
}

const MONITORINFO& BestMonitor(const RECT& rect,
                              const std::vector<MONITORINFO>& monitors) {
  const MONITORINFO* best = &PrimaryMonitor(monitors);
  int64_t best_area = 0;
  int64_t best_distance = (std::numeric_limits<int64_t>::max)();
  for (const auto& monitor : monitors) {
    RECT intersection = {};
    int64_t area = 0;
    if (IntersectRect(&intersection, &rect, &monitor.rcWork))
      area = static_cast<int64_t>(intersection.right - intersection.left) *
             (intersection.bottom - intersection.top);
    const int64_t dx = (std::max)(static_cast<int64_t>(monitor.rcWork.left) - rect.right,
        (std::max)(static_cast<int64_t>(rect.left) - monitor.rcWork.right, int64_t{0}));
    const int64_t dy = (std::max)(static_cast<int64_t>(monitor.rcWork.top) - rect.bottom,
        (std::max)(static_cast<int64_t>(rect.top) - monitor.rcWork.bottom, int64_t{0}));
    const int64_t distance = dx * dx + dy * dy;
    if (area > best_area || (area == best_area && distance < best_distance)) {
      best = &monitor;
      best_area = area;
      best_distance = distance;
    }
  }
  return *best;
}

RECT ClampToWorkarea(const RECT& rect, const MONITORINFO& monitor) {
  const RECT& work = monitor.rcWork;
  const LONG width = (std::min)(rect.right - rect.left, work.right - work.left);
  const LONG height = (std::min)(rect.bottom - rect.top, work.bottom - work.top);
  const LONG left = (std::max)(work.left, (std::min)(rect.left, work.right - width));
  const LONG top = (std::max)(work.top, (std::min)(rect.top, work.bottom - height));
  return {left, top, left + width, top + height};
}

RECT RestoredNormalRect(const RECT& rect,
                        const std::vector<MONITORINFO>& monitors) {
  return IntersectsWorkarea(rect, monitors)
      ? rect : ClampToWorkarea(rect, BestMonitor(rect, monitors));
}

bool UsableDialogRect(const RECT& rect, const std::vector<MONITORINFO>& monitors) {
  // Keep enough of the top/title area reachable to drag a new owned dialog.
  const LONG width = (std::min)(LONG{120}, rect.right - rect.left);
  const LONG height = (std::min)(LONG{24}, rect.bottom - rect.top);
  const RECT title = {rect.left, rect.top, rect.right,
                     (std::min)(rect.bottom, rect.top + LONG{32})};
  for (const auto& monitor : monitors) {
    RECT visible = {};
    if (IntersectRect(&visible, &title, &monitor.rcWork) &&
        visible.right - visible.left >= width &&
        visible.bottom - visible.top >= height) return true;
  }
  return false;
}

const RECT& SavedVisibleRect(const WindowPlacementRecord& saved) {
  return saved.placement.showCmd == SW_SHOWMINIMIZED
      ? saved.normal_screen_rect : saved.screen_rect;
}

bool NewWindowNeedsRescue(const WindowPlacementRecord& saved,
                          const std::vector<MONITORINFO>& monitors) {
  HWND window = reinterpret_cast<HWND>(static_cast<uintptr_t>(saved.window));
  const RECT& visible = SavedVisibleRect(saved);
  return GetWindow(window, GW_OWNER) ? !UsableDialogRect(visible, monitors)
                                   : !IntersectsWorkarea(visible, monitors);
}

RECT RecoveryRect(const WindowPlacementRecord& saved, bool is_new,
                  const std::vector<MONITORINFO>& monitors) {
  HWND window = reinterpret_cast<HWND>(static_cast<uintptr_t>(saved.window));
  if (is_new && GetWindow(window, GW_OWNER) && NewWindowNeedsRescue(saved, monitors))
    return ClampToWorkarea(saved.normal_screen_rect,
                           BestMonitor(saved.normal_screen_rect, monitors));
  return RestoredNormalRect(saved.normal_screen_rect, monitors);
}

bool SameMonitors(const std::vector<MONITORINFO>& left,
                  const std::vector<MONITORINFO>& right) {
  if (left.size() != right.size()) return false;
  for (size_t index = 0; index < left.size(); ++index) {
    if (!EqualRect(&left[index].rcMonitor, &right[index].rcMonitor) ||
        !EqualRect(&left[index].rcWork, &right[index].rcWork) ||
        left[index].dwFlags != right[index].dwFlags) return false;
  }
  return true;
}

void RecordFailure(DWORD error, PrivacyWindowRestoreSummary* summary) {
  ++summary->failed;
  if (!summary->first_error) summary->first_error = error;
}

bool InputDesktopIsWinlogon() {
  // Inspection only. The placement thread remains bound to default throughout.
  HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
  if (!input) return false;
  wchar_t name[64] = {};
  DWORD bytes = 0;
  const bool locked = GetUserObjectInformationW(input, UOI_NAME, name,
      sizeof(name), &bytes) && !_wcsicmp(name, L"Winlogon");
  CloseDesktop(input);
  return locked;
}

bool MaximizedFrame(HWND window, const MONITORINFO& monitor, RECT* frame) {
  *frame = monitor.rcWork;
  const DWORD style = static_cast<DWORD>(GetWindowLongPtrW(window, GWL_STYLE));
  if (style & WS_THICKFRAME) {
    const UINT dpi = GetDpiForWindow(window);
    if (!dpi) return false;
    const int padded = GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
    const int horizontal = GetSystemMetricsForDpi(SM_CXSIZEFRAME, dpi) + padded;
    const int vertical = GetSystemMetricsForDpi(SM_CYSIZEFRAME, dpi) + padded;
    InflateRect(frame, horizontal, vertical);
  }
  return true;
}

bool SavedMaximizedFrame(const WindowPlacementRecord& saved,
                         const MONITORINFO& monitor, const RECT& system_frame) {
  if (saved.placement.showCmd != SW_SHOWMAXIMIZED || !ValidRect(saved.screen_rect))
    return false;
  const RECT& frame = saved.screen_rect;
  const RECT& work = monitor.rcWork;
  // The restored physical workarea must still fit the saved maximum exactly,
  // apart from the application's own choice of invisible resize borders.
  // Small stale maximized frames and frames on a removed display are ineligible.
  return frame.left <= work.left && frame.top <= work.top &&
      frame.right >= work.right && frame.bottom >= work.bottom &&
      frame.left >= system_frame.left && frame.top >= system_frame.top &&
      frame.right <= system_frame.right && frame.bottom <= system_frame.bottom;
}

bool RestoredMaximizedFrame(HWND window, const WindowPlacementRecord& saved,
                            const MONITORINFO& monitor, RECT* frame) {
  if (!MaximizedFrame(window, monitor, frame)) return false;
  // Custom-frame applications need not use the system's outside border. Keep
  // their measured original frame, rather than converting it to another shape.
  if (SavedMaximizedFrame(saved, monitor, *frame)) *frame = saved.screen_rect;
  return true;
}

const MONITORINFO& PlacementMonitor(const WindowPlacementRecord& saved,
                                    const RECT& normal_rect,
                                    const std::vector<MONITORINFO>& monitors) {
  if (saved.placement.showCmd == SW_SHOWMAXIMIZED && ValidRect(saved.screen_rect)) {
    const auto& monitor = BestMonitor(saved.screen_rect, monitors);
    RECT frame = {};
    HWND window = reinterpret_cast<HWND>(static_cast<uintptr_t>(saved.window));
    if (MaximizedFrame(window, monitor, &frame) &&
        SavedMaximizedFrame(saved, monitor, frame)) return monitor;
  }
  return BestMonitor(normal_rect, monitors);
}

DWORD PlaceWindow(HWND window, DWORD session, const WindowPlacementRecord& saved,
                  const MONITORINFO& monitor, const RECT& normal_rect,
                  bool session_locked = false) {
  WINDOWPLACEMENT placement = saved.placement;
  placement.rcNormalPosition = ScreenToWorkspace(normal_rect, monitor);
  placement.ptMinPosition = {-1, -1};
  placement.ptMaxPosition = {-1, -1};
  placement.flags &= WPF_RESTORETOMAXIMIZED;
  placement.flags |= WPF_ASYNCWINDOWPLACEMENT;
  // SW_SHOWNA keeps an existing maximized window maximized without activating.
  // Windows provides no nonactivating show command that newly maximizes a window.
  bool cannot_maximize = false;
  if (placement.showCmd == SW_SHOWMINIMIZED) placement.showCmd = SW_SHOWMINNOACTIVE;
  else if (placement.showCmd == SW_SHOWMAXIMIZED) {
    cannot_maximize = !IsZoomed(window);
    placement.showCmd = SW_SHOWNA;
  } else placement.showCmd = SW_SHOWNOACTIVATE;
  // Recheck immediately before mutation; never resurrect a newly hidden window.
  if (!SameWindow(window, session, saved)) return ERROR_CANCELLED;
  if (saved.placement.showCmd == SW_SHOWMAXIMIZED && !cannot_maximize) {
    // Updating rcNormalPosition with SW_SHOWNA does not relocate an already
    // maximized frame. Move that frame explicitly without changing show state;
    // SetWindowPlacement below then restores its separate normal rectangle.
    RECT frame = {};
    if (!RestoredMaximizedFrame(window, saved, monitor, &frame)) return ERROR_CANCELLED;
    if (!SameWindow(window, session, saved)) return ERROR_CANCELLED;
    SetLastError(ERROR_SUCCESS);
    if (!SetWindowPos(window, nullptr, frame.left, frame.top,
        frame.right - frame.left, frame.bottom - frame.top,
        SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS))
      return PlacementError();
  }
  // A confirmed locked session (Winlogon or Windows 11 LockApp curtain on
  // Default with WTS_SESSIONSTATE_LOCK) permits re-maximizing on default
  // without activating a window on an unlocked interactive desktop.
  if (cannot_maximize && (session_locked || InputDesktopIsWinlogon())) {
    placement.showCmd = SW_SHOWMAXIMIZED;
    cannot_maximize = false;
  }
  if (!SameWindow(window, session, saved)) return ERROR_CANCELLED;
  SetLastError(ERROR_SUCCESS);
  if (!SetWindowPlacement(window, &placement)) return PlacementError();
  return cannot_maximize ? ERROR_NOT_SUPPORTED : ERROR_SUCCESS;
}

bool PlacementMatches(HWND window, const WindowPlacementRecord& saved,
                      const RECT& target, const MONITORINFO& monitor) {
  WINDOWPLACEMENT current = {};
  current.length = sizeof(current);
  if (!GetWindowPlacement(window, &current)) return false;
  const RECT normal = WorkspaceToScreen(current.rcNormalPosition, monitor);
  if (!EqualRect(&normal, &target)) return false;
  if (saved.placement.showCmd == SW_SHOWMINIMIZED) return IsIconic(window) != FALSE;
  if (IsIconic(window)) return false;
  RECT frame = {};
  if (!GetWindowRect(window, &frame)) return false;
  if (saved.placement.showCmd == SW_SHOWMAXIMIZED) {
    RECT expected = {};
    return IsZoomed(window) && RestoredMaximizedFrame(window, saved, monitor, &expected) &&
           EqualRect(&frame, &expected);
  }
  return !IsZoomed(window) && EqualRect(&frame, &target);
}

DWORD RestoreWindowList(const std::vector<WindowPlacementRecord>& records,
                        const std::vector<HWND>& windows, DWORD session,
                        const std::vector<MONITORINFO>& monitors,
                        PrivacyWindowRestoreSummary* summary,
                        bool session_locked = false) {
  struct PendingPlacement {
    WindowPlacementRecord saved;
    RECT target;
    unsigned owner_depth;
    bool is_new;
    bool done = false;
    unsigned attempts = 0;
    ULONGLONG sent = 0;
    ULONGLONG matched_since = 0;
  };
  std::vector<PendingPlacement> pending;
  pending.reserve(records.size() + windows.size());
  auto add = [&](const WindowPlacementRecord& saved, bool is_new) {
    HWND window = reinterpret_cast<HWND>(static_cast<uintptr_t>(saved.window));
    pending.push_back({saved, RecoveryRect(saved, is_new, monitors),
                       OwnerDepth(window), is_new});
  };
  for (const auto& saved : records) add(saved, false);
  for (HWND window : windows) {
    const uint64_t value = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(window));
    // An old HWND whose identity changed is deliberately skipped, not treated as
    // a new window. It must never receive an old process's persisted placement.
    if (std::any_of(records.begin(), records.end(), [value](const auto& record) {
          return record.window == value;
        })) continue;
    WindowPlacementRecord current = {};
    if (!ReadWindowRecord(window, session, &current)) continue;
    add(current, true);
  }
  std::stable_sort(pending.begin(), pending.end(), [](const auto& left, const auto& right) {
    return left.owner_depth < right.owner_depth;
  });
  // All windows share one settle budget. A hung UI thread cannot multiply the
  // wait by the number of windows, and accepted async requests are not success.
  const HWND prior_foreground =
      (session_locked && !InputDesktopIsWinlogon()) ? GetForegroundWindow() : nullptr;
  constexpr ULONGLONG budget_ms = 1000;
  constexpr ULONGLONG stable_ms = 200;
  constexpr ULONGLONG retry_ms = 200;
  const ULONGLONG deadline = GetTickCount64() + budget_ms;
  auto current_monitors = monitors;
  size_t remaining = pending.size();
  while (remaining) {
    // DisplayConfig can finish before Win32 workareas/DPI notifications settle.
    // Refresh within the same budget instead of pinning the first stale layout.
    MonitorList refreshed;
    if (EnumDisplayMonitors(nullptr, nullptr, CollectMonitor,
          reinterpret_cast<LPARAM>(&refreshed)) && !refreshed.monitors.empty() &&
        !SameMonitors(current_monitors, refreshed.monitors)) {
      current_monitors.swap(refreshed.monitors);
      for (auto& item : pending) {
        item.target = RecoveryRect(item.saved, item.is_new, current_monitors);
        item.matched_since = 0;
        item.attempts = 0;
      }
    }
    for (auto& item : pending) {
      if (item.done) continue;
      HWND window = reinterpret_cast<HWND>(static_cast<uintptr_t>(item.saved.window));
      DWORD error = ERROR_SUCCESS;
      const ULONGLONG now = GetTickCount64();
      if (!SameWindow(window, session, item.saved)) error = ERROR_CANCELLED;
      else {
        if (item.is_new && !item.attempts &&
            !NewWindowNeedsRescue(item.saved, current_monitors)) {
          if (now < deadline) continue;
          item.done = true;
          --remaining;
          continue;
        }
        const auto& monitor = PlacementMonitor(item.saved, item.target, current_monitors);
        if (item.attempts && PlacementMatches(window, item.saved, item.target, monitor)) {
          if (!item.matched_since) item.matched_since = now;
          if (now < deadline) continue;
          if (now - item.matched_since >= stable_ms) {
            if (item.is_new) ++summary->moved_new;
            else ++summary->restored;
            item.done = true;
            --remaining;
            continue;
          }
        } else item.matched_since = 0;
        if (now >= deadline) error = ERROR_TIMEOUT;
        else {
          if (item.attempts >= 3 || (item.attempts && now - item.sent < retry_ms))
            continue;
          // PlaceWindow rechecks eligibility immediately before each mutation.
          error = PlaceWindow(window, session, item.saved, monitor, item.target,
                              session_locked);
          ++item.attempts;
          item.sent = now;
          if (!error) continue;
        }
      }
      if (error == ERROR_CANCELLED) ++summary->skipped;
      else RecordFailure(error, summary);
      item.done = true;
      --remaining;
    }
    if (remaining) Sleep(20);
  }
  if (prior_foreground && IsWindow(prior_foreground) &&
      GetForegroundWindow() != prior_foreground) {
    SetForegroundWindow(prior_foreground);
  }
  return summary->first_error;
}

template <typename Operation>
DWORD OnDefaultDesktop(Operation operation) {
  DWORD session = 0;
  if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) return PlacementError();
  if (session != WTSGetActiveConsoleSessionId()) return ERROR_ACCESS_DENIED;
  wchar_t station_name[64] = {};
  DWORD bytes = 0;
  if (!GetUserObjectInformationW(GetProcessWindowStation(), UOI_NAME, station_name,
                                 sizeof(station_name), &bytes)) return PlacementError();
  if (_wcsicmp(station_name, L"WinSta0")) return ERROR_ACCESS_DENIED;
  HDESK desktop = OpenDesktopW(L"default", 0, FALSE,
      DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS);
  if (!desktop) return PlacementError();
  DWORD result = ERROR_GEN_FAILURE;
  try {
    std::thread thread([&] {
      if (!SetThreadDesktop(desktop)) { result = PlacementError(); return; }
      if (!SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        result = PlacementError();
        return;
      }
      try { result = operation(desktop, session); }
      catch (const std::bad_alloc&) { result = ERROR_NOT_ENOUGH_MEMORY; }
    });
    thread.join();
  } catch (const std::system_error&) { result = ERROR_NOT_ENOUGH_MEMORY; }
  CloseDesktop(desktop);
  return result;
}
}  // namespace

DWORD SnapshotPrivacyWindows(std::vector<WindowPlacementRecord>* records) {
  if (!records) return ERROR_INVALID_PARAMETER;
  std::vector<WindowPlacementRecord> snapshot;
  const DWORD result = OnDefaultDesktop([&](HDESK desktop, DWORD session) {
    WindowList list;
    if (!EnumDesktopWindows(desktop, CollectWindow, reinterpret_cast<LPARAM>(&list)))
      return list.error ? list.error : PlacementError();
    snapshot.reserve(list.windows.size());
    for (HWND window : list.windows) {
      WindowPlacementRecord record = {};
      if (ReadWindowRecord(window, session, &record)) snapshot.push_back(record);
    }
    return DWORD{ERROR_SUCCESS};
  });
  if (!result) records->swap(snapshot);
  return result;
}

DWORD RestorePrivacyWindows(const std::vector<WindowPlacementRecord>& records,
                            PrivacyWindowRestoreSummary* summary,
                            bool session_locked) {
  if (!summary) return ERROR_INVALID_PARAMETER;
  *summary = {};
  if (records.size() > kMaxWindows) return ERROR_INVALID_DATA;
  for (size_t index = 0; index < records.size(); ++index) {
    if (!ValidRecord(records[index])) return ERROR_INVALID_DATA;
    for (size_t previous = 0; previous < index; ++previous)
      if (records[previous].window == records[index].window) return ERROR_INVALID_DATA;
  }
  return OnDefaultDesktop([&](HDESK desktop, DWORD session) {
    MonitorList monitors;
    if (!EnumDisplayMonitors(nullptr, nullptr, CollectMonitor,
                             reinterpret_cast<LPARAM>(&monitors)))
      return monitors.error ? monitors.error : PlacementError();
    if (monitors.monitors.empty()) return DWORD{ERROR_NOT_FOUND};
    WindowList windows;
    if (!EnumDesktopWindows(desktop, CollectWindow, reinterpret_cast<LPARAM>(&windows)))
      return windows.error ? windows.error : PlacementError();
    return RestoreWindowList(records, windows.windows, session,
                              monitors.monitors, summary, session_locked);
  });
}
}  // namespace bao_screen
