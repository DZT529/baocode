// Standalone test. Includes private helpers to restrict mutations to owned
// fixtures on a private desktop. Never switches desktops, moves user windows,
// changes display topology, locks Windows or invokes production restore.
#include "../privacy_windows.cpp"

#include <cstdlib>
#include <cstring>
#include <iostream>

namespace {
void Check(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << " (Win32 " << GetLastError() << ")\n";
    std::exit(1);
  }
}

bool EqualRectValue(const RECT& left, const RECT& right) {
  return EqualRect(&left, &right) != FALSE;
}

void TestGeometryAndPersistence() {
  using namespace bao_screen;
  MONITORINFO primary = {};
  primary.cbSize = sizeof(primary);
  primary.dwFlags = MONITORINFOF_PRIMARY;
  primary.rcMonitor = {0, 0, 1920, 1080};
  primary.rcWork = {40, 25, 1920, 1040};
  MONITORINFO secondary = {};
  secondary.cbSize = sizeof(secondary);
  secondary.rcMonitor = {-1600, 120, 0, 1020};
  secondary.rcWork = {-1600, 160, 0, 1020};
  const std::vector<MONITORINFO> monitors = {primary, secondary};
  const RECT workspace = {-1400, 200, -700, 700};
  const RECT screen = WorkspaceToScreen(workspace, secondary);
  Check(screen.top == 240 && screen.left == -1400, "secondary taskbar offset");
  Check(EqualRectValue(ScreenToWorkspace(screen, secondary), workspace),
        "workspace screen round trip");
  const RECT virtual_rect = {2800, 200, 3600, 900};
  const RECT clamped = ClampToWorkarea(virtual_rect, primary);
  Check(clamped.left == 1120 && clamped.right == 1920 && clamped.top == 200,
        "removed virtual display normal rectangle clamped");
  Check(&BestMonitor(screen, monitors) == &monitors[1], "retain secondary monitor");
  Check(!IntersectsWorkarea(virtual_rect, monitors), "fully offscreen recognized");
  Check(IntersectsWorkarea({1900, 200, 2100, 500}, monitors),
        "partly visible new windows retained");
  const RECT oversized = ClampToWorkarea({-500, -500, 4500, 3500}, primary);
  Check(EqualRectValue(oversized, primary.rcWork), "oversized window bounded");
  const RECT spanning = {-300, 300, 500, 700};
  Check(EqualRectValue(RestoredNormalRect(spanning, monitors), spanning),
        "saved window spanning surviving monitors preserves geometry");
  const RECT edge = {1900, 200, 2600, 800};
  Check(EqualRectValue(RestoredNormalRect(edge, monitors), edge),
        "saved edge window preserves geometry");
  Check(EqualRectValue(RestoredNormalRect(virtual_rect, monitors), clamped),
        "saved fully offscreen window rescued");
  MONITORINFO dialog_monitor = primary;
  dialog_monitor.rcWork = {0, 0, 1920, 1080};
  const std::vector<MONITORINFO> dialog_monitors = {dialog_monitor};
  const RECT one_pixel_dialog = {-319, -199, 1, 1};
  Check(IntersectsWorkarea(one_pixel_dialog, dialog_monitors) &&
      !UsableDialogRect(one_pixel_dialog, dialog_monitors),
      "one-pixel dialog intersection is not usable");
  Check(UsableDialogRect(ClampToWorkarea(one_pixel_dialog, dialog_monitor), dialog_monitors),
        "clamped dialog title area is usable");

  WindowPlacementRecord record = {};
  record.window = 123;
  record.process_id = 456;
  record.process_creation_time = 789;
  record.placement.length = sizeof(WINDOWPLACEMENT);
  record.placement.showCmd = SW_SHOWNORMAL;
  record.normal_screen_rect = workspace;
  Check(ValidRecord(record), "persisted record valid");
  BYTE bytes[sizeof(record)] = {};
  std::memcpy(bytes, &record, sizeof(record));
  WindowPlacementRecord decoded = {};
  std::memcpy(&decoded, bytes, sizeof(decoded));
  Check(ValidRecord(decoded) && decoded.window == 123,
        "persisted record byte round trip");
  decoded.placement.showCmd = SW_HIDE;
  Check(!ValidRecord(decoded), "hidden persisted state rejected");
  decoded = record;
  decoded.reserved = 1;
  Check(!ValidRecord(decoded), "unknown reserved bytes rejected");
  PrivacyWindowRestoreSummary summary;
  Check(RestorePrivacyWindows({decoded}, &summary) == ERROR_INVALID_DATA,
        "bad input rejected before desktop mutation");
  Check(SnapshotPrivacyWindows(nullptr) == ERROR_INVALID_PARAMETER,
        "null snapshot rejected");
}

