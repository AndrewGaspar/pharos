#pragma once
#include <string>

namespace aco {
// An environment variable from Windows or, for variables Wine omits, its Unix environment. "" when unset.
std::string process_env(const char* name);
}  // namespace aco
