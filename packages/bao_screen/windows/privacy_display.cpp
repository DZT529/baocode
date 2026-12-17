#ifndef UNICODE
#define UNICODE
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "privacy_display.h"
#include "privacy_windows.h"

#include <aclapi.h>
#include <cfgmgr32.h>
#include <sddl.h>
#include <setupapi.h>
#include <wtsapi32.h>

#include <algorithm>
#include <cstring>
#include <functional>
#include <mutex>
#include <sstream>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace bao_screen {
namespace {
constexpr UINT32 kQueryFlags = QDC_ONLY_ACTIVE_PATHS | QDC_VIRTUAL_MODE_AWARE;
constexpr UINT32 kSetFlags = SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_VIRTUAL_MODE_AWARE;
constexpr UINT32 kMaxPaths = 256;
constexpr UINT32 kMaxModes = 1024;
constexpr DWORD kMaxFileBytes = 1024 * 1024;
constexpr uint32_t kSnapshotOwnsVdd = 1u;
constexpr wchar_t kStateFile[] = L"privacy-display-state.bin";
// A display node that was just enabled takes time to appear in the display
// topology; wait a bounded time for it instead of failing immediately.
constexpr ULONGLONG kMttTargetWaitMs = 6000;
constexpr DWORD kMttTargetPollMs = 100;
std::mutex g_operation_mutex;
thread_local std::vector<HDESK>* g_open_desktops = nullptr;

class Handle {
 public:
  explicit Handle(HANDLE value = INVALID_HANDLE_VALUE) : value_(value) {}
  ~Handle() { if (valid()) CloseHandle(value_); }
  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;
  bool valid() const { return value_ && value_ != INVALID_HANDLE_VALUE; }
  HANDLE get() const { return value_; }
  void reset(HANDLE value) { if (valid()) CloseHandle(value_); value_ = value; }
 private:
  HANDLE value_;
};

struct Snapshot {
  std::vector<DISPLAYCONFIG_PATH_INFO> paths;
  std::vector<DISPLAYCONFIG_MODE_INFO> modes;
  std::vector<WindowPlacementRecord> windows;
  bool owns_vdd = false;
};

#pragma pack(push, 1)
struct SnapshotHeader {
  char magic[8];
  uint32_t version;
  uint32_t header_size;
  uint32_t path_size;
  uint32_t mode_size;
  uint32_t query_flags;
  uint32_t session_id;
  uint32_t path_count;
  uint32_t mode_count;
  uint32_t payload_bytes;
  uint32_t reserved;
  uint64_t checksum;
  uint32_t window_count;
  uint32_t window_size;
};
#pragma pack(pop)
constexpr uint32_t kLegacyHeaderSize = 56;
static_assert(sizeof(SnapshotHeader) == 64, "Stable privacy snapshot header");

DWORD LastError(DWORD fallback = ERROR_GEN_FAILURE) {
  const DWORD error = GetLastError();
  return error ? error : fallback;
}

void ReportRecoveryError(const wchar_t* stage, DWORD error) {
  wchar_t message[160] = {};
  swprintf_s(message, L"BaoCode privacy recovery stage=%s error=%lu process=%lu",
             stage, error, GetCurrentProcessId());
  OutputDebugStringW(message);
  HANDLE log = RegisterEventSourceW(nullptr, L"BaoCodePrivacy");
  if (!log) return;
  const wchar_t* strings[] = {message};
  ReportEventW(log, EVENTLOG_ERROR_TYPE, 0, 1001, nullptr, 1, 0, strings, nullptr);
  DeregisterEventSource(log);
}

bool SameLuid(LUID left, LUID right) {
  return left.HighPart == right.HighPart && left.LowPart == right.LowPart;
}

bool SameTarget(const DISPLAYCONFIG_PATH_INFO& left,
                const DISPLAYCONFIG_PATH_INFO& right) {
  return SameLuid(left.targetInfo.adapterId, right.targetInfo.adapterId) &&
         left.targetInfo.id == right.targetInfo.id;
}

UINT32 SourceIndex(const DISPLAYCONFIG_PATH_INFO& path) {
  return (path.flags & DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE)
      ? path.sourceInfo.sourceModeInfoIdx : path.sourceInfo.modeInfoIdx;
}

UINT32 TargetIndex(const DISPLAYCONFIG_PATH_INFO& path) {
  return (path.flags & DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE)
      ? path.targetInfo.targetModeInfoIdx : path.targetInfo.modeInfoIdx;
}

bool IndexIsValid(const Snapshot& state, UINT32 index,
                  DISPLAYCONFIG_MODE_INFO_TYPE type, LUID adapter, UINT32 id) {
  return index < state.modes.size() && state.modes[index].infoType == type &&
         SameLuid(state.modes[index].adapterId, adapter) && state.modes[index].id == id;
}

bool ValidSnapshot(const Snapshot& state) {
  if (state.paths.empty() || state.paths.size() > kMaxPaths ||
      state.modes.empty() || state.modes.size() > kMaxModes) return false;
  for (size_t path_index = 0; path_index < state.paths.size(); ++path_index) {
    const auto& path = state.paths[path_index];
    for (size_t previous = 0; previous < path_index; ++previous)
      if (SameTarget(path, state.paths[previous])) return false;
    if (!(path.flags & DISPLAYCONFIG_PATH_ACTIVE) ||
        !IndexIsValid(state, SourceIndex(path), DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE,
                      path.sourceInfo.adapterId, path.sourceInfo.id) ||
        !IndexIsValid(state, TargetIndex(path), DISPLAYCONFIG_MODE_INFO_TYPE_TARGET,
                      path.targetInfo.adapterId, path.targetInfo.id)) return false;
    const auto& source = state.modes[SourceIndex(path)].sourceMode;
    if (!source.width || !source.height || source.width > 16384 || source.height > 16384)
      return false;
    if (path.flags & DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE) {
      const UINT32 index = path.targetInfo.desktopModeInfoIdx;
      if (index != DISPLAYCONFIG_PATH_DESKTOP_IMAGE_IDX_INVALID &&
          (index >= state.modes.size() ||
           state.modes[index].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_DESKTOP_IMAGE ||
           !SameLuid(state.modes[index].adapterId, path.targetInfo.adapterId))) return false;
    }
  }
  return true;
}

uint64_t SnapshotChecksum(SnapshotHeader header, const BYTE* payload, size_t length) {
  header.checksum = 0;
  uint64_t value = 14695981039346656037ULL;
  auto add = [&value](const BYTE* data, size_t count) {
    for (size_t i = 0; i < count; ++i) value = (value ^ data[i]) * 1099511628211ULL;
  };
  add(reinterpret_cast<const BYTE*>(&header), sizeof(header));
  add(payload, length);
  return value;
}

DWORD EncodeSnapshot(const Snapshot& state, DWORD session, std::vector<BYTE>* bytes) {
  if (!ValidSnapshot(state) || state.windows.size() > kMaxPrivacyWindows)
    return ERROR_INVALID_DATA;
  const size_t path_bytes = state.paths.size() * sizeof(DISPLAYCONFIG_PATH_INFO);
  const size_t mode_bytes = state.modes.size() * sizeof(DISPLAYCONFIG_MODE_INFO);
  SnapshotHeader header = {};
  std::memcpy(header.magic, "BAOPRIV2", sizeof(header.magic));
  header.version = 2;
  header.header_size = sizeof(header);
  header.path_size = sizeof(DISPLAYCONFIG_PATH_INFO);
  header.mode_size = sizeof(DISPLAYCONFIG_MODE_INFO);
  header.query_flags = kQueryFlags;
  header.session_id = session;
  header.reserved = state.owns_vdd ? kSnapshotOwnsVdd : 0;
  header.path_count = static_cast<uint32_t>(state.paths.size());
  header.mode_count = static_cast<uint32_t>(state.modes.size());
  header.window_count = static_cast<uint32_t>(state.windows.size());
  header.window_size = sizeof(WindowPlacementRecord);
  const size_t window_bytes = state.windows.size() * sizeof(WindowPlacementRecord);
  header.payload_bytes = static_cast<uint32_t>(path_bytes + mode_bytes + window_bytes);
  if (sizeof(header) + header.payload_bytes > kMaxFileBytes)
    return ERROR_BUFFER_OVERFLOW;
  bytes->resize(sizeof(header) + header.payload_bytes);
  BYTE* payload = bytes->data() + sizeof(header);
  std::memcpy(payload, state.paths.data(), path_bytes);
  std::memcpy(payload + path_bytes, state.modes.data(), mode_bytes);
  if (window_bytes)
    std::memcpy(payload + path_bytes + mode_bytes, state.windows.data(), window_bytes);
  header.checksum = SnapshotChecksum(header, payload, header.payload_bytes);
  std::memcpy(bytes->data(), &header, sizeof(header));
  return ERROR_SUCCESS;
}

DWORD DecodeSnapshot(const std::vector<BYTE>& bytes, Snapshot* state) {
  if (bytes.size() < kLegacyHeaderSize || bytes.size() > kMaxFileBytes)
    return ERROR_INVALID_DATA;
  SnapshotHeader header = {};
  std::memcpy(&header, bytes.data(), kLegacyHeaderSize);
  const bool legacy = !std::memcmp(header.magic, "BAOPRIV1", 8) && header.version == 1;
  if (!legacy) {
    if (bytes.size() < sizeof(header)) return ERROR_INVALID_DATA;
    std::memcpy(&header, bytes.data(), sizeof(header));
  }
  if ((!legacy && (std::memcmp(header.magic, "BAOPRIV2", 8) || header.version != 2)) ||
      header.header_size != (legacy ? kLegacyHeaderSize : sizeof(header)) ||
      header.path_size != sizeof(DISPLAYCONFIG_PATH_INFO) ||
      header.mode_size != sizeof(DISPLAYCONFIG_MODE_INFO) ||
      header.query_flags != kQueryFlags ||
      (header.reserved & ~kSnapshotOwnsVdd) ||
      (legacy && header.reserved) ||
      !header.path_count || header.path_count > kMaxPaths ||
      !header.mode_count || header.mode_count > kMaxModes ||
      (!legacy && (header.window_size != sizeof(WindowPlacementRecord) ||
                    header.window_count > kMaxPrivacyWindows))) return ERROR_INVALID_DATA;
  const size_t path_bytes = header.path_count * sizeof(DISPLAYCONFIG_PATH_INFO);
  const size_t mode_bytes = header.mode_count * sizeof(DISPLAYCONFIG_MODE_INFO);
  const size_t window_bytes = legacy ? 0 : header.window_count * sizeof(WindowPlacementRecord);
  if (header.payload_bytes != path_bytes + mode_bytes + window_bytes ||
      bytes.size() != header.header_size + header.payload_bytes) return ERROR_INVALID_DATA;
  uint64_t checksum = 14695981039346656037ULL;
  auto checked_header = header;
  checked_header.checksum = 0;
  const auto* header_data = reinterpret_cast<const BYTE*>(&checked_header);
  for (size_t i = 0; i < header.header_size; ++i)
    checksum = (checksum ^ header_data[i]) * 1099511628211ULL;
  for (size_t i = header.header_size; i < bytes.size(); ++i)
    checksum = (checksum ^ bytes[i]) * 1099511628211ULL;
  if (checksum != header.checksum) return ERROR_INVALID_DATA;
  state->paths.resize(header.path_count);
  state->modes.resize(header.mode_count);
  state->windows.resize(legacy ? 0 : header.window_count);
  state->owns_vdd = !legacy && (header.reserved & kSnapshotOwnsVdd) != 0;
  std::memcpy(state->paths.data(), bytes.data() + header.header_size, path_bytes);
  std::memcpy(state->modes.data(), bytes.data() + header.header_size + path_bytes, mode_bytes);
  if (window_bytes) std::memcpy(state->windows.data(),
      bytes.data() + header.header_size + path_bytes + mode_bytes, window_bytes);
  for (const auto& window : state->windows) {
    if (!window.window || !window.process_id || !window.process_creation_time ||
        window.reserved || window.placement.length != sizeof(WINDOWPLACEMENT))
      return ERROR_INVALID_DATA;
  }
  return ValidSnapshot(*state) ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}

DWORD Query(UINT32 flags, Snapshot* state,
            DISPLAYCONFIG_TOPOLOGY_ID* topology = nullptr) {
  const bool database = (flags & QDC_DATABASE_CURRENT) != 0;
  if (database != (topology != nullptr)) return ERROR_INVALID_PARAMETER;
  for (int attempt = 0; attempt < 3; ++attempt) {
    UINT32 path_count = 0, mode_count = 0;
    LONG error = GetDisplayConfigBufferSizes(flags, &path_count, &mode_count);
    if (error != ERROR_SUCCESS) return error;
    if (path_count > kMaxPaths || mode_count > kMaxModes) return ERROR_BUFFER_OVERFLOW;
    state->paths.resize(path_count);
    state->modes.resize(mode_count);
    error = QueryDisplayConfig(flags, &path_count, state->paths.data(), &mode_count,
                               state->modes.data(), topology);
    if (error == ERROR_INSUFFICIENT_BUFFER) continue;
    if (error != ERROR_SUCCESS) return error;
    state->paths.resize(path_count);
    state->modes.resize(mode_count);
    return ERROR_SUCCESS;
  }
  return ERROR_RETRY;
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

const DISPLAYCONFIG_PATH_INFO* SelectMttTarget(const Snapshot& available,
                                               DWORD* error) {
  const DISPLAYCONFIG_PATH_INFO* selected = nullptr;
  for (const auto& path : available.paths) {
    if (!path.targetInfo.targetAvailable || !IsMttTarget(path)) continue;
    if (selected && !SameTarget(*selected, path)) {
      *error = ERROR_DUP_NAME;
      return nullptr;
    }
    if (!selected || (path.flags & DISPLAYCONFIG_PATH_ACTIVE)) selected = &path;
  }
  return selected;
}

DWORD MakeIdleTopology(Snapshot* state) {
  auto& paths = state->paths;
  paths.erase(std::remove_if(paths.begin(), paths.end(), IsMttTarget), paths.end());
  if (paths.empty()) return ERROR_NOT_SUPPORTED;
  // Removing a virtual primary must leave a local source at the desktop origin.
  bool have_origin = false;
  for (const auto& path : paths) {
    const auto& mode = state->modes[SourceIndex(path)].sourceMode;
    have_origin = have_origin || (!mode.position.x && !mode.position.y);
  }
  if (!have_origin) {
    const POINTL origin = state->modes[SourceIndex(paths.front())].sourceMode.position;
    std::vector<UINT32> shifted;
    for (const auto& path : paths) {
      const UINT32 index = SourceIndex(path);
      if (std::find(shifted.begin(), shifted.end(), index) != shifted.end()) continue;
      auto& position = state->modes[index].sourceMode.position;
      position.x -= origin.x;
      position.y -= origin.y;
      shifted.push_back(index);
    }
  }
  return ValidSnapshot(*state) ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}

struct PrivacyDesktopSize {
  UINT32 width = 0;
  UINT32 height = 0;
};

DWORD PrimaryDesktopSize(const Snapshot& original, PrivacyDesktopSize* size) {
  if (!size || !ValidSnapshot(original)) return ERROR_INVALID_DATA;
  for (const auto& path : original.paths) {
    const auto& source = original.modes[SourceIndex(path)].sourceMode;
    if (!source.position.x && !source.position.y) {
      *size = {source.width, source.height};
      return ERROR_SUCCESS;
    }
  }
  return ERROR_NOT_FOUND;
}

DWORD MakeOnlyTarget(const DISPLAYCONFIG_PATH_INFO& target,
                      const PrivacyDesktopSize& size, Snapshot* privacy) {
  if (!size.width || !size.height || size.width > 16384 || size.height > 16384)
    return ERROR_INVALID_DATA;
  DISPLAYCONFIG_MODE_INFO source = {};
  source.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
  source.adapterId = target.sourceInfo.adapterId;
  source.id = target.sourceInfo.id;
  source.sourceMode.width = size.width;
  source.sourceMode.height = size.height;
  source.sourceMode.pixelFormat = DISPLAYCONFIG_PIXELFORMAT_32BPP;
  source.sourceMode.position = {0, 0};
  privacy->modes = {source};
  privacy->paths = {target};
  auto& path = privacy->paths.front();
  path.flags |= DISPLAYCONFIG_PATH_ACTIVE;
  // Supply the required desktop size, leaving target timing unspecified so
  // SetDisplayConfig resolves it instead of reusing Mtt's stale 800x600 mode.
  path.targetInfo.rotation = DISPLAYCONFIG_ROTATION_IDENTITY;
  path.targetInfo.scaling = DISPLAYCONFIG_SCALING_IDENTITY;
  path.targetInfo.refreshRate = {0, 0};
  path.targetInfo.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_UNSPECIFIED;
  if (path.flags & DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE) {
    path.sourceInfo.cloneGroupId = DISPLAYCONFIG_PATH_CLONE_GROUP_INVALID;
    path.sourceInfo.sourceModeInfoIdx = 0;
    path.targetInfo.desktopModeInfoIdx = DISPLAYCONFIG_PATH_DESKTOP_IMAGE_IDX_INVALID;
    path.targetInfo.targetModeInfoIdx = DISPLAYCONFIG_PATH_TARGET_MODE_IDX_INVALID;
  } else {
    path.sourceInfo.modeInfoIdx = 0;
    path.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
  }
  return ERROR_SUCCESS;
}

bool PrivacySizeMatches(const Snapshot& current, const PrivacyDesktopSize& size) {
  if (current.paths.size() != 1 || !ValidSnapshot(current)) return false;
  const auto& source = current.modes[SourceIndex(current.paths.front())].sourceMode;
  return source.width == size.width && source.height == size.height &&
         !source.position.x && !source.position.y;
}

DWORD Apply(Snapshot* state, bool allow_changes, bool save_to_database) {
  const UINT32 flags = kSetFlags | (allow_changes ? SDC_ALLOW_CHANGES : 0);
  LONG error = SetDisplayConfig(static_cast<UINT32>(state->paths.size()), state->paths.data(),
      static_cast<UINT32>(state->modes.size()), state->modes.data(), flags | SDC_VALIDATE);
  if (error != ERROR_SUCCESS) return error;
  return SetDisplayConfig(static_cast<UINT32>(state->paths.size()), state->paths.data(),
      static_cast<UINT32>(state->modes.size()), state->modes.data(),
      flags | SDC_APPLY | (save_to_database ? SDC_SAVE_TO_DATABASE : 0));
}

bool SameTargets(const Snapshot& expected, const Snapshot& actual) {
  if (expected.paths.size() != actual.paths.size()) return false;
  for (const auto& path : expected.paths) {
    if (std::none_of(actual.paths.begin(), actual.paths.end(),
        [&path](const auto& other) { return SameTarget(path, other); })) return false;
  }
  return true;
}

bool RestoredTopologyMatches(const Snapshot& expected, const Snapshot& actual) {
  if (!ValidSnapshot(expected) || !ValidSnapshot(actual) ||
      !SameTargets(expected, actual)) return false;
  for (const auto& path : expected.paths) {
    const auto found = std::find_if(actual.paths.begin(), actual.paths.end(),
        [&path](const auto& other) { return SameTarget(path, other); });
    const auto& wanted = expected.modes[SourceIndex(path)].sourceMode;
    const auto& restored = actual.modes[SourceIndex(*found)].sourceMode;
    // Position also preserves which source occupies (0, 0), the primary display.
    // Compare values through each path's indices, not mode enumeration order.
    if (wanted.width != restored.width || wanted.height != restored.height ||
        wanted.pixelFormat != restored.pixelFormat ||
        wanted.position.x != restored.position.x ||
        wanted.position.y != restored.position.y ||
        path.targetInfo.rotation != found->targetInfo.rotation ||
        path.targetInfo.scaling != found->targetInfo.scaling ||
        path.targetInfo.scanLineOrdering != found->targetInfo.scanLineOrdering)
      return false;
    const auto& wanted_refresh = path.targetInfo.refreshRate;
    const auto& restored_refresh = found->targetInfo.refreshRate;
    if (wanted_refresh.Numerator && wanted_refresh.Denominator &&
        (!restored_refresh.Numerator || !restored_refresh.Denominator ||
         static_cast<uint64_t>(wanted_refresh.Numerator) * restored_refresh.Denominator !=
             static_cast<uint64_t>(restored_refresh.Numerator) * wanted_refresh.Denominator))
      return false;
  }
  return true;
}

uint64_t TargetFingerprint(const Snapshot& state) {
  std::vector<std::tuple<DWORD, DWORD, UINT32>> targets;
  for (const auto& path : state.paths) {
    const auto& target = path.targetInfo;
    targets.emplace_back(static_cast<DWORD>(target.adapterId.HighPart),
                         target.adapterId.LowPart, target.id);
  }
  std::sort(targets.begin(), targets.end());
  uint64_t hash = 14695981039346656037ULL;
  for (const auto& target : targets) {
    const DWORD values[] = {std::get<0>(target), std::get<1>(target),
                            std::get<2>(target)};
    for (DWORD value : values) {
      for (int shift = 0; shift < 32; shift += 8) {
        hash = (hash ^ ((value >> shift) & 0xff)) * 1099511628211ULL;
      }
    }
  }
  return hash;
}

bool TrustedAcl(HANDLE object) {
  PSID owner = nullptr;
  PACL acl = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (GetSecurityInfo(object, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION |
      DACL_SECURITY_INFORMATION, &owner, nullptr, &acl, nullptr, &descriptor) != ERROR_SUCCESS)
    return false;
  SECURITY_DESCRIPTOR_CONTROL control = 0;
  DWORD revision = 0;
  bool trusted = owner && acl && GetSecurityDescriptorControl(descriptor, &control, &revision) &&
      (control & SE_DACL_PROTECTED) &&
      (IsWellKnownSid(owner, WinLocalSystemSid) || IsWellKnownSid(owner, WinBuiltinAdministratorsSid));
  constexpr ACCESS_MASK writes = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA |
      FILE_WRITE_ATTRIBUTES | FILE_DELETE_CHILD | DELETE | WRITE_DAC | WRITE_OWNER |
      GENERIC_WRITE | GENERIC_ALL;
  for (DWORD i = 0; trusted && i < acl->AceCount; ++i) {
    void* raw = nullptr;
    if (!GetAce(acl, i, &raw)) { trusted = false; break; }
    const auto* header = static_cast<ACE_HEADER*>(raw);
    if (header->AceType == ACCESS_DENIED_ACE_TYPE) continue;
    if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) { trusted = false; break; }
    const auto* ace = static_cast<ACCESS_ALLOWED_ACE*>(raw);
    if ((ace->Mask & writes) &&
        !IsWellKnownSid(const_cast<DWORD*>(&ace->SidStart), WinLocalSystemSid) &&
        !IsWellKnownSid(const_cast<DWORD*>(&ace->SidStart), WinBuiltinAdministratorsSid)) trusted = false;
  }
  LocalFree(descriptor);
  return trusted;
}

std::wstring ServiceDirectory() {
  wchar_t windows[MAX_PATH] = {};
  const UINT count = GetSystemWindowsDirectoryW(windows, MAX_PATH);
  if (!count || count >= MAX_PATH) return {};
  return std::wstring(windows, count) + L"\\System32\\BaoCodeSecureCapture";
}

DWORD CheckDirectory(const std::wstring& directory, Handle* held) {
  // Caller holds this handle until state creation/loading has completed.
  HANDLE raw = CreateFileW(directory.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (raw == INVALID_HANDLE_VALUE) return LastError();
  held->reset(raw);
  FILE_ATTRIBUTE_TAG_INFO attributes = {};
  if (!GetFileInformationByHandleEx(raw, FileAttributeTagInfo, &attributes, sizeof(attributes)) ||
      !(attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
      (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || !TrustedAcl(raw))
    return ERROR_ACCESS_DENIED;
  return ERROR_SUCCESS;
}

bool RegularProtectedFile(HANDLE file) {
  FILE_ATTRIBUTE_TAG_INFO attributes = {};
  return GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) &&
      !(attributes.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
      GetFileType(file) == FILE_TYPE_DISK && TrustedAcl(file);
}

DWORD DeleteState(HANDLE file) {
  FILE_DISPOSITION_INFO disposition = {TRUE};
  return SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition))
      ? ERROR_SUCCESS : LastError();
}

DWORD CompleteRestore(HANDLE file, const Snapshot& expected, DWORD window_error) {
  // Retain the original placements until both windows and the final active
  // target layouts have been verified, including changes during window restoration.
  if (window_error) {
    ReportRecoveryError(L"windows", window_error);
    return window_error;
  }
  Snapshot current;
  DWORD error = Query(kQueryFlags, &current);
  if (error) { ReportRecoveryError(L"final-query", error); return error; }
  if (!RestoredTopologyMatches(expected, current)) {
    ReportRecoveryError(L"final-topology", ERROR_BAD_CONFIGURATION);
    return ERROR_BAD_CONFIGURATION;
  }
  if (expected.owns_vdd) {
    bool changed = false;
    error = PrivacyDisplay::SetMttVddEnabled(false, &changed);
    if (error == ERROR_NOT_FOUND) error = ERROR_SUCCESS;
    if (error) {
      ReportRecoveryError(L"disable-owned-vdd", error);
      return error;
    }
  }
  error = DeleteState(file);
  if (error) ReportRecoveryError(L"delete", error);
  return error;
}

DWORD SaveState(const std::wstring& path, const Snapshot& state, Handle* held) {
  DWORD session = 0;
  if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) return LastError();
  std::vector<BYTE> bytes;
  DWORD error = EncodeSnapshot(state, session, &bytes);
  if (error != ERROR_SUCCESS) return error;
  PSECURITY_DESCRIPTOR sd = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
      L"O:BAG:SYD:P(A;;FA;;;SY)(A;;FA;;;BA)", SDDL_REVISION_1, &sd, nullptr)) return LastError();
  SECURITY_ATTRIBUTES attributes = {sizeof(attributes), sd, FALSE};
  HANDLE raw = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL,
      0, &attributes, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  error = raw == INVALID_HANDLE_VALUE ? LastError() : ERROR_SUCCESS;
  LocalFree(sd);
  if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS || error == ERROR_SHARING_VIOLATION)
    return ERROR_BUSY;
  if (error != ERROR_SUCCESS) return error;
  held->reset(raw);
  DWORD written = 0;
  if (!RegularProtectedFile(raw) ||
      !WriteFile(raw, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) ||
      written != bytes.size() || !FlushFileBuffers(raw)) {
    error = LastError(ERROR_WRITE_FAULT);
    DeleteState(raw);
    return error;
  }
  return ERROR_SUCCESS;
}

