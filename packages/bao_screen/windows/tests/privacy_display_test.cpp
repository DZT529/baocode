// Build this standalone translation unit (it includes the module so pure
// serialization/path helpers remain private). Default tests never query/apply
// displays, toggle drivers, lock Windows, or access the production state file.
#include <windows.h>

namespace {
LONG WINAPI TestGetDisplayConfigBufferSizes(UINT32 flags, UINT32* paths, UINT32* modes);
LONG WINAPI TestQueryDisplayConfig(UINT32 flags, UINT32* path_count,
    DISPLAYCONFIG_PATH_INFO* paths, UINT32* mode_count,
    DISPLAYCONFIG_MODE_INFO* modes, DISPLAYCONFIG_TOPOLOGY_ID* topology);
LONG WINAPI TestSetDisplayConfig(UINT32 path_count, DISPLAYCONFIG_PATH_INFO* paths,
    UINT32 mode_count, DISPLAYCONFIG_MODE_INFO* modes, UINT32 flags);
BOOL WINAPI TestLockWorkStation();
}
#define GetDisplayConfigBufferSizes TestGetDisplayConfigBufferSizes
#define QueryDisplayConfig TestQueryDisplayConfig
#define SetDisplayConfig TestSetDisplayConfig
#define LockWorkStation TestLockWorkStation
#include "../privacy_display.cpp"
#undef GetDisplayConfigBufferSizes
#undef QueryDisplayConfig
#undef SetDisplayConfig
#undef LockWorkStation

#include <cstdlib>
#include <iostream>

