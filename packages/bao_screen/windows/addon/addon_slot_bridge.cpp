#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <atomic>
#include <cstdint>
#include <string>
#include <thread>

namespace {

constexpr wchar_t kRegSubkey[] = L"Software\\BaoCode\\RemotePrivacy";
constexpr uint16_t kLoopbackPort = 47189;

std::wstring SelfDir() {
  wchar_t buf[MAX_PATH] = {};
  const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return {};
  std::wstring p(buf, n);
  const size_t s = p.find_last_of(L"\\/");
  return s == std::wstring::npos ? std::wstring() : p.substr(0, s);
}

DWORD ReadFlag(const wchar_t* name, DWORD def_val) {
  HKEY k = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegSubkey, 0, KEY_READ, &k) != ERROR_SUCCESS) return def_val;
  DWORD v = def_val, t = 0, cb = sizeof(v);
  if (RegQueryValueExW(k, name, nullptr, &t, reinterpret_cast<LPBYTE>(&v), &cb) != ERROR_SUCCESS || t != REG_DWORD) v = def_val;
  RegCloseKey(k);
  return v;
}

void WriteFlag(const wchar_t* name, DWORD v) {
  HKEY k = nullptr;
  if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegSubkey, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
    RegSetValueExW(k, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof(v));
    RegCloseKey(k);
  }
}

uint32_t PackFlags() {
  uint32_t m = 0;
  if (ReadFlag(L"Enabled", 1) != 0) m |= 1u;
  if (ReadFlag(L"LockOnExit", 1) != 0) m |= 2u;
  if (ReadFlag(L"AutoUnlock", 1) != 0) m |= 4u;
  return m;
}

void WriteStateJson(const std::wstring& dir) {
  const uint32_t m = PackFlags();
  std::string js = std::string("{\"enabled\":") + ((m & 1u) ? "true" : "false") +
                   ",\"lockOnExit\":" + ((m & 2u) ? "true" : "false") +
                   ",\"autoUnlock\":" + ((m & 4u) ? "true" : "false") + "}\n";
  const std::wstring tmp = dir + L"\\state.json.tmp";
  const std::wstring dst = dir + L"\\state.json";
  HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h != INVALID_HANDLE_VALUE) {
    DWORD w = 0;
    WriteFile(h, js.data(), static_cast<DWORD>(js.size()), &w, nullptr);
    CloseHandle(h);
    MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING);
  }
}

int ProbePluginAbi(const wchar_t* app_dir, const wchar_t* dll_path) {
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
  SetDllDirectoryW(app_dir);
  const std::wstring engine = std::wstring(app_dir) + L"\\flutter_windows.dll";
  HMODULE h_eng = LoadLibraryW(engine.c_str());
  if (!h_eng) return 2;
  HMODULE h_mod = LoadLibraryW(dll_path);
  if (!h_mod) return 3;
  FARPROC fn = GetProcAddress(h_mod, "BaoScreenPluginCApiRegisterWithRegistrar");
  return fn ? 0 : 4;
}

void OpenSettingsUi(const std::wstring& dir) {
  const std::wstring script = dir + L"\\BaoCodePrivacySettings.ps1";
  if (GetFileAttributesW(script.c_str()) == INVALID_FILE_ATTRIBUTES) return;
  std::wstring params = L"-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" + script + L"\" -Gui";
  ShellExecuteW(nullptr, L"open", L"pwsh.exe", params.c_str(), dir.c_str(), SW_HIDE);
}

void HandleClient(SOCKET client, const std::wstring& dir, std::atomic<uint32_t>* cached_flags) {
  char buf[2048] = {};
  const int n = recv(client, buf, sizeof(buf) - 1, 0);
  if (n > 0) {
    std::string req(buf, static_cast<size_t>(n));
    if (req.find(" /toggle?") != std::string::npos) {
      const bool val1 = req.find("val=1") != std::string::npos;
      if (req.find("key=enabled") != std::string::npos) WriteFlag(L"Enabled", val1 ? 1 : 0);
      else if (req.find("key=lockOnExit") != std::string::npos) WriteFlag(L"LockOnExit", val1 ? 1 : 0);
      else if (req.find("key=autoUnlock") != std::string::npos) WriteFlag(L"AutoUnlock", val1 ? 1 : 0);
      WriteStateJson(dir);
      cached_flags->store(PackFlags());
    } else if (req.find(" /open-config") != std::string::npos) {
      OpenSettingsUi(dir);
    }
    const uint32_t m = PackFlags();
    std::string body = std::string("{\"ok\":true,\"enabled\":") + ((m & 1u) ? "true" : "false") +
                       ",\"lockOnExit\":" + ((m & 2u) ? "true" : "false") +
                       ",\"autoUnlock\":" + ((m & 4u) ? "true" : "false") + "}";
    std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    send(client, resp.data(), static_cast<int>(resp.size()), 0);
  }
  closesocket(client);
}

}  // namespace

int wmain(int argc, wchar_t* argv[]) {
  if (argc >= 4 && wcscmp(argv[1], L"--probe-abi") == 0) {
    return ProbePluginAbi(argv[2], argv[3]);
  }
  const std::wstring dir = SelfDir();
  if (dir.empty()) return 1;
  if (argc >= 2 && wcscmp(argv[1], L"--sync-state") == 0) {
    WriteStateJson(dir);
    return 0;
  }
  HANDLE mtx = CreateMutexW(nullptr, TRUE, L"Local\\BaoCodePrivacySlotBridge");
  if (!mtx || GetLastError() == ERROR_ALREADY_EXISTS) return 0;

  WriteStateJson(dir);
  std::atomic<uint32_t> cached_flags{PackFlags()};
  std::atomic<bool> running{true};
  std::thread watcher([&]() {
    while (running.load()) {
      Sleep(3000);
      const uint32_t cur = PackFlags();
      if (cur != cached_flags.load()) {
        WriteStateJson(dir);
        cached_flags.store(cur);
      }
    }
  });
  watcher.detach();

  WSADATA wsa = {};
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
  SOCKET srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (srv == INVALID_SOCKET) return 1;
  BOOL excl = TRUE;
  setsockopt(srv, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
  sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(kLoopbackPort);
  inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
  if (bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(srv, 8) != 0) {
    closesocket(srv);
    return 1;
  }
  while (running.load()) {
    SOCKET c = accept(srv, nullptr, nullptr);
    if (c == INVALID_SOCKET) continue;
    HandleClient(c, dir, &cached_flags);
  }
  return 0;
}
