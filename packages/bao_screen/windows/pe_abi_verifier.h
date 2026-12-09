#ifndef BAO_SCREEN_WINDOWS_PE_ABI_VERIFIER_H_
#define BAO_SCREEN_WINDOWS_PE_ABI_VERIFIER_H_

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_set>

namespace bao_screen {
namespace pe_detail {

struct PeView64 {
  const BYTE* base = nullptr;
  size_t size = 0;
  const IMAGE_NT_HEADERS64* nt = nullptr;
  const IMAGE_SECTION_HEADER* sections = nullptr;
  WORD section_count = 0;
};

inline bool ParsePe64(const BYTE* buf, size_t size, PeView64* out) {
  if (!buf || !out || size < sizeof(IMAGE_DOS_HEADER)) return false;
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(buf);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return false;
  const size_t nt_off = static_cast<size_t>(dos->e_lfanew);
  if (nt_off > size || size - nt_off < sizeof(IMAGE_NT_HEADERS64)) return false;
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(buf + nt_off);
  if (nt->Signature != IMAGE_NT_SIGNATURE ||
      nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
    return false;
  }
  const size_t sec_off = nt_off + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) +
                         nt->FileHeader.SizeOfOptionalHeader;
  const size_t sec_bytes = static_cast<size_t>(nt->FileHeader.NumberOfSections) *
                           sizeof(IMAGE_SECTION_HEADER);
  if (sec_off > size || sec_bytes > size - sec_off) return false;
  out->base = buf;
  out->size = size;
  out->nt = nt;
  out->sections = reinterpret_cast<const IMAGE_SECTION_HEADER*>(buf + sec_off);
  out->section_count = nt->FileHeader.NumberOfSections;
  return true;
}

inline bool RvaToOffset(const PeView64& pe, DWORD rva, size_t min_bytes,
                        size_t* out_off) {
  if (rva == 0) return false;
  for (WORD i = 0; i < pe.section_count; ++i) {
    const auto& sec = pe.sections[i];
    const DWORD span = sec.Misc.VirtualSize > sec.SizeOfRawData
                           ? sec.Misc.VirtualSize
                           : sec.SizeOfRawData;
    if (rva >= sec.VirtualAddress && rva < sec.VirtualAddress + span) {
      const DWORD delta = rva - sec.VirtualAddress;
      if (delta >= sec.SizeOfRawData) return false;
      const size_t file_off = static_cast<size_t>(sec.PointerToRawData) + delta;
      if (file_off > pe.size || min_bytes > pe.size - file_off) return false;
      *out_off = file_off;
      return true;
    }
  }
  return false;
}

inline bool ReadCStringAtRva(const PeView64& pe, DWORD rva, std::string* out) {
  size_t off = 0;
  if (!RvaToOffset(pe, rva, 1, &off)) return false;
  const char* p = reinterpret_cast<const char*>(pe.base + off);
  const size_t max_len = pe.size - off;
  size_t len = 0;
  while (len < max_len && len < 512 && p[len] != '\0') ++len;
  if (len == max_len || len >= 512) return false;
  if (out) out->assign(p, len);
  return true;
}

inline bool CollectExports(const PeView64& pe,
                           std::unordered_set<std::string>* names,
                           DWORD* out_ord_base, DWORD* out_func_count) {
  const auto& dir =
      pe.nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
  if (dir.VirtualAddress == 0 || dir.Size < sizeof(IMAGE_EXPORT_DIRECTORY)) {
    return false;
  }
  size_t exp_off = 0;
  if (!RvaToOffset(pe, dir.VirtualAddress, sizeof(IMAGE_EXPORT_DIRECTORY),
                   &exp_off)) {
    return false;
  }
  const auto* exp =
      reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(pe.base + exp_off);
  if (exp->NumberOfNames > 65536) return false;
  if (out_ord_base) *out_ord_base = exp->Base;
  if (out_func_count) *out_func_count = exp->NumberOfFunctions;
  names->clear();
  if (exp->NumberOfNames == 0) return true;
  size_t names_off = 0;
  const size_t table_bytes = static_cast<size_t>(exp->NumberOfNames) * sizeof(DWORD);
  if (!RvaToOffset(pe, exp->AddressOfNames, table_bytes, &names_off)) {
    return false;
  }
  const auto* name_rvas = reinterpret_cast<const DWORD*>(pe.base + names_off);
  std::string sym;
  for (DWORD i = 0; i < exp->NumberOfNames; ++i) {
    if (!ReadCStringAtRva(pe, name_rvas[i], &sym)) return false;
    names->insert(sym);
  }
  return true;
}

}  // namespace pe_detail

