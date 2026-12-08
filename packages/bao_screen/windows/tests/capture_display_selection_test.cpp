// Pure selection checks: no capture, input, services, or display changes.
#include "../capture_display_selection.h"
#include "../input_event_validation.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>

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

void WriteFloat(uint8_t* destination, float value) {
  std::memcpy(destination, &value, sizeof(value));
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
  Check(SelectInputDisplay(displays, 2) == &displays[1],
        "input uses an explicit display id when it is present");
  Check(!SelectInputDisplay(displays, 99),
        "input rejects a stale explicit display id instead of retargeting it");
  Check(SelectInputDisplay(displays, 0) == &displays[1],
        "legacy input id zero uses the active output");
  Check(!SelectInputDisplay(displays, 99, true),
        "secure alias is limited to a single endpoint display");
  std::vector<WinDisplayInfo> secure_displays = {
      Display(0, L"\\\\.\\DISPLAY9", true)};
  Check(SelectInputDisplay(secure_displays, 99, true) == &secure_displays[0],
        "secure single-display endpoint maps remote IDs to its authorized output");
  Check(!SelectInputDisplay(secure_displays, 99),
        "ordinary single-display endpoint still rejects unknown explicit IDs");
  displays[0].primary = true;
  for (auto& display : displays) display.active = false;
  Check(SelectInputDisplay(displays, 0) == &displays[0],
        "legacy input id zero falls back to the primary output");
  displays[0].primary = false;
  Check(SelectInputDisplay(displays, 0) == &displays[0],
        "legacy input id zero falls back to the first output");
  displays[1].active = true;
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

  const float nan = std::numeric_limits<float>::quiet_NaN();
  const float infinity = std::numeric_limits<float>::infinity();
  Check(IsFiniteInputPair(0.2f, -0.4f) && !IsFiniteInputPair(nan, 0.0f) &&
            !IsFiniteInputPair(0.0f, infinity),
        "pointer input rejects non-finite coordinates and deltas");
  Check(ClassifyPointerButtonPosition(-1.0f, -1.0f) ==
            PointerButtonPositionKind::kCurrentCursor &&
            ClassifyPointerButtonPosition(0.5f, 0.7f) ==
                PointerButtonPositionKind::kNormalized &&
            ClassifyPointerButtonPosition(nan, -1.0f) ==
                PointerButtonPositionKind::kInvalid,
        "button keeps negative current-cursor sentinel and rejects NaN");

  uint8_t modern_scroll[11] = {4, 2, 0};
  WriteFloat(modern_scroll + 3, -12.5f);
  WriteFloat(modern_scroll + 7, 48.25f);
  PointerScrollInput scroll;
  Check(DecodePointerScrollInput(modern_scroll, sizeof(modern_scroll), &scroll) &&
            scroll.has_display_id && scroll.display_id == 2 &&
            scroll.dx == -12.5f && scroll.dy == 48.25f,
        "modern scroll parses and preserves its display ID");
  Check(SelectInputDisplay(displays, scroll.display_id) == &displays[1] &&
            !SelectInputDisplay(displays, 99),
        "modern scroll display selection rejects stale IDs");
  Check(SelectInputDisplay(secure_displays, scroll.display_id, true) ==
            &secure_displays[0],
        "secure scroll maps the remote ID to its single endpoint display");

  uint8_t legacy_scroll[9] = {4};
  WriteFloat(legacy_scroll + 1, 1.0f);
  WriteFloat(legacy_scroll + 5, -2.0f);
  Check(DecodePointerScrollInput(legacy_scroll, sizeof(legacy_scroll), &scroll) &&
            !scroll.has_display_id && scroll.dx == 1.0f && scroll.dy == -2.0f,
        "nine-byte legacy scroll remains supported without a display ID");
  uint8_t malformed_scroll[10] = {4};
  Check(!DecodePointerScrollInput(malformed_scroll, sizeof(malformed_scroll),
                                  &scroll),
        "partial scroll header is rejected");
  WriteFloat(modern_scroll + 3, nan);
  Check(!DecodePointerScrollInput(modern_scroll, sizeof(modern_scroll), &scroll),
        "modern scroll rejects NaN deltas");
  std::cout << "PASS: " << checks << " capture display selection checks\n";
  return 0;
}
