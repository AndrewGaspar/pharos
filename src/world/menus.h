#pragma once

struct IDXGISwapChain;

namespace aco {

// Odyssey's menus for a phone (direction C, docs/MENUS.md): Aegis reads the menu page on top of
// the game's page stack, hides the game's widgets, draws its own game-styled, touch-sized screen
// (ui/menus.h) and drives the page through the game's own calls on the game's UI thread.
//
// Built so far: Yes/No dialogs (Travel, Apply settings) and the pause menu. Used only when
// [touch] menu_cards is on and a phone that presses items and scrolls groups streams (its
// viewport says "items" and "groups"); otherwise the game's own UI stays. Every address is
// checked against ACOdyssey.exe 1.5.6 (code bytes and vtables); on a mismatch nothing is hooked.
//
// Lab verb `menu` (docs/MENUS.md, "Lab verb"): the page stack, the top page's fields, the Discovery
// Tour's tours and categories, back, answer, hide, and `menu cards ...`.
void menus_init();                         // DllMain, after lab_init and quiver_init
void menus_on_present(IDXGISwapChain* sc);  // Present, after the dialogue cards
// Aegis draws a Yes/No (Travel's) over the map tab in a portrait window: world/dialog_pan.cpp keeps
// the game's portrait frame for it rather than the 16:9 one its other menu screens take.
bool menus_portrait_map_confirm();

}  // namespace aco
