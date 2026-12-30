#include "neural/pairs.h"

#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <vector>

#include "core/lab.h"
#include "core/log.h"

namespace aco::neural {
namespace {
using Microsoft::WRL::ComPtr;
std::mutex g_mutex;
int g_left = 0, g_set = 0, g_number = 0;
unsigned long long g_passes = 0;
double g_part[4] = {0, 0, 1, 1};
// Render thread only.
ComPtr<ID3D11Texture2D> g_copy[2];  // before | after
D3D11_TEXTURE2D_DESC g_desc{};
bool g_open = false;

std::string pairs_verb(const std::vector<std::string>& a, bool& ok) {
  std::lock_guard lock(g_mutex);
  if (!a.empty()) {
    const int n = atoi(a[0].c_str());
    double part[4] = {0, 0, 1, 1};
    if (a.size() == 5)
      for (int i = 0; i < 4; ++i) part[i] = atof(a[i + 1].c_str());
    if (n < 1 || n > 2000 || (a.size() != 1 && a.size() != 5) || !(part[0] >= 0 && part[1] >= 0 && part[2] <= 1 && part[3] <= 1 && part[0] < part[2] && part[1] < part[3]))
      return lab_error(ok, "neural-pairs COUNT (1 to 2000) [LEFT TOP RIGHT BOTTOM], shares of the picture");
    if (g_left) return lab_error(ok, "the last set isn't finished");
    std::copy(part, part + 4, g_part);
    g_left = n, g_number = 0, ++g_set;
  }
  char text[120];
  snprintf(text, sizeof(text), "{\"left\":%d,\"set\":%d,\"written\":%d,\"passes\":%llu}", g_left, g_set, g_number, g_passes);
  return text;
}

bool write(ID3D11DeviceContext* ctx, ID3D11Texture2D* from, const std::wstring& path, const double (&part)[4]) {
  D3D11_MAPPED_SUBRESOURCE m{};
  if (FAILED(ctx->Map(from, 0, D3D11_MAP_READ, 0, &m))) return false;
  const UINT x0 = UINT(part[0] * g_desc.Width), y0 = UINT(part[1] * g_desc.Height), x1 = std::max(x0 + 1, UINT(part[2] * g_desc.Width)),
             y1 = std::max(y0 + 1, UINT(part[3] * g_desc.Height));
  const UINT w = std::min(x1, g_desc.Width) - x0, h = std::min(y1, g_desc.Height) - y0;
  std::vector<unsigned char> rgb(size_t(w) * h * 3);
  auto* to = rgb.data();
  for (UINT y = 0; y < h; ++y) {
    auto* line = static_cast<const unsigned char*>(m.pData) + size_t(y0 + y) * m.RowPitch + size_t(x0) * 4;
    for (UINT x = 0; x < w; ++x, line += 4) *to++ = line[0], *to++ = line[1], *to++ = line[2];
  }
  ctx->Unmap(from, 0);
  FILE* f = _wfopen(path.c_str(), L"wb");
  if (!f) return false;
  fprintf(f, "P6\n%u %u\n255\n", w, h);
  const bool all = fwrite(rgb.data(), 1, rgb.size(), f) == rgb.size();
  return fclose(f) == 0 && all;
}
}  // namespace

void pairs_init() {
  static const bool once = (lab_verb("neural-pairs", pairs_verb), true);
  (void)once;
}

void pairs_before(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* picture) {
  g_open = false;
  {
    std::lock_guard lock(g_mutex);
    if (!g_left) {
      g_copy[0].Reset(), g_copy[1].Reset();
      return;
    }
  }
  D3D11_TEXTURE2D_DESC d;
  picture->GetDesc(&d);
  if (!g_copy[0] || !g_copy[1] || g_desc.Width != d.Width || g_desc.Height != d.Height || g_desc.Format != d.Format) {
    g_desc = d;
    d.Usage = D3D11_USAGE_STAGING, d.BindFlags = 0, d.MiscFlags = 0, d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (auto& c : g_copy)
      if (FAILED(dev->CreateTexture2D(&d, nullptr, c.ReleaseAndGetAddressOf()))) return;
  }
  ctx->CopyResource(g_copy[0].Get(), picture);
  g_open = true;
}

void pairs_after(ID3D11DeviceContext* ctx, ID3D11Texture2D* picture, bool ran, const PairNote& n) {
  if (!ran) return;
  std::unique_lock lock(g_mutex);
  ++g_passes;
  if (!g_open || !g_left) return;
  const int set = g_set, number = g_number;
  double part[4];
  std::copy(g_part, g_part + 4, part);
  const auto pass = g_passes;
  lock.unlock();  // the verb answers while the files are written
  g_open = false;
  ctx->CopyResource(g_copy[1].Get(), picture);
  const std::wstring dir = out_dir() + L"\\pairs";
  CreateDirectoryW(dir.c_str(), nullptr);
  bool ok = true;
  for (int i = 0; i < 2; ++i) {
    wchar_t name[48];
    swprintf(name, 48, L"\\%03d-%04d-%ls.ppm", set, number, i ? L"on" : L"off");
    ok = write(ctx, g_copy[i].Get(), dir + name, part) && ok;
  }
  if (FILE* f = _wfopen((dir + L"\\list.txt").c_str(), L"a")) {
    fprintf(f, "%03d-%04d pass %llu eye %d preset %d style %u%s%s\n", set, number, pass, n.eye, n.preset, n.style, n.reset ? " reset" : "", n.video ? " video" : "");
    fclose(f);
  }
  lock.lock();
  ++g_number, --g_left;
  if (!ok) g_left = 0;
  if (!g_left) ACO_LOG("neural: set %03d of pairs: %d written%s", set, g_number, ok ? "" : ", then the disk or the card refused");
}

}  // namespace aco::neural