DWORD RewriteStateOwnership(HANDLE file, const Snapshot& state) {
  if (!file || file == INVALID_HANDLE_VALUE) return ERROR_INVALID_HANDLE;
  DWORD session = 0;
  if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) return LastError();
  std::vector<BYTE> bytes;
  DWORD error = EncodeSnapshot(state, session, &bytes);
  if (error != ERROR_SUCCESS) return error;
  LARGE_INTEGER origin = {};
  if (!SetFilePointerEx(file, origin, nullptr, FILE_BEGIN)) return LastError();
  DWORD written = 0;
  if (!WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written,
                 nullptr) || written != bytes.size() || !FlushFileBuffers(file))
    return LastError(ERROR_WRITE_FAULT);
  return ERROR_SUCCESS;
}

DWORD LoadState(const std::wstring& path, Snapshot* state, Handle* held) {
  HANDLE raw = CreateFileW(path.c_str(), GENERIC_READ | DELETE | READ_CONTROL,
      0, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (raw == INVALID_HANDLE_VALUE) return LastError();
  held->reset(raw);
  if (!RegularProtectedFile(raw)) return ERROR_ACCESS_DENIED;
  LARGE_INTEGER size = {};
  if (!GetFileSizeEx(raw, &size)) return LastError();
  if (size.QuadPart < kLegacyHeaderSize || size.QuadPart > kMaxFileBytes)
    return ERROR_INVALID_DATA;
  std::vector<BYTE> bytes(static_cast<size_t>(size.QuadPart));
  DWORD read = 0;
  if (!ReadFile(raw, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr)) return LastError();
  if (read != bytes.size()) return ERROR_HANDLE_EOF;
  return DecodeSnapshot(bytes, state);
}

bool SessionLocked(DWORD session) {
  if (!session || session == MAXDWORD ||
      WTSGetActiveConsoleSessionId() != session) return false;
  wchar_t* raw = nullptr;
  DWORD bytes = 0;
  if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session,
      WTSSessionInfoEx, &raw, &bytes)) return false;
  const bool result = raw && bytes >= sizeof(WTSINFOEXW) &&
      reinterpret_cast<WTSINFOEXW*>(raw)->Level == 1 &&
      reinterpret_cast<WTSINFOEXW*>(raw)->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_LOCK;
  if (raw) WTSFreeMemory(raw);
  return result;
}