// Statically verifies without LoadLibrary that plugin_pe is a 64-bit DLL
// matching engine_pe architecture, exports BaoScreenPluginCApiRegisterWithRegistrar,
// and every symbol it imports from flutter_windows.dll is exported by engine_pe.
inline bool VerifyPluginPeCompatibility(const BYTE* engine_buf,
                                        size_t engine_size,
                                        const BYTE* plugin_buf,
                                        size_t plugin_size) {
  pe_detail::PeView64 eng, plg;
  if (!pe_detail::ParsePe64(engine_buf, engine_size, &eng) ||
      !pe_detail::ParsePe64(plugin_buf, plugin_size, &plg)) {
    return false;
  }
  if (eng.nt->FileHeader.Machine != plg.nt->FileHeader.Machine) return false;

  std::unordered_set<std::string> plg_exports;
  if (!pe_detail::CollectExports(plg, &plg_exports, nullptr, nullptr) ||
      plg_exports.count("BaoScreenPluginCApiRegisterWithRegistrar") == 0) {
    return false;
  }

  std::unordered_set<std::string> eng_exports;
  DWORD ord_base = 0, func_count = 0;
  if (!pe_detail::CollectExports(eng, &eng_exports, &ord_base, &func_count)) {
    return false;
  }

  const auto& imp_dir =
      plg.nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (imp_dir.VirtualAddress == 0 ||
      imp_dir.Size < sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
    return false;
  }
  size_t imp_off = 0;
  if (!pe_detail::RvaToOffset(plg, imp_dir.VirtualAddress,
                              sizeof(IMAGE_IMPORT_DESCRIPTOR), &imp_off)) {
    return false;
  }

  bool found_flutter_import = false;
  for (size_t pos = imp_off;; pos += sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
    if (pos + sizeof(IMAGE_IMPORT_DESCRIPTOR) > plg.size) return false;
    const auto* desc =
        reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(plg.base + pos);
    if (desc->Name == 0 && desc->FirstThunk == 0) break;
    std::string dll_name;
    if (!pe_detail::ReadCStringAtRva(plg, desc->Name, &dll_name)) return false;
    if (_stricmp(dll_name.c_str(), "flutter_windows.dll") != 0) continue;
    found_flutter_import = true;
    const DWORD thunk_rva = desc->OriginalFirstThunk != 0
                                ? desc->OriginalFirstThunk
                                : desc->FirstThunk;
    size_t thunk_off = 0;
    if (!pe_detail::RvaToOffset(plg, thunk_rva, sizeof(IMAGE_THUNK_DATA64),
                                &thunk_off)) {
      return false;
    }
    for (size_t tpos = thunk_off;; tpos += sizeof(IMAGE_THUNK_DATA64)) {
      if (tpos + sizeof(IMAGE_THUNK_DATA64) > plg.size) return false;
      const auto* th =
          reinterpret_cast<const IMAGE_THUNK_DATA64*>(plg.base + tpos);
      if (th->u1.AddressOfData == 0) break;
      if (IMAGE_SNAP_BY_ORDINAL64(th->u1.Ordinal)) {
        const ULONGLONG ord = IMAGE_ORDINAL64(th->u1.Ordinal);
        if (ord < ord_base || ord >= static_cast<ULONGLONG>(ord_base) + func_count) {
          return false;
        }
      } else {
        std::string sym;
        const DWORD name_rva = static_cast<DWORD>(th->u1.AddressOfData) + 2;
        if (!pe_detail::ReadCStringAtRva(plg, name_rva, &sym) ||
            eng_exports.count(sym) == 0) {
          return false;
        }
      }
    }
  }
  return found_flutter_import;
}

}  // namespace bao_screen

#endif  // BAO_SCREEN_WINDOWS_PE_ABI_VERIFIER_H_
