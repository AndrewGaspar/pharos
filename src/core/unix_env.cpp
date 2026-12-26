#include "core/unix_env.h"

#include <windows.h>

namespace aco {
namespace {
// GE-Proton omits some Unix variables, including XDG_RUNTIME_DIR, from the Windows environment.
std::string unix_env(const char* name) {
  // GE-Proton exposes the game's own Unix environment, including explicit removals
  // by the launcher. /proc/self may instead resolve to a shared wineserver.
  using GetUnixEnv = LONG(WINAPI*)(const char*, char*, unsigned int);
  static auto get_unix_env = reinterpret_cast<GetUnixEnv>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "__wine_get_unix_env"));
  if (get_unix_env) {
    char value[1024];
    return get_unix_env(name, value, sizeof value) == 0 ? value : "";
  }
  HANDLE f = CreateFileA("Z:\\proc\\self\\environ", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_EXISTING, 0, nullptr);
  if (f == INVALID_HANDLE_VALUE) return {};
  std::string all;
  char buf[4096];
  DWORD n = 0;
  while (ReadFile(f, buf, sizeof buf, &n, nullptr) && n > 0) all.append(buf, n);
  CloseHandle(f);
  std::string key = std::string(name) + "=";
  for (size_t p = 0; p < all.size();) {
    size_t e = all.find('\0', p);
    if (e == std::string::npos) e = all.size();
    if (all.compare(p, key.size(), key) == 0) return all.substr(p + key.size(), e - p - key.size());
    p = e + 1;
  }
  return {};
}

}  // namespace

std::string process_env(const char* name) {
  char buf[512];
  DWORD n = GetEnvironmentVariableA(name, buf, sizeof buf);
  if (n && n < sizeof buf) return std::string(buf, n);
  return unix_env(name);
}
}  // namespace aco