bool LockedInputDesktop(bool allow_default_curtain) {
  HDESK desktop = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
  if (!desktop) return false;
  wchar_t name[256] = {};
  DWORD bytes = 0;
  const bool ok = GetUserObjectInformationW(desktop, UOI_NAME, name, sizeof(name), &bytes) &&
      (_wcsicmp(name, L"Winlogon") == 0 ||
       (allow_default_curtain && _wcsicmp(name, L"Default") == 0));
  CloseDesktop(desktop);
  return ok;
}

bool SecureInputDesktop() {
  return LockedInputDesktop(false);
}

void ReportLockTimeout(DWORD session, bool lock_called, BOOL lock_ok,
                       DWORD lock_error) {
  wchar_t* raw = nullptr;
  DWORD bytes = 0;
  const BOOL wts_ok = WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE,
      session, WTSSessionInfoEx, &raw, &bytes);
  const DWORD wts_error = wts_ok ? ERROR_SUCCESS : LastError();
  DWORD level = 0;
  LONG flags = -1;
  if (wts_ok && raw && bytes >= sizeof(DWORD))
    level = reinterpret_cast<WTSINFOEXW*>(raw)->Level;
  if (wts_ok && raw && bytes >= sizeof(WTSINFOEXW) && level == 1)
    flags = reinterpret_cast<WTSINFOEXW*>(raw)->Data.WTSInfoExLevel1.SessionFlags;
  if (raw) WTSFreeMemory(raw);

  wchar_t input_name[256] = {}, bound_name[256] = {};
  DWORD input_bytes = 0, bound_bytes = 0;
  HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
  DWORD input_error = input ? ERROR_SUCCESS : LastError();
  if (input) {
    if (!GetUserObjectInformationW(input, UOI_NAME, input_name,
                                    sizeof(input_name), &input_bytes))
      input_error = LastError();
    CloseDesktop(input);
  }
  HDESK bound = GetThreadDesktop(GetCurrentThreadId());
  DWORD bound_error = bound ? ERROR_SUCCESS : LastError();
  if (bound && !GetUserObjectInformationW(bound, UOI_NAME, bound_name,
                                           sizeof(bound_name), &bound_bytes))
    bound_error = LastError();
  input_name[std::size(input_name) - 1] = L'\0';
  bound_name[std::size(bound_name) - 1] = L'\0';

  wchar_t message[1024] = {};
  swprintf_s(message,
      L"BaoCode privacy recovery stage=lock-diagnostics session=%lu "
      L"wts_ok=%u wts_error=%lu wts_bytes=%lu wts_level=%lu wts_flags=%ld "
      L"input_name=%s input_error=%lu input_bytes=%lu "
      L"bound_name=%s bound_error=%lu bound_bytes=%lu "
      L"lock_called=%u lock_ok=%u lock_error=%lu process=%lu thread=%lu",
      session, wts_ok ? 1u : 0u, wts_error, bytes, level, flags,
      input_name, input_error, input_bytes, bound_name, bound_error, bound_bytes,
      lock_called ? 1u : 0u, lock_ok ? 1u : 0u, lock_error,
      GetCurrentProcessId(), GetCurrentThreadId());
  OutputDebugStringW(message);
  HANDLE log = RegisterEventSourceW(nullptr, L"BaoCodePrivacy");
  if (!log) return;
  const wchar_t* strings[] = {message};
  ReportEventW(log, EVENTLOG_ERROR_TYPE, 0, 1001, nullptr, 1, 0, strings, nullptr);
  DeregisterEventSource(log);
}

