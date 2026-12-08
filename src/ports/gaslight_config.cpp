#include "ports/gaslight_config.h"

#include <windows.h>

#include <cstring>
#include <string>

#include "core/lab.h"
#include "core/log.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace gaslight {
namespace {
Config g_config;
bool g_loaded = false;

std::wstring ini_path() {
  wchar_t buf[MAX_PATH];
  GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), buf, MAX_PATH);
  std::wstring p = buf;
  return p.substr(0, p.find_last_of(L"\\/")) + L"\\gaslight.ini";
}

std::string read(const std::wstring& ini, const wchar_t* section, const wchar_t* key, const char* fallback) {
  wchar_t buf[256];
  std::wstring def(fallback, fallback + strlen(fallback));
  GetPrivateProfileStringW(section, key, def.c_str(), buf, 256, ini.c_str());
  std::string s;
  for (wchar_t* c = buf; *c; ++c) s += char(*c < 128 ? *c : '?');
  if (auto semi = s.find(';'); semi != std::string::npos) s.resize(semi);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
  return s;
}
}  // namespace

const Config& config() { return g_config; }

void reload_config() {
  const std::wstring ini = ini_path();
  Config c = g_config;
  if (!g_loaded) {
    // The recorder's hooks go in with the device, so [trace] is fixed from then on.
    std::string trace = read(ini, L"trace", L"enabled", "auto");
    c.trace = trace == "on" || trace == "1" || (trace == "auto" && aco::lab_active());
    ACO_LOG("config: [trace] enabled=%s: frame recorder %s", trace.c_str(), c.trace ? "on" : "off");
  }
  g_config = c;
  g_loaded = true;
}

std::string config_json() { return std::string("{\"trace\":") + (g_config.trace ? "true" : "false") + "}"; }
}  // namespace gaslight
