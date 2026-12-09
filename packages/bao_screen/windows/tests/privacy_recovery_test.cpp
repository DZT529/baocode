#include "host_state_policy.h"
#include "pe_abi_verifier.h"
// Pure recovery scheduling checks. Including the broker keeps its policy private;
// these tests do not start services, query/apply displays, or read recovery files.
#include "../secure_capture_broker.cpp"

#include <cstdlib>
#include <iostream>

namespace {
void Check(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    std::exit(1);
  }
}
}  // namespace

int main() {
  using namespace bao_screen;
  PrivacyGuard guard;
  guard.worker_image.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  guard.process.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  Check(!!guard.worker_image && !!guard.process, "worker lifetime test handles");
  const HANDLE image_handle = guard.worker_image.get();
  ReleaseIdlePrivacyWorkerImage(&guard);
  DWORD flags = 0;
  Check(guard.worker_image.get() == image_handle &&
            GetHandleInformation(image_handle, &flags),
        "running worker retains its image protection");
  guard.host_pid = 123;
  guard.owned_vdd = true;
  guard.recovery.StartAttempt(100);
  guard.process.reset();  // FinishPrivacy has consumed the worker's exit.
  ReleaseIdlePrivacyWorkerImage(&guard);
  SetLastError(ERROR_SUCCESS);
  Check(!guard.worker_image &&
            !GetHandleInformation(image_handle, &flags) &&
            GetLastError() == ERROR_INVALID_HANDLE,
        "exited worker releases its image handle");
  Check(guard.host_pid == 123 && guard.owned_vdd &&
            guard.recovery.attempts == 1 &&
            guard.recovery.retry_after == 1100,
        "releasing an exited image preserves recovery ownership and budget");
  guard.worker_image.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  Check(!!guard.worker_image, "failed launch image test handle");
  ReleaseIdlePrivacyWorkerImage(&guard);
  Check(!guard.worker_image, "failed launch without a process releases image");
  guard = PrivacyGuard();
  Check(!PrivacyRecoveryDue(guard, false, 100), "no pending snapshot");
  Check(PrivacyRecoveryDue(guard, true, 100),
        "pending snapshot without a process must recover");

  guard.process.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  Check(!!guard.process, "test event creation");
  Check(!PrivacyRecoveryDue(guard, true, 100),
        "a live guard must not be replaced");
  SetEvent(guard.process.get());
  Check(!PrivacyRecoveryDue(guard, true, 100),
        "an exited process must be consumed before replacement");
  guard.process.reset();

  guard.owned_vdd = true;
  guard.recovery.StartAttempt(100);
  Check(!PrivacyRecoveryDue(guard, true, 1099), "first retry delay");
  Check(PrivacyRecoveryDue(guard, true, 1100), "first retry becomes due");

  PrivacyGuard replacement;
  replacement.recovery = guard.recovery;
  replacement.owned_vdd = guard.owned_vdd;
  replacement.recovery.StartAttempt(1100);
  replacement.recovery.DeferAfterCompletion(4200);  // Failed launch elapsed.
  guard = std::move(replacement);  // No process was created by the failed launch.
  Check(guard.recovery.attempts == 2 && guard.owned_vdd,
        "failed replacement retains budget and VDD ownership");
  Check(!PrivacyRecoveryDue(guard, true, 5199),
        "delay survives a failed launch without a process");
  Check(PrivacyRecoveryDue(guard, true, 5200),
        "pending snapshot retries after a failed launch");

  guard.recovery.StartAttempt(5200);
  Check(guard.recovery.attempts == 3 &&
            !PrivacyRecoveryDue(guard, true, 15199) &&
            PrivacyRecoveryDue(guard, true, 15200),
        "recovery backs off after three fast attempts and remains retryable");
  guard.recovery.StartAttempt(15200);
  Check(guard.recovery.attempts == 3 &&
            !PrivacyRecoveryDue(guard, true, 25199) &&
            PrivacyRecoveryDue(guard, true, 25200),
        "repeated recovery failures keep the bounded backoff");
  guard.recovery.DeferAfterCompletion(40000);
  Check(!PrivacyRecoveryDue(guard, true, 49999) &&
            PrivacyRecoveryDue(guard, true, 50000),
        "a long-running failed worker gets a full cooldown after exit");
  guard.recovery = {};  // Explicit Stop starts a new budget.
  Check(PrivacyRecoveryDue(guard, true, 50000),
        "explicit stop permits a fresh recovery budget");
  guard = PrivacyGuard();  // Completed recovery clears pending ownership/budget.
  Check(!guard.owned_vdd && guard.recovery.attempts == 0 &&
            !PrivacyRecoveryDue(guard, false, 50000),
        "successful recovery clears the budget and ownership");
  {
    std::vector<BYTE> sealed;
    const wchar_t kSample[] = L"UnitTest-Sample-Secret-42!";
    Check(SealAutoUnlockPayload(L"S-1-5-21-100-200-300-1001", L"TestUser", L".",
                                kSample, wcslen(kSample), 0u, &sealed) ==
              ERROR_SUCCESS,
          "DPAPI seal succeeds in memory");
    AutoUnlockRecordHeader hdr;
    SecureWCharBuffer unsealed;
    Check(UnsealAutoUnlockPayload(sealed.data(), sealed.size(),
                                  L"S-1-5-21-100-200-300-1001", &hdr,
                                  &unsealed) == ERROR_SUCCESS &&
              wcscmp(unsealed.chars.data(), kSample) == 0,
          "DPAPI unseal round-trips matching SID");
    Check(UnsealAutoUnlockPayload(sealed.data(), sealed.size(),
                                  L"S-1-5-21-100-200-300-9999", &hdr,
                                  &unsealed) == ERROR_ACCESS_DENIED &&
              unsealed.chars.empty(),
          "DPAPI unseal rejects mismatched SID");
    sealed.back() ^= 0x5Au;
    Check(UnsealAutoUnlockPayload(sealed.data(), sealed.size(),
                                  L"S-1-5-21-100-200-300-1001", &hdr,
                                  &unsealed) != ERROR_SUCCESS,
          "DPAPI unseal rejects tampered ciphertext");

    SecureCaptureRequest req;
    req.command = SecureCaptureCommand::kAutoUnlockStatus;
    Check(ValidRequest(req), "auto-unlock status request valid");
    req.command = SecureCaptureCommand::kAutoUnlockSet;
    req.max_width = 0;
    Check(!ValidRequest(req), "empty auto-unlock secret rejected");
    req.max_width = 12;
    req.max_height = 0;
    Check(ValidRequest(req), "bounded auto-unlock secret accepted");
    req.max_width = 300;
    Check(!ValidRequest(req), "oversized auto-unlock secret rejected");
    req.max_width = 8;
    req.max_height = 2;
    Check(!ValidRequest(req), "invalid skipVerify flag value rejected");

    // Static PE64 import/export ABI compatibility verifier checks.
    {
      auto read_bin = [](const wchar_t* p, std::vector<BYTE>* out) {
        HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER sz = {};
        if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 64 * 1024 * 1024) {
          CloseHandle(h); return false;
        }
        out->resize(static_cast<size_t>(sz.QuadPart));
        DWORD got = 0;
        const BOOL ok = ReadFile(h, out->data(), static_cast<DWORD>(out->size()), &got, nullptr);
        CloseHandle(h);
        return ok != FALSE && got == out->size();
      };
      std::vector<BYTE> eng_pe, plg_pe;
      if (read_bin(L"D:\\AI\\BaoCode\\flutter_windows.dll", &eng_pe) &&
          read_bin(L"D:\\AI\\BaoCode\\bao_screen_plugin.dll", &plg_pe)) {
        Check(VerifyPluginPeCompatibility(eng_pe.data(), eng_pe.size(),
                                          plg_pe.data(), plg_pe.size()),
              "static PE verifier accepts real flutter_windows.dll + bao_screen_plugin.dll");
        std::vector<BYTE> bad_import = plg_pe;
        const char kNeedle[] = "FlutterDesktopPluginRegistrar";
        bool mutated = false;
        for (size_t i = 0; i + sizeof(kNeedle) < bad_import.size(); ++i) {
          if (std::memcmp(bad_import.data() + i, kNeedle, sizeof(kNeedle) - 1) == 0) {
            bad_import[i + 5] = 'X';
            mutated = true;
            break;
          }
        }
        Check(mutated && !VerifyPluginPeCompatibility(
                             eng_pe.data(), eng_pe.size(),
                             bad_import.data(), bad_import.size()),
              "static PE verifier rejects missing imported Flutter engine symbol");
        std::vector<BYTE> bad_export = plg_pe;
        const char kExp[] = "BaoScreenPluginCApiRegisterWithRegistrar";
        bool exp_mut = false;
        for (size_t i = 0; i + sizeof(kExp) < bad_export.size(); ++i) {
          if (std::memcmp(bad_export.data() + i, kExp, sizeof(kExp) - 1) == 0) {
            bad_export[i] = 'Z';
            exp_mut = true;
            break;
          }
        }
        Check(exp_mut && !VerifyPluginPeCompatibility(
                             eng_pe.data(), eng_pe.size(),
                             bad_export.data(), bad_export.size()),
              "static PE verifier rejects missing plugin C-API entry export");
      }
      const BYTE junk[32] = {1, 2, 3};
      Check(!VerifyPluginPeCompatibility(junk, sizeof(junk), junk, sizeof(junk)),
            "static PE verifier safely rejects non-PE buffers");
    }

    // Official app.so state/mobile.json fallback policy checks.
    Check(ParseMobileJsonControlAllowed(
              "{\"version\":2,\"enabled\":true,\"allowScreenView\":true,"
              "\"allowScreenControl\":true}"),
          "mobile.json allows control when enabled, view, and control are true");
    Check(!ParseMobileJsonControlAllowed(
              "{\"enabled\":true,\"allowScreenView\":true,"
              "\"allowScreenControl\":false}"),
          "mobile.json blocks auto-unlock in view-only mode");
    Check(!ParseMobileJsonControlAllowed(
              "{\"enabled\":false,\"allowScreenView\":true,"
              "\"allowScreenControl\":true}"),
          "mobile.json blocks auto-unlock when mobile link is disabled");
    Check(!ParseMobileJsonControlAllowed(
              "{\"enabled\":true,\"allowScreenView\":true,"
              "\"allowScreenControl\":false,\"phones\":[{\"name\":"
              "\"\\\"allowScreenControl\\\":true\",\"allowScreenControl\":true}]}"),
          "mobile.json ignores nested or string-embedded allowScreenControl");
    Check(!ParseMobileJsonControlAllowed("") &&
              !ParseMobileJsonControlAllowed("{corrupt"),
          "mobile.json fails closed on empty or malformed JSON");

    // Boundary & Unicode credential matrix: 1-char, CJK+symbols, max 256-char, 257-char reject.
    const std::wstring kSid = L"S-1-5-21-111-222-333-1001";
    const std::wstring kShort = L"7";
    const std::wstring kUnicode = L"BaoCode_隐私防窥#2026!αβγ";
    const std::wstring kMax256(256, L'Z');
    const std::wstring kTooLong257(257, L'X');
    for (const auto& candidate : {kShort, kUnicode, kMax256}) {
      std::vector<BYTE> blob;
      Check(SealAutoUnlockPayload(kSid, L"PC", L"DESKTOP-TVDB3B9",
                                  candidate.c_str(), candidate.size(),
                                  kAutoUnlockFlagSkipVerify, &blob) == ERROR_SUCCESS,
            "DPAPI seal accepts valid boundary/Unicode secret");
      AutoUnlockRecordHeader out_hdr;
      SecureWCharBuffer out_sec;
      Check(UnsealAutoUnlockPayload(blob.data(), blob.size(), kSid, &out_hdr,
                                    &out_sec) == ERROR_SUCCESS &&
                (out_hdr.flags & kAutoUnlockFlagSkipVerify) != 0 &&
                std::wstring(out_hdr.domain) == L"DESKTOP-TVDB3B9" &&
                std::wstring(out_sec.chars.data()) == candidate,
            "DPAPI unseal preserves exact Unicode secret, flags, and domain");
    }
    {
      std::vector<BYTE> bad_blob;
      Check(SealAutoUnlockPayload(kSid, L"PC", L".", L"", 0, 0, &bad_blob) ==
                ERROR_INVALID_PARAMETER,
            "0-length secret rejected");
      Check(SealAutoUnlockPayload(kSid, L"PC", L".", kTooLong257.c_str(),
                                  kTooLong257.size(), 0, &bad_blob) ==
                ERROR_INVALID_PARAMETER,
            "257-char secret rejected");
    }

    wchar_t tmp_dir[MAX_PATH] = {};
    const DWORD tlen = GetTempPathW(MAX_PATH, tmp_dir);
    Check(tlen > 0 && tlen < MAX_PATH, "temp path available");
    const std::wstring atomic_test_path =
        std::wstring(tmp_dir) + L"baocode-atomic-secret-" +
        std::to_wstring(GetCurrentProcessId()) + L".bin";
    const BYTE v1[] = {1, 2, 3, 4, 5};
    const BYTE v2[] = {9, 8, 7};
    DeleteFileW(atomic_test_path.c_str());
    // Note: setting owner to BA/SY requires elevation; test atomic write when elevated,
    // or verify clean failure without leaving .tmp residue when non-elevated.
    const bool wrote1 = WriteRestrictedBlobAtomic(atomic_test_path, v1, sizeof(v1));
    Check(GetFileAttributesW((atomic_test_path + L".tmp").c_str()) ==
              INVALID_FILE_ATTRIBUTES,
          "atomic writer leaves no .tmp residue");
    if (wrote1) {
      Check(WriteRestrictedBlobAtomic(atomic_test_path, v2, sizeof(v2)),
            "atomic overwrite succeeds");
      std::vector<BYTE> read_back;
      Check(ReadAutoUnlockFileBytes(atomic_test_path, &read_back) == ERROR_SUCCESS &&
                read_back.size() == sizeof(v2) &&
                std::memcmp(read_back.data(), v2, sizeof(v2)) == 0,
            "atomic overwrite replaces exact payload");
      DeleteFileW(atomic_test_path.c_str());
    }
  }
  std::cout << "privacy_recovery_test=pass\n";
  return 0;
}