DWORD RequestInteractiveSessionLock(DWORD session) {
  if (!session || session == MAXDWORD ||
      WTSGetActiveConsoleSessionId() != session)
    return ERROR_CTX_WINSTATION_NOT_FOUND;
  // LockWorkStation must run under the console user's interactive token.
  // The SYSTEM recovery worker may return TRUE without leaving Default.
  HANDLE raw_token = nullptr;
  if (!WTSQueryUserToken(session, &raw_token))
    return LastError(ERROR_ACCESS_DENIED);
  Handle token(raw_token);
  DWORD token_session = MAXDWORD, needed = 0;
  TOKEN_TYPE token_type = TokenImpersonation;
  if (!GetTokenInformation(token.get(), TokenSessionId, &token_session,
                           sizeof(token_session), &needed) ||
      !GetTokenInformation(token.get(), TokenType, &token_type,
                           sizeof(token_type), &needed)) return LastError();
  if (token_session != session || token_type != TokenPrimary)
    return ERROR_ACCESS_DENIED;

  const std::wstring directory = ServiceDirectory();
  if (directory.empty()) return ERROR_PATH_NOT_FOUND;
  const std::wstring executable = directory + L"\\baocode-secure-capture-worker.exe";
  wchar_t current[MAX_PATH] = {};
  const DWORD count = GetModuleFileNameW(nullptr, current, MAX_PATH);
  if (!count || count >= MAX_PATH || _wcsicmp(current, executable.c_str()) != 0)
    return ERROR_ACCESS_DENIED;
  Handle directory_handle;
  DWORD error = CheckDirectory(directory, &directory_handle);
  if (error) return error;
  Handle image(CreateFileW(executable.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (!image.valid()) return LastError();
  if (!RegularProtectedFile(image.get())) return ERROR_ACCESS_DENIED;
  if (WTSGetActiveConsoleSessionId() != session)
    return ERROR_CTX_WINSTATION_NOT_FOUND;

  std::wstring command = L"\"" + executable + L"\" --lock-session " +
      std::to_wstring(session);
  wchar_t desktop[] = L"winsta0\\default";
  STARTUPINFOW startup = {};
  startup.cb = sizeof(startup);
  startup.lpDesktop = desktop;
  PROCESS_INFORMATION process = {};
  if (!CreateProcessAsUserW(token.get(), executable.c_str(), command.data(),
      nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, directory.c_str(),
      &startup, &process)) return LastError(ERROR_ACCESS_DENIED);
  Handle child(process.hProcess), thread(process.hThread);
  const DWORD wait = WaitForSingleObject(child.get(), 5000);
  if (wait != WAIT_OBJECT_0) {
    error = wait == WAIT_TIMEOUT ? ERROR_TIMEOUT : LastError();
    // Do not leave a delayed lock request behind after reporting failure.
    TerminateProcess(child.get(), error);
    WaitForSingleObject(child.get(), 1000);
    return error;
  }
  DWORD exit_code = ERROR_GEN_FAILURE;
  if (!GetExitCodeProcess(child.get(), &exit_code)) return LastError();
  return exit_code;
}

DWORD (*g_request_session_lock)(DWORD) = &RequestInteractiveSessionLock;

DWORD EnsureLocked(bool* allow_default_curtain = nullptr) {
  if (allow_default_curtain) *allow_default_curtain = false;
  const DWORD session = WTSGetActiveConsoleSessionId();
  if (SessionLocked(session) && SecureInputDesktop()) return ERROR_SUCCESS;
  // Windows 11 LockApp.exe renders the initial lock curtain on Default with
  // SessionFlags == WTS_SESSIONSTATE_LOCK before any key opens Winlogon.
  // Confirm the lock via the console user's interactive token first.
  const DWORD lock_error = g_request_session_lock(session);
  if (lock_error) {
    ReportLockTimeout(session, true, FALSE, lock_error);
    return lock_error;
  }
  for (int i = 0; i < 100; ++i) {
    if (SessionLocked(session) && LockedInputDesktop(true)) {
      if (allow_default_curtain) *allow_default_curtain = !SecureInputDesktop();
      return ERROR_SUCCESS;
    }
    Sleep(50);
  }
  ReportLockTimeout(session, true, TRUE, ERROR_SUCCESS);
  return ERROR_TIMEOUT;
}

DWORD BindInputDesktop() {
  if (!g_open_desktops) return ERROR_INVALID_STATE;
  HDESK desktop = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS |
      DESKTOP_WRITEOBJECTS | DESKTOP_SWITCHDESKTOP);
  if (!desktop) return LastError(ERROR_ACCESS_DENIED);
  if (!SetThreadDesktop(desktop)) {
    const DWORD error = LastError(ERROR_ACCESS_DENIED);
    CloseDesktop(desktop);
    return error;
  }
  g_open_desktops->push_back(desktop);
  return ERROR_SUCCESS;
}

DWORD OnInputDesktop(const std::function<DWORD()>& operation) {
  DWORD result = ERROR_GEN_FAILURE;
  std::vector<HDESK> desktops;
  try {
    desktops.reserve(2);
    std::thread worker([&]() {
      std::lock_guard<std::mutex> lock(g_operation_mutex);
      DWORD session = 0;
      const DWORD console = WTSGetActiveConsoleSessionId();
      if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) ||
          console == 0xffffffff || session != console || !session) {
        result = ERROR_ACCESS_DENIED;
        return;
      }
      g_open_desktops = &desktops;
      result = BindInputDesktop();
      if (result != ERROR_SUCCESS) return;
      try { result = operation(); }
      catch (...) { result = ERROR_NOT_ENOUGH_MEMORY; }
      g_open_desktops = nullptr;
    });
    worker.join();
  } catch (...) { return ERROR_NOT_ENOUGH_MEMORY; }
  // Close only after the fresh thread has exited; CloseDesktop cannot close a
  // desktop still assigned to a running thread.
  for (HDESK desktop : desktops) CloseDesktop(desktop);
  return result;
}