void TestSavedMaximizedFrames() {
  using namespace bao_screen;
  // Recorded application geometry: a borderless maximum on the primary screen
  // and a standard maximum on the portrait screen must retain their own frame.
  MONITORINFO primary = {};
  primary.cbSize = sizeof(primary);
  primary.dwFlags = MONITORINFOF_PRIMARY;
  primary.rcMonitor = {0, 0, 2560, 1440};
  primary.rcWork = {0, 0, 2560, 1380};
  MONITORINFO secondary = {};
  secondary.cbSize = sizeof(secondary);
  secondary.rcMonitor = {-1080, 208, 0, 2128};
  secondary.rcWork = {-1080, 208, 0, 2068};
  const RECT primary_system = {-9, -9, 2569, 1389};
  const RECT secondary_system = {-1089, 199, 9, 2077};
  WindowPlacementRecord saved = {};
  saved.placement.showCmd = SW_SHOWMAXIMIZED;
  saved.normal_screen_rect = {6, 5, 804, 543};
  saved.screen_rect = primary.rcWork;
  Check(SavedMaximizedFrame(saved, primary, primary_system),
        "saved borderless application maximum accepted");
  saved.screen_rect = secondary_system;
  Check(SavedMaximizedFrame(saved, secondary, secondary_system),
        "saved system-bordered portrait maximum accepted");
  saved.screen_rect = {-1085, 203, 5, 2073};
  Check(SavedMaximizedFrame(saved, secondary, secondary_system),
        "saved application-specific invisible border accepted");
  for (const RECT& stale : {
      RECT{0, 0, 1280, 690}, RECT{1, 0, 2560, 1380},
      RECT{0, 0, 2560, 1379}, RECT{-10, -9, 2569, 1389},
      RECT{2800, 200, 3600, 900}, RECT{2560, 1380, 0, 0},
      RECT{0, 0, 0, 0}, RECT{-1000001, -1000001, 1000001, 1000001}}) {
    saved.screen_rect = stale;
    Check(!SavedMaximizedFrame(saved, primary, primary_system),
          "stale, offscreen or malformed maximum rejected");
  }
  saved.screen_rect = primary.rcWork;
  MONITORINFO changed = primary;
  changed.rcWork.bottom = 1340;
  Check(!SavedMaximizedFrame(saved, changed, { -9, -9, 2569, 1349 }),
        "changed taskbar workarea rejects old maximum");
  saved.placement.showCmd = SW_SHOWNORMAL;
  Check(!SavedMaximizedFrame(saved, primary, primary_system),
        "normal window never treated as saved maximum");

  saved.placement.showCmd = SW_SHOWMAXIMIZED;
  saved.screen_rect = secondary.rcWork;
  const std::vector<MONITORINFO> monitors = {primary, secondary};
  // The saved normal/reopen rectangle can legitimately be on another screen.
  // A borderless frame needs no HWND-specific system metrics in this pure test.
  Check(&PlacementMonitor(saved, saved.normal_screen_rect, monitors) == &monitors[1],
        "saved maximized screen takes precedence over normal reopen screen");
  saved.screen_rect = {2800, 200, 3600, 900};
  Check(&PlacementMonitor(saved, saved.normal_screen_rect, monitors) == &monitors[0],
        "removed maximum screen falls back to normal reopen screen");
}

