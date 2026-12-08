// Standalone C++17 smoke: build with secure_capture_client.cpp and
// dxgi_capture.cpp. Link advapi32, user32, gdi32, d3d11, dxgi, ole32, wtsapi32,
// setupapi
// (use this checkout's existing SDK aliases where configured).
#include <windows.h>
#include <objbase.h>
#include <setupapi.h>

#include "secure_capture_client.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
using Target = std::tuple<LONG, DWORD, UINT32>;
using Targets = std::set<Target>;

enum class Mode { kCycle, kDenyOnly, kAbandon, kInspect, kWindowFixture };
struct Options {
  Mode mode = Mode::kCycle;
  std::filesystem::path output;
  std::wstring fixture_id;
  DWORD fixture_parent = 0;
  UINT32 expected_width = 0;
  UINT32 expected_height = 0;
};

bool ParseOptions(int argc, wchar_t** argv, Options* options) {
  bool have_mode = false;
  for (int i = 1; i < argc; ++i) {
    const std::wstring arg(argv[i]);
    if (arg == L"--output" && options->output.empty() && i + 1 < argc) {
      options->output = argv[++i];
      if (options->output.empty()) return false;
    } else if (arg == L"--expect-desktop" && !options->expected_width &&
               i + 2 < argc) {
      wchar_t* end = nullptr;
      const unsigned long width = wcstoul(argv[++i], &end, 10);
      if (!width || width > 16384 || !end || *end) return false;
      const unsigned long height = wcstoul(argv[++i], &end, 10);
      if (!height || height > 16384 || !end || *end) return false;
      options->expected_width = static_cast<UINT32>(width);
      options->expected_height = static_cast<UINT32>(height);
    } else if (arg == L"--fixture-id" && options->fixture_id.empty() &&
               i + 1 < argc) {
      options->fixture_id = argv[++i];
      if (options->fixture_id.empty() || options->fixture_id.size() > 80 ||
          options->fixture_id.find_first_not_of(L"0123456789abcdefABCDEF-.") !=
              std::wstring::npos) return false;
    } else if (arg == L"--fixture-parent" && !options->fixture_parent &&
               i + 1 < argc) {
      wchar_t* end = nullptr;
      const unsigned long value = wcstoul(argv[++i], &end, 10);
      if (!value || !end || *end) return false;
      options->fixture_parent = value;
    } else if (!have_mode && (arg == L"--cycle" || arg == L"--deny-only" ||
                              arg == L"--abandon" || arg == L"--inspect" ||
                              arg == L"--window-fixture")) {
      options->mode = arg == L"--deny-only" ? Mode::kDenyOnly :
          (arg == L"--abandon" ? Mode::kAbandon :
           (arg == L"--inspect" ? Mode::kInspect :
            (arg == L"--window-fixture" ? Mode::kWindowFixture : Mode::kCycle)));
      have_mode = true;
    } else {
      return false;
    }
  }
  return options->mode == Mode::kWindowFixture ?
      (!options->fixture_id.empty() && options->fixture_parent &&
       !options->output.empty()) :
      (options->fixture_id.empty() && !options->fixture_parent);
}

int64_t ElapsedMs(Clock::time_point since) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      Clock::now() - since).count();
}

bool IsAuthorizationDenial(const std::string& error) {
  constexpr char prefix[] = "capture_denied_";
  if (error.rfind(prefix, 0) != 0) return false;
  uint32_t code = 0;
  const char* first = error.data() + sizeof(prefix) - 1;
  const char* last = error.data() + error.size();
  const auto parsed = std::from_chars(first, last, code);
  return parsed.ec == std::errc{} && parsed.ptr == last &&
      (code == ERROR_ACCESS_DENIED || code == ERROR_PRIVILEGE_NOT_HELD);
}

bool MultiSzContainsExact(const std::vector<wchar_t>& value, const wchar_t* expected) {
  size_t offset = 0;
  while (offset < value.size() && value[offset]) {
    const wchar_t* end = std::find(value.data() + offset,
                                  value.data() + value.size(), L'\0');
    if (end == value.data() + value.size()) return false;
    if (_wcsicmp(value.data() + offset, expected) == 0) return true;
    offset = static_cast<size_t>(end - value.data()) + 1;
  }
  return false;
}

bool InterfaceHardwareId(const wchar_t* path, const wchar_t* expected) {
  HDEVINFO devices = SetupDiCreateDeviceInfoList(nullptr, nullptr);
  if (devices == INVALID_HANDLE_VALUE) return false;
  SP_DEVICE_INTERFACE_DATA interface_data = {};
  interface_data.cbSize = sizeof(interface_data);
  SP_DEVINFO_DATA device = {};
  device.cbSize = sizeof(device);
  DWORD needed = 0;
  bool found = false;
  if (SetupDiOpenDeviceInterfaceW(devices, path, 0, &interface_data)) {
    SetupDiGetDeviceInterfaceDetailW(devices, &interface_data, nullptr, 0, &needed, nullptr);
    if (needed >= sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) && needed <= 65536) {
      std::vector<BYTE> detail_bytes(needed);
      auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detail_bytes.data());
      detail->cbSize = sizeof(*detail);
      if (SetupDiGetDeviceInterfaceDetailW(devices, &interface_data, detail, needed,
                                          nullptr, &device)) {
        DWORD type = 0;
        needed = 0;
        SetupDiGetDeviceRegistryPropertyW(devices, &device, SPDRP_HARDWAREID,
                                           &type, nullptr, 0, &needed);
        if (needed && needed <= 65536 && needed % sizeof(wchar_t) == 0) {
          std::vector<wchar_t> ids(needed / sizeof(wchar_t) + 2, L'\0');
          if (SetupDiGetDeviceRegistryPropertyW(devices, &device, SPDRP_HARDWAREID,
                &type, reinterpret_cast<BYTE*>(ids.data()), needed, nullptr) &&
              type == REG_MULTI_SZ) found = MultiSzContainsExact(ids, expected);
        }
      }
    }
  }
  SetupDiDestroyDeviceInfoList(devices);
  return found;
}

bool IsMttTarget(const DISPLAYCONFIG_PATH_INFO& path) {
  DISPLAYCONFIG_ADAPTER_NAME adapter = {};
  adapter.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME;
  adapter.header.size = sizeof(adapter);
  adapter.header.adapterId = path.targetInfo.adapterId;
  DISPLAYCONFIG_TARGET_DEVICE_NAME target = {};
  target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
  target.header.size = sizeof(target);
  target.header.adapterId = path.targetInfo.adapterId;
  target.header.id = path.targetInfo.id;
  return DisplayConfigGetDeviceInfo(&adapter.header) == ERROR_SUCCESS &&
         DisplayConfigGetDeviceInfo(&target.header) == ERROR_SUCCESS &&
         InterfaceHardwareId(adapter.adapterDevicePath, L"Root\\MttVDD") &&
         InterfaceHardwareId(target.monitorDevicePath, L"MONITOR\\MTT1337");
}