DWORD RestoreTopologyIfNeeded(Snapshot* original, bool lock_session,
                              bool* secure_desktop_bound = nullptr,
                              bool* topology_already_restored = nullptr) {
  if (secure_desktop_bound) *secure_desktop_bound = false;
  if (topology_already_restored) *topology_already_restored = false;
  Snapshot current;
  DWORD error = Query(kQueryFlags, &current);
  if (error != ERROR_SUCCESS) { ReportRecoveryError(L"initial-query", error); return error; }
  Snapshot persisted;
  DISPLAYCONFIG_TOPOLOGY_ID topology = {};
  error = Query(QDC_DATABASE_CURRENT | QDC_VIRTUAL_MODE_AWARE, &persisted, &topology);
  // A failed database query cannot prove that Windows will restore the same
  // layout at the next sign-in, so use the ordinary secure save path.
  const bool persisted_matches = error == ERROR_SUCCESS &&
      RestoredTopologyMatches(*original, persisted);
  // A prior attempt may have restored the displays but left window placements
  // pending. Skip apply only when both the active and saved database layouts
  // already match the original physical configuration.
  if (RestoredTopologyMatches(*original, current) && persisted_matches) {
    if (topology_already_restored) *topology_already_restored = true;
    return ERROR_SUCCESS;
  }
  if (lock_session) {
    bool allow_default_curtain = false;
    error = EnsureLocked(&allow_default_curtain);
    if (error != ERROR_SUCCESS) { ReportRecoveryError(L"lock", error); return error; }
    // LockWorkStation switched input desktops; bind the same fresh thread to
    // the newly active desktop before querying/applying the restored topology.
    error = BindInputDesktop();
    if (error != ERROR_SUCCESS) { ReportRecoveryError(L"desktop", error); return error; }
    if (!SessionLocked(WTSGetActiveConsoleSessionId()) ||
        !LockedInputDesktop(allow_default_curtain)) {
      ReportRecoveryError(L"desktop-verify", ERROR_ACCESS_DENIED);
      return ERROR_ACCESS_DENIED;
    }
    if (secure_desktop_bound) *secure_desktop_bound = true;
  }
  error = Apply(original, false, true);
  if (error == ERROR_BAD_CONFIGURATION) error = Apply(original, true, true);
  if (error != ERROR_SUCCESS) { ReportRecoveryError(L"apply", error); return error; }
  Snapshot restored;
  error = Query(kQueryFlags, &restored);
  if (error != ERROR_SUCCESS) { ReportRecoveryError(L"query", error); return error; }
  if (!RestoredTopologyMatches(*original, restored)) {
    ReportRecoveryError(L"topology", ERROR_BAD_CONFIGURATION);
    return ERROR_BAD_CONFIGURATION;
  }
  return ERROR_SUCCESS;
}