LRESULT CALLBACK FixtureProc(HWND window, UINT message, WPARAM first, LPARAM second) {
  return DefWindowProcW(window, message, first, second);
}

void TestOwnedWindows() {
  using namespace bao_screen;
  DWORD session = 0;
  Check(ProcessIdToSessionId(GetCurrentProcessId(), &session) != FALSE,
        "fixture session");
  MonitorList list;
  Check(EnumDisplayMonitors(nullptr, nullptr, CollectMonitor,
      reinterpret_cast<LPARAM>(&list)) && !list.monitors.empty(), "current workareas");
  const MONITORINFO& monitor = PrimaryMonitor(list.monitors);
  const RECT& work = monitor.rcWork;
  const int x = work.left + 100;
  const int y = work.top + 100;
  WNDCLASSW fixture_class = {};
  fixture_class.lpfnWndProc = FixtureProc;
  fixture_class.hInstance = GetModuleHandleW(nullptr);
  fixture_class.lpszClassName = L"BaoPrivacyPlacementFixture";
  Check(RegisterClassW(&fixture_class) != 0, "fixture class registered");
  auto create = [&](DWORD extended, HWND owner) {
    HWND window = CreateWindowExW(extended, fixture_class.lpszClassName, L"Fixture",
        WS_OVERLAPPEDWINDOW, x, y, 400, 300, owner, nullptr,
        fixture_class.hInstance, nullptr);
    Check(window != nullptr, "fixture created");
    return window;
  };
  HWND normal = create(0, nullptr);
  HWND minimized = create(0, nullptr);
  HWND maximized = create(0, nullptr);
  HWND hidden = create(0, nullptr);
  HWND tool = create(WS_EX_TOOLWINDOW, nullptr);
  HWND owned = create(0, normal);
  HWND hidden_owned = create(0, normal);
  HWND tool_owned = create(WS_EX_TOOLWINDOW, normal);
  HWND noactivate_owned = create(WS_EX_NOACTIVATE, normal);
  HWND hidden_owner_dialog = create(0, hidden);
  HWND nested = create(0, owned);
  HWND new_dialog = create(0, normal);
  HWND edge_dialog = create(0, normal);
  HWND edge = create(0, nullptr);
  HWND identity = create(0, nullptr);
  HWND closed = create(0, nullptr);
  HWND fresh = create(0, nullptr);
  HWND partial = create(0, nullptr);
  const std::vector<HWND> fixtures = {
      normal, minimized, maximized, hidden, tool, owned, hidden_owned, tool_owned,
      noactivate_owned, hidden_owner_dialog, nested, new_dialog, edge_dialog, edge,
      identity, closed, fresh, partial};
  for (HWND window : fixtures)
    if (window != hidden && window != hidden_owned)
      ShowWindow(window, SW_SHOWNOACTIVATE);
  for (bool restore_to_maximized : {false, true}) {
    HWND window = create(0, nullptr);
    ShowWindow(window, restore_to_maximized ? SW_SHOWMAXIMIZED : SW_SHOWNOACTIVATE);
    ShowWindow(window, SW_SHOWMINNOACTIVE);
    WindowPlacementRecord saved_minimized = {};
    Check(ReadWindowRecord(window, session, &saved_minimized),
          "minimized restore target snapshotted");
    Check(((saved_minimized.placement.flags & WPF_RESTORETOMAXIMIZED) != 0) ==
        restore_to_maximized, "saved minimized reopen state");

    // Change both the normal rectangle and the minimized window's reopen state,
    // as can happen when the user operates it on the temporary virtual output.
    ShowWindow(window, SW_RESTORE);
    ShowWindow(window, SW_RESTORE);
    Check(SetWindowPos(window, nullptr, x + 200, y + 100, 500, 350,
        SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER),
        "minimized fixture normal rectangle displaced");
    if (!restore_to_maximized) ShowWindow(window, SW_SHOWMAXIMIZED);
    ShowWindow(window, SW_SHOWMINNOACTIVE);
    WINDOWPLACEMENT current = {};
    current.length = sizeof(current);
    Check(GetWindowPlacement(window, &current) &&
        ((current.flags & WPF_RESTORETOMAXIMIZED) != 0) != restore_to_maximized,
        "minimized fixture reopen state changed");

    PrivacyWindowRestoreSummary minimized_summary;
    Check(RestoreWindowList({saved_minimized}, {window}, session, list.monitors,
        &minimized_summary) == ERROR_SUCCESS && minimized_summary.restored == 1 &&
        !minimized_summary.failed && IsIconic(window),
        "minimized fixture restored without opening it");
    Check(GetWindowPlacement(window, &current) &&
        ((current.flags & WPF_RESTORETOMAXIMIZED) != 0) == restore_to_maximized,
        "minimized fixture original reopen state restored");
    const auto& target_monitor = BestMonitor(saved_minimized.normal_screen_rect,
                                            list.monitors);
    Check(EqualRectValue(WorkspaceToScreen(current.rcNormalPosition, target_monitor),
                         saved_minimized.normal_screen_rect),
          "minimized fixture original normal rectangle restored");
    ShowWindow(window, SW_RESTORE);
    Check((IsZoomed(window) != FALSE) == restore_to_maximized &&
        GetWindowPlacement(window, &current) &&
        EqualRectValue(WorkspaceToScreen(current.rcNormalPosition, target_monitor),
                       saved_minimized.normal_screen_rect),
        "reopening minimized fixture retains original state and normal rectangle");
    Check(DestroyWindow(window), "minimized reopen fixture destroyed");
  }
  // These are on the test-only desktop, which is never made the input desktop.
  ShowWindow(minimized, SW_SHOWMINNOACTIVE);
  ShowWindow(maximized, SW_SHOWMAXIMIZED);
  Check(!OrdinaryVisibleWindow(hidden), "hidden fixture excluded");
  Check(!OrdinaryVisibleWindow(tool), "tool fixture excluded");
  Check(!OrdinaryVisibleWindow(owned), "owned popup fixture excluded");
  DWORD pid = 0;
  uint64_t creation = 0;
  Check(EligibleWindow(owned, session, &pid, &creation), "visible owned dialog eligible");
  Check(!EligibleWindow(owned, session + 1, &pid, &creation),
        "owned dialog outside session excluded");
  Check(!EligibleWindow(hidden_owned, session, &pid, &creation), "hidden dialog excluded");
  Check(!EligibleWindow(tool_owned, session, &pid, &creation), "owned tool excluded");
  Check(!EligibleWindow(noactivate_owned, session, &pid, &creation),
        "owned noactivate helper excluded");
  Check(!EligibleWindow(hidden_owner_dialog, session, &pid, &creation),
        "dialog with hidden owner excluded");
  Check(SetWindowPos(edge, nullptr, work.right - 40, y, 700, 300,
      SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER), "saved edge fixture positioned");

  std::vector<WindowPlacementRecord> saved;
  for (HWND window : {normal, minimized, maximized, identity, closed}) {
    WindowPlacementRecord record = {};
    Check(ReadWindowRecord(window, session, &record), "ordinary fixture snapshotted");
    saved.push_back(record);
  }
  // Reverse owner order in the snapshot; restore must still place roots first.
  for (HWND window : {nested, owned, edge}) {
    WindowPlacementRecord record = {};
    Check(ReadWindowRecord(window, session, &record), "dialog or edge fixture saved");
    saved.push_back(record);
  }
  EnableWindow(normal, FALSE);
  EnableWindow(owned, FALSE);
  const RECT original_normal = saved[0].normal_screen_rect;
  const RECT target = RestoredNormalRect(original_normal, list.monitors);
  const RECT dialog_target = saved[6].normal_screen_rect;
  const RECT edge_target = saved[7].normal_screen_rect;
  Check(SetWindowPos(normal, nullptr, x + 200, y + 100, 500, 350,
      SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER), "normal fixture moved");
  ShowWindow(normal, SW_SHOWMAXIMIZED);
  ShowWindow(minimized, SW_SHOWNOACTIVATE);
  Check(SetWindowPos(maximized, nullptr, 90000, 90000, 800, 600,
      SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER),
      "maximized fixture relocated outside visible workareas");
  Check(IsZoomed(maximized), "relocated maximized fixture retains state");
  // Spoofing both identity fields must prevent mutation even for an existing HWND.
  ++saved[3].process_creation_time;
  saved[3].normal_screen_rect = {x + 300, y + 300, x + 700, y + 600};
  RECT identity_before = {};
  Check(GetWindowRect(identity, &identity_before), "identity fixture rectangle");
  Check(DestroyWindow(closed), "closed fixture destroyed");
  // A saved visible window subsequently hidden must stay hidden.
  WindowPlacementRecord became_hidden = saved[0];
  became_hidden.window = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hidden));
  saved.push_back(became_hidden);

  const RECT offscreen = {90000, 90000, 90400, 90300};
  Check(SetWindowPos(edge_dialog, nullptr, work.left - 399, work.top - 299, 400, 300,
      SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER), "one-pixel new dialog positioned");
  RECT edge_dialog_before = {};
  Check(GetWindowRect(edge_dialog, &edge_dialog_before) &&
      !UsableDialogRect(edge_dialog_before, list.monitors), "new dialog title unreachable");
  for (HWND window : {owned, nested, new_dialog, edge})
    Check(SetWindowPos(window, nullptr, offscreen.left, offscreen.top, 400, 300,
        SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER), "dialog or edge displaced");
  Check(SetWindowPos(fresh, nullptr, offscreen.left, offscreen.top, 400, 300,
      SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER), "new fixture offscreen");
  Check(SetWindowPos(partial, nullptr, work.right - 40, y, 400, 300,
      SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER), "partially visible fixture");
  RECT partial_before = {};
  Check(GetWindowRect(partial, &partial_before), "partially visible rectangle");
  HWND foreground = GetForegroundWindow();
  PrivacyWindowRestoreSummary summary;
  Check(RestoreWindowList(saved, fixtures, session, list.monitors, &summary) ==
      ERROR_SUCCESS, "controlled restore succeeds");
  Check(summary.restored == 6 && summary.skipped == 3 && summary.moved_new == 3 &&
      !summary.failed, "restore result counters");
  RECT actual = {};
  Check(GetWindowRect(normal, &actual) && EqualRectValue(actual, target),
        "normal fixture original rectangle restored");
  Check(IsIconic(minimized), "minimized state preserved");
  Check(IsZoomed(maximized), "maximized state preserved");
  Check(GetWindowRect(maximized, &actual) &&
      EqualRectValue(actual, saved[2].screen_rect),
      "maximized fixture restored to exact saved outer frame");
  const RECT maximum_normal = RestoredNormalRect(saved[2].normal_screen_rect, list.monitors);
  const auto& maximum_monitor = BestMonitor(maximum_normal, list.monitors);
  const RECT& maximum_work = maximum_monitor.rcWork;
  Check(SetWindowPos(maximized, nullptr, maximum_work.left, maximum_work.top,
      (maximum_work.right - maximum_work.left) / 2,
      (maximum_work.bottom - maximum_work.top) / 2,
      SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER), "stale small maximized frame");
  WINDOWPLACEMENT maximum_placement = {};
  maximum_placement.length = sizeof(maximum_placement);
  Check(GetWindowPlacement(maximized, &maximum_placement) && IsZoomed(maximized) &&
      EqualRectValue(WorkspaceToScreen(maximum_placement.rcNormalPosition, maximum_monitor),
                     maximum_normal), "stale max frame retains correct normal placement");
  Check(!PlacementMatches(maximized, saved[2], maximum_normal, maximum_monitor),
        "intersecting stale maximized frame rejected");
  Check(PlaceWindow(maximized, session, saved[2], maximum_monitor, maximum_normal) ==
      ERROR_SUCCESS && PlacementMatches(maximized, saved[2], maximum_normal, maximum_monitor),
      "maximized frame restored to exact workarea plus DPI borders");
  Check(!IsWindowVisible(hidden), "hidden fixture remains hidden");
  Check(!IsWindowVisible(hidden_owned), "hidden owned helper remains hidden");
  Check(GetWindowRect(owned, &actual) && EqualRectValue(actual, dialog_target),
        "offscreen modal dialog restored to saved position");
  Check(!IsWindowEnabled(normal), "modal owner remains disabled");
  Check(GetWindowRect(new_dialog, &actual) && IntersectsWorkarea(actual, list.monitors),
        "new offscreen owned dialog rescued");
  Check(GetWindowRect(edge_dialog, &actual) && UsableDialogRect(actual, list.monitors) &&
      !EqualRectValue(actual, edge_dialog_before), "one-pixel new owned dialog rescued");
  Check(GetWindowRect(edge, &actual) && EqualRectValue(actual, edge_target),
        "saved partially visible wide window not squeezed");
  Check(GetWindowRect(identity, &actual) && EqualRectValue(actual, identity_before),
        "process identity mismatch not moved");
  Check(GetWindowRect(fresh, &actual) && IntersectsWorkarea(actual, list.monitors),
        "new offscreen fixture returned to primary");
  Check(GetWindowRect(partial, &actual) && EqualRectValue(actual, partial_before),
        "partly visible new fixture not moved");
  Check(GetForegroundWindow() == foreground, "restore did not change input foreground");
  for (HWND window : fixtures) if (IsWindow(window)) DestroyWindow(window);
  Check(UnregisterClassW(fixture_class.lpszClassName, fixture_class.hInstance),
        "fixture class removed");
}