DWORD ActiveTargets(Targets* targets) {
  constexpr UINT32 flags = QDC_ONLY_ACTIVE_PATHS | QDC_VIRTUAL_MODE_AWARE;
  for (int attempt = 0; attempt < 3; ++attempt) {
    UINT32 path_count = 0;
    UINT32 mode_count = 0;
    LONG error = GetDisplayConfigBufferSizes(flags, &path_count, &mode_count);
    if (error != ERROR_SUCCESS) return static_cast<DWORD>(error);
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
    error = QueryDisplayConfig(flags, &path_count, paths.data(), &mode_count,
                               modes.data(), nullptr);
    if (error == ERROR_INSUFFICIENT_BUFFER) continue;
    if (error != ERROR_SUCCESS) return static_cast<DWORD>(error);
    targets->clear();
    for (UINT32 i = 0; i < path_count; ++i) {
      const auto& path = paths[i];
      if (path.flags & DISPLAYCONFIG_PATH_ACTIVE) {
        if (IsMttTarget(path)) continue;
        targets->emplace(path.targetInfo.adapterId.HighPart,
                         path.targetInfo.adapterId.LowPart,
                         path.targetInfo.id);
      }
    }
    return targets->empty() ? ERROR_NOT_FOUND : ERROR_SUCCESS;
  }
  return ERROR_INSUFFICIENT_BUFFER;
}

void LogTargets(std::ostream& log, const char* label, const Targets& targets) {
  log << label << "_count=" << targets.size() << '\n';
  for (const auto& target : targets) {
    log << label << "_target=" << std::get<0>(target) << ':'
        << std::get<1>(target) << ':' << std::get<2>(target) << '\n';
  }
  log.flush();
}

constexpr LONG kFixtureMagic = 0x42504631;
enum class FixtureCommand : LONG { kMove = 1, kVerify, kQuit, kArmAbandon };
struct FixtureShared {
  LONG magic = kFixtureMagic;
  LONG command = 0;
  LONG result = 0;
  DWORD parent_pid = 0;
  RECT virtual_work = {};
};

std::string Utf8(const std::wstring& value) {
  if (value.empty()) return {};
  const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(),
      static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
  if (size <= 0) return {};
  std::string result(static_cast<size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                      result.data(), size, nullptr, nullptr);
  return result;
}

bool IsLocalMonitor(HMONITOR monitor, MONITORINFOEXW* info) {
  info->cbSize = sizeof(*info);
  if (!GetMonitorInfoW(monitor, info)) return false;
  for (DWORD index = 0; ; ++index) {
    DISPLAY_DEVICEW adapter = {};
    adapter.cb = sizeof(adapter);
    if (!EnumDisplayDevicesW(nullptr, index, &adapter, 0)) return false;
    if (_wcsicmp(adapter.DeviceName, info->szDevice) != 0) continue;
    // The restored local topology excludes Mtt. Do not accept its still-active
    // path as evidence merely because its coordinates overlap a physical screen.
    return _wcsicmp(adapter.DeviceID, L"Root\\MttVDD") != 0 &&
           wcsstr(adapter.DeviceString, L"Virtual") == nullptr;
  }
}

BOOL CALLBACK FindLocalPrimary(HMONITOR monitor, HDC, LPRECT, LPARAM context) {
  auto* selected = reinterpret_cast<MONITORINFOEXW*>(context);
  MONITORINFOEXW info = {};
  if (!IsLocalMonitor(monitor, &info)) return TRUE;
  if (!selected->cbSize || (info.dwFlags & MONITORINFOF_PRIMARY)) *selected = info;
  return TRUE;
}

BOOL CALLBACK CollectLocalMonitors(HMONITOR monitor, HDC, LPRECT, LPARAM context) {
  MONITORINFOEXW info = {};
  if (IsLocalMonitor(monitor, &info))
    reinterpret_cast<std::vector<MONITORINFOEXW>*>(context)->push_back(info);
  return TRUE;
}

void PumpFixtureMessages() {
  MSG message;
  while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
}

UINT g_fixture_display_messages = 0;
LPARAM g_fixture_last_display_size = 0;

void LogFixtureRect(std::ostream& log, const char* label, const RECT& rect) {
  log << ' ' << label << '=' << rect.left << ',' << rect.top << ','
      << rect.right << ',' << rect.bottom;
}

BOOL CALLBACK LogFixtureMonitor(HMONITOR monitor, HDC, LPRECT, LPARAM context) {
  auto& log = *reinterpret_cast<std::ostream*>(context);
  MONITORINFOEXW info = {};
  info.cbSize = sizeof(info);
  if (!GetMonitorInfoW(monitor, &info)) {
    log << "fixture_monitor_query_error=" << GetLastError() << std::endl;
    return TRUE;
  }
  DEVMODEW mode = {};
  mode.dmSize = sizeof(mode);
  const bool source_ok = EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode) != FALSE;
  log << "fixture_monitor_device=" << Utf8(info.szDevice)
      << " primary=" << ((info.dwFlags & MONITORINFOF_PRIMARY) != 0);
  LogFixtureRect(log, "monitor", info.rcMonitor);
  LogFixtureRect(log, "work", info.rcWork);
  log << " source_ok=" << source_ok << " source=" << mode.dmPosition.x << ','
      << mode.dmPosition.y << ',' << mode.dmPelsWidth << ',' << mode.dmPelsHeight
      << std::endl;
  return TRUE;
}

LRESULT CALLBACK FixtureWindowProc(HWND window, UINT message, WPARAM wparam,
                                    LPARAM lparam) {
  // Only the fixture controller closes these windows. Never act on user windows.
  if (message == WM_CLOSE) return 0;
  if (message == WM_DISPLAYCHANGE) {
    ++g_fixture_display_messages;
    g_fixture_last_display_size = lparam;
  }
  return DefWindowProcW(window, message, wparam, lparam);
}

struct FixtureWindows {
  HWND normal = nullptr;
  HWND minimized = nullptr;
  HWND maximized = nullptr;
  HWND hidden = nullptr;
  HWND added = nullptr;
  HWND modal_owner = nullptr;
  HWND modal = nullptr;
  HWND new_modal_owner = nullptr;
  HWND new_modal = nullptr;
  HWND geometry = nullptr;
  WINDOWPLACEMENT original = {sizeof(WINDOWPLACEMENT)};
  WINDOWPLACEMENT modal_owner_original = {sizeof(WINDOWPLACEMENT)};
  WINDOWPLACEMENT modal_original = {sizeof(WINDOWPLACEMENT)};
  WINDOWPLACEMENT geometry_original = {sizeof(WINDOWPLACEMENT)};
  RECT new_modal_created_bounds = {};
  MONITORINFOEXW primary = {};
  std::vector<MONITORINFOEXW> original_monitors;
  const char* geometry_kind = "skipped_single_local_monitor";
  bool new_modal_started_offscreen = false;
  static constexpr LONG kRequiredChecks = 31 | 32 | 64 | 128;

