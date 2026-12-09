#ifndef BAO_SCREEN_WINDOWS_HOST_STATE_POLICY_H_
#define BAO_SCREEN_WINDOWS_HOST_STATE_POLICY_H_

#include <windows.h>

#include <cstdint>
#include <string>

namespace bao_screen {

namespace detail {

inline size_t SkipJsonWhitespace(const std::string& s, size_t i) {
  while (i < s.size()) {
    const char c = s[i];
    if (c != ' ' && c != '\t' && c != '\r' && c != '\n') break;
    ++i;
  }
  return i;
}

inline bool ReadJsonStringToken(const std::string& s, size_t* io_pos,
                                std::string* out_str) {
  size_t i = *io_pos;
  if (i >= s.size() || s[i] != '"') return false;
  ++i;
  std::string acc;
  while (i < s.size()) {
    const char c = s[i++];
    if (c == '"') {
      *io_pos = i;
      if (out_str) *out_str = std::move(acc);
      return true;
    }
    if (c == '\\') {
      if (i >= s.size()) return false;
      const char esc = s[i++];
      acc.push_back(esc);
    } else {
      acc.push_back(c);
    }
  }
  return false;
}

}  // namespace detail

// Parses top-level mobile.json policy flags without external dependencies.
// Fails closed unless enabled (default true if omitted), allowScreenView,
// and allowScreenControl are all explicitly true at brace depth 1.
inline bool ParseMobileJsonControlAllowed(const std::string& json) {
  int depth = 0;
  bool seen_root_obj = false;
  bool has_enabled = false;
  bool enabled_val = false;
  bool has_view = false;
  bool view_val = false;
  bool has_control = false;
  bool control_val = false;

  size_t i = detail::SkipJsonWhitespace(json, 0);
  if (i >= json.size() || json[i] != '{') return false;

  while (i < json.size()) {
    const char c = json[i];
    if (c == '"') {
      std::string token;
      if (!detail::ReadJsonStringToken(json, &i, &token)) return false;
      if (depth == 1) {
        const size_t colon = detail::SkipJsonWhitespace(json, i);
        if (colon < json.size() && json[colon] == ':') {
          i = detail::SkipJsonWhitespace(json, colon + 1);
          bool parsed_bool = false;
          bool bool_val = false;
          if (json.compare(i, 4, "true") == 0) {
            const size_t end = i + 4;
            if (end == json.size() || json[end] == ',' || json[end] == '}' ||
                json[end] == ' ' || json[end] == '\t' ||
                json[end] == '\r' || json[end] == '\n') {
              parsed_bool = true;
              bool_val = true;
              i = end;
            }
          } else if (json.compare(i, 5, "false") == 0) {
            const size_t end = i + 5;
            if (end == json.size() || json[end] == ',' || json[end] == '}' ||
                json[end] == ' ' || json[end] == '\t' ||
                json[end] == '\r' || json[end] == '\n') {
              parsed_bool = true;
              bool_val = false;
              i = end;
            }
          }
          if (parsed_bool) {
            if (token == "enabled") {
              has_enabled = true;
              enabled_val = bool_val;
            } else if (token == "allowScreenView") {
              has_view = true;
              view_val = bool_val;
            } else if (token == "allowScreenControl") {
              has_control = true;
              control_val = bool_val;
            }
          }
        }
      }
      continue;
    }
    if (c == '{') {
      seen_root_obj = true;
      ++depth;
    } else if (c == '}') {
      --depth;
      if (depth <= 0) break;
    }
    ++i;
  }
  if (!seen_root_obj || depth != 0) return false;
  if (has_enabled && !enabled_val) return false;
  return has_view && view_val && has_control && control_val;
}

inline bool ReadFileUtf8Bounded(const std::wstring& path, std::string* out) {
  if (!out) return false;
  out->clear();
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER sz = {};
  const bool size_ok = GetFileSizeEx(h, &sz) != FALSE && sz.QuadPart > 0 &&
                       sz.QuadPart <= 512 * 1024;
  if (!size_ok) {
    CloseHandle(h);
    return false;
  }
  out->resize(static_cast<size_t>(sz.QuadPart));
  DWORD got = 0;
  const BOOL ok = ReadFile(h, out->data(), static_cast<DWORD>(out->size()), &got, nullptr);
  CloseHandle(h);
  if (!ok || got != out->size()) {
    out->clear();
    return false;
  }
  return true;
}

inline bool ReadHostMobileControlAllowed() {
  wchar_t exe_buf[MAX_PATH] = {};
  const DWORD n = GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return false;
  std::wstring dir(exe_buf, n);
  const size_t slash = dir.find_last_of(L"\\/");
  if (slash == std::wstring::npos) return false;
  dir.resize(slash);
  std::string content;
  if (ReadFileUtf8Bounded(dir + L"\\state\\mobile.json", &content)) {
    return ParseMobileJsonControlAllowed(content);
  }
  return false;
}

inline bool ParseEnabledJsonFlag(const std::string& json, bool* out_val) {
  if (!out_val) return false;
  const size_t pos = json.find("\"enabled\"");
  if (pos == std::string::npos) return false;
  const size_t colon = detail::SkipJsonWhitespace(json, pos + 9);
  if (colon >= json.size() || json[colon] != ':') return false;
  const size_t v = detail::SkipJsonWhitespace(json, colon + 1);
  if (json.compare(v, 4, "true") == 0) { *out_val = true; return true; }
  if (json.compare(v, 5, "false") == 0) { *out_val = false; return true; }
  return false;
}

inline bool ReadStateDirToggle(const wchar_t* file_name, bool* out_val) {
  wchar_t dir[MAX_PATH] = {};
  DWORD cb = sizeof(dir) - sizeof(wchar_t);
  if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\BaoCode\\RemotePrivacy",
                   L"StateDir", RRF_RT_REG_SZ, nullptr, dir, &cb) != ERROR_SUCCESS ||
      dir[0] == L'\0') {
    return false;
  }
  std::string content;
  const std::wstring full = std::wstring(dir) + L"\\" + file_name;
  return ReadFileUtf8Bounded(full, &content) && ParseEnabledJsonFlag(content, out_val);
}

}  // namespace bao_screen

#endif  // BAO_SCREEN_WINDOWS_HOST_STATE_POLICY_H_
