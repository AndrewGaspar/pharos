#pragma once

#include <windows.h>
#include <wincrypt.h>
#include <cstdio>
#include <string>

#include "ports/anvil11_hdr_fg_sequence.h"

namespace anvil11::hdr_fg_capture {

inline bool text_file(const std::wstring& path, const std::string& text) {
  FILE* f = _wfopen(path.c_str(), L"wb");
  if (!f) return false;
  const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
  return fclose(f) == 0 && ok;
}

// Hash the bytes as captured, without including D3D's optional row padding.
inline bool write_pixels(FILE* f, const void* pixels, unsigned pitch, unsigned width, unsigned height, std::string& digest, unsigned pixel_bytes = 8) {
  HCRYPTPROV provider = 0;
  HCRYPTHASH hash = 0;
  const unsigned stride = width * pixel_bytes;
  bool ok = pitch >= stride &&
            CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT) &&
            CryptCreateHash(provider, CALG_SHA_256, 0, 0, &hash);
  for (unsigned y = 0; ok && y < height; ++y) {
    auto* row = static_cast<const BYTE*>(pixels) + size_t(y) * pitch;
    ok = fwrite(row, 1, stride, f) == stride && CryptHashData(hash, row, stride, 0);
  }
  BYTE bytes[32]{};
  DWORD length = sizeof(bytes);
  if (ok) ok = CryptGetHashParam(hash, HP_HASHVAL, bytes, &length, 0) && length == sizeof(bytes);
  if (hash) CryptDestroyHash(hash);
  if (provider) CryptReleaseContext(provider, 0);
  if (ok) {
    constexpr char hex[] = "0123456789abcdef";
    for (const auto value : bytes) {
      digest += hex[value >> 4];
      digest += hex[value & 15];
    }
  }
  return ok;
}

template <typename Shots>
bool save_manifest(const std::wstring& directory, const Group& group, const Shots& shots) {
  using std::to_string;
  std::string json = "{\"serial\":" + to_string(group.anchor.serial + 1) +
                     ",\"swapchain_epoch\":" + to_string(group.anchor.epoch) +
                     ",\"multiplier\":" + to_string(group.multiplier) +
                     ",\"source\":\"physical_d3d11_pre_present\",\"regions\":[],\"frames\":[";
  for (unsigned i = 0; i < group.size; ++i) {
    const auto& shot = shots[i];
    const auto& l = shot.leg;
    if (i) json += ',';
    json += "{\"serial\":" + to_string(l.serial) + ",\"kind\":\"" + (l.index ? "G" : "R") +
            "\",\"index\":" + to_string(l.index) + ",\"multiplier\":" + to_string(l.multiplier) +
            ",\"present_seq\":" + to_string(l.sequence) + ",\"swapchain_epoch\":" + to_string(l.epoch) +
            ",\"hud_path\":\"" + hdr::hud_name(l.hud) + "\",\"carrier_frame\":" + to_string(l.world) + ",\"result\":\"S_OK\",\"capture\":\"" +
            to_string(i) + ".json\",\"sha256\":\"" + shot.hash + "\"}";
  }
  const auto temp = directory + L"\\manifest.tmp";
  return text_file(temp, json + "]}\n") &&
         MoveFileW(temp.c_str(), (directory + L"\\manifest.json").c_str());
}

inline bool write_frame(const std::wstring& directory, unsigned index, const void* pixels, unsigned pitch,
                        unsigned width, unsigned height, std::string& hash) {
  const auto stem = directory + L"\\" + std::to_wstring(index);
  FILE* f = _wfopen((stem + L".raw").c_str(), L"wb");
  if (!f) return false;
  const bool ok = write_pixels(f, pixels, pitch, width, height, hash);
  if (fclose(f) || !ok) return false;
  const std::string meta = "{\"width\":" + std::to_string(width) + ",\"height\":" + std::to_string(height) +
      ",\"bytes_per_pixel\":8,\"row_bytes\":" + std::to_string(width * 8) +
      ",\"format\":97,\"color_space\":1000104002,\"dxgi_format\":10,\"dxgi_color_space\":1}\n";
  return text_file(stem + L".json", meta);
}

}  // namespace anvil11::hdr_fg_capture