  LONG RequiredChecks() const { return kRequiredChecks | (geometry ? 256 : 0); }

  ~FixtureWindows() {
    for (HWND window : {new_modal, new_modal_owner, modal, modal_owner,
                        geometry, added, hidden, maximized, minimized, normal}) {
      if (window) DestroyWindow(window);
    }
  }

  HWND Create(const wchar_t* type, const RECT& bounds, bool helper = false,
              HWND owner = nullptr) {
    return CreateWindowExW(helper ? WS_EX_NOACTIVATE : 0,
        helper ? L"Chrome_WidgetWin_0" : L"BaoCodePrivacyFixtureMain", type,
        WS_OVERLAPPEDWINDOW, bounds.left, bounds.top,
        bounds.right - bounds.left, bounds.bottom - bounds.top, owner, nullptr,
        GetModuleHandleW(nullptr), nullptr);
  }

  bool GeometryBounds(RECT* bounds) {
    if (original_monitors.size() < 2) return false;
    geometry_kind = "skipped_layout_no_fit";
    for (size_t first = 0; first < original_monitors.size(); ++first) {
      const RECT& a = original_monitors[first].rcMonitor;
      for (size_t second = first + 1; second < original_monitors.size(); ++second) {
        const RECT& b = original_monitors[second].rcMonitor;
        const LONG top = (std::max)(a.top, b.top);
        const LONG bottom = (std::min)(a.bottom, b.bottom);
        if ((a.right == b.left || b.right == a.left) && bottom - top >= 240 &&
            a.right - a.left >= 180 && b.right - b.left >= 180) {
          const LONG seam = a.right == b.left ? a.right : b.right;
          const LONG y = top + (bottom - top - 240) / 2;
          *bounds = {seam - 180, y, seam + 180, y + 240};
          geometry_kind = "cross_physical";
          return true;
        }
        const LONG left = (std::max)(a.left, b.left);
        const LONG right = (std::min)(a.right, b.right);
        if ((a.bottom == b.top || b.bottom == a.top) && right - left >= 360 &&
            a.bottom - a.top >= 120 && b.bottom - b.top >= 120) {
          const LONG seam = a.bottom == b.top ? a.bottom : b.bottom;
          const LONG x = left + (right - left - 360) / 2;
          *bounds = {x, seam - 120, x + 360, seam + 120};
          geometry_kind = "cross_physical";
          return true;
        }
      }
    }
    const auto leftmost = std::min_element(original_monitors.begin(), original_monitors.end(),
        [](const auto& a, const auto& b) { return a.rcMonitor.left < b.rcMonitor.left; });
    const RECT& work = leftmost->rcWork;
    if (work.right - work.left < 240 || work.bottom - work.top < 240) return false;
    const LONG y = work.top + (work.bottom - work.top - 240) / 2;
    *bounds = {leftmost->rcMonitor.left - 120, y,
               leftmost->rcMonitor.left + 240, y + 240};
    geometry_kind = "partial_offscreen";
    return true;
  }

  bool VisibleOnLocalWork(HWND window) const {
    MONITORINFOEXW monitor = {};
    RECT bounds = {}, intersection = {};
    return window && IsWindowVisible(window) && !IsIconic(window) &&
        IsLocalMonitor(MonitorFromWindow(window, MONITOR_DEFAULTTONULL), &monitor) &&
        GetWindowRect(window, &bounds) &&
        IntersectRect(&intersection, &bounds, &monitor.rcWork);
  }

  bool MaximizedOnLocalWork(HWND window) const {
    MONITORINFOEXW monitor = {};
    RECT actual = {};
    if (!window || !IsWindowVisible(window) || !IsZoomed(window) ||
        !IsLocalMonitor(MonitorFromWindow(window, MONITOR_DEFAULTTONULL), &monitor) ||
        !GetWindowRect(window, &actual)) return false;
    RECT expected = monitor.rcWork;
    if (GetWindowLongPtrW(window, GWL_STYLE) & WS_THICKFRAME) {
      const UINT dpi = GetDpiForWindow(window);
      if (!dpi) return false;
      const int padded = GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
      InflateRect(&expected, GetSystemMetricsForDpi(SM_CXSIZEFRAME, dpi) + padded,
                  GetSystemMetricsForDpi(SM_CYSIZEFRAME, dpi) + padded);
    }
    constexpr LONG tolerance = 12;
    return std::abs(actual.left - expected.left) <= tolerance &&
        std::abs(actual.top - expected.top) <= tolerance &&
        std::abs(actual.right - expected.right) <= tolerance &&
        std::abs(actual.bottom - expected.bottom) <= tolerance;
  }

  bool WithinRect(HWND window, const RECT& expected) const {
    RECT actual = {};
    return window && IsWindowVisible(window) && !IsIconic(window) &&
        GetWindowRect(window, &actual) && actual.left >= expected.left &&
        actual.top >= expected.top && actual.right <= expected.right &&
        actual.bottom <= expected.bottom;
  }

  bool PlacementRestored(HWND window, const WINDOWPLACEMENT& expected) const {
    constexpr LONG tolerance = 12;
    WINDOWPLACEMENT placement = {sizeof(WINDOWPLACEMENT)};
    return VisibleOnLocalWork(window) && !IsZoomed(window) &&
        GetWindowPlacement(window, &placement) &&
        std::abs(placement.rcNormalPosition.left - expected.rcNormalPosition.left) <= tolerance &&
        std::abs(placement.rcNormalPosition.top - expected.rcNormalPosition.top) <= tolerance &&
        std::abs(placement.rcNormalPosition.right - expected.rcNormalPosition.right) <= tolerance &&
        std::abs(placement.rcNormalPosition.bottom - expected.rcNormalPosition.bottom) <= tolerance;
  }

