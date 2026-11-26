#pragma once
// Odyssey's localised strings by id, through the game's own lookup (ACOdyssey.exe 1.5.6, RVA 0x18e4730;
// docs/DIALOGUE.md §7, "Ids to text").
//
// Many of the game's view models hold string ids (u32) rather than text: the Learn More page's
// titles and transcript, the tour panel. loc_text resolves one in the game's current language.
//
// - The game's function is `bool lookup(const uint32_t* id, wchar_t** out, bool)`: it stores a
//   pointer to a NUL-terminated UTF-16 buffer that the engine allocated. Aegis copies the text and
//   keeps the buffer (one small buffer per id, once: results are cached), rather than call the
//   engine's allocator to free it.
// - Callable from any thread: the lookup takes the localisation manager's own lock. Checked live from
//   a lab verb's thread (not the game's) for three ids, all resolved (aegis-touch2 r2).
// - Cached per id. A language change is noticed within a few seconds: every 5 s one cached id is
//   looked up again, and a different text drops the cache.
// - The function's first 24 bytes are checked once; on a mismatch (another game version) every
//   call returns empty and nothing is called.

#include <cstdint>
#include <string>

namespace aco {

// The text for `id` (empty if unknown, id 0 or 0xffffffff, or the lookup is unavailable).
std::u16string loc_text(uint32_t id);
std::string loc_text_utf8(uint32_t id);
bool loc_available();  // the lookup's code matched
void loc_reset();      // drop the cache

}  // namespace aco