DWORD RestoreWindowsOnDesktop(const std::vector<WindowPlacementRecord>& original,
                             bool lock_session,
                             PrivacyWindowRestoreSummary* windows,
                             bool secure_desktop_bound = false,
                             bool allow_unlocked_maximize = false) {
  DWORD error = RestorePrivacyWindows(
      original, windows, secure_desktop_bound || allow_unlocked_maximize);
  if (error != ERROR_NOT_SUPPORTED || !lock_session || secure_desktop_bound)
    return error;
  // A saved maximized window cannot be restored without activating it while
  // Default is visible. Topology may already match, so request the secure
  // desktop here too, then retry placements once with the user safely locked.
  bool allow_default_curtain = false;
  error = EnsureLocked(&allow_default_curtain);
  if (error) { ReportRecoveryError(L"window-lock", error); return error; }
  error = BindInputDesktop();
  if (error) { ReportRecoveryError(L"window-desktop", error); return error; }
  if (!SessionLocked(WTSGetActiveConsoleSessionId()) ||
      !LockedInputDesktop(allow_default_curtain)) {
    ReportRecoveryError(L"window-desktop-verify", ERROR_ACCESS_DENIED);
    return ERROR_ACCESS_DENIED;
  }
  *windows = {};
  return RestorePrivacyWindows(original, windows, true);
}

DWORD RestoreOnDesktop(bool lock_session) {
  const std::wstring directory = ServiceDirectory();
  if (directory.empty()) {
    ReportRecoveryError(L"directory-path", ERROR_PATH_NOT_FOUND);
    return ERROR_PATH_NOT_FOUND;
  }
  Handle directory_handle;
  DWORD error = CheckDirectory(directory, &directory_handle);
  if (error != ERROR_SUCCESS) { ReportRecoveryError(L"directory", error); return error; }
  Snapshot original;
  Handle file;
  error = LoadState(directory + L"\\" + kStateFile, &original, &file);
  if (error != ERROR_SUCCESS) {
    if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
      ReportRecoveryError(L"load", error);
    return error;
  }
  // Legacy recovery files can contain the always-active MTT screen too.
  error = MakeIdleTopology(&original);
  if (error != ERROR_SUCCESS) { ReportRecoveryError(L"idle-topology", error); return error; }
  bool secure_desktop_bound = false;
  bool topology_already_restored = false;
  error = RestoreTopologyIfNeeded(&original, lock_session, &secure_desktop_bound,
                                  &topology_already_restored);
  if (error != ERROR_SUCCESS) return error;
  // Never surprise-lock an already-restored physical desktop while the user is
  // actively working in an unlocked session.
  const bool lock_for_windows = lock_session &&
      (!topology_already_restored ||
       SessionLocked(WTSGetActiveConsoleSessionId()));
  PrivacyWindowRestoreSummary windows;
  const DWORD window_error = RestoreWindowsOnDesktop(
      original.windows, lock_for_windows, &windows, secure_desktop_bound,
      !lock_session);
  if (window_error) {
    wchar_t message[192] = {};
    swprintf_s(message, L"BaoCode privacy window restore: error=%lu restored=%u new=%u failed=%u\n",
        window_error, windows.restored, windows.moved_new, windows.failed);
    OutputDebugStringW(message);
  }
  return CompleteRestore(file.get(), original, window_error);
}