  bool Initialize(std::ostream& log) {
    for (const wchar_t* name : {L"BaoCodePrivacyFixtureMain", L"Chrome_WidgetWin_0"}) {
      WNDCLASSW window_class = {};
      window_class.lpfnWndProc = FixtureWindowProc;
      window_class.hInstance = GetModuleHandleW(nullptr);
      window_class.lpszClassName = name;
      if (!RegisterClassW(&window_class)) return false;
    }
    EnumDisplayMonitors(nullptr, nullptr, FindLocalPrimary,
                        reinterpret_cast<LPARAM>(&primary));
    if (!primary.cbSize) return false;
    if (!EnumDisplayMonitors(nullptr, nullptr, CollectLocalMonitors,
                             reinterpret_cast<LPARAM>(&original_monitors))) return false;
    const RECT& work = primary.rcWork;
    if (work.right - work.left < 480 || work.bottom - work.top < 400) return false;
    const RECT bounds = {work.left + 80, work.top + 100,
                         work.left + 440, work.top + 340};
    normal = Create(L"BaoCode privacy fixture normal", bounds);
    minimized = Create(L"BaoCode privacy fixture minimized", bounds);
    maximized = Create(L"BaoCode privacy fixture maximized", bounds);
    hidden = Create(L"BaoCode privacy fixture hidden helper", bounds, true);
    const RECT owner_bounds = {work.left + 120, work.top + 140,
                              work.left + 520, work.top + 440};
    const RECT modal_bounds = {work.left + 160, work.top + 180,
                              work.left + 480, work.top + 380};
    modal_owner = Create(L"BaoCode privacy fixture disabled modal owner", owner_bounds);
    modal = Create(L"BaoCode privacy fixture owned modal", modal_bounds, false, modal_owner);
    if (!normal || !minimized || !maximized || !hidden || !modal_owner || !modal) return false;
    ShowWindow(normal, SW_SHOWNOACTIVATE);
    ShowWindow(minimized, SW_SHOWMINNOACTIVE);
    ShowWindow(maximized, SW_SHOWMAXIMIZED);
    ShowWindow(modal_owner, SW_SHOWNOACTIVATE);
    EnableWindow(modal_owner, FALSE);
    ShowWindow(modal, SW_SHOWNOACTIVATE);
    RECT geometry_bounds = {};
    if (GeometryBounds(&geometry_bounds)) {
      geometry = Create(L"BaoCode privacy fixture original cross-screen geometry", geometry_bounds);
      if (!geometry) return false;
      ShowWindow(geometry, SW_SHOWNOACTIVATE);
    }
    PumpFixtureMessages();
    if (!GetWindowPlacement(normal, &original) ||
        !GetWindowPlacement(modal_owner, &modal_owner_original) ||
        !GetWindowPlacement(modal, &modal_original) ||
        (geometry && !GetWindowPlacement(geometry, &geometry_original))) return false;
    RECT geometry_actual = {};
    size_t geometry_monitor_count = 0;
    if (geometry) {
      if (!GetWindowRect(geometry, &geometry_actual)) return false;
      for (const auto& monitor : original_monitors) {
        RECT intersection = {};
        if (IntersectRect(&intersection, &geometry_actual, &monitor.rcMonitor))
          ++geometry_monitor_count;
      }
      if ((!strcmp(geometry_kind, "cross_physical") && geometry_monitor_count < 2) ||
          (!strcmp(geometry_kind, "partial_offscreen") &&
           geometry_actual.left >= geometry_bounds.left + 120)) return false;
    }
    log << "fixture_ready=1 fixture_pid=" << GetCurrentProcessId()
        << " fixture_primary=" << Utf8(primary.szDevice)
        << " fixture_normal_bounds=" << original.rcNormalPosition.left << ','
        << original.rcNormalPosition.top << ',' << original.rcNormalPosition.right
        << ',' << original.rcNormalPosition.bottom
        << " fixture_bounds_tolerance_px=12" << std::endl;
    log << "fixture_old_modal_owned=" << (GetWindow(modal, GW_OWNER) == modal_owner)
        << " fixture_old_modal_owner_disabled=" << !IsWindowEnabled(modal_owner)
        << " fixture_old_modal_visible=" << IsWindowVisible(modal)
        << " fixture_geometry_case=" << geometry_kind
        << " fixture_original_local_monitors=" << original_monitors.size()
        << " fixture_geometry_initial_monitor_count=" << geometry_monitor_count;
    LogFixtureRect(log, "old_modal_owner_original", modal_owner_original.rcNormalPosition);
    LogFixtureRect(log, "old_modal_original", modal_original.rcNormalPosition);
    if (geometry) LogFixtureRect(log, "geometry_original", geometry_original.rcNormalPosition);
    log << std::endl;
    return IsWindowVisible(normal) && IsIconic(minimized) &&
           IsZoomed(maximized) && !IsWindowVisible(hidden) &&
           GetWindow(modal, GW_OWNER) == modal_owner && !IsWindowEnabled(modal_owner) &&
           IsWindowVisible(modal_owner) && IsWindowVisible(modal) &&
           (!geometry || IsWindowVisible(geometry));
  }

