// Build this standalone translation unit (it includes the module so pure
// serialization/path helpers remain private). Default tests never query/apply
// displays, toggle drivers, lock Windows, or access the production state file.
#include "../privacy_display.cpp"

#include <cstdlib>
#include <iostream>

namespace {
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

  for (const auto& path : original.paths) {
    Snapshot privacy;
    Check(MakeOnlyTarget(original, path, &privacy) == ERROR_SUCCESS, "build single target");
    Check(privacy.paths.size() == 1 && privacy.modes.size() == 2, "physical paths removed");
    Check(privacy.modes.front().sourceMode.position.x == 0 &&
          privacy.modes.front().sourceMode.position.y == 0, "privacy origin is zero");
    Check(ValidSnapshot(privacy), "single-target virtual/native indices valid");
    Check(SameTarget(path, privacy.paths.front()), "only selected target survives");
  }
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

void TestRecoveryFileLifetime() {
  using namespace bao_screen;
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
  Check(CompleteRestore(file.get(), ERROR_TIMEOUT) == ERROR_TIMEOUT,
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
  Check(CompleteRestore(file.get(), ERROR_SUCCESS) == ERROR_SUCCESS,
      "completed window restore retires snapshot");
  file.reset(INVALID_HANDLE_VALUE);
  Check(GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES &&
      GetLastError() == ERROR_FILE_NOT_FOUND, "completed snapshot deleted after close");
  std::cout << "PASS: failed recovery retains snapshot until successful retry\n";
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
  TestRecoveryFileLifetime();
  return 0;
}