namespace {
bool fake_displays = false;
bao_screen::Snapshot queried_topology;
bao_screen::Snapshot persisted_topology;
LONG query_error = ERROR_SUCCESS;
LONG database_query_error = ERROR_SUCCESS;
LONG set_error = ERROR_SUCCESS;
UINT32 query_calls = 0;
UINT32 database_query_calls = 0;
UINT32 lock_calls = 0;
std::vector<UINT32> set_flags;

BOOL WINAPI TestLockWorkStation() {
  ++lock_calls;
  SetLastError(ERROR_ACCESS_DENIED);
  return FALSE;
}

LONG WINAPI TestGetDisplayConfigBufferSizes(UINT32 flags, UINT32* paths, UINT32* modes) {
  if (!fake_displays) return GetDisplayConfigBufferSizes(flags, paths, modes);
  if (query_error) return query_error;
  const auto& state = (flags & QDC_DATABASE_CURRENT) ? persisted_topology : queried_topology;
  *paths = static_cast<UINT32>(state.paths.size());
  *modes = static_cast<UINT32>(state.modes.size());
  return ERROR_SUCCESS;
}

LONG WINAPI TestQueryDisplayConfig(UINT32 flags, UINT32* path_count,
    DISPLAYCONFIG_PATH_INFO* paths, UINT32* mode_count,
    DISPLAYCONFIG_MODE_INFO* modes, DISPLAYCONFIG_TOPOLOGY_ID* topology) {
  if (!fake_displays)
    return QueryDisplayConfig(flags, path_count, paths, mode_count, modes, topology);
  ++query_calls;
  const bool database = (flags & QDC_DATABASE_CURRENT) != 0;
  if (database != (topology != nullptr)) return ERROR_INVALID_PARAMETER;
  if (database) {
    ++database_query_calls;
    if (database_query_error) return database_query_error;
    *topology = DISPLAYCONFIG_TOPOLOGY_EXTEND;
  }
  const auto& state = database ? persisted_topology : queried_topology;
  if (*path_count < state.paths.size() ||
      *mode_count < state.modes.size()) return ERROR_INSUFFICIENT_BUFFER;
  std::copy(state.paths.begin(), state.paths.end(), paths);
  std::copy(state.modes.begin(), state.modes.end(), modes);
  *path_count = static_cast<UINT32>(state.paths.size());
  *mode_count = static_cast<UINT32>(state.modes.size());
  return ERROR_SUCCESS;
}

LONG WINAPI TestSetDisplayConfig(UINT32 path_count, DISPLAYCONFIG_PATH_INFO* paths,
    UINT32 mode_count, DISPLAYCONFIG_MODE_INFO* modes, UINT32 flags) {
  if (!fake_displays) return SetDisplayConfig(path_count, paths, mode_count, modes, flags);
  set_flags.push_back(flags);
  return set_error;
}

void Check(bool condition, const char* message) {
  if (!condition) { std::cerr << "FAIL: " << message << '\n'; std::exit(1); }
}

bao_screen::Snapshot SyntheticTopology() {
  using namespace bao_screen;
  Snapshot state;
  state.paths.resize(2);
  state.modes.resize(4);
  for (UINT32 index = 0; index < 2; ++index) {
    auto& path = state.paths[index];
    const LUID adapter = {index + 10, 0};
    path.flags = DISPLAYCONFIG_PATH_ACTIVE;
    path.sourceInfo.adapterId = adapter;
    path.sourceInfo.id = index + 1;
    path.targetInfo.adapterId = adapter;
    path.targetInfo.id = index + 100;
    path.targetInfo.targetAvailable = TRUE;
    path.targetInfo.rotation = DISPLAYCONFIG_ROTATION_IDENTITY;
    path.sourceInfo.modeInfoIdx = index * 2;
    path.targetInfo.modeInfoIdx = index * 2 + 1;
    if (index == 0) {
      path.flags |= DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE;
      path.sourceInfo.cloneGroupId = DISPLAYCONFIG_PATH_CLONE_GROUP_INVALID;
      path.sourceInfo.sourceModeInfoIdx = 0;
      path.targetInfo.desktopModeInfoIdx = DISPLAYCONFIG_PATH_DESKTOP_IMAGE_IDX_INVALID;
      path.targetInfo.targetModeInfoIdx = 1;
    }
    auto& source = state.modes[index * 2];
    source.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
    source.adapterId = adapter;
    source.id = path.sourceInfo.id;
    source.sourceMode.width = 1920;
    source.sourceMode.height = 1080;
    source.sourceMode.pixelFormat = DISPLAYCONFIG_PIXELFORMAT_32BPP;
    source.sourceMode.position.x = index ? 0 : -1920;
    source.sourceMode.position.y = index ? 0 : 120;
    auto& target = state.modes[index * 2 + 1];
    target.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_TARGET;
    target.adapterId = adapter;
    target.id = path.targetInfo.id;
  }
  return state;
}

void RepairChecksum(std::vector<BYTE>* bytes) {
  bao_screen::SnapshotHeader header = {};
  std::memcpy(&header, bytes->data(), sizeof(header));
  header.checksum = bao_screen::SnapshotChecksum(header,
      bytes->data() + sizeof(header), bytes->size() - sizeof(header));
  std::memcpy(bytes->data(), &header, sizeof(header));
}

std::vector<BYTE> LegacySnapshot(const bao_screen::Snapshot& state) {
  using namespace bao_screen;
  auto topology = state;
  topology.windows.clear();
  std::vector<BYTE> version_two;
  Check(EncodeSnapshot(topology, 42, &version_two) == ERROR_SUCCESS, "encode legacy source");
  SnapshotHeader header = {};
  std::memcpy(&header, version_two.data(), sizeof(header));
  std::memcpy(header.magic, "BAOPRIV1", 8);
  header.version = 1;
  header.header_size = kLegacyHeaderSize;
  header.checksum = 0;
  std::vector<BYTE> bytes(kLegacyHeaderSize + header.payload_bytes);
  std::memcpy(bytes.data(), &header, kLegacyHeaderSize);
  std::memcpy(bytes.data() + kLegacyHeaderSize,
      version_two.data() + sizeof(header), header.payload_bytes);
  uint64_t checksum = 14695981039346656037ULL;
  for (BYTE value : bytes) checksum = (checksum ^ value) * 1099511628211ULL;
  std::memcpy(bytes.data() + offsetof(SnapshotHeader, checksum), &checksum, sizeof(checksum));
  return bytes;
}

void TestPureOperations() {
  using namespace bao_screen;
  Snapshot original = SyntheticTopology();
  WindowPlacementRecord window = {};
  window.window = 0x1234;
  window.process_id = 42;
  window.process_creation_time = 123456789;
  window.placement.length = sizeof(WINDOWPLACEMENT);
  window.placement.showCmd = SW_SHOWMAXIMIZED;
  window.placement.rcNormalPosition = {50, 60, 850, 660};
  window.normal_screen_rect = {50, 60, 850, 660};
  window.screen_rect = {0, 0, 1920, 1080};
  original.windows.push_back(window);
  Check(ValidSnapshot(original), "synthetic topology valid");
  std::vector<BYTE> bytes;
  Check(EncodeSnapshot(original, 42, &bytes) == ERROR_SUCCESS, "encode snapshot");
  Snapshot decoded;
  Check(DecodeSnapshot(bytes, &decoded) == ERROR_SUCCESS, "decode snapshot");
  Check(SameTargets(original, decoded), "round-trip target identities");
  Check(std::memcmp(original.paths.data(), decoded.paths.data(),
      original.paths.size() * sizeof(DISPLAYCONFIG_PATH_INFO)) == 0, "round-trip paths byte exact");
  Check(std::memcmp(original.modes.data(), decoded.modes.data(),
      original.modes.size() * sizeof(DISPLAYCONFIG_MODE_INFO)) == 0, "round-trip modes byte exact");
  Check(decoded.windows.size() == 1 && std::memcmp(&original.windows.front(),
      &decoded.windows.front(), sizeof(window)) == 0, "v2 window placement round-trip exact");
  auto legacy = LegacySnapshot(original);
  Check(DecodeSnapshot(legacy, &decoded) == ERROR_SUCCESS && decoded.windows.empty() &&
      SameTargets(original, decoded), "read legacy v1 topology without windows");
  legacy.back() ^= 1;
  Check(DecodeSnapshot(legacy, &decoded) == ERROR_INVALID_DATA, "legacy checksum checked");

  auto bad = bytes;
  bad.pop_back();
  Check(DecodeSnapshot(bad, &decoded) == ERROR_INVALID_DATA, "reject truncated state");
  bad = bytes;
  bad.back() ^= 1;
  Check(DecodeSnapshot(bad, &decoded) == ERROR_INVALID_DATA, "reject damaged checksum");
  bad = bytes;
  auto* header = reinterpret_cast<SnapshotHeader*>(bad.data());
  header->path_count = kMaxPaths + 1;
  RepairChecksum(&bad);
  Check(DecodeSnapshot(bad, &decoded) == ERROR_INVALID_DATA, "reject oversized path count");
  bad = bytes;
  header = reinterpret_cast<SnapshotHeader*>(bad.data());
  ++header->mode_size;
  RepairChecksum(&bad);
  Check(DecodeSnapshot(bad, &decoded) == ERROR_INVALID_DATA, "reject incompatible native layout");
  bad = bytes;
  header = reinterpret_cast<SnapshotHeader*>(bad.data());
  header->window_count = kMaxPrivacyWindows + 1;
  RepairChecksum(&bad);
  Check(DecodeSnapshot(bad, &decoded) == ERROR_INVALID_DATA, "reject oversized window count");
  bad = bytes;
  header = reinterpret_cast<SnapshotHeader*>(bad.data());
  ++header->window_size;
  RepairChecksum(&bad);
  Check(DecodeSnapshot(bad, &decoded) == ERROR_INVALID_DATA, "reject incompatible window record");
  bad = bytes;
  auto bad_window = window;
  bad_window.process_creation_time = 0;
  std::memcpy(bad.data() + bad.size() - sizeof(window), &bad_window, sizeof(window));
  RepairChecksum(&bad);
  Check(DecodeSnapshot(bad, &decoded) == ERROR_INVALID_DATA, "reject window without process identity");
  bad = bytes;
  DISPLAYCONFIG_PATH_INFO bad_path = {};
  std::memcpy(&bad_path, bad.data() + sizeof(SnapshotHeader), sizeof(bad_path));
  bad_path.sourceInfo.sourceModeInfoIdx = 300;
  std::memcpy(bad.data() + sizeof(SnapshotHeader), &bad_path, sizeof(bad_path));
  RepairChecksum(&bad);
  Check(DecodeSnapshot(bad, &decoded) == ERROR_INVALID_DATA, "reject out-of-range mode index");
  auto duplicate = original;
  duplicate.paths.push_back(duplicate.paths.front());
  Check(!ValidSnapshot(duplicate), "reject duplicate target paths");

  PrivacyDesktopSize primary_size;
  Check(PrimaryDesktopSize(original, &primary_size) == ERROR_SUCCESS &&
      primary_size.width == 1920 && primary_size.height == 1080,
      "primary at origin selected beside negative-coordinate secondary");
  auto different_secondary = original;
  different_secondary.modes.front().sourceMode.width = 2560;
  Check(PrimaryDesktopSize(different_secondary, &primary_size) == ERROR_SUCCESS &&
      primary_size.width == 1920, "first enumerated negative secondary is not primary");
  for (const auto& path : original.paths) {
    Snapshot privacy;
    Check(MakeOnlyTarget(path, primary_size, &privacy) == ERROR_SUCCESS, "build single target");
    Check(privacy.paths.size() == 1 && privacy.modes.size() == 1, "old target timing removed");
    Check(privacy.modes.front().sourceMode.position.x == 0 &&
          privacy.modes.front().sourceMode.position.y == 0, "privacy origin is zero");
    Check(SourceIndex(privacy.paths.front()) == 0 &&
        TargetIndex(privacy.paths.front()) == ((path.flags & DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE)
            ? DISPLAYCONFIG_PATH_TARGET_MODE_IDX_INVALID : DISPLAYCONFIG_PATH_MODE_IDX_INVALID),
        "virtual/native target index requests Windows best-mode timing");
    Check(!privacy.paths.front().targetInfo.refreshRate.Numerator &&
        !privacy.paths.front().targetInfo.refreshRate.Denominator &&
        privacy.paths.front().targetInfo.scanLineOrdering ==
            DISPLAYCONFIG_SCANLINE_ORDERING_UNSPECIFIED,
        "old refresh and scan-line constraints removed");
    Check(SameTarget(path, privacy.paths.front()), "only selected target survives");
  }
  auto portrait = original;
  portrait.modes[2].sourceMode.width = 1080;
  portrait.modes[2].sourceMode.height = 1920;
  portrait.paths[1].targetInfo.rotation = DISPLAYCONFIG_ROTATION_ROTATE90;
  Check(PrimaryDesktopSize(portrait, &primary_size) == ERROR_SUCCESS &&
      primary_size.width == 1080 && primary_size.height == 1920,
      "portrait primary source dimensions retained without a second rotation");
  auto stale_mtt = original;
  stale_mtt.modes.front().sourceMode.width = 800;
  stale_mtt.modes.front().sourceMode.height = 600;
  Snapshot requested;
  Check(MakeOnlyTarget(stale_mtt.paths.front(), primary_size, &requested) == ERROR_SUCCESS &&
      requested.modes.front().sourceMode.width == 1080 &&
      requested.modes.front().sourceMode.height == 1920 &&
      requested.paths.front().targetInfo.rotation == DISPLAYCONFIG_ROTATION_IDENTITY,
      "Mtt stale 800x600 replaced by portrait desktop dimensions");
  Check(stale_mtt.modes.front().sourceMode.width == 800 &&
      original.modes[2].sourceMode.height == 1080,
      "mode request never changes original or available topology");
  auto resolved = requested;
  auto resolved_target = original.modes[1];
  resolved.modes.push_back(resolved_target);
  resolved.paths.front().targetInfo.targetModeInfoIdx = 1;
  Check(PrivacySizeMatches(resolved, primary_size), "matching applied desktop accepted");
  resolved.modes.front().sourceMode.width = 800;
  resolved.modes.front().sourceMode.height = 600;
  Check(!PrivacySizeMatches(resolved, primary_size), "silently lowered 800x600 mode rejected");
  Check(MakeOnlyTarget(stale_mtt.paths.front(), {0, 1080}, &requested) == ERROR_INVALID_DATA,
        "invalid requested desktop size rejected before apply");
  Check(original.modes.front().sourceMode.position.x == -1920, "source topology unmodified");
  const wchar_t match[] = L"unrelated\0rOoT\\mTtVdD\0\0";
  const wchar_t other[] = L"Root\\GameViewerIddDriver\0Root\\MttVDDFake\0\0";
  Check(MultiSzContainsExact(std::vector<wchar_t>(std::begin(match), std::end(match)),
      L"Root\\MttVDD"), "case-insensitive exact MTT hardware ID");
  Check(!MultiSzContainsExact(std::vector<wchar_t>(std::begin(other), std::end(other)),
      L"Root\\MttVDD"), "reject GameViewer and prefix/suffix matches");
  Check(!MultiSzContainsExact({L'X', L'Y'}, L"Root\\MttVDD"), "reject unterminated hardware ID");
  Check(JsonString(L"\\\\.\\DISPLAY1") == "\"\\\\\\\\.\\\\DISPLAY1\"", "escape display name JSON");
  Check(PrivacyDisplay::Inspect(nullptr) == ERROR_INVALID_PARAMETER, "inspect rejects null");
  Check(PrivacyDisplay::InspectStatus(nullptr) == ERROR_INVALID_PARAMETER,
      "compact inspect rejects null");
  Check(PrivacyDisplay::SetMttVddEnabled(true, nullptr) == ERROR_INVALID_PARAMETER,
      "toggle rejects null before touching PnP");
  Check(TargetFingerprint(original) == TargetFingerprint(SyntheticTopology()),
      "target fingerprint independent of windows");
  auto reordered = original;
  std::reverse(reordered.paths.begin(), reordered.paths.end());
  Check(TargetFingerprint(original) == TargetFingerprint(reordered),
      "target fingerprint independent of enumeration order");
  std::cout << "PASS: v1/v2 privacy serialization, window bounds, identity and topology tests\n";
}

void TestRestoredTopology() {
  using namespace bao_screen;
  auto expected = SyntheticTopology();
  expected.modes[2].sourceMode.width = 1080;
  expected.modes[2].sourceMode.height = 1920;
  expected.paths[1].targetInfo.rotation = DISPLAYCONFIG_ROTATION_ROTATE90;
  Check(RestoredTopologyMatches(expected, expected), "matching portrait dual display accepted");
  auto actual = expected;
  std::reverse(actual.paths.begin(), actual.paths.end());
  Check(RestoredTopologyMatches(expected, actual), "target enumeration order does not affect layout");
  std::swap(actual.modes[0], actual.modes[2]);
  actual.paths[0].sourceInfo.modeInfoIdx = 0;
  actual.paths[1].sourceInfo.sourceModeInfoIdx = 2;
  Check(RestoredTopologyMatches(expected, actual), "source mode enumeration order does not affect layout");
  // The snapshot already supports both classic and virtual-aware index fields.
  actual = expected;
  actual.paths[0].flags &= ~DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE;
  actual.paths[0].sourceInfo.modeInfoIdx = 0;
  actual.paths[0].targetInfo.modeInfoIdx = 1;
  Check(RestoredTopologyMatches(expected, actual), "equivalent classic mode indices accepted");
  std::vector<Snapshot> wrong_layouts;
  actual = expected;
  actual.modes[0].sourceMode.width = 1280;
  wrong_layouts.push_back(actual);
  actual = expected;
  actual.modes[2].sourceMode.height = 1080;
  wrong_layouts.push_back(actual);
  actual = expected;
  actual.modes[0].sourceMode.position.x += 100;
  wrong_layouts.push_back(actual);
  actual = expected;
  actual.modes[0].sourceMode.position.y = 0;
  wrong_layouts.push_back(actual);
  actual = expected;
  std::swap(actual.modes[0].sourceMode.position, actual.modes[2].sourceMode.position);
  wrong_layouts.push_back(actual);
  actual = expected;
  actual.paths[1].targetInfo.rotation = DISPLAYCONFIG_ROTATION_IDENTITY;
  wrong_layouts.push_back(actual);
  for (const auto& wrong : wrong_layouts) {
    Check(SameTargets(expected, wrong) && !RestoredTopologyMatches(expected, wrong),
        "same target IDs cannot hide wrong resolution, position, primary or rotation");
  }
  actual = expected;
  actual.paths[0].sourceInfo.sourceModeInfoIdx = 100;
  Check(!RestoredTopologyMatches(expected, actual), "invalid source index rejected before mode access");
  actual = expected;
  actual.paths.resize(1);
  Check(!RestoredTopologyMatches(expected, actual), "missing physical target rejected");
  expected.paths[0].targetInfo.refreshRate = {144000, 1000};
  expected.paths[1].targetInfo.refreshRate = {60000, 1000};
  actual = expected;
  actual.paths[0].targetInfo.refreshRate = {144, 1};
  actual.paths[1].targetInfo.refreshRate = {60, 1};
  Check(RestoredTopologyMatches(expected, actual), "equivalent 144Hz and 60Hz rational refresh rates accepted");
  actual.paths[0].targetInfo.refreshRate = {60, 1};
  Check(SameTargets(expected, actual) && !RestoredTopologyMatches(expected, actual),
      "144Hz primary silently lowered to 60Hz rejected");
  actual = expected;
  actual.paths[1].targetInfo.refreshRate = {0, 0};
  Check(!RestoredTopologyMatches(expected, actual), "missing restored rate cannot confirm saved 60Hz");
  expected.paths[0].targetInfo.refreshRate = {4000000000u, 3000000000u};
  actual = expected;
  actual.paths[0].targetInfo.refreshRate = {4, 3};
  Check(RestoredTopologyMatches(expected, actual), "refresh comparison uses 64-bit products");
  expected.paths[0].targetInfo.refreshRate = {0, 0};
  Check(RestoredTopologyMatches(expected, actual), "unspecified saved refresh permits resolved rate");
  std::cout << "PASS: restored resolution, position, primary, rotation, refresh and index compatibility\n";
}

void TestAlreadyRestoredTopology() {
  using namespace bao_screen;
  fake_displays = true;
  Snapshot expected = SyntheticTopology();
  for (bool lock_session : {false, true}) {
    queried_topology = expected;
    std::reverse(queried_topology.paths.begin(), queried_topology.paths.end());
    persisted_topology = queried_topology;
    query_calls = database_query_calls = lock_calls = 0;
    set_flags.clear();
    Check(RestoreTopologyIfNeeded(&expected, lock_session) == ERROR_SUCCESS &&
        query_calls == 2 && database_query_calls == 1 &&
        lock_calls == 0 && set_flags.empty(),
        "matching active and persisted layouts resume windows without lock or apply");
  }
  Snapshot queried;
  DISPLAYCONFIG_TOPOLOGY_ID topology = {};
  query_calls = 0;
  Check(Query(QDC_DATABASE_CURRENT | QDC_VIRTUAL_MODE_AWARE, &queried) ==
      ERROR_INVALID_PARAMETER &&
      Query(kQueryFlags, &queried, &topology) == ERROR_INVALID_PARAMETER &&
      query_calls == 0,
      "database queries require a topology ID pointer and active queries reject one");
  query_error = ERROR_ACCESS_DENIED;
  set_flags.clear();
  Check(RestoreTopologyIfNeeded(&expected, true) == ERROR_ACCESS_DENIED &&
      lock_calls == 0 && set_flags.empty(),
      "unknown current layout fails before applying or locking");
  query_error = ERROR_SUCCESS;
  persisted_topology = expected;
  persisted_topology.modes[0].sourceMode.width = 1280;
  query_calls = database_query_calls = 0;
  Check(RestoreTopologyIfNeeded(&expected, false) == ERROR_SUCCESS &&
      query_calls == 3 && database_query_calls == 1 && set_flags.size() == 2 &&
      (set_flags.back() & SDC_SAVE_TO_DATABASE) && lock_calls == 0,
      "matching active layout with different saved mode still applies and persists");
  persisted_topology = expected;
  database_query_error = ERROR_ACCESS_DENIED;
  query_calls = database_query_calls = 0;
  set_flags.clear();
  Check(RestoreTopologyIfNeeded(&expected, false) == ERROR_SUCCESS &&
      query_calls == 3 && database_query_calls == 1 && set_flags.size() == 2 &&
      (set_flags.back() & SDC_SAVE_TO_DATABASE) && lock_calls == 0,
      "unreadable database falls back to applying and saving the original layout");
  database_query_error = ERROR_SUCCESS;
  queried_topology = expected;
  queried_topology.modes[0].sourceMode.width = 1280;
  query_calls = database_query_calls = 0;
  set_flags.clear();
  Check(RestoreTopologyIfNeeded(&expected, false) == ERROR_BAD_CONFIGURATION &&
      query_calls == 3 && database_query_calls == 1 &&
      set_flags.size() == 2 && lock_calls == 0,
      "same targets with wrong physical mode still require apply and exact verification");
  fake_displays = false;
  std::cout << "PASS: only matching active and persisted displays resume window recovery\n";
}

void TestRecoveryFileLifetime() {
  using namespace bao_screen;
  fake_displays = true;
  const Snapshot expected = SyntheticTopology();
  queried_topology = expected;
  wchar_t directory[MAX_PATH] = {};
  wchar_t path[MAX_PATH] = {};
  Check(GetTempPathW(MAX_PATH, directory) != 0 &&
      GetTempFileNameW(directory, L"bpr", 0, path) != 0, "temporary recovery fixture");
  Handle file(CreateFileW(path, GENERIC_READ | GENERIC_WRITE | DELETE,
      FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
      FILE_ATTRIBUTE_TEMPORARY, nullptr));
  Check(file.valid(), "open temporary recovery fixture");
  const BYTE payload[] = {1, 2, 3, 4};
  DWORD written = 0;
  Check(WriteFile(file.get(), payload, sizeof(payload), &written, nullptr) &&
      written == sizeof(payload), "write pending snapshot fixture");
  query_calls = 0;
  Check(CompleteRestore(file.get(), expected, ERROR_TIMEOUT) == ERROR_TIMEOUT &&
      query_calls == 0,
      "incomplete window restore reports timeout");
  file.reset(INVALID_HANDLE_VALUE);
  Check(GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES,
      "incomplete window restore preserves snapshot for retry");
  file.reset(CreateFileW(path, GENERIC_READ | DELETE,
      FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr));
  Check(file.valid(), "reopen retained snapshot fixture");
  BYTE readback[sizeof(payload)] = {};
  DWORD read = 0;
  Check(ReadFile(file.get(), readback, sizeof(readback), &read, nullptr) &&
      read == sizeof(payload) && std::memcmp(payload, readback, sizeof(payload)) == 0,
      "retry retains the original snapshot bytes");
  persisted_topology = expected;
  database_query_error = ERROR_ACCESS_DENIED;
  set_error = ERROR_ACCESS_DENIED;
  Check(RestoreTopologyIfNeeded(&queried_topology, false) == ERROR_ACCESS_DENIED,
      "database query and apply failure propagate without completing recovery");
  database_query_error = set_error = ERROR_SUCCESS;
  file.reset(INVALID_HANDLE_VALUE);
  Check(GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES,
      "database query and apply failure preserve the original snapshot");
  file.reset(CreateFileW(path, GENERIC_READ | DELETE,
      FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr));
  Check(file.valid(), "reopen snapshot after database query and apply failure");
  Check(SameTargets(expected, queried_topology), "initial restored targets match");
  // Model a target change while RestorePrivacyWindows runs, after the first
  // target verification but before completing recovery.
  queried_topology.paths.resize(1);
  query_calls = 0;
  Check(CompleteRestore(file.get(), expected, ERROR_SUCCESS) == ERROR_BAD_CONFIGURATION &&
      query_calls == 1, "final query rejects topology changed during window restore");
  file.reset(INVALID_HANDLE_VALUE);
  Check(GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES,
      "changed final topology preserves snapshot");
  file.reset(CreateFileW(path, GENERIC_READ | DELETE,
      FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr));
  Check(file.valid(), "reopen snapshot after changed topology");
  queried_topology = expected;
  queried_topology.modes[0].sourceMode.width = 1280;
  Check(SameTargets(expected, queried_topology) &&
      CompleteRestore(file.get(), expected, ERROR_SUCCESS) == ERROR_BAD_CONFIGURATION,
      "same target IDs with wrong resolution do not retire snapshot");
  file.reset(INVALID_HANDLE_VALUE);
  Check(GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES,
      "wrong restored mode preserves snapshot");
  file.reset(CreateFileW(path, GENERIC_READ | DELETE,
      FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr));
  Check(file.valid(), "reopen snapshot after changed mode");
  query_error = ERROR_ACCESS_DENIED;
  Check(CompleteRestore(file.get(), expected, ERROR_SUCCESS) == ERROR_ACCESS_DENIED,
      "final query failure preserves recovery instead of deleting it");
  file.reset(INVALID_HANDLE_VALUE);
  Check(GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES,
      "query failure leaves the recovery file available for retry");
  file.reset(CreateFileW(path, GENERIC_READ | DELETE,
      FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr));
  Check(file.valid(), "reopen snapshot after final query failure");
  query_error = ERROR_SUCCESS;
  queried_topology = expected;
  query_calls = 0;
  Check(CompleteRestore(file.get(), expected, ERROR_SUCCESS) == ERROR_SUCCESS &&
      query_calls == 1,
      "completed window restore retires snapshot");
  file.reset(INVALID_HANDLE_VALUE);
  Check(GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES &&
      GetLastError() == ERROR_FILE_NOT_FOUND, "completed snapshot deleted after close");
  fake_displays = false;
  std::cout << "PASS: failed recovery retains snapshot until successful retry\n";
}

void TestApplyPersistence() {
  using namespace bao_screen;
  fake_displays = true;
  auto state = SyntheticTopology();
  for (bool allow_changes : {false, true}) {
    for (bool save : {false, true}) {
      set_flags.clear();
      Check(Apply(&state, allow_changes, save) == ERROR_SUCCESS && set_flags.size() == 2,
          "apply validates then applies supplied configuration");
      const UINT32 base = kSetFlags | (allow_changes ? SDC_ALLOW_CHANGES : 0);
      Check(set_flags[0] == (base | SDC_VALIDATE),
          "validation never saves configuration");
      Check(set_flags[1] == (base | SDC_APPLY | (save ? SDC_SAVE_TO_DATABASE : 0)),
          "recovery persists on apply while privacy remains temporary");
    }
  }
  fake_displays = false;
  std::cout << "PASS: restore persistence and temporary privacy apply flags\n";
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc == 2 && std::wstring(argv[1]) == L"--inspect") {
    std::string json;
    const DWORD error = bao_screen::PrivacyDisplay::Inspect(&json);
    if (error != ERROR_SUCCESS) { std::cerr << "inspect_error=" << error << '\n'; return 1; }
    std::cout << json << '\n';
    return 0;
  }
  if (argc != 1) { std::cerr << "Usage: privacy_display_test.exe [--inspect]\n"; return 2; }
  TestPureOperations();
  TestRestoredTopology();
  TestApplyPersistence();
  TestAlreadyRestoredTopology();
  TestRecoveryFileLifetime();
  return 0;
}