  bool MoveAndCreate(const RECT& work, std::ostream& log) {
    const UINT display_messages_before = g_fixture_display_messages;
    const LONG width = (std::min)(360L, work.right - work.left - 48);
    const LONG height = (std::min)(240L, work.bottom - work.top - 48);
    if (width < 120 || height < 80) {
      log << "fixture_move_stage=dimensions";
      LogFixtureRect(log, "expected_monitor", work);
      log << std::endl;
      return false;
    }
    const RECT bounds = {work.left + 24, work.top + 24,
                         work.left + 24 + width, work.top + 24 + height};
    if (!SetWindowPos(normal, nullptr, bounds.left, bounds.top, width, height,
                      SWP_NOACTIVATE | SWP_NOZORDER)) {
      log << "fixture_move_stage=set_window_pos error=" << GetLastError() << std::endl;
      return false;
    }
    RECT after_setpos = {};
    const bool setpos_rect_ok = GetWindowRect(normal, &after_setpos) != FALSE;
    for (HWND window : {modal_owner, modal, geometry}) {
      if (window && !SetWindowPos(window, nullptr, bounds.left, bounds.top, width, height,
                                 SWP_NOACTIVATE | SWP_NOZORDER)) {
        log << "fixture_move_stage=move_existing_layout error=" << GetLastError() << std::endl;
        return false;
      }
    }
    added = Create(L"BaoCode privacy fixture new during privacy", bounds);
    if (!added) {
      log << "fixture_move_stage=create_window error=" << GetLastError() << std::endl;
      return false;
    }
    ShowWindow(added, SW_SHOWNOACTIVATE);
    LONG outside_right = work.right;
    LONG outside_bottom = work.bottom;
    for (const auto& monitor : original_monitors) {
      outside_right = (std::max)(outside_right, monitor.rcMonitor.right);
      outside_bottom = (std::max)(outside_bottom, monitor.rcMonitor.bottom);
    }
    const RECT new_owner_bounds = {outside_right + 64, outside_bottom + 64,
                                   outside_right + 464, outside_bottom + 364};
    const RECT new_modal_bounds = {outside_right + 96, outside_bottom + 96,
                                   outside_right + 416, outside_bottom + 296};
    new_modal_owner = Create(L"BaoCode privacy fixture new disabled modal owner", new_owner_bounds);
    new_modal = Create(L"BaoCode privacy fixture new offscreen owned modal",
                        new_modal_bounds, false, new_modal_owner);
    if (!new_modal_owner || !new_modal) {
      log << "fixture_move_stage=create_modal error=" << GetLastError() << std::endl;
      return false;
    }
    ShowWindow(new_modal_owner, SW_SHOWNOACTIVATE);
    EnableWindow(new_modal_owner, FALSE);
    ShowWindow(new_modal, SW_SHOWNOACTIVATE);
    PumpFixtureMessages();
    new_modal_started_offscreen = GetWindowRect(new_modal, &new_modal_created_bounds) &&
        !MonitorFromRect(&new_modal_created_bounds, MONITOR_DEFAULTTONULL);
    const bool existing_layout_moved = WithinRect(modal_owner, work) && WithinRect(modal, work) &&
        (!geometry || WithinRect(geometry, work));
    const bool modal_states_valid = GetWindow(modal, GW_OWNER) == modal_owner &&
        GetWindow(new_modal, GW_OWNER) == new_modal_owner &&
        !IsWindowEnabled(modal_owner) && !IsWindowEnabled(new_modal_owner) &&
        IsWindowVisible(modal) && IsWindowVisible(new_modal);
    RECT actual = {};
    MONITORINFOEXW monitor = {};
    monitor.cbSize = sizeof(monitor);
    const bool rect_ok = GetWindowRect(normal, &actual) != FALSE;
    const DWORD rect_error = rect_ok ? ERROR_SUCCESS : GetLastError();
    const HMONITOR selected = MonitorFromWindow(normal, MONITOR_DEFAULTTONULL);
    const bool monitor_ok = GetMonitorInfoW(selected, &monitor) != FALSE;
    const DWORD monitor_error = monitor_ok ? ERROR_SUCCESS : GetLastError();
    const bool same_monitor = monitor_ok && EqualRect(&monitor.rcMonitor, &work);
    const bool contained = actual.left >= work.left &&
        actual.top >= work.top && actual.right <= work.right &&
        actual.bottom <= work.bottom;
    const bool moved = rect_ok && monitor_ok && same_monitor && contained;
    log << "fixture_moved_to_privacy=" << moved
        << " fixture_new_created=" << (added != nullptr) << std::endl;
    log << "fixture_existing_layout_moved=" << existing_layout_moved
        << " fixture_modal_states_valid=" << modal_states_valid
        << " fixture_new_modal_initially_offscreen=" << new_modal_started_offscreen;
    LogFixtureRect(log, "new_modal_initial", new_modal_created_bounds);
    log << std::endl;
    log << "fixture_move_stage=verify rect_ok=" << rect_ok << " rect_error=" << rect_error
        << " setpos_rect_ok=" << setpos_rect_ok << " monitor_ok=" << monitor_ok
        << " monitor_error=" << monitor_error << " same_monitor=" << same_monitor
        << " contained=" << contained << " monitor_device=" << Utf8(monitor.szDevice)
        << " normal_visible=" << IsWindowVisible(normal)
        << " normal_iconic=" << IsIconic(normal) << " normal_zoomed=" << IsZoomed(normal)
        << " normal_dpi=" << GetDpiForWindow(normal)
        << " display_messages_before=" << display_messages_before
        << " display_messages_after=" << g_fixture_display_messages
        << " last_display_size=" << LOWORD(g_fixture_last_display_size) << ','
        << HIWORD(g_fixture_last_display_size);
    LogFixtureRect(log, "expected_monitor", work);
    LogFixtureRect(log, "requested_window", bounds);
    LogFixtureRect(log, "after_setpos", after_setpos);
    LogFixtureRect(log, "actual_window", actual);
    LogFixtureRect(log, "actual_monitor", monitor.rcMonitor);
    LogFixtureRect(log, "actual_work", monitor.rcWork);
    log << std::endl;
    if (!moved && !EnumDisplayMonitors(nullptr, nullptr, LogFixtureMonitor,
                                       reinterpret_cast<LPARAM>(&log)))
      log << "fixture_monitor_enum_error=" << GetLastError() << std::endl;
    return moved && existing_layout_moved && modal_states_valid && new_modal_started_offscreen;
  }

  LONG Check() const {
    constexpr LONG kBoundsTolerance = 12;
    WINDOWPLACEMENT placement = {sizeof(WINDOWPLACEMENT)};
    MONITORINFOEXW normal_monitor = {};
    const bool local_normal = IsLocalMonitor(
        MonitorFromWindow(normal, MONITOR_DEFAULTTONULL), &normal_monitor);
    LONG result = 0;
    if (GetWindowPlacement(normal, &placement) && IsWindowVisible(normal) &&
        !IsIconic(normal) && !IsZoomed(normal) && local_normal &&
        std::abs(placement.rcNormalPosition.left - original.rcNormalPosition.left) <= kBoundsTolerance &&
        std::abs(placement.rcNormalPosition.top - original.rcNormalPosition.top) <= kBoundsTolerance &&
        std::abs(placement.rcNormalPosition.right - original.rcNormalPosition.right) <= kBoundsTolerance &&
        std::abs(placement.rcNormalPosition.bottom - original.rcNormalPosition.bottom) <= kBoundsTolerance)
      result |= 1;
    if (IsWindowVisible(minimized) && IsIconic(minimized)) result |= 2;
    if (MaximizedOnLocalWork(maximized)) result |= 4;
    if (!IsWindowVisible(hidden)) result |= 8;
    RECT added_rect = {};
    RECT intersection = {};
    MONITORINFOEXW added_monitor = {};
    if (added && IsWindowVisible(added) && !IsIconic(added) &&
        IsLocalMonitor(MonitorFromWindow(added, MONITOR_DEFAULTTONULL), &added_monitor) &&
        GetWindowRect(added, &added_rect) &&
        IntersectRect(&intersection, &added_rect, &added_monitor.rcWork)) result |= 16;
    if (GetWindow(modal, GW_OWNER) == modal_owner &&
        PlacementRestored(modal_owner, modal_owner_original) &&
        PlacementRestored(modal, modal_original)) result |= 32;
    if (new_modal_started_offscreen && GetWindow(new_modal, GW_OWNER) == new_modal_owner &&
        VisibleOnLocalWork(new_modal_owner) && VisibleOnLocalWork(new_modal)) result |= 64;
    if (IsWindow(modal_owner) && IsWindow(new_modal_owner) &&
        !IsWindowEnabled(modal_owner) && !IsWindowEnabled(new_modal_owner) &&
        IsWindowEnabled(modal) && IsWindowEnabled(new_modal)) result |= 128;
    if (geometry && PlacementRestored(geometry, geometry_original)) result |= 256;
    return result;
  }