DWORD FindMttVddDevice(DEVINST* selected, bool* was_disabled) {
  if (!selected || !was_disabled) return ERROR_INVALID_PARAMETER;
  *selected = 0;
  *was_disabled = false;
  const GUID display_class = {0x4d36e968, 0xe325, 0x11ce,
      {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}};
  HDEVINFO devices = SetupDiGetClassDevsW(
      &display_class, nullptr, nullptr, DIGCF_PRESENT);
  if (devices == INVALID_HANDLE_VALUE) return LastError();
  DWORD error = ERROR_NOT_FOUND;
  for (DWORD index = 0;; ++index) {
    SP_DEVINFO_DATA device = {};
    device.cbSize = sizeof(device);
    if (!SetupDiEnumDeviceInfo(devices, index, &device)) {
      const DWORD enumeration_error = LastError(ERROR_NO_MORE_ITEMS);
      if (enumeration_error != ERROR_NO_MORE_ITEMS) error = enumeration_error;
      break;
    }
    DWORD type = 0, needed = 0;
    SetupDiGetDeviceRegistryPropertyW(devices, &device, SPDRP_HARDWAREID,
                                      &type, nullptr, 0, &needed);
    if (!needed || needed > 65536 || needed % sizeof(wchar_t)) continue;
    std::vector<wchar_t> ids(needed / sizeof(wchar_t) + 2, L'\0');
    if (!SetupDiGetDeviceRegistryPropertyW(devices, &device, SPDRP_HARDWAREID,
        &type, reinterpret_cast<BYTE*>(ids.data()), needed, nullptr) ||
        type != REG_MULTI_SZ || !MultiSzContainsExact(ids, L"Root\\MttVDD"))
      continue;
    if (*selected) { error = ERROR_DUP_NAME; break; }
    ULONG status = 0, problem = 0;
    const CONFIGRET result = CM_Get_DevNode_Status(
        &status, &problem, device.DevInst, 0);
    if (result != CR_SUCCESS) {
      error = CM_MapCrToWin32Err(result, ERROR_GEN_FAILURE);
      break;
    }
    *selected = device.DevInst;
    *was_disabled = problem == CM_PROB_DISABLED;
    error = ERROR_SUCCESS;
  }
  SetupDiDestroyDeviceInfoList(devices);
  return error;
}

std::string JsonString(const std::wstring& value) {
  std::ostringstream out;
  out << '"';
  for (wchar_t ch : value) {
    if (ch == L'"' || ch == L'\\') out << '\\' << static_cast<char>(ch);
    else if (ch >= 0x20 && ch < 0x7f) out << static_cast<char>(ch);
    else { const char hex[] = "0123456789abcdef"; out << "\\u";
      for (int shift = 12; shift >= 0; shift -= 4) out << hex[(ch >> shift) & 15]; }
  }
  out << '"';
  return out.str();
}
}  // namespace

PrivacyDisplay::~PrivacyDisplay() {
  if (active_) Restore(true);
}

DWORD PrivacyDisplay::Begin(PrivacyDisplayInfo* info,
                            uint32_t* owned_vdd_state) {
  if (!info) return ERROR_INVALID_PARAMETER;
  if (active_) return ERROR_BUSY;
  const DWORD result = OnInputDesktop([&]() -> DWORD {
    const std::wstring directory = ServiceDirectory();
    if (directory.empty()) return ERROR_PATH_NOT_FOUND;
    Handle directory_handle;
    DWORD error = CheckDirectory(directory, &directory_handle);
    if (error != ERROR_SUCCESS) return error;
    Snapshot original;
    error = Query(kQueryFlags, &original);
    if (error != ERROR_SUCCESS) return error;
    if (!ValidSnapshot(original)) return ERROR_INVALID_DATA;
    error = MakeIdleTopology(&original);
    if (error != ERROR_SUCCESS) return error;
    PrivacyDesktopSize size;
    error = PrimaryDesktopSize(original, &size);
    if (error != ERROR_SUCCESS) return error;
    error = SnapshotPrivacyWindows(&original.windows);
    if (error != ERROR_SUCCESS) return error;
    bool vdd_enabled_before = false;
    error = IsMttVddEnabled(&vdd_enabled_before);
    if (error != ERROR_SUCCESS) return error;
    original.owns_vdd = !vdd_enabled_before;
    // Persist both the local topology and window positions before enabling a
    // disabled driver, because that operation can already move application UI.
    Handle file;
    error = SaveState(directory + L"\\" + kStateFile, original, &file);
    if (error != ERROR_SUCCESS) return error;
    bool enabled = false;
    error = SetMttVddEnabled(true, &enabled);
    if (enabled && owned_vdd_state) {
      *owned_vdd_state = 1;
      MemoryBarrier();
    }
    if (error == ERROR_SUCCESS && original.owns_vdd != enabled) {
      // The device may have been enabled by another owner between the status
      // query and our transition. Persist the actual transition result before
      // applying the privacy topology so recovery never disables that owner's
      // already-enabled device.
      original.owns_vdd = enabled;
      error = RewriteStateOwnership(file.get(), original);
    }
    Snapshot available;
    const DISPLAYCONFIG_PATH_INFO* selected = nullptr;
    if (error == ERROR_SUCCESS) {
      // Wait briefly for a just-enabled virtual display target to show up in
      // the topology instead of failing the whole privacy session.
      const ULONGLONG deadline = GetTickCount64() + kMttTargetWaitMs;
      for (;;) {
        error = Query(QDC_ALL_PATHS | QDC_VIRTUAL_MODE_AWARE, &available);
        if (error != ERROR_SUCCESS) break;
        selected = SelectMttTarget(available, &error);
        if (error != ERROR_SUCCESS || selected) break;
        if (GetTickCount64() >= deadline) { error = ERROR_NOT_FOUND; break; }
        Sleep(kMttTargetPollMs);
      }
    }
    Snapshot privacy;
    if (error == ERROR_SUCCESS) error = MakeOnlyTarget(*selected, size, &privacy);
    // Missing target timing is resolved by best-mode logic. Do not permit that
    // logic to silently lower the explicitly supplied source dimensions.
    if (error == ERROR_SUCCESS) error = Apply(&privacy, false, false);
    Snapshot current;
    if (error == ERROR_SUCCESS) {
      // The applied topology can take a moment to settle; verify with retries.
      const ULONGLONG deadline = GetTickCount64() + kMttTargetWaitMs;
      for (;;) {
        const DWORD query_error = Query(kQueryFlags, &current);
        if (query_error != ERROR_SUCCESS) {
          if (GetTickCount64() >= deadline) { error = query_error; break; }
          Sleep(kMttTargetPollMs);
          continue;
        }
        const bool same = SameTargets(privacy, current);
        const bool valid = ValidSnapshot(current);
        const bool sized = PrivacySizeMatches(current, size);
        if (same && valid && sized) break;
        if (GetTickCount64() >= deadline) {
          error = !same ? ERROR_BAD_CONFIGURATION
                : !valid ? ERROR_INVALID_DATA
                         : ERROR_BAD_CONFIGURATION;
          break;
        }
        Sleep(kMttTargetPollMs);
      }
    }
    if (error == ERROR_SUCCESS) {
      const auto& path = current.paths.front();
      const auto& mode = current.modes[SourceIndex(path)].sourceMode;
      DISPLAYCONFIG_SOURCE_DEVICE_NAME name = {};
      name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
      name.header.size = sizeof(name);
      name.header.adapterId = path.sourceInfo.adapterId;
      name.header.id = path.sourceInfo.id;
      error = DisplayConfigGetDeviceInfo(&name.header);
      if (error == ERROR_SUCCESS && (mode.position.x || mode.position.y)) error = ERROR_BAD_CONFIGURATION;
      if (error == ERROR_SUCCESS) {
        info->device_name = name.viewGdiDeviceName;
        info->width = static_cast<int32_t>(mode.width);
        info->height = static_cast<int32_t>(mode.height);
        info->x = mode.position.x;
        info->y = mode.position.y;
        return ERROR_SUCCESS;
      }
    }
    const DWORD original_error = error;
    DWORD rollback = Apply(&original, false, true);
    if (rollback == ERROR_BAD_CONFIGURATION) rollback = Apply(&original, true, true);
    if (rollback == ERROR_SUCCESS) {
      Snapshot verified;
      rollback = Query(kQueryFlags, &verified);
      if (rollback == ERROR_SUCCESS && RestoredTopologyMatches(original, verified)) {
        PrivacyWindowRestoreSummary windows;
        const DWORD window_error = RestorePrivacyWindows(original.windows, &windows);
        const DWORD complete_error = CompleteRestore(file.get(), original, window_error);
        if (complete_error) ReportRecoveryError(L"rollback-complete", complete_error);
      }
    }
    return original_error;
  });
  if (result == ERROR_SUCCESS) active_ = true;
  return result;
}