constexpr UINT kArmDeferredMove = WM_APP + 1;
struct AsyncState {
  bool armed = false;
  bool deferred = false;
};

LRESULT CALLBACK AsyncProc(HWND window, UINT message, WPARAM first, LPARAM second) {
  auto* state = reinterpret_cast<AsyncState*>(GetWindowLongPtrW(window, GWLP_USERDATA));
  if (message == kArmDeferredMove) {
    state->armed = true;
    return 0;
  }
  if (message == WM_WINDOWPOSCHANGED && state && state->armed) {
    state->armed = false;
    Check(SetTimer(window, 1, 80, nullptr) != 0, "deferred display adjustment timer");
  }
  if (message == WM_TIMER && first == 1) {
    KillTimer(window, 1);
    state->deferred = true;
    Check(SetWindowPos(window, nullptr, 90000, 90000, 400, 300,
        SWP_NOACTIVATE | SWP_NOZORDER), "deferred application reposition");
    return 0;
  }
  if (message == WM_CLOSE) { DestroyWindow(window); return 0; }
  if (message == WM_DESTROY) { PostQuitMessage(0); return 0; }
  return DefWindowProcW(window, message, first, second);
}

void TestAsyncPlacement(HDESK desktop) {
  using namespace bao_screen;
  DWORD session = 0;
  Check(ProcessIdToSessionId(GetCurrentProcessId(), &session), "async session");
  MonitorList monitors;
  Check(EnumDisplayMonitors(nullptr, nullptr, CollectMonitor,
      reinterpret_cast<LPARAM>(&monitors)), "async workareas");
  const RECT& work = PrimaryMonitor(monitors.monitors).rcWork;
  const RECT target = {work.left + 100, work.top + 100, work.left + 500, work.top + 400};
  WNDCLASSW cls = {};
  cls.lpfnWndProc = AsyncProc;
  cls.hInstance = GetModuleHandleW(nullptr);
  cls.lpszClassName = L"BaoPrivacyAsyncFixture";
  Check(RegisterClassW(&cls) != 0, "async fixture registered");
  for (bool blocked : {false, true}) {
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    Check(ready && release, "async events created");
    std::vector<HWND> windows;
    AsyncState state;
    std::thread ui([&] {
      Check(SetThreadDesktop(desktop), "async UI private desktop");
      Check(SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)
          != nullptr, "async UI DPI");
      for (unsigned index = 0; index < (blocked ? 3u : 1u); ++index) {
        HWND window = CreateWindowExW(0, cls.lpszClassName, L"Async fixture",
            WS_OVERLAPPEDWINDOW, 90000, 90000, 400, 300, nullptr, nullptr,
            cls.hInstance, nullptr);
        Check(window != nullptr, "async fixture created");
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&state));
        ShowWindow(window, SW_SHOWNOACTIVATE);
        windows.push_back(window);
      }
      SetEvent(ready);
      if (blocked) WaitForSingleObject(release, INFINITE);
      MSG message = {};
      while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
      }
      for (HWND window : windows) if (IsWindow(window)) DestroyWindow(window);
    });
    Check(WaitForSingleObject(ready, 5000) == WAIT_OBJECT_0, "async fixture ready");
    std::vector<WindowPlacementRecord> records;
    for (HWND window : windows) {
      WindowPlacementRecord saved = {};
      Check(ReadWindowRecord(window, session, &saved), "async fixture snapshotted");
      saved.normal_screen_rect = target;
      records.push_back(saved);
    }
    HWND healthy = nullptr;
    auto restore_windows = windows;
    if (blocked) {
      healthy = CreateWindowExW(0, cls.lpszClassName, L"Responsive fixture",
          WS_OVERLAPPEDWINDOW, 90000, 90000, 400, 300, nullptr, nullptr,
          cls.hInstance, nullptr);
      Check(healthy != nullptr, "responsive fixture beside hung windows created");
      ShowWindow(healthy, SW_SHOWNOACTIVATE);
      WindowPlacementRecord saved = {};
      Check(ReadWindowRecord(healthy, session, &saved), "responsive fixture saved");
      saved.normal_screen_rect = target;
      records.push_back(saved);
      restore_windows.push_back(healthy);
    }
    if (!blocked) SendMessageW(windows.front(), kArmDeferredMove, 0, 0);
    PrivacyWindowRestoreSummary summary;
    const ULONGLONG start = GetTickCount64();
    const DWORD result = RestoreWindowList(records, restore_windows, session, monitors.monitors,
                                           &summary);
    const ULONGLONG elapsed = GetTickCount64() - start;
    Check(elapsed < 1800, "all async windows share bounded settle time");
    if (blocked) {
      Check(result == ERROR_TIMEOUT && summary.failed == 3 && summary.restored == 1,
            "hung windows time out while responsive window succeeds");
      Check(DestroyWindow(healthy), "responsive fixture destroyed");
    } else {
      RECT actual = {};
      Check(result == ERROR_SUCCESS && summary.restored == 1 &&
          GetWindowRect(windows.front(), &actual) && EqualRectValue(actual, target),
          "late application movement reconciled before successful restore");
    }
    SetEvent(release);
    PostMessageW(windows.front(), WM_CLOSE, 0, 0);
    ui.join();
    if (!blocked) Check(state.deferred, "cross-thread deferred move exercised");
    CloseHandle(ready);
    CloseHandle(release);
  }
  Check(UnregisterClassW(cls.lpszClassName, cls.hInstance), "async fixture removed");
}
}  // namespace

int main() {
  TestGeometryAndPersistence();
  TestSavedMaximizedFrames();
  wchar_t desktop_name[80] = {};
  swprintf_s(desktop_name, L"BaoPrivacyPlacementTest_%lu", GetCurrentProcessId());
  HDESK desktop = CreateDesktopW(desktop_name, nullptr, nullptr, 0,
      DESKTOP_CREATEWINDOW | DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS, nullptr);
  Check(desktop != nullptr, "private test desktop created");
  std::thread test([&] {
    Check(SetThreadDesktop(desktop), "test thread bound to private desktop");
    Check(SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)
        != nullptr, "fixture per-monitor-v2 DPI");
    TestOwnedWindows();
    TestAsyncPlacement(desktop);
  });
  test.join();
  Check(CloseDesktop(desktop), "test desktop closed after thread exit");
  std::cout << "PASS: persistence/geometry; normal/minimized/maximized; owned/nested/new-modal; "
      "hidden/tool/noactivate/session/identity exclusions; preserved edge layout; "
      "saved application maximum/screen geometry; cross-thread late move/shared timeout; "
      "no input activation\n";
  return 0;
}