  LONG WaitAndReport(std::ostream& log) const {
    const auto since = Clock::now();
    LONG result = 0;
    int stable = 0;
    while (Clock::now() - since < std::chrono::seconds(20)) {
      PumpFixtureMessages();
      result = Check();
      stable = result == RequiredChecks() ? stable + 1 : 0;
      if (stable >= 3) break;
      MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);
    }
    log << "fixture_layout_final old_owner_disabled=" << !IsWindowEnabled(modal_owner)
        << " new_owner_disabled=" << !IsWindowEnabled(new_modal_owner);
    for (const auto& item : {std::make_pair("old_owner", modal_owner),
                             std::make_pair("old_modal", modal),
                             std::make_pair("new_owner", new_modal_owner),
                             std::make_pair("new_modal", new_modal),
                             std::make_pair("geometry", geometry)}) {
      WINDOWPLACEMENT placement = {sizeof(WINDOWPLACEMENT)};
      if (item.second && GetWindowPlacement(item.second, &placement))
        LogFixtureRect(log, item.first, placement.rcNormalPosition);
    }
    log << std::endl;
    log << "fixture_normal_restored=" << !!(result & 1) << '\n'
        << "fixture_minimized_preserved=" << !!(result & 2) << '\n'
        << "fixture_maximized_preserved=" << !!(result & 4) << '\n'
        << "fixture_hidden_preserved=" << !!(result & 8) << '\n'
        << "fixture_new_visible=" << !!(result & 16) << '\n'
        << "fixture_old_modal_restored=" << !!(result & 32) << '\n'
        << "fixture_new_modal_visible=" << !!(result & 64) << '\n'
        << "fixture_modal_owner_disabled_preserved=" << !!(result & 128) << '\n'
        << "fixture_geometry_case=" << geometry_kind << '\n'
        << "fixture_geometry_restored=" << (geometry ? ((result & 256) ? "1" : "0") : "skipped") << '\n'
        << "fixture_check_mask=" << result << " fixture_required_mask=" << RequiredChecks() << '\n'
        << "fixture_verify_elapsed_ms=" << ElapsedMs(since) << '\n'
        << "fixture_result=" << (result == RequiredChecks() && stable >= 3 ? "pass" : "fail")
        << std::endl;
    return result == RequiredChecks() && stable >= 3 ? 1 : 0;
  }
};

int WindowFixture(const Options& options, std::ostream& log) {
  const std::wstring base = L"Local\\BaoCodePrivacySmoke." + options.fixture_id;
  HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, (base + L".map").c_str());
  HANDLE request = OpenEventW(SYNCHRONIZE, FALSE, (base + L".request").c_str());
  HANDLE reply = OpenEventW(EVENT_MODIFY_STATE, FALSE, (base + L".reply").c_str());
  HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, options.fixture_parent);
  auto* shared = mapping ? static_cast<FixtureShared*>(
      MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(FixtureShared))) : nullptr;
  int exit_code = 1;
  {
    FixtureWindows windows;
    if (shared && request && reply && parent && shared->magic == kFixtureMagic &&
        shared->parent_pid == options.fixture_parent && windows.Initialize(log)) {
      shared->result = 1;
      SetEvent(reply);
      bool armed = false;
      const auto since = Clock::now();
      HANDLE waits[] = {request, parent};
      while (Clock::now() - since < std::chrono::seconds(90)) {
        const DWORD wait = MsgWaitForMultipleObjects(2, waits, FALSE, 1000, QS_ALLINPUT);
        if (wait == WAIT_OBJECT_0 + 1) {
          log << "fixture_parent_exited=1 fixture_abandon_armed=" << armed << std::endl;
          exit_code = armed && windows.WaitAndReport(log) ? 0 : 1;
          break;
        }
        if (wait == WAIT_OBJECT_0) {
          const auto command = static_cast<FixtureCommand>(shared->command);
          if (command == FixtureCommand::kQuit) { exit_code = 0; break; }
          if (command == FixtureCommand::kMove)
            shared->result = windows.MoveAndCreate(shared->virtual_work, log) ? 1 : 0;
          else if (command == FixtureCommand::kVerify)
            shared->result = windows.WaitAndReport(log);
          else if (command == FixtureCommand::kArmAbandon) {
            armed = true;
            shared->result = 1;
          } else shared->result = 0;
          SetEvent(reply);
        }
        if (wait == WAIT_FAILED) break;
        PumpFixtureMessages();
      }
    } else {
      log << "fixture_setup_error=" << GetLastError() << '\n'
          << "fixture_result=fail" << std::endl;
      if (shared && reply) { shared->result = 0; SetEvent(reply); }
    }
  }
  if (shared) UnmapViewOfFile(shared);
  for (HANDLE handle : {parent, reply, request, mapping}) if (handle) CloseHandle(handle);
  return exit_code;
}

class FixtureController {
 public:
  explicit FixtureController(std::ostream& log) : log_(log) {}
  ~FixtureController() {
    if (process_ && WaitForSingleObject(process_, 0) == WAIT_TIMEOUT) {
      if (shared_) { shared_->command = static_cast<LONG>(FixtureCommand::kQuit); SetEvent(request_); }
      WaitForSingleObject(process_, 2000);
    }
    if (shared_) UnmapViewOfFile(shared_);
    for (HANDLE handle : {process_, reply_, request_, mapping_}) if (handle) CloseHandle(handle);
  }