DWORD PrivacyDisplay::Restore(bool lock_session) {
  const DWORD error = Recover(lock_session);
  if (error == ERROR_SUCCESS || error == ERROR_FILE_NOT_FOUND) active_ = false;
  return error;
}

DWORD PrivacyDisplay::Recover(bool lock_session) {
  const DWORD error = OnInputDesktop(
      [lock_session]() { return RestoreOnDesktop(lock_session); });
  if (error != ERROR_SUCCESS && error != ERROR_FILE_NOT_FOUND &&
      error != ERROR_PATH_NOT_FOUND) ReportRecoveryError(L"recover-return", error);
  return error;
}

DWORD PrivacyDisplay::IsMttVddEnabled(bool* enabled) {
  if (!enabled) return ERROR_INVALID_PARAMETER;
  *enabled = false;
  DEVINST device = 0;
  bool disabled = false;
  const DWORD error = FindMttVddDevice(&device, &disabled);
  if (error != ERROR_SUCCESS) return error;
  *enabled = !disabled;
  return ERROR_SUCCESS;
}

DWORD PrivacyDisplay::SetMttVddEnabled(bool enabled, bool* changed) {
  if (!changed) return ERROR_INVALID_PARAMETER;
  *changed = false;
  DEVINST selected = 0;
  bool was_disabled = false;
  DWORD error = FindMttVddDevice(&selected, &was_disabled);
  if (error == ERROR_SUCCESS && was_disabled == enabled) {
    const CONFIGRET result = enabled ? CM_Enable_DevNode(selected, 0)
        : CM_Disable_DevNode(selected, CM_DISABLE_UI_NOT_OK);
    error = CM_MapCrToWin32Err(result, ERROR_GEN_FAILURE);
    *changed = error == ERROR_SUCCESS;
  }
  return error;
}

DWORD PrivacyDisplay::Inspect(std::string* json) {
  if (!json) return ERROR_INVALID_PARAMETER;
  return OnInputDesktop([json]() -> DWORD {
    Snapshot active;
    DWORD error = Query(kQueryFlags, &active);
    if (error != ERROR_SUCCESS) return error;
    Snapshot available;
    error = Query(QDC_ALL_PATHS | QDC_VIRTUAL_MODE_AWARE, &available);
    if (error != ERROR_SUCCESS) return error;
    std::ostringstream out;
    out << "{\"activePaths\":" << active.paths.size()
        << ",\"activeTopologyValid\":" << (ValidSnapshot(active) ? "true" : "false")
        << ",\"allPathCount\":" << available.paths.size()
        << ",\"paths\":[";
    bool first = true;
    for (const auto& path : available.paths) {
      if (!path.targetInfo.targetAvailable && !(path.flags & DISPLAYCONFIG_PATH_ACTIVE)) continue;
      if (!first) out << ',';
      first = false;
      DISPLAYCONFIG_SOURCE_DEVICE_NAME name = {};
      name.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(name),
                      path.sourceInfo.adapterId, path.sourceInfo.id};
      DisplayConfigGetDeviceInfo(&name.header);
      out << "{\"device\":" << JsonString(name.viewGdiDeviceName)
          << ",\"sourceId\":" << path.sourceInfo.id
          << ",\"targetId\":" << path.targetInfo.id
          << ",\"active\":" << ((path.flags & DISPLAYCONFIG_PATH_ACTIVE) ? "true" : "false")
          << ",\"available\":" << (path.targetInfo.targetAvailable ? "true" : "false")
          << ",\"mttVdd\":" << (IsMttTarget(path) ? "true" : "false") << '}';
    }
    out << "]}";
    *json = out.str();
    return ERROR_SUCCESS;
  });
}

DWORD PrivacyDisplay::InspectStatus(std::wstring* status) {
  if (!status) return ERROR_INVALID_PARAMETER;
  return OnInputDesktop([status]() -> DWORD {
    Snapshot current;
    DWORD error = Query(kQueryFlags, &current);
    if (error != ERROR_SUCCESS) return error;
    const size_t target_count = current.paths.size();
    const uint64_t hash = TargetFingerprint(current);
    // During privacy mode there can be no active local target. An empty local
    // set is still meaningful diagnostics, so do not use MakeIdleTopology.
    current.paths.erase(std::remove_if(current.paths.begin(), current.paths.end(),
                                      IsMttTarget), current.paths.end());
    const std::wstring directory = ServiceDirectory();
    if (directory.empty()) return ERROR_PATH_NOT_FOUND;
    const std::wstring path = directory + L"\\" + kStateFile;
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
      error = GetLastError();
      if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) return error;
    }
    wchar_t text[128] = {};
    const int count = swprintf_s(text,
        L"targets=%u;hash=%016llx;localTargets=%u;localHash=%016llx;snapshot=%u",
        static_cast<UINT32>(target_count), static_cast<unsigned long long>(hash),
        static_cast<UINT32>(current.paths.size()),
        static_cast<unsigned long long>(TargetFingerprint(current)),
        attributes != INVALID_FILE_ATTRIBUTES ? 1u : 0u);
    if (count < 0) return ERROR_BUFFER_OVERFLOW;
    *status = text;
    return ERROR_SUCCESS;
  });
}
}  // namespace bao_screen
