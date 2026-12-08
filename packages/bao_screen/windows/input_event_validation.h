#ifndef BAO_SCREEN_WINDOWS_INPUT_EVENT_VALIDATION_H_
#define BAO_SCREEN_WINDOWS_INPUT_EVENT_VALIDATION_H_

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace bao_screen {

inline bool IsFiniteInputPair(float x, float y) {
  return std::isfinite(x) && std::isfinite(y);
}

enum class PointerButtonPositionKind { kInvalid, kCurrentCursor, kNormalized };

inline PointerButtonPositionKind ClassifyPointerButtonPosition(float x,
                                                               float y) {
  if (!IsFiniteInputPair(x, y)) return PointerButtonPositionKind::kInvalid;
  return x >= 0.0f && y >= 0.0f
             ? PointerButtonPositionKind::kNormalized
             : PointerButtonPositionKind::kCurrentCursor;
}

struct PointerScrollInput {
  bool has_display_id = false;
  uint16_t display_id = 0;
  float dx = 0.0f;
  float dy = 0.0f;
};

inline bool DecodePointerScrollInput(const uint8_t* payload, size_t length,
                                     PointerScrollInput* result) {
  if (!payload || !result) return false;

  PointerScrollInput decoded;
  if (length == 9) {
    // Legacy [kind][dx:f32][dy:f32].
    std::memcpy(&decoded.dx, payload + 1, sizeof(decoded.dx));
    std::memcpy(&decoded.dy, payload + 5, sizeof(decoded.dy));
  } else if (length >= 11) {
    // Current [kind][displayId:u16][dx:f32][dy:f32].
    decoded.has_display_id = true;
    decoded.display_id = static_cast<uint16_t>(payload[1]) |
                         (static_cast<uint16_t>(payload[2]) << 8);
    std::memcpy(&decoded.dx, payload + 3, sizeof(decoded.dx));
    std::memcpy(&decoded.dy, payload + 7, sizeof(decoded.dy));
  } else {
    return false;
  }

  if (!IsFiniteInputPair(decoded.dx, decoded.dy)) return false;
  *result = decoded;
  return true;
}

}  // namespace bao_screen

#endif  // BAO_SCREEN_WINDOWS_INPUT_EVENT_VALIDATION_H_