  bool Start(const Options& options, std::string* error) {
    GUID guid = {};
    wchar_t guid_text[40] = {};
    if (FAILED(CoCreateGuid(&guid)) || !StringFromGUID2(guid, guid_text, 40)) return Fail(error, "fixture_guid");
    std::wstring suffix = std::to_wstring(GetCurrentProcessId()) + L"." +
        std::wstring(guid_text + 1, 36);
    const std::wstring base = L"Local\\BaoCodePrivacySmoke." + suffix;
    mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        0, sizeof(FixtureShared), (base + L".map").c_str());
    request_ = CreateEventW(nullptr, FALSE, FALSE, (base + L".request").c_str());
    reply_ = CreateEventW(nullptr, FALSE, FALSE, (base + L".reply").c_str());
    shared_ = mapping_ ? static_cast<FixtureShared*>(MapViewOfFile(
        mapping_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(FixtureShared))) : nullptr;
    if (!shared_ || !request_ || !reply_) return Fail(error, "fixture_ipc");
    *shared_ = FixtureShared{};
    shared_->parent_pid = GetCurrentProcessId();
    wchar_t executable[32768] = {};
    const DWORD length = GetModuleFileNameW(nullptr, executable, 32768);
    if (!length || length >= 32768) return Fail(error, "fixture_executable");
    const std::filesystem::path report = options.output.empty() ?
        std::filesystem::temp_directory_path() / (L"BaoCodePrivacySmoke-" + suffix + L".fixture.log") :
        std::filesystem::path(std::filesystem::absolute(options.output).wstring() + L".fixture.log");
    std::wstring command = L"\"" + std::wstring(executable) + L"\" --window-fixture --fixture-id " +
        suffix + L" --fixture-parent " + std::to_wstring(GetCurrentProcessId()) +
        L" --output \"" + report.wstring() + L"\"";
    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process = {};
    if (!CreateProcessW(executable, command.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process))
      return Fail(error, "fixture_launch");
    process_ = process.hProcess;
    CloseHandle(process.hThread);
    log_ << "fixture_pid=" << process.dwProcessId << '\n'
         << "fixture_report=" << Utf8(report.wstring()) << std::endl;
    return WaitReply(5000, error);
  }

  bool Move(const bao_screen::WinDisplayInfo& display, std::string* error) {
    shared_->virtual_work = {display.x, display.y,
                            display.x + display.width, display.y + display.height};
    log_ << "fixture_move_source_device=" << Utf8(display.device_name)
         << " use_gdi=" << display.use_gdi << " adapter=" << display.adapter_index
         << " output=" << display.output_index << " scale=" << display.scale;
    LogFixtureRect(log_, "source_rect", shared_->virtual_work);
    log_ << std::endl;
    return Command(FixtureCommand::kMove, 5000, error);
  }
  bool ArmAbandon(std::string* error) { return Command(FixtureCommand::kArmAbandon, 2000, error); }
  bool Verify(std::string* error) {
    const bool passed = Command(FixtureCommand::kVerify, 22000, error);
    log_ << "fixture_result=" << (passed ? "pass" : "fail") << std::endl;
    return passed;
  }

 private:
  bool Fail(std::string* error, const char* stage) {
    *error = std::string(stage) + "_" + std::to_string(GetLastError());
    return false;
  }
  bool WaitReply(DWORD timeout, std::string* error) {
    HANDLE waits[] = {reply_, process_};
    if (WaitForMultipleObjects(2, waits, FALSE, timeout) != WAIT_OBJECT_0 ||
        shared_->result != 1) return Fail(error, "fixture_reply");
    return true;
  }
  bool Command(FixtureCommand command, DWORD timeout, std::string* error) {
    shared_->result = 0;
    shared_->command = static_cast<LONG>(command);
    if (!SetEvent(request_)) return Fail(error, "fixture_request");
    return WaitReply(timeout, error);
  }
  std::ostream& log_;
  HANDLE mapping_ = nullptr;
  HANDLE request_ = nullptr;
  HANDLE reply_ = nullptr;
  HANDLE process_ = nullptr;
  FixtureShared* shared_ = nullptr;
};

class CycleCleanup {
 public:
  explicit CycleCleanup(std::ostream& log) : log_(log) {}
  ~CycleCleanup() { Finish(); }
  bao_screen::SecureCaptureClient client;
  bool privacy_attempted = false;

  bool Finish() {
    if (finished_) return restored_;
    finished_ = true;
    const auto since = Clock::now();
    client.Stop();
    log_ << "capture_stop_returned=1 elapsed_ms=" << ElapsedMs(since) << '\n';
    if (privacy_attempted) {
      std::string error;
      restored_ = bao_screen::StopRemotePrivacy(&error);
      log_ << "privacy_stopped=" << restored_
           << " error=" << std::quoted(error) << '\n';
    }
    log_.flush();
    return restored_;
  }

 private:
  std::ostream& log_;
  bool finished_ = false;
  bool restored_ = true;
};

bool ValidFrame(bao_screen::SecureCaptureClient& client,
                const std::vector<uint8_t>& pixels, std::string* error) {
  const int32_t width = client.output_width();
  const int32_t height = client.output_height();
  if (width < 2 || height < 2 || (width & 1) || (height & 1) ||
      pixels.size() != static_cast<size_t>(width) * height * 3 / 2) {
    *error = "invalid_nv12_frame_layout";
    return false;
  }
  return true;
}

bool FirstFrame(bao_screen::SecureCaptureClient& client, std::ostream& log,
                 std::string* error) {
  const auto since = Clock::now();
  std::vector<uint8_t> pixels;
  while (Clock::now() - since < std::chrono::seconds(8)) {
    bool updated = false;
    bool changed = false;
    if (!client.AcquireFrameNV12(100, &pixels, &updated, &changed, error))
      return false;
    if (!updated) continue;
    if (!ValidFrame(client, pixels, error)) return false;
    log << "privacy_frame_received=1 first_frame_elapsed_ms=" << ElapsedMs(since)
        << " width=" << client.output_width()
        << " height=" << client.output_height() << std::endl;
    return true;
  }
  *error = "first_frame_timeout_1460";
  return false;
}

bool ObserveFrames(bao_screen::SecureCaptureClient& client, std::ostream& log,
                    std::string* error) {
  const auto since = Clock::now();
  uint64_t frames = 0;
  uint64_t desktop_changes = 0;
  std::vector<uint8_t> pixels;
  while (Clock::now() - since < std::chrono::seconds(3)) {
    bool updated = false;
    bool changed = false;
    if (!client.AcquireFrameNV12(100, &pixels, &updated, &changed, error))
      return false;
    if (!updated) continue;
    if (!ValidFrame(client, pixels, error)) return false;
    ++frames;
    if (changed) ++desktop_changes;
  }
  log << "observation_ms=" << ElapsedMs(since) << " frames=" << frames
      << " desktop_changes=" << desktop_changes << std::endl;
  if (!frames) *error = "no_frames_in_observation_window";
  return frames != 0;
}

bool CheckMouseInput(bao_screen::SecureCaptureClient& client,
                     const bao_screen::WinDisplayInfo& display,
                     std::ostream& log, std::string* error) {
  // PointerMoveRel only: two screen pixels, no buttons, keys or text.
  uint8_t move[11] = {2, 0, 0};
  const float dx = 2.0f / static_cast<float>(display.width);
  std::memcpy(move + 3, &dx, sizeof(dx));
  bao_screen::SecureInputReply reply;
  const bool sent = client.InjectInput(move, sizeof(move), false, &reply, error);
  const bool input_ok = sent && reply.error_code == ERROR_SUCCESS &&
      reply.accepted == 1 && reply.requested == 1 && reply.sent == 1;
  log << "privacy_input_mouse_ack=" << input_ok << " requested=" << reply.requested
      << " sent=" << reply.sent << " accepted=" << reply.accepted
      << " error_code=" << reply.error_code
      << " stage=" << static_cast<uint32_t>(reply.stage) << std::endl;
  std::string release_error;
  const bool released = client.ReleaseInput(&release_error);
  log << "privacy_input_release_ack=" << released
      << " error=" << std::quoted(release_error) << std::endl;
  if (!input_ok && error->empty()) *error = "mouse_native_ack_failed";
  if (input_ok && !released) *error = release_error;
  return input_ok && released;
}

int Inspect(std::ostream& log) {
  std::wstring status;
  std::string error;
  const bool inspected = bao_screen::InspectRemotePrivacy(&status, &error);
  std::string ascii;
  bool valid_ascii = inspected;
  for (wchar_t ch : status) {
    if (ch < L' ' || ch > L'~') {
      valid_ascii = false;
      break;
    }
    ascii.push_back(static_cast<char>(ch));
  }
  if (!valid_ascii) ascii.clear();
  const bool snapshot_clear = valid_ascii &&
      (";" + ascii + ";").find(";snapshot=0;") != std::string::npos;
  if (inspected && !valid_ascii) error = "privacy_inspect_non_ascii_reply";
  if (valid_ascii && !snapshot_clear) error = "privacy_snapshot_not_clear";
  log << "privacy_inspect=" << ascii << std::endl;
  log << "result=" << (snapshot_clear ? "pass" : "fail")
      << " error=" << std::quoted(error) << std::endl;
  return snapshot_clear ? 0 : 1;
}

