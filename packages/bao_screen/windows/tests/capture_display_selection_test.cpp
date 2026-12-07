// Pure selection checks: no capture, input, services, or display changes.
#include "../capture_display_selection.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>

namespace {
int checks = 0;

void Check(bool condition, const char* message) {
  ++checks;
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    std::exit(1);
  }
}

bao_screen::WinDisplayInfo Display(int32_t id, const wchar_t* name,
                                  bool active = false) {
  bao_screen::WinDisplayInfo display;
  display.id = id;
  display.device_name = name;
  display.active = active;
  display.width = id == 2 ? 1080 : 2560;
  display.height = id == 2 ? 1920 : 1440;
  display.x = id == 2 ? 2560 : 0;
  return display;
}
}  // namespace

int main() {
  using namespace bao_screen;
  std::vector<WinDisplayInfo> displays = {
      Display(1, L"\\\\.\\DISPLAY1"),
      Display(2, L"\\\\.\\DISPLAY2", true),
      Display(3, L"\\\\.\\DISPLAY9")};
  const std::wstring privacy_device = L"\\\\.\\display9";
  for (size_t index = 0; index < displays.size(); ++index) {
    Check(SelectCaptureDisplay(displays, displays[index].id, false, {}) ==
              &displays[index],
          "ordinary explicit selections map to their own output");
    Check(IsCaptureDisplaySelectable(displays[index], false, {}),
          "ordinary mode exposes every attached output");
  }
  Check(SelectCaptureDisplay(displays, 0, false, {}) == &displays[1],
        "default selection retains active-output behavior");
  Check(!SelectCaptureDisplay(displays, 99, false, {}),
        "stale explicit selection does not fall back to active output");
  Check(!SelectCaptureDisplay(displays, -1, false, {}),
        "invalid explicit selection does not fall back to active output");
  Check(SelectCaptureDisplay(displays, 1, true, privacy_device) == &displays[2],
        "privacy uses the authorized stable device name rather than request id");
  Check(std::count_if(displays.begin(), displays.end(), [&](const auto& display) {
          return IsCaptureDisplaySelectable(display, true, privacy_device);
        }) == 1,
        "privacy menu exposes only its actually capturable output");
  Check(!IsCaptureDisplaySelectable(displays[0], true, privacy_device) &&
            !IsCaptureDisplaySelectable(displays[1], true, privacy_device) &&
            IsCaptureDisplaySelectable(displays[2], true, privacy_device),
        "privacy menu omits both physical outputs");
  Check(!SelectCaptureDisplay(displays, 1, true, L"\\\\.\\DISPLAY99"),
        "missing privacy output fails without exposing another screen");
  Check(!SelectCaptureDisplay(displays, 1, true, {}),
        "privacy without a device name fails closed");
  Check(!IsCaptureDisplaySelectable(displays[0], true, {}),
        "privacy without a device name lists no unrelated output");
  std::reverse(displays.begin(), displays.end());
  displays.front().id = 7;
  Check(SelectCaptureDisplay(displays, 2, true, privacy_device) ==
            &displays.front(),
        "privacy identity survives enumeration reordering and changed ids");
  Check(displays.size() == 3 && displays.back().id == 1 &&
            displays[1].width == 1080 && displays[1].height == 1920 &&
            displays[1].x == 2560,
        "menu filtering retains the complete input-coordinate mapping");
  for (auto& display : displays) display.active = false;
  Check(SelectCaptureDisplay(displays, 0, false, {}) == &displays.front(),
        "default falls back to the first output when none is active");
  Check(!SelectCaptureDisplay({}, 0, false, {}) &&
            !SelectCaptureDisplay({}, 3, true, privacy_device),
        "empty output list cannot select an output");
  std::cout << "PASS: " << checks << " capture display selection checks\n";
  return 0;
}