int DenyOnly(std::ostream& log) {
  CycleCleanup cleanup(log);
  cleanup.privacy_attempted = true;
  std::wstring device;
  std::string error;
  const bool started = bao_screen::StartRemotePrivacy(&device, &error);
  const bool denied = !started && IsAuthorizationDenial(error);
  if (denied) cleanup.privacy_attempted = false;
  log << "mode=deny-only start_ok=" << started
      << " expected_authorization_denial=" << denied
      << " error=" << std::quoted(error) << std::endl;
  log << "deny_only_result=" << (denied ? "expected_denial" :
      (started ? "unexpected_start_success" : "failed_without_denial"))
      << std::endl;
  const bool cleaned = cleanup.Finish();
  log << "result=" << (denied && cleaned ? "pass" : "fail") << std::endl;
  return denied && cleaned ? 0 : 1;
}

int Cycle(const Options& options, std::ostream& log) {
  Targets original;
  const DWORD original_error = ActiveTargets(&original);
  const bool original_available = original_error == ERROR_SUCCESS;
  if (original_error == ERROR_ACCESS_DENIED) {
    log << "topology_before_locked_unavailable=5"
           " system_native_snapshot_validation_required=1" << std::endl;
  } else if (original_error) {
    log << "topology_before_error=" << original_error << std::endl;
    return 1;
  } else {
    LogTargets(log, "topology_before", original);
  }
  std::string error;
  FixtureController fixture(log);
  if (!fixture.Start(options, &error)) {
    log << "result=fail error=" << std::quoted(error) << std::endl;
    return 1;
  }
  CycleCleanup cleanup(log);
  bool cycle_ok = false;
  try {
    do {
      std::wstring device;
      cleanup.privacy_attempted = true;
      const bool started = bao_screen::StartRemotePrivacy(&device, &error);
      log << "privacy_started=" << started
          << " error=" << std::quoted(error) << std::endl;
      if (!started) break;
      bao_screen::WinDisplayInfo display;
      bool found = false;
      for (const auto& candidate : bao_screen::EnumerateDisplays(nullptr)) {
        if (_wcsicmp(candidate.device_name.c_str(), device.c_str()) == 0) {
          display = candidate;
          found = true;
          break;
        }
      }
      log << "privacy_device=";
      for (const wchar_t ch : device) log << static_cast<char>(ch);
      log << " enumerated=" << found << std::endl;
      if (!found || display.width < 1 || display.height < 1) {
        error = "privacy_device_not_enumerated";
        break;
      }
      log << "privacy_desktop_width=" << display.width
          << " privacy_desktop_height=" << display.height
          << " expected_width=" << options.expected_width
          << " expected_height=" << options.expected_height << std::endl;
      if (options.expected_width &&
          (static_cast<UINT32>(display.width) != options.expected_width ||
           static_cast<UINT32>(display.height) != options.expected_height)) {
        error = "privacy_desktop_size_mismatch";
        break;
      }
      if (!cleanup.client.Start(display, 1280, 720, &error)) break;
      log << "secure_capture_start_ack=1" << std::endl;
      if (!FirstFrame(cleanup.client, log, &error)) break;
      if (!fixture.Move(display, &error)) break;
      if (options.mode == Mode::kAbandon) {
        if (!fixture.ArmAbandon(&error)) break;
        log << "privacy_abandon=1 host_pid=" << GetCurrentProcessId()
            << " expected_recovery=guard_host_exit" << std::endl;
        ExitProcess(0);  // Deliberately bypasses destructors to exercise recovery.
      }
      if (!ObserveFrames(cleanup.client, log, &error)) break;
      if (!CheckMouseInput(cleanup.client, display, log, &error)) break;
      cycle_ok = true;
    } while (false);
  } catch (const std::exception& exception) {
    error = exception.what();
  }
  const bool restored = cleanup.Finish();
  const bool windows_restored = cycle_ok && restored && fixture.Verify(&error);
  Targets after;
  const DWORD after_error = ActiveTargets(&after);
  bool topology_ok = false;
  if (after_error == ERROR_SUCCESS) {
    LogTargets(log, "topology_after", after);
    if (original_available) {
      topology_ok = after == original;
      log << "topology_targets_restored=" << topology_ok << std::endl;
    } else {
      topology_ok = restored;
      log << "topology_before_locked_unavailable=5 native_restore_ack="
          << restored << " system_inspect_receipt_required=1" << std::endl;
    }
  } else if (after_error == ERROR_ACCESS_DENIED && restored) {
    // Stop locks Windows first. The SYSTEM module already verifies restoration;
    // a post-lock interactive read may need the separate SYSTEM Inspect receipt.
    topology_ok = true;
    log << "topology_after_locked_unavailable=5 native_restore_ack=1"
           " system_inspect_receipt_required=1" << std::endl;
  } else {
    log << "topology_after_error=" << after_error << std::endl;
  }
  const bool passed = cycle_ok && restored && topology_ok && windows_restored;
  log << "result=" << (passed ? "pass" : "fail")
      << " error=" << std::quoted(error) << std::endl;
  return passed ? 0 : 1;
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
  SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  Options options;
  if (!ParseOptions(argc, argv, &options)) {
    std::cerr << "Usage: remote_privacy_smoke.exe"
                 " [--cycle | --deny-only | --abandon | --inspect]"
                 " [--expect-desktop <width> <height>]"
                 " [--output <log-file>]\n";
    return 2;
  }
  std::ofstream file;
  if (!options.output.empty()) {
    file.open(options.output);
    if (!file.good()) {
      std::cerr << "output_open_failed\n";
      return 3;
    }
  }
  std::ostream& log = options.output.empty() ? std::cout : file;
  log << "mode=" << (options.mode == Mode::kDenyOnly ? "deny-only" :
      (options.mode == Mode::kAbandon ? "abandon" :
       (options.mode == Mode::kInspect ? "inspect" :
        (options.mode == Mode::kWindowFixture ? "window-fixture" : "cycle"))))
      << " host_pid=" << GetCurrentProcessId()
      << " raw_frames_logged=0 credentials_accessed=0" << std::endl;
  const int result = options.mode == Mode::kWindowFixture ? WindowFixture(options, log) :
      (options.mode == Mode::kInspect ? Inspect(log) :
       (options.mode == Mode::kDenyOnly ? DenyOnly(log) : Cycle(options, log)));
  log.flush();
  return log.good() ? result : 3;
}
