#include "world/menus.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/config.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/quiver.h"
#include "core/screen.h"
#include "core/vswap.h"
#include "stereo/stereo.h"
#include "ui/menus.h"
#include "world/loc.h"
#include "world/map_touch.h"
#include "world/menus_ext.h"

namespace aco {
namespace {

// ACOdyssey.exe 1.5.6 RVAs (docs/MENUS.md). Static RE of an image dump; type names from the
// engine's TypeInfo records. Marked (live) once checked in the lab.
constexpr uintptr_t kHubPtr = 0x59ee838;  // the UI page hub (vtable 0x41c6dd0): the page stacks
constexpr size_t kStackA = 0x288, kStackACount = 0x290;  // main stack: handle* array, count = u32 >> 17
constexpr size_t kStackB = 0x294, kStackBCount = 0x29c;  // the second stack (packed: 4-aligned), on top when non-empty
constexpr uintptr_t kHubVt = 0x41c6dd0;
constexpr uintptr_t kMenuManagerPtr = 0x59eeae0;  // MenuManagerGame*
constexpr uintptr_t kMenuManagerGameVt = 0x442d508;
constexpr unsigned kMgrUpdateSlot = 25;            // MenuManager::Update (vtable +0xc8)
constexpr uintptr_t kMgrUpdate = 0x2f32680;        // MenuManagerGame's override; runs every page's update
constexpr size_t kPageEntity = 0xc0, kPageState = 0xe8, kPageVm = 0x100;  // page fields (state 3 = active)
constexpr unsigned kPageBackSlot = 28;             // page->vtbl[28](page): back (queues the pop)

constexpr uintptr_t kPausePageVt = 0x4449580, kPauseVmVt = 0x4449730;
constexpr uintptr_t kPauseBack = 0x2ed0390;        // PausePage's back: the base's, unless a transition is pending
// PausePage is the pause of a tour in progress: the tour runs as a Story Creator story underneath.
// (vm) Quit Tour (+0xc8): a Yes/No whose Yes ends the story and pushes page hash 0xeb7294e2 =
// CRC32("UGCQuestResultPage"), the "STORY CANCELLED" screen with Rating and Tags (static; seen on the
// person's phone, 2026-11-26 19:36: Yes led to UGCQuestResultPage). It is not Quit to Title Screen.
constexpr uintptr_t kPauseQuitTour = 0x2f08810;
// (vm) the delegate at +0x20: a Yes/No whose Yes calls the game-flow manager's (0x59ee598) slot 30
// (+0xf0). Probably the game's own Quit to Title Screen (static: low). The lab verb `menu pause cmd20`
// opens its Yes/No so that its text can be read; the phone doesn't offer it until that is known.
constexpr uintptr_t kPauseCmd20 = 0x2f089a0;
constexpr size_t kPauseCmd20Off = 0x20;
// The story's end screen ("STORY CANCELLED", or the end of a tour): Rating, Tags and the legends
// Esc EXIT STORY, F1 RESTART, F2 REPORT. The type from the engine's TypeInfo; the top page after Quit
// Tour on the person's phone (2026-11-26 19:36).
constexpr uintptr_t kStoryResultVt = 0x44527c0;  // UGCQuestResultPage
constexpr uintptr_t kPauseQuitDesktop = 0x2efff90; // (vm) the "quit to desktop" Yes/No (static: medium-high)
// (vm) a menu transition to OptionsPage: it writes MenuManagerGame's request (+0x4a8 = 0xde9bfe2f,
// CRC32("OptionsPage"), +0x49c = 1). Static: high (page hashes are the CRC32 of the type's name).
constexpr uintptr_t kPauseOptions = 0x2f05d10;

// The pause menu of the Discovery Tour (and the story's Animus menu) is a BladePage (live, touch-dt
// r33: Esc in the tour). Its view model lists the rows as BladeItemViewModels: label id (+0x70),
// the page hash they open (+0x78: OptionsPage, CreditsPage, ...), enabled (+0x7c). A row's own
// callback (2f05e30, item) pushes its page; Quit to Desktop is the view model's command (+0xb8,
// 0x2efff90, the same function as PausePage's); back (slot 28, 0x2ecfce0) resumes the game.
constexpr uintptr_t kBladePageVt = 0x4435700, kBladeVmVt = 0x4435990, kBladeItemVt = 0x44358b0;
constexpr size_t kBladeItems = 0x128, kBladeItemsCount = 0x130;  // handle* array, count = u32 >> 17 (live: 3)
constexpr size_t kBladeItemLabel = 0x70, kBladeItemPage = 0x78, kBladeItemEnabled = 0x7c;
constexpr uintptr_t kBladeActivate = 0x2f05e30, kBladeBack = 0x2ecfce0;
// String ids of labels the layout supplies (live r33, through loc_text and the text components).
constexpr uint32_t kLocContinue = 546916, kLocQuitDesktop = 2400961, kLocDiscoveryTour = 2476215;

// The tour menu (Tab in the tour) is a MainMenuPage: SuperPage's layout, its current tab's page
// through a handle pointer at +0x178 (live r35: DiscoveryToursPage on Tours, DiscoveryCustomization-
// Page on Characters). The Tours page holds its view model at +0x150 (a plain pointer), and a stack
// of opened category lists at +0x128 (count +0x130 >> 17). The view model: the featured tour's item
// (+0x20, handle pointer) and the list's items (+0x60, count +0x68 >> 17). An item: its title id
// (+0x40, -1 for Options), flags (+0x48), a category's done and total (+0x68, +0x6c), a tour's
// category title id (+0x68). Its primary call is its vtable slot 26 (+0xd0): a category opens its
// tours, a tour asks to travel there, Options opens the options (static, fork C).
constexpr uintptr_t kTourMenuVt = 0x4432ea0, kToursPageVt = 0x44425a0, kToursVmVt = 0x4441280;
constexpr size_t kTmChild = 0x178, kToursVm = 0x150, kToursStack = 0x128, kToursStackCount = 0x130;
constexpr size_t kTvFeatured = 0x20, kTvItems = 0x60, kTvItemsCount = 0x68;
constexpr size_t kItTitle = 0x40, kItFlags = 0x48, kItDone = 0x68, kItTotal = 0x6c, kItCategory = 0x60;
constexpr unsigned kItemPrimarySlot = 26;
struct ItemType {
  uintptr_t vt, primary;
};
const ItemType kItemTypes[] = {
    {0x4441190, 0x2f00fc0},  // DiscoveryCategoryViewModel: open the category's tours
    {0x4441428, 0x2eff640},  // a tour: Go to Tour (the Travel Yes/No)
    {0x44416e0, 0x2eff470},  // DiscoveryOptionItemViewModel: the options
    {0x4440658, 0x2f00fc0},  // the Character category: open its list
    {0x4440bf8, 0x2f00fc0},  // the Mount category
    {0x4440760, 0x2eff450},  // a character: select it
    {0x4440d00, 0x2eff450},  // a mount: select it
};
// A category's list of tours (live r35): the Tours page's stack +0x128 holds handle pointers to
// DiscoveryContentPageViewModels: the title id (+0x28), the tours' items (+0x68, count +0x70 >> 17).
// A tour's item: its title id (+0x40) and its tour (+0x60, handle pointer; done at the tour's +0x5c).
constexpr uintptr_t kContentVmVt = 0x443fc08, kTourItemVt = 0x4441428;
// The Characters tab (live r42): DiscoveryCustomizationPage, with its own stack of opened lists at
// +0x128 (as the Tours page) and its view model at +0x168 (a plain pointer; 0x4440590) holding the
// Character and Mount categories (+0x20, count +0x28 >> 17; title ids at +0x40). An opened category is
// the same DiscoveryContentPageViewModel, its items DiscoveryCustomizationCharacterEntryViewModels
// (or the mount's), title id at +0x40; an entry's primary call (slot 26, 0x2eff450) selects it.
constexpr uintptr_t kCustomPageVt = 0x4440a10, kCustomVmVt = 0x4440590, kControlsPageVt = 0x443fd30;
constexpr size_t kCustomVm = 0x168, kCvmCats = 0x20, kCvmCatsCount = 0x28;
constexpr uintptr_t kCharEntryVt = 0x4440760, kMountEntryVt = 0x4440d00, kCharCatVt = 0x4440658, kMountCatVt = 0x4440bf8;
constexpr size_t kCvTitle = 0x28, kCvItems = 0x68, kCvItemsCount = 0x70, kTourDone = 0x5c;
// An item's flags byte (+0x48, kItFlags), from the setters in DiscoveryContentItemViewModel's
// reflection table (static: each setter flips one bit and notifies the property's hash):
// IsLocked 1 (0x2f22000), IsCompleted 2, IsSelected 4 (0x2f22500), IsSuggested 8, IsAvailable 0x10, IsNew 0x20.
// A character entry (static, 0x2ed8c20 when the list is built by 0x2f08e80): IsAvailable is its
// DiscoveryCharacter's unlock state, IsLocked its inverse. IsSelected is the current choice: the
// entry's refresh (slot 29: 0x2f0f9b0 for a character, 0x2f0fa50 for a mount) sets it when the
// entry's character (+0x68) is the one the page's owner holds (+0x140; a mount +0x138). The
// select (slot 26 -> the delegate at +0x70: 0x2ef4170 for a character) stores the entry's
// character there and refreshes every entry, so the bit reads back at once. It does not check
// IsLocked: the game's layout keeps a locked entry's button from pressing.
constexpr uint8_t kItLocked = 0x01, kItSelected = 0x04;
constexpr uint32_t kLocGoToTour = 0;  // the card's "GO TO TOUR" is a resolved string in the card, not an id
constexpr uint32_t kLocSuggested = 100016466, kLocTours = 100016469, kLocOptions = 663085;

// Options (static, fork B, from the view models' reflection tables). OptionsPage's view model
// (OptionsPageViewModel, 0x4437cc8) lists its sections (+0x258, count +0x260 >> 17); a section
// (OptionsSectionViewModel) its title id (+0x7c), options (+0x58, count +0x60 >> 17) and
// subsections (+0x30, count +0x38 >> 17; each with options at +0x20, count +0x28 >> 17). An option
// (OptionViewModel and its families): label id +0x120, description id +0x124, waits for Apply
// +0x15e, hidden +0x168. Values by family: a switch's byte at +0x2bc; a float at +0x298 (min, max,
// step +0x29c..+0x2a4); a byte at +0x298 (min, max +0x299, +0x29a); an int at +0x298 (min, max
// +0x29c, +0x2a0); a list's choice through its container at +0x298 (index +0x2c0, choices +0x2c4,
// count +0x2cc >> 17, each a TextualOption with its label at +0x20). The data-binding setters of
// "Value" (hash 0xdcb67730) set, apply and refresh, as the game's own slider or switch does.
constexpr uintptr_t kOptionsPageVt = 0x4433c58, kOptionsVmVt = 0x4437cc8;
constexpr size_t kOvSections = 0x258, kOvSectionsCount = 0x260;
constexpr size_t kOsTitle = 0x7c, kOsOptions = 0x58, kOsOptionsCount = 0x60, kOsSubs = 0x30, kOsSubsCount = 0x38;
constexpr size_t kOpLabel = 0x120, kOpDesc = 0x124, kOpDeferred = 0x15e, kOpHidden = 0x168;
enum class OptFamily : uint8_t { Other, Bool, Float, Byte, Int, List };
OptFamily opt_family(uintptr_t vt) {
  switch (vt) {
    case 0x4436488: case 0x443b7b8: case 0x443a8a8: case 0x4439020: case 0x443a008: case 0x443a118:
    case 0x4436728: case 0x443b5a0: case 0x4439bb8: case 0x4432b18: case 0x443b160: case 0x4439768:
    case 0x4444a58:
      return OptFamily::Bool;
    case 0x4436378: case 0x443a7a0: case 0x4439aa0: return OptFamily::Float;
    case 0x4436270: case 0x4437928: return OptFamily::Byte;
    case 0x4436168: case 0x4438930: case 0x443a330: case 0x443a438: case 0x4438a38: case 0x443a5d0:
    case 0x4439f00: case 0x443b058:
      return OptFamily::Int;
    case 0x4432718: case 0x4438b40: case 0x4439cc8: case 0x4439650: case 0x4437150: case 0x4439130:
    case 0x4438080: case 0x4437e58: case 0x4438d18: case 0x443b270: case 0x4437370: case 0x443aca8:
    case 0x4438ef8: case 0x4439438: case 0x4437038: case 0x443af48: case 0x4437f68: case 0x4437260:
    case 0x443a9c0: case 0x4438640: case 0x4436e10: case 0x4442d10: case 0x4438528: case 0x44376c0:
    case 0x4437808: case 0x4439990: case 0x44375a0: case 0x4436f28: case 0x443ab98:
      return OptFamily::List;
    default: return OptFamily::Other;
  }
}

// The families' "Value" setters (the data binding's, as the game's widgets call them): set the
// value, notify, apply the setting and refresh the page (static; checked live, docs/MENUS.md).
constexpr uintptr_t kSetBool = 0x2f277a0, kSetFloat = 0x2f27860, kSetByte = 0x2f27920, kSetInt = 0x2f279c0;
constexpr uintptr_t kSetIndex = 0x18a85c0;  // a list's container (vm + 0x298): select choice n
constexpr uintptr_t kOptionsBack = 0x2ed0360;  // OptionsPage's back (vtable slot 28, live r39): leaves or asks to apply
// Quick settings: the options a phone player touches, by their label ids (live r39; the same in
// every language). A section starts at each title.
struct QuickOption {
  uint32_t label;
  const char32_t* section;  // starts a section ("" = continues)
};
const QuickOption kQuick[] = {
    {456235, U"Screen"},      // Brightness (byte 0..10)
    {456237, U"Subtitles"},   // Subtitle Display (switch)
    {2020172, U""},           // Subtitle Speaker Name (switch)
    {2447960, U""},           // Dialog Text Size (list)
    {2447961, U""},           // Dialog Text Background (list)
    {2419363, U"Sound"},      // Voice Volume (float 0..1)
    {456230, U""},            // Music Volume
    {456231, U""},            // Sound FX Volume
};
constexpr uint32_t kLocOptionsTitle = 880588;

// The title and main menu (live r33, r46): TitleScreenPage (vtable 0x444f860), its view model
// TitleScreenViewModel (0x4450bd8) at the page's +0x100 (a handle pointer). The view model holds a
// command per entry, each a 0x38-byte delegate (vtable 0x41ccfd0): +0x10 the view model, +0x18 the
// function, which the game calls as fn(vm) (live r46 dump; static: the functions read the view model
// at +0x358 and +0x3eb). What each opens (static, docs/MENUS.md): the page hashes they push are the
// CRC32 of the page's type name.
constexpr uintptr_t kTitlePageVt = 0x444f860, kTitleVmVt = 0x4450bd8, kDelegateVt = 0x41ccfd0;
constexpr size_t kDelegateObj = 0x10, kDelegateFn = 0x18;
struct TitleCmd {
  uint16_t off;          // the delegate in the view model
  uintptr_t fn;          // its function
  uint32_t label;        // the row's string id (0: the fallback)
  const char32_t* name;  // English, until the id is known
  uint8_t role;          // 0 a row, 1 a row the game shows focused at rest (gold; none, live r10), 2 the ghost (Quit to Desktop)
  bool chevron;          // opens a page
};
// The game's own order, top to bottom (aegis-touch2 r10: Continue, New Game, Load Game, The Fate of
// Atlantis, Discovery Tour, Store, Benchmark, My Stories, Options, Ubisoft Club, Quit to Desktop),
// all as equal rows; portrait stacks them from the bottom in the same order. The game shows no entry
// focused until the pointer or a pad moves, so none is gold. Store, Benchmark, Ubisoft Club and
// Assassin's Franchise are left to the game's own page (docs/MENUS.md).
const TitleCmd kTitleCmds[] = {
    {0x080, 0x2f99360, 546916, U"Continue", 0, false},             // live r49: loaded the story's last save
    {0x048, 0x2f9c440, 2034381, U"New Game", 0, false},                  // asks first when there are saves
    {0x0b8, 0x2f9bac0, 2028021, U"Load Game", 0, true},                  // SaveGamePage
    {0x2e8, 0x2f9dd80, 2408501, U"The Fate of Atlantis", 0, true},       // NewDLC2WarningPage
    {0x198, 0x2fa0060, 2476215, U"Discovery Tour", 0, false},      // checks the mode, loads its save (2f9fd80)
    {0x278, 0x2f9f930, 2447787, U"My Stories", 0, true},                 // UGCStoryModePage
    {0x0f0, 0x2f9f8a0, 880588, U"Options", 0, true},               // OptionsPage
    {0x208, 0x2efff90, 2400961, U"Quit to Desktop", 2, false},     // its Yes/No, as the pause's
};
// The view model's other delegates, for the lab's `menu title call <offset>`: Benchmark (+0x1d0, live
// r49: its Yes/No), UpsellPage (+0x2b0), TrialPage (+0x360).
const uintptr_t kTitleOther[] = {0x2f9d2f0, 0x2f9e630, 0x2f9fa00};
// The title's backdrop: the 2048x1024 BC7 pictures it draws over a 4x4 white (docs/TOUCH.md,
// "Title/pause/options background"), taken from its draws while the title screen shows.
std::atomic<bool> g_bg_want{false};

constexpr uintptr_t kMsgBoxPageVt = 0x4448758, kMsgBoxVmVt = 0x4448a98;
constexpr size_t kMsgPageVm = 0x108;               // -> handle of the MsgBoxViewModel (live r33)
constexpr size_t kMsgTitle = 0x108, kMsgBody = 0x140, kMsgButtons = 0x180;  // bindable strings; bits 1/2/4/8
constexpr uintptr_t kMsgButton1 = 0x2f05010, kMsgButton2 = 0x2eff140;  // (vm) answer button 1 (Yes) / 2 (No)

constexpr uintptr_t kSetVisible = 0x18fd580;  // UI entity visibility (entity, visible, immediate)
// The hidden flag the game sets on a page's root entity when it closes it, and clears on the page
// below (entity, hidden, immediate): entity +0x164 bit 6, notified as property 0xb0438131.
constexpr uintptr_t kSetHidden = 0x18f7c20;

// The game's generic UI sounds (static): ButtonComponent's press (0x186f7b0) plays one when the
// button has no sound of its own: 0x189e460 for a plain enabled press (the accept), 0x189e320 for a
// disabled one. Each takes the UIGenericSounds (vtable 0x41cc660) behind the UI settings' handle
// at +0x250 (else the default at +0x258; settings from 0x18e1e00 = the global 0x59f0ee0) and posts
// its SoundInstance (+0x128 accept, +0x150 disabled) through 0x1825c80. Called with no arguments,
// from the menu update as the game calls them from its widgets' input.
constexpr uintptr_t kUiSoundAccept = 0x189e460, kUiSoundDenied = 0x189e320;
constexpr uintptr_t kUiSettingsPtr = 0x59f0ee0, kUiGenericSoundsVt = 0x41cc660;
constexpr size_t kUiSoundsOverride = 0x250, kUiSoundsDefault = 0x258;

constexpr uintptr_t kDiscoveryManagerPtr = 0x5afd758, kDiscoveryManagerVt = 0x431fd78;
constexpr size_t kDmTours = 0x148, kDmToursCount = 0x150, kDmCategories = 0x160, kDmCategoriesCount = 0x168,
                 kDmCurrentTour = 0x48;

struct PageType {
  uintptr_t vt;
  const char* name;
};
const PageType kPageTypes[] = {
    {kPausePageVt, "PausePage"},           {kMsgBoxPageVt, "MsgBoxPage"},
    {0x4433c58, "OptionsPage"},            {0x4432c80, "SuperPage"},
    {0x4432ea0, "MainMenuPage"},           {0x44425a0, "DiscoveryToursPage"},
    {0x443f6c8, "DiscoveryContentPage"},   {0x443f878, "DiscoveryBasePage"},
    {0x4440a10, "DiscoveryCustomizationPage"}, {0x44423e0, "DiscoveryTimelinePage"},
    {0x443fd30, "DiscoveryControlsPage"},  {0x444f860, "TitleScreenPage"},
    {0x444e9b0, "PressStartPage"},         {0x4435e48, "BrightnessCalibrationPage"},
    {0x443b9d8, "ScreenCalibrationPage"},  {0x4449580, "PausePage"},
    {0x44420a0, "DiscoveryStationPage"},   {0x4448f20, "HDRSettingsPage"},
    {0x44481b0, "LegendPage"},             {0x4446c28, "HelpPage"},
    {0x4255040, "CreditsPage"},            {0x41c69f0, "EmptyPage"},
    {kStoryResultVt, "UGCQuestResultPage"}, {0x44529d8, "UGCQuestStartPage"},
    {menus_ext::kWorldMapPageVt, "WorldMapPage"},
};

struct Sig {
  uintptr_t rva;
  uint8_t bytes[16];
};
const Sig kSigs[] = {
    {kMgrUpdate, {0x40, 0x53, 0x48, 0x83, 0xec, 0x40, 0x48, 0x8b, 0x05, 0x33, 0x85, 0x75, 0x02, 0x48, 0x33, 0xc4}},
    {kMsgButton1, {0xf6, 0x81, 0x80, 0x01, 0x00, 0x00, 0x01, 0x74, 0x24, 0x48, 0x8d, 0x81, 0x88, 0x01, 0x00, 0x00}},
    {kMsgButton2, {0xf6, 0x81, 0x80, 0x01, 0x00, 0x00, 0x02, 0x74, 0x24, 0x48, 0x8d, 0x81, 0x88, 0x01, 0x00, 0x00}},
    {kPauseBack, {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0xe8, 0xc2, 0x4d, 0xf5, 0xff, 0x84, 0xc0}},
    {kPauseQuitTour, {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x7c, 0x24, 0x10, 0x55, 0x48, 0x8d, 0x6c, 0x24, 0xa9}},
    {kPauseQuitDesktop, {0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x81, 0xec, 0xf0, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x05}},
    {kPauseOptions, {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0x15, 0xc3, 0x8d, 0xae, 0x02, 0x48, 0x8b, 0xd9}},
    {kPauseCmd20, {0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x81, 0xec, 0xf0, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x05}},
    {kBladeActivate, {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x80, 0x79, 0x7c, 0x00, 0x48, 0x8b, 0xd9, 0x74, 0x7e, 0xe8}},
    {kBladeBack, {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x80, 0xb9, 0x48, 0x01, 0x00, 0x00, 0x00, 0x48, 0x8b, 0xd9}},
    {0x2f00fc0, {0x48, 0x8b, 0x41, 0x50, 0x48, 0x8b, 0xd1, 0x48, 0x8b, 0x48, 0x08, 0x48, 0xc1, 0xe1, 0x20, 0x48}},
    {0x2eff640, {0x48, 0x83, 0xec, 0x68, 0x48, 0x8b, 0x05, 0x75, 0xb5, 0x78, 0x02, 0x48, 0x33, 0xc4, 0x48, 0x89}},
    {0x2eff450, {0x48, 0x8b, 0x51, 0x70, 0x48, 0x8d, 0x41, 0x70, 0x4c, 0x8b, 0xc1, 0x48, 0x8b, 0xc8, 0x48, 0xff}},
    {0x2eff470, {0x48, 0x83, 0xec, 0x28, 0x48, 0x8b, 0x0d, 0x65, 0xf6, 0xae, 0x02, 0x48, 0x85, 0xc9, 0x0f, 0x84}},
    {kSetBool, {0x48, 0x89, 0x5c, 0x24, 0x08, 0x88, 0x54, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b}},
    {kSetFloat, {0xf3, 0x0f, 0x11, 0x4c, 0x24, 0x10, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0x33, 0xd2}},
    {kSetByte, {0x88, 0x54, 0x24, 0x10, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0x45, 0x33, 0xc0, 0x48}},
    {kSetInt, {0x89, 0x54, 0x24, 0x10, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0x45, 0x33, 0xc0, 0x48}},
    {kSetIndex, {0x40, 0x53, 0x57, 0x48, 0x83, 0xec, 0x38, 0x48, 0x8b, 0x01, 0x8b, 0xda, 0x48, 0x8b, 0xf9, 0xc7}},
    {kOptionsBack, {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0xe8, 0xf2, 0x29, 0x02, 0x00, 0x48, 0x8b}},
    {kSetHidden, {0x40, 0x53, 0x57, 0x41, 0x57, 0x48, 0x83, 0xec, 0x20, 0x45, 0x0f, 0xb6, 0xf8, 0x0f, 0xb6, 0xfa}},
    {kUiSoundAccept, {0x40, 0x53, 0x48, 0x81, 0xec, 0x40, 0x02, 0x00, 0x00, 0x48, 0x8b, 0x05, 0x50, 0xc7, 0xde, 0x03}},
    {kUiSoundDenied, {0x40, 0x53, 0x48, 0x81, 0xec, 0x40, 0x02, 0x00, 0x00, 0x48, 0x8b, 0x05, 0x90, 0xc8, 0xde, 0x03}},
    {0x18e1e00, {0x48, 0x8b, 0x05, 0xd9, 0xf0, 0x10, 0x04, 0xc3, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc}},
    // The title menu's commands (kTitleCmds; live r49).
    {0x2fa0060, {0x40, 0x57, 0x48, 0x81, 0xec, 0xf0, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x05, 0x50, 0xab, 0x6e, 0x02}},
    {0x2f9bac0, {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x4c, 0x8b, 0x05, 0x2b, 0x89, 0x72, 0x02, 0xba, 0x08, 0x00}},
    {0x2f9c440, {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89, 0x7c, 0x24, 0x18, 0x55}},
    {0x2f9dd80, {0x33, 0xd2, 0xb9, 0x06, 0x84, 0xdb, 0x54, 0xe9, 0xf4, 0x22, 0x90, 0xfe, 0xcc, 0xcc, 0xcc, 0xcc}},
    {0x2f9f930, {0x40, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xf9, 0x41, 0xb0, 0x01, 0x48, 0x8b, 0x0d, 0x55}},
    {0x2f9f8a0, {0x48, 0x83, 0xec, 0x28, 0x4c, 0x8b, 0x05, 0x4d, 0x4b, 0x72, 0x02, 0xba, 0x08, 0x00, 0x00, 0x00}},
    {0x2f99360, {0x48, 0x83, 0xec, 0x28, 0x48, 0x8b, 0x81, 0x58, 0x03, 0x00, 0x00, 0x48, 0x8b, 0x48, 0x08, 0x48}},
    {kSetVisible, {0x48, 0x89, 0x6c, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57, 0x48, 0x83, 0xec, 0x20, 0x41}},
};

using UpdateFn = void(__fastcall*)(uintptr_t self);
using VmFn = void(__fastcall*)(uintptr_t vm);
using PageFn = void(__fastcall*)(uintptr_t page);
using SetVisibleFn = uintptr_t(__fastcall*)(uintptr_t entity, bool visible, bool immediate);
using SetHiddenFn = void(__fastcall*)(uintptr_t entity, bool hidden, bool immediate);

uintptr_t base() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }

bool readable(uintptr_t p, size_t n) {
  if (p < 0x10000) return false;
  MEMORY_BASIC_INFORMATION mbi{};
  if (!VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
  if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
  return p + n <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}
template <typename T>
T rd(uintptr_t p) {
  T v{};
  if (readable(p, sizeof(T))) memcpy(&v, reinterpret_cast<void*>(p), sizeof(T));
  return v;
}
// The engine's handles: {object, meta}; the object is valid while bit 31 of meta is set.
uintptr_t deref(uintptr_t handle) {
  if (!readable(handle, 16)) return 0;
  return (rd<uint64_t>(handle + 8) & 0x80000000ull) ? rd<uintptr_t>(handle) : 0;
}
// Most object fields hold a pointer to a handle (live r33: page +0x100/+0x108, a tour's +0x18).
uintptr_t hptr(uintptr_t field) { return deref(rd<uintptr_t>(field)); }
uintptr_t vt_rva(uintptr_t obj) {
  const uintptr_t v = rd<uintptr_t>(obj);
  return v > base() ? v - base() : 0;
}
const char* type_name(uintptr_t vt) {
  for (const auto& t : kPageTypes)
    if (t.vt == vt) return t.name;
  return nullptr;
}

std::u16string utf16z(uintptr_t p, size_t max = 4096) {
  std::u16string s;
  for (size_t i = 0; p && i < max && readable(p + i * 2, 2); ++i) {
    const char16_t c = *reinterpret_cast<const char16_t*>(p + i * 2);
    if (!c) break;
    s.push_back(c);
  }
  return s;
}
// A bindable string (0x38 bytes): bit 0 of +8 set = +0 is the text (wchar_t*), else +0xc is its id.
std::u16string bindable(uintptr_t s, uint32_t* id = nullptr) {
  if (!readable(s, 0x10)) return {};
  if (rd<uint8_t>(s + 8) & 1) {
    if (id) *id = 0;
    return utf16z(rd<uintptr_t>(s));
  }
  const uint32_t i = rd<uint32_t>(s + 0xc);
  if (id) *id = i;
  return loc_text(i);
}
std::string utf8(const std::u16string& w) {
  if (w.empty()) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, reinterpret_cast<const wchar_t*>(w.data()), int(w.size()), nullptr, 0,
                                    nullptr, nullptr);
  std::string s(size_t(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, reinterpret_cast<const wchar_t*>(w.data()), int(w.size()), s.data(), n, nullptr,
                      nullptr);
  return s;
}
std::u32string u32(const std::u16string& w) { return ui::decode_ui_text(utf8(w)); }

bool sigs_ok() {
  static int state = 0;  // 0 unchecked, 1 ok, -1 mismatch
  if (state) return state > 0;
  const uintptr_t b = base();
  for (const Sig& s : kSigs) {
    if (!readable(b + s.rva, 16) || memcmp(reinterpret_cast<void*>(b + s.rva), s.bytes, 16)) {
      ACO_LOG("menus: signature mismatch at +%llx: off", static_cast<unsigned long long>(s.rva));
      state = -1;
      return false;
    }
  }
  state = 1;
  return true;
}

uintptr_t hub() {
  const uintptr_t h = rd<uintptr_t>(base() + kHubPtr);
  return h && rd<uintptr_t>(h) == base() + kHubVt ? h : 0;
}

// The page stacks, bottom to top (the second stack's pages are above the main stack's).
struct StackPage {
  uintptr_t page = 0, vt = 0;
  int stack = 0;  // 0 main, 1 second
};
std::vector<StackPage> read_stacks(uintptr_t h) {
  std::vector<StackPage> out;
  if (!h) return out;
  for (int s = 0; s < 2; ++s) {
    const uintptr_t arr = rd<uintptr_t>(h + (s ? kStackB : kStackA));
    const uint32_t n = rd<uint32_t>(h + (s ? kStackBCount : kStackACount)) >> 17;
    for (uint32_t i = 0; arr && i < n && i < 32; ++i) {
      const uintptr_t page = deref(rd<uintptr_t>(arr + i * 8));
      out.push_back({page, page ? vt_rva(page) : 0, s});
    }
  }
  return out;
}

// A delegate's function, if it is one of the view model's own.
uintptr_t title_fn(uintptr_t vm, size_t off) {
  if (!off || rd<uintptr_t>(vm + off) != base() + kDelegateVt || rd<uintptr_t>(vm + off + kDelegateObj) != vm) return 0;
  return rd<uintptr_t>(vm + off + kDelegateFn);
}

// ---- the game's pictures (docs/MENUS.md, "Photos in rows") ----
// A row's photo, emblem or portrait is an engine image handle in its view model (an item's +0x30
// Image and +0x38 Icon; a category list's +0x20 photo). Through it (live, touch-dt r46): the image
// (vtable 0x40b95a0; its +0x18 is a handle to the texture map) or the texture map itself (0x40b8020,
// as a tour's icon), the map's platform texture at +0xe0 (0x40cdc60), and there the D3D11 texture
// (+0x60) and its view (+0x68). These are only read here; the render thread uses a texture only
// when the game draws that same view of that same texture (sprite_sink), and copies it then.
constexpr uintptr_t kImageVt = 0x40b95a0, kTexMapVt = 0x40b8020, kTexPlatVt = 0x40cdc60;
constexpr size_t kImageMap = 0x18, kTexMapPlat = 0xe0, kPlatTex = 0x60, kPlatSrv = 0x68;
constexpr size_t kItImage = 0x30, kItIcon = 0x38, kCvPhoto = 0x20;
struct PicRef {
  uintptr_t srv = 0, tex = 0;
  bool ok() const { return srv && tex; }
  bool operator==(const PicRef& o) const { return srv == o.srv && tex == o.tex; }
};
PicRef pic_ref(uintptr_t field) {
  uintptr_t o = hptr(field);
  if (o && vt_rva(o) == kImageVt) o = hptr(o + kImageMap);
  if (!o || vt_rva(o) != kTexMapVt) return {};
  const uintptr_t pl = rd<uintptr_t>(o + kTexMapPlat);
  if (!pl || vt_rva(pl) != kTexPlatVt) return {};
  PicRef r{rd<uintptr_t>(pl + kPlatSrv), rd<uintptr_t>(pl + kPlatTex)};
  return r.ok() ? r : PicRef{};
}

// ---- what the UI thread saw: the top page, copied out each update ----
enum class Kind : uint8_t { None, Confirm, Pause, Blade, Tours, TourList, Options, Custom, Controls, Title, Timeline, Map };

struct Row {
  std::u16string label, sub;
  uint32_t page_hash = 0;  // Blade: the page it opens
  bool enabled = false;
  bool locked = false;     // a character or mount not unlocked yet (its IsLocked)
  uint8_t type = 0;        // Tours: 1 featured, 2 category, 3 options, 4 tour, 5 character, 6 mount; Options: OptFamily
  int done = 0, total = 0;
  uint32_t id = 0;         // Options: the option's label id
  float min = 0, max = 0, step = 0;
  std::vector<std::u16string> choices;
  bool operator==(const Row& o) const {
    return label == o.label && sub == o.sub && page_hash == o.page_hash && enabled == o.enabled && locked == o.locked &&
           type == o.type &&
           done == o.done && total == o.total && id == o.id && min == o.min && max == o.max && choices == o.choices;
  }
};
// Which of the tour menu's tabs shows (the child page's type): 0 map, 1 tours, 2 characters, 3 timeline, 4 controls.
int tour_tab(uintptr_t child_vt) {
  switch (child_vt) {
    case 0x44425a0: return 1;
    case 0x4440a10: return 2;
    case 0x44423e0: return 3;
    case 0x443fd30: return 4;
    default: return 0;
  }
}

struct Snap {
  uintptr_t page = 0;
  uintptr_t page_vt = 0;
  int state = 0;
  Kind kind = Kind::None;
  uint64_t serial = 0;  // bumped whenever the top page or its content changes
  // Confirm
  std::u16string title, body;
  uint32_t buttons = 0;
  // Blade, Tours
  std::vector<Row> rows;
  int tab = -1;  // Tours: the tab showing
  bool over_title = false;  // a page under the top one is the title screen (a Yes/No asked there)
  bool over_map = false;    // ... is the tour menu on its Map tab (Travel's Yes/No, asked by Go to Tour)
  std::vector<float> vals;  // Options: each row's value (not part of the screen's identity: a drag keeps its ids)
  // A character or mount list: each row's IsSelected, the game's current choice (not part of the
  // identity either: a Select changes it and must keep the list where it is).
  std::vector<uint8_t> chosen;
  // Each row's photo and emblem or portrait, and the focused item's photo (not part of the identity
  // either: they load after the page opens).
  std::vector<PicRef> thumbs, pics;
  PicRef detail;
  // The Timeline's entries and eras, or the Map's card (world/menus_ext.h).
  std::vector<menus_ext::Entry> ext;
  std::vector<std::u16string> eras;
  uintptr_t ext_page = 0;  // the Timeline or Map page
  bool operator==(const Snap& o) const {
    return page == o.page && kind == o.kind && title == o.title && body == o.body && buttons == o.buttons &&
           rows == o.rows && tab == o.tab && ext == o.ext && eras == o.eras;
  }
};
std::mutex g_snap_mu;
Snap g_snap;

enum class Act : uint8_t { None, Back, Yes, No, QuitTour, QuitDesktop, Options, Row, Item, Esc, Tab, Set, Full, Section,
                           Title, TitleCall, Sound, PauseCmd20, Travel, Marker };
// The Map and Timeline screens' keys (world/menus_ext.h).
Act ext_act(menus_ext::Do d) {
  return d == menus_ext::Do::Travel ? Act::Travel : d == menus_ext::Do::ClearMarker ? Act::Marker : Act::None;
}
const char* act_name(Act a) {
  switch (a) {
    case Act::Marker: return "clear_marker";
    case Act::Back: return "back";
    case Act::Yes: return "yes";
    case Act::No: return "no";
    case Act::QuitTour: return "quit_tour";
    case Act::PauseCmd20: return "pause_cmd20";
    case Act::QuitDesktop: return "quit_desktop";
    case Act::Options: return "options";
    case Act::Row: return "row";
    case Act::Item: return "item";
    case Act::Esc: return "esc";
    case Act::Tab: return "tab";
    case Act::Set: return "set";
    case Act::Full: return "full";
    case Act::Section: return "section";
    case Act::Title: return "title";
    case Act::TitleCall: return "title_call";
    case Act::Sound: return "sound";
    case Act::Travel: return "travel";
    default: return "none";
  }
}
std::mutex g_act_mu;
struct Pending {
  Act act = Act::None;
  int index = 0;        // Act::Row: the row
  uint64_t serial = 0;  // 0 = whatever page is on top (the lab verb)
  double t = 0;         // when the phone asked (0 = the lab verb): a tap the UI thread hasn't run in 2 s is dropped
} g_pending;
std::atomic<int> g_act_result{0};  // 1 done, -1 refused

UpdateFn g_mgr_update = nullptr;
std::atomic<bool> g_hooked{false};
std::atomic<unsigned> g_updates{0};
std::atomic<unsigned long> g_ui_thread{0};
std::atomic<uintptr_t> g_hide_want{0};  // the page Aegis draws over (render thread), 0 = none
std::atomic<int> g_hide_force{-1};      // lab: 1 hide the top page, 0 never, -1 follow the cards
std::atomic<bool> g_hide_cover{false};  // the drawn screen covers the page: leave it visible (its keys work)
std::atomic<int> g_hide_method{0};      // 0 the hidden flag (kSetHidden), 1 SetVisible, 2 none (Aegis covers it)
// The safety net: a page on which the game refused one of Aegis's actions. It is not drawn over
// again (its own page shows, with the layout's buttons) until it leaves the top of the stack.
std::atomic<uintptr_t> g_undrivable{0};
bool g_refused_by_design = false;  // UI thread: run_action refused on purpose (a locked character), not the safety net's case
std::atomic<uintptr_t> g_top_vt{0};     // the active top page's vtable RVA (UI thread), 0 = none

std::atomic<bool> g_options_full{false};  // the player chose the game's own Options page (until it closes)
std::atomic<bool> g_map_drawn{false};     // Aegis draws its bar over the Map tab
// Lab (`menu pmap`): the Map tab in a portrait window, -1 Aegis's (the default), 0 the game's (as
// before), and the band of the game's UI kept there (menus_ext::kMapChromeTopPortrait).
std::atomic<int> g_pmap_force{-1};
std::atomic<float> g_pmap_top{menus_ext::kMapChromeTopPortrait}, g_pmap_bottom{menus_ext::kMapChromeBottomPortrait};
std::atomic<bool> g_map_tall{false};  // the map tab drawn over the game's portrait frame
std::atomic<bool> g_confirm_on_map{false};  // Aegis draws a Yes/No over the map tab in a portrait window
uintptr_t g_options_full_page = 0;          // ... for this page (UI thread)

// An option of the Options page by its label id (any section or subsection), or 0.
uintptr_t find_option(uintptr_t vm, uint32_t label) {
  const uintptr_t secs = rd<uintptr_t>(vm + kOvSections);
  const uint32_t ns = rd<uint32_t>(vm + kOvSectionsCount) >> 17;
  for (uint32_t i = 0; secs && i < ns && i < 16; ++i) {
    const uintptr_t sec = deref(rd<uintptr_t>(secs + i * 8));
    if (!sec) continue;
    const uintptr_t opts = rd<uintptr_t>(sec + kOsOptions);
    const uint32_t no = rd<uint32_t>(sec + kOsOptionsCount) >> 17;
    for (uint32_t k = 0; opts && k < no && k < 64; ++k) {
      const uintptr_t o = deref(rd<uintptr_t>(opts + k * 8));
      if (o && rd<uint32_t>(o + kOpLabel) == label) return o;
    }
    const uintptr_t subs = rd<uintptr_t>(sec + kOsSubs);
    const uint32_t nsub = rd<uint32_t>(sec + kOsSubsCount) >> 17;
    for (uint32_t k = 0; subs && k < nsub && k < 16; ++k) {
      const uintptr_t sub = deref(rd<uintptr_t>(subs + k * 8));
      const uintptr_t so = sub ? rd<uintptr_t>(sub + 0x20) : 0;
      const uint32_t sn = sub ? rd<uint32_t>(sub + 0x28) >> 17 : 0;
      for (uint32_t m = 0; so && m < sn && m < 64; ++m) {
        const uintptr_t o = deref(rd<uintptr_t>(so + m * 8));
        if (o && rd<uint32_t>(o + kOpLabel) == label) return o;
      }
    }
  }
  return 0;
}

// The Options page's sections Aegis shows in full (live r39 titles): Gameplay, HUD, Sound, Language.
// Display, Graphics and Controls stay the game's own (All settings): resolution and window modes
// don't belong to a phone stream, and Controls is the keyboard's.
const uint32_t kOptionSections[] = {2020142, 2408307, 456223, 2020141};
std::atomic<int> g_opt_section{-1};  // Aegis's own: -1 the quick list, else the section shown
std::atomic<int64_t> g_opt_section_want{-2};  // from a tap: a section's title id, -1 the quick list, -2 none

uintptr_t section_at(uintptr_t vm, int i) {
  const uint32_t ns = rd<uint32_t>(vm + kOvSectionsCount) >> 17;
  if (i < 0 || uint32_t(i) >= ns) return 0;
  return deref(rd<uintptr_t>(rd<uintptr_t>(vm + kOvSections) + size_t(i) * 8));
}
int section_index(uintptr_t vm, uint32_t title) {
  const uint32_t ns = rd<uint32_t>(vm + kOvSectionsCount) >> 17;
  for (uint32_t i = 0; i < ns && i < 16; ++i) {
    const uintptr_t sec = section_at(vm, int(i));
    if (sec && rd<uint32_t>(sec + kOsTitle) == title) return int(i);
  }
  return -1;
}
template <typename F>
void for_each_option(uintptr_t sec, F f) {
  if (!sec) return;
  const uintptr_t opts = rd<uintptr_t>(sec + kOsOptions);
  const uint32_t no = rd<uint32_t>(sec + kOsOptionsCount) >> 17;
  for (uint32_t k = 0; opts && k < no && k < 64; ++k)
    if (const uintptr_t o = deref(rd<uintptr_t>(opts + k * 8))) f(o);
  const uintptr_t subs = rd<uintptr_t>(sec + kOsSubs);
  const uint32_t nsub = rd<uint32_t>(sec + kOsSubsCount) >> 17;
  for (uint32_t k = 0; subs && k < nsub && k < 16; ++k) {
    const uintptr_t sub = deref(rd<uintptr_t>(subs + k * 8));
    const uintptr_t so = sub ? rd<uintptr_t>(sub + 0x20) : 0;
    const uint32_t sn = sub ? rd<uint32_t>(sub + 0x28) >> 17 : 0;
    for (uint32_t m = 0; so && m < sn && m < 64; ++m)
      if (const uintptr_t o = deref(rd<uintptr_t>(so + m * 8))) f(o);
  }
}

// One option as a row: its label, family, range or choices, and value. False for what Aegis
// doesn't offer: unknown kinds, options that wait for Apply, hidden ones, lists without choices
// (the languages' lists are filled elsewhere).
bool option_row(uintptr_t o, Row* r, float* v) {
  if (!o) return false;
  const OptFamily f = opt_family(vt_rva(o));
  if (f == OptFamily::Other || rd<uint8_t>(o + kOpDeferred) || rd<uint8_t>(o + kOpHidden)) return false;
  // The HUD's compass is how Aegis tells the world from menus and dialogue (core/screen.cpp): not
  // offered here (the game's own options still have it).
  if (rd<uint32_t>(o + kOpLabel) == 2408287) return false;
  r->type = uint8_t(f);
  r->id = rd<uint32_t>(o + kOpLabel);
  r->enabled = true;
  r->label = loc_text(r->id);
  switch (f) {
    case OptFamily::Bool: *v = rd<uint8_t>(o + 0x2bc); break;
    case OptFamily::Float:
      *v = rd<float>(o + 0x298), r->min = rd<float>(o + 0x29c), r->max = rd<float>(o + 0x2a0), r->step = rd<float>(o + 0x2a4);
      break;
    case OptFamily::Byte:
      *v = rd<uint8_t>(o + 0x298), r->min = rd<uint8_t>(o + 0x299), r->max = rd<uint8_t>(o + 0x29a), r->step = 1;
      break;
    case OptFamily::Int:
      *v = float(rd<int32_t>(o + 0x298)), r->min = float(rd<int32_t>(o + 0x29c)), r->max = float(rd<int32_t>(o + 0x2a0)),
      r->step = 1;
      break;
    case OptFamily::List: {
      *v = float(rd<int32_t>(o + 0x2c0));
      const uintptr_t arr = rd<uintptr_t>(o + 0x2c4);
      const uint32_t n = rd<uint32_t>(o + 0x2cc) >> 17;
      for (uint32_t i = 0; arr && i < n && i < 16; ++i) {
        const uintptr_t ch = deref(rd<uintptr_t>(arr + i * 8));
        r->choices.push_back(ch ? bindable(ch + 0x20) : std::u16string());
      }
      bool named = !r->choices.empty();
      for (const auto& c : r->choices) named = named && !c.empty();
      if (!named) return false;
      break;
    }
    default: return false;
  }
  return !r->label.empty();
}

// Option values the phone set, applied on the UI thread at the next menu update (latest wins).
std::mutex g_set_mu;
std::vector<std::pair<uint32_t, float>> g_sets;

void apply_option_sets(const Snap& s) {
  std::vector<std::pair<uint32_t, float>> sets;
  {
    std::lock_guard lk(g_set_mu);
    sets.swap(g_sets);
  }
  if (sets.empty() || s.kind != Kind::Options || s.state != 3) return;
  const uintptr_t vm = hptr(s.page + kPageVm);
  if (!vm || vt_rva(vm) != kOptionsVmVt) return;
  const uintptr_t b = base();
  for (const auto& [label, v] : sets) {
    const uintptr_t o = find_option(vm, label);
    if (!o || rd<uint8_t>(o + kOpDeferred)) continue;
    switch (opt_family(vt_rva(o))) {
      case OptFamily::Bool: reinterpret_cast<void(__fastcall*)(uintptr_t, char)>(b + kSetBool)(o, v != 0); break;
      case OptFamily::Float: reinterpret_cast<void(__fastcall*)(uintptr_t, float)>(b + kSetFloat)(o, v); break;
      case OptFamily::Byte: reinterpret_cast<void(__fastcall*)(uintptr_t, char)>(b + kSetByte)(o, char(std::lround(v))); break;
      case OptFamily::Int: reinterpret_cast<void(__fastcall*)(uintptr_t, int)>(b + kSetInt)(o, int(std::lround(v))); break;
      case OptFamily::List: {
        const uint32_t n = rd<uint32_t>(o + 0x2cc) >> 17;
        const long i = std::lround(v);
        if (i >= 0 && uint32_t(i) < n) reinterpret_cast<void(__fastcall*)(uintptr_t, uint32_t)>(b + kSetIndex)(o + 0x298, uint32_t(i));
        break;
      }
      default: continue;
    }
    ACO_LOG("menus: [ui thread %lu] option %u set to %.3f", GetCurrentThreadId(), label, v);
  }
}

// The tour menu's current tab page, and the list opened over it (a category's tours or characters), if any.
uintptr_t open_list(uintptr_t child) {
  const uintptr_t v = child ? vt_rva(child) : 0;
  if (v != kToursPageVt && v != kCustomPageVt) return 0;
  const uint32_t opened = rd<uint32_t>(child + kToursStackCount) >> 17;
  const uintptr_t cvm = opened ? deref(rd<uintptr_t>(rd<uintptr_t>(child + kToursStack) + (opened - 1) * 8)) : 0;
  return cvm && vt_rva(cvm) == kContentVmVt ? cvm : 0;
}
bool list_item_ok(uintptr_t v) { return v == kTourItemVt || v == kCharEntryVt || v == kMountEntryVt; }
// The items behind a screen's rows, in row order.
std::vector<uintptr_t> screen_items(Kind kind, uintptr_t page) {
  std::vector<uintptr_t> out;
  const uintptr_t child = hptr(page + kTmChild);
  if (kind == Kind::TourList) {
    const uintptr_t cvm = open_list(child);
    const uintptr_t arr = cvm ? rd<uintptr_t>(cvm + kCvItems) : 0;
    const uint32_t n = cvm ? rd<uint32_t>(cvm + kCvItemsCount) >> 17 : 0;
    for (uint32_t i = 0; arr && i < n && i < 64; ++i) {
      const uintptr_t it = deref(rd<uintptr_t>(arr + i * 8));
      if (it && list_item_ok(vt_rva(it))) out.push_back(it);
    }
  } else if (kind == Kind::Custom) {
    const uintptr_t vm = child && vt_rva(child) == kCustomPageVt ? rd<uintptr_t>(child + kCustomVm) : 0;
    if (!vm || vt_rva(vm) != kCustomVmVt) return out;
    const uintptr_t arr = rd<uintptr_t>(vm + kCvmCats);
    const uint32_t n = rd<uint32_t>(vm + kCvmCatsCount) >> 17;
    for (uint32_t i = 0; arr && i < n && i < 8; ++i) {
      const uintptr_t it = deref(rd<uintptr_t>(arr + i * 8));
      if (it && (vt_rva(it) == kCharCatVt || vt_rva(it) == kMountCatVt)) out.push_back(it);
    }
  }
  return out;
}

void take_snapshot(const std::vector<StackPage>& st) {
  Snap s;
  if (!st.empty()) {
    s.page = st.back().page;
    s.page_vt = st.back().vt;
    s.state = rd<int32_t>(s.page + kPageState);
  }
  for (size_t i = 0; i + 1 < st.size(); ++i) {
    s.over_title = s.over_title || st[i].vt == kTitlePageVt;
    if (st[i].vt == kTourMenuVt)
      if (const uintptr_t c = hptr(st[i].page + kTmChild)) s.over_map = s.over_map || vt_rva(c) == menus_ext::kWorldMapPageVt;
  }
  if (s.page && s.page_vt == kMsgBoxPageVt) {
    const uintptr_t vm = hptr(s.page + kMsgPageVm);
    if (vm && vt_rva(vm) == kMsgBoxVmVt) {
      s.title = bindable(vm + kMsgTitle);
      s.body = bindable(vm + kMsgBody);
      s.buttons = rd<uint32_t>(vm + kMsgButtons) & 0xf;
      // Aegis answers buttons 1 (Yes) and 2 (No) only. A box without Yes enabled, or with buttons 4
      // or 8, stays the game's own (the layout's confirm layer: Space, Esc): drawing a YES the game
      // refuses left the person stuck on the story's "Exit story?" (2026-11-26 19:38).
      if ((s.buttons & 1) && !(s.buttons & ~3u)) s.kind = Kind::Confirm;
    }
  } else if (s.page && s.page_vt == kPausePageVt) {
    const uintptr_t vm = hptr(s.page + kPageVm);
    if (vm && vt_rva(vm) == kPauseVmVt) s.kind = Kind::Pause;
  } else if (s.page && s.page_vt == kTourMenuVt) {
    const uintptr_t child = hptr(s.page + kTmChild);
    s.tab = child ? tour_tab(vt_rva(child)) : -1;
    const uintptr_t vm = child && vt_rva(child) == kToursPageVt ? rd<uintptr_t>(child + kToursVm) : 0;
    const uint32_t opened = vm ? rd<uint32_t>(child + kToursStackCount) >> 17 : 0;
    const uintptr_t cvm = open_list(child);
    if (cvm) {
      // A category's tours, or the characters or mounts to choose from.
      s.kind = Kind::TourList;
      s.title = loc_text(rd<uint32_t>(cvm + kCvTitle));
      for (const uintptr_t it : screen_items(Kind::TourList, s.page)) {
        Row r;
        const uintptr_t v = vt_rva(it);
        r.type = v == kTourItemVt ? 4 : v == kCharEntryVt ? 5 : 6;
        r.label = loc_text(rd<uint32_t>(it + kItTitle));
        if (r.type == 4) r.done = rd<uint8_t>(hptr(it + kItCategory) + kTourDone);
        const uint8_t flags = r.type == 4 ? 0 : rd<uint8_t>(it + kItFlags);
        r.locked = flags & kItLocked;
        r.enabled = !r.locked;
        s.rows.push_back(r);
        s.chosen.push_back(flags & kItSelected ? 1 : 0);
        // A tour's row: its category's emblem (its Icon). A character or mount: its portrait (Image).
        s.thumbs.push_back({});
        s.pics.push_back(pic_ref(it + (r.type == 4 ? kItIcon : kItImage)));
      }
      s.detail = pic_ref(cvm + kCvPhoto);  // the category's photo, behind the game's list
    } else if (child && vt_rva(child) == kCustomPageVt) {
      // The Characters tab: the Character and Mount categories.
      s.kind = Kind::Custom;
      for (const uintptr_t it : screen_items(Kind::Custom, s.page)) {
        Row r;
        r.type = 7;
        r.enabled = true;
        r.label = loc_text(rd<uint32_t>(it + kItTitle));
        s.rows.push_back(r);
        s.thumbs.push_back(pic_ref(it + kItImage));
        s.pics.push_back({});
      }
      if (s.rows.empty()) s.kind = Kind::None;
    } else if (child && vt_rva(child) == kControlsPageVt) {
      s.kind = Kind::Controls;  // the keyboard's diagram: Aegis shows the phone's controls instead
    } else if (child && vt_rva(child) == menus_ext::kTimelinePageVt && menus_ext::sigs_ok()) {
      // The Timeline: its tours by era (world/menus_timeline.cpp).
      s.kind = Kind::Timeline;
      s.ext = menus_ext::timeline_read(child, &s.eras);
      s.ext_page = child;
      for (const auto& e : s.ext) s.thumbs.push_back(pic_ref(e.image)), s.pics.push_back(pic_ref(e.icon));
      if (s.ext.empty()) s.kind = Kind::None;
    } else if (child && vt_rva(child) == menus_ext::kWorldMapPageVt && menus_ext::sigs_ok()) {
      // The Map: the game's map, icons and card under Aegis's bar (world/menus_map.cpp).
      s.kind = Kind::Map;
      s.ext_page = child;
      menus_ext::Entry e;
      if (menus_ext::map_card(child, &e)) {
        s.ext.push_back(e);
        s.thumbs.push_back(pic_ref(e.image)), s.pics.push_back(pic_ref(e.icon));  // its photo and emblem
      }
    } else if (vm && vt_rva(vm) == kToursVmVt && !opened) {
      // The Tours tab's own list.
      s.kind = Kind::Tours;
      auto item_row = [&](uintptr_t it, uint8_t type) {
        Row r;
        r.type = type;
        r.enabled = true;
        const uint32_t tid = rd<uint32_t>(it + kItTitle);
        r.label = tid != 0xffffffffu ? loc_text(tid) : std::u16string();
        if (vt_rva(it) == 0x4441190) {
          r.done = rd<int32_t>(it + kItDone), r.total = rd<int32_t>(it + kItTotal);
        } else if (vt_rva(it) == 0x4441428) {
          r.sub = loc_text(rd<uint32_t>(it + kItDone));  // a tour item: its category's title id here
        }
        return r;
      };
      // Each tile's photo (its Image) and emblem (its Icon); Options has neither.
      auto add = [&](uintptr_t it, uint8_t type) {
        s.rows.push_back(item_row(it, type));
        s.thumbs.push_back(type == 3 ? PicRef{} : pic_ref(it + kItImage));
        s.pics.push_back(type == 3 ? PicRef{} : pic_ref(it + kItIcon));
      };
      const uintptr_t feat = hptr(vm + kTvFeatured);
      if (feat) add(feat, 1);
      const uintptr_t arr = rd<uintptr_t>(vm + kTvItems);
      const uint32_t n = rd<uint32_t>(vm + kTvItemsCount) >> 17;
      for (uint32_t i = 0; arr && i < n && i < 16; ++i) {
        const uintptr_t it = deref(rd<uintptr_t>(arr + i * 8));
        if (!it) continue;
        const uintptr_t v = vt_rva(it);
        add(it, v == 0x4441190 ? 2 : v == 0x44416e0 ? 3 : 4);
      }
    }
  } else if (s.page && s.page_vt == kOptionsPageVt && !g_options_full.load()) {
    const uintptr_t vm = hptr(s.page + kPageVm);
    if (vm && vt_rva(vm) == kOptionsVmVt) {
      s.kind = Kind::Options;
      const int sec = g_opt_section.load();
      s.tab = sec;  // the screen's identity: the quick list (-1) or a section
      if (sec < 0) {
        for (const auto& q : kQuick) {
          Row r;
          float v = 0;
          if (!option_row(find_option(vm, q.label), &r, &v)) continue;
          for (const char32_t* c = q.section; *c; ++c) r.sub.push_back(char16_t(*c));  // the section it starts (ASCII)
          s.rows.push_back(r);
          s.vals.push_back(v);
        }
        // Then the sections a phone player can change in full.
        for (const uint32_t t : kOptionSections) {
          if (section_index(vm, t) < 0) continue;
          Row r;
          r.type = 0x80;  // a section link
          r.id = t;
          r.label = loc_text(t);
          s.rows.push_back(r);
          s.vals.push_back(0);
        }
      } else {
        s.title = loc_text(rd<uint32_t>(section_at(vm, sec) + kOsTitle));
        for_each_option(section_at(vm, sec), [&](uintptr_t o) {
          Row r;
          float v = 0;
          if (!option_row(o, &r, &v)) return;
          s.rows.push_back(r);
          s.vals.push_back(v);
        });
      }
    }
  } else if (s.page && s.page_vt == kTitlePageVt) {
    const uintptr_t vm = hptr(s.page + kPageVm);
    if (vm && vt_rva(vm) == kTitleVmVt) {
      s.kind = Kind::Title;
      for (const auto& t : kTitleCmds) {
        Row r;
        r.label = t.label ? loc_text(t.label) : std::u16string();
        r.page_hash = t.off;
        r.type = t.role;
        r.enabled = t.fn && title_fn(vm, t.off) == base() + t.fn;
        s.rows.push_back(r);
      }
    }
  } else if (s.page && s.page_vt == kBladePageVt) {
    const uintptr_t vm = hptr(s.page + kPageVm);
    if (vm && vt_rva(vm) == kBladeVmVt) {
      s.kind = Kind::Blade;
      const uintptr_t arr = rd<uintptr_t>(vm + kBladeItems);
      const uint32_t n = rd<uint32_t>(vm + kBladeItemsCount) >> 17;
      for (uint32_t i = 0; arr && i < n && i < 16; ++i) {
        const uintptr_t it = deref(rd<uintptr_t>(arr + i * 8));
        if (!it || vt_rva(it) != kBladeItemVt) {
          s.kind = Kind::None;  // a list we can't read whole stays the game's
          break;
        }
        Row r;
        r.label = loc_text(rd<uint32_t>(it + kBladeItemLabel));
        r.page_hash = rd<uint32_t>(it + kBladeItemPage);
        r.enabled = rd<uint8_t>(it + kBladeItemEnabled) != 0;
        s.rows.push_back(r);
      }
    }
  }
  g_top_vt.store(s.page && s.state == 3 ? s.page_vt : 0);
  if (g_undrivable.load() && g_undrivable.load() != s.page) g_undrivable.store(0);  // that page is gone
  std::lock_guard lk(g_snap_mu);
  s.serial = g_snap.serial;
  if (!(s == g_snap)) {
    ++s.serial;
    ACO_LOG("menus: top page %s (%llx), serial %llu", type_name(s.page_vt) ? type_name(s.page_vt) : "?",
            static_cast<unsigned long long>(s.page_vt), static_cast<unsigned long long>(s.serial));
    if (s.page_vt == kMsgBoxPageVt)
      ACO_LOG("menus: the Yes/No \"%s\" has buttons %u: %s", utf8(s.title).c_str(), s.buttons,
              s.kind == Kind::Confirm ? "Aegis answers it" : "the game's own");
  }
  g_snap = std::move(s);
}

double now_s();

// The game's generic UI sound `fn` (kUiSoundAccept, kUiSoundDenied), if its sound set is there.
// Returns the Wwise event id it posts (0 = not played). `inst`: the SoundInstance's offset in
// UIGenericSounds (+0x128 accept, +0x150 denied); the function takes the override's when its event
// id is set, else the default's, as it checks.
uint32_t ui_sound(uintptr_t fn, size_t inst) {
  const uintptr_t ui = rd<uintptr_t>(base() + kUiSettingsPtr);
  uintptr_t g = ui ? hptr(ui + kUiSoundsOverride) : 0;
  if (!g || vt_rva(g) != kUiGenericSoundsVt || !rd<uint32_t>(g + inst + 0x10)) g = ui ? hptr(ui + kUiSoundsDefault) : 0;
  const uint32_t id = g && vt_rva(g) == kUiGenericSoundsVt ? rd<uint32_t>(g + inst + 0x10) : 0;
  if (!id) {
    static bool said = false;
    if (!said) ACO_LOG("menus: the game's UI sounds are not there (settings %llx): no sound", (unsigned long long)ui);
    said = true;
    return 0;
  }
  reinterpret_cast<void(__fastcall*)()>(base() + fn)();
  return id;
}

// A Select that applied (the game's IsSelected read back on its entry): its row flashes.
std::atomic<uint64_t> g_applied_serial{0};
std::atomic<int> g_applied_index{-1};
std::atomic<double> g_applied_t{0};

// After a character's or mount's select: read the game's choice back and say so with its sound.
void after_select(uintptr_t it, int index, const Snap& s) {
  const bool applied = rd<uint8_t>(it + kItFlags) & kItSelected;
  const uint32_t ev = applied ? ui_sound(kUiSoundAccept, 0x128) : ui_sound(kUiSoundDenied, 0x150);
  ACO_LOG("menus: [ui thread %lu] select %d (%s): %s; the game's %s sound, event %u (sound switches %u %u)",
          GetCurrentThreadId(), index, utf8(loc_text(rd<uint32_t>(it + kItTitle))).c_str(),
          applied ? "now the current choice" : "did not apply", applied ? "accept" : "denied", ev,
          rd<uint8_t>(base() + 0x4feec00), rd<uint8_t>(base() + 0x4fed973));
  if (applied) {
    g_applied_serial.store(s.serial), g_applied_index.store(index), g_applied_t.store(now_s());
  }
}

bool run_action(Act a, int index, const Snap& s) {
  if (!s.page || s.state != 3) return false;
  const uintptr_t b = base();
  switch (a) {
    case Act::Back: {
      // A dialog's back is a no-op; other pages' backs are unchecked.
      const uintptr_t fn = rd<uintptr_t>(rd<uintptr_t>(s.page) + kPageBackSlot * 8);
      if (!((s.kind == Kind::Pause && fn == b + kPauseBack) || (s.kind == Kind::Blade && fn == b + kBladeBack) ||
            (s.kind == Kind::Options && fn == b + kOptionsBack)))
        return false;
      reinterpret_cast<PageFn>(fn)(s.page);
      return true;
    }
    case Act::Item: {
      // The Tours list's item `index` (0 the featured tour, then the list): its own primary call.
      if (s.kind != Kind::Tours && s.kind != Kind::TourList && s.kind != Kind::Custom) return false;
      const uintptr_t child = hptr(s.page + kTmChild);
      if (s.kind == Kind::TourList || s.kind == Kind::Custom) {
        const std::vector<uintptr_t> items = screen_items(s.kind, s.page);
        if (index < 0 || size_t(index) >= items.size()) return false;
        const uintptr_t it = items[size_t(index)];
        const uintptr_t fn = rd<uintptr_t>(rd<uintptr_t>(it) + kItemPrimarySlot * 8);
        const bool entry = vt_rva(it) == kCharEntryVt || vt_rva(it) == kMountEntryVt;
        if (entry && (rd<uint8_t>(it + kItFlags) & kItLocked)) {
          // Never the game's select for a locked character: its own list doesn't press one.
          ACO_LOG("menus: [ui thread %lu] select %d refused: locked", GetCurrentThreadId(), index);
          ui_sound(kUiSoundDenied, 0x150);
          g_refused_by_design = true;  // the page is fine: no safety net
          return false;
        }
        for (const auto& t : kItemTypes)
          if (vt_rva(it) == t.vt && fn == b + t.primary) {
            reinterpret_cast<VmFn>(fn)(it);
            if (entry) after_select(it, index, s);
            return true;
          }
        return false;
      }
      if (!child || vt_rva(child) != kToursPageVt) return false;
      const uintptr_t vm = rd<uintptr_t>(child + kToursVm);
      if (!vm || vt_rva(vm) != kToursVmVt) return false;
      uintptr_t it = 0;
      const uint32_t opened = rd<uint32_t>(child + kToursStackCount) >> 17;
      if (s.kind == Kind::TourList) {
        const uintptr_t cvm = opened ? deref(rd<uintptr_t>(rd<uintptr_t>(child + kToursStack) + (opened - 1) * 8)) : 0;
        if (!cvm || vt_rva(cvm) != kContentVmVt) return false;
        // Rows are the list's tour items in order (non-tour items were skipped when read).
        const uint32_t n = rd<uint32_t>(cvm + kCvItemsCount) >> 17;
        int k = 0;
        for (uint32_t i = 0; i < n && i < 32 && !it; ++i) {
          const uintptr_t c = deref(rd<uintptr_t>(rd<uintptr_t>(cvm + kCvItems) + i * 8));
          if (c && vt_rva(c) == kTourItemVt && k++ == index) it = c;
        }
      } else {
        if (opened) return false;
        const uintptr_t feat = hptr(vm + kTvFeatured);
        int i = index;
        if (feat) {
          if (i == 0) it = feat;
          --i;
        }
        const uint32_t n = rd<uint32_t>(vm + kTvItemsCount) >> 17;
        if (!it && i >= 0 && uint32_t(i) < n) it = deref(rd<uintptr_t>(rd<uintptr_t>(vm + kTvItems) + size_t(i) * 8));
      }
      if (!it) return false;
      const uintptr_t fn = rd<uintptr_t>(rd<uintptr_t>(it) + kItemPrimarySlot * 8);
      for (const auto& t : kItemTypes)
        if (vt_rva(it) == t.vt && fn == b + t.primary) {
          reinterpret_cast<VmFn>(fn)(it);
          return true;
        }
      return false;
    }
    case Act::Travel:
      // The Timeline's entry `index`, or the Map's card: the card's own Go to Tour (Travel's Yes/No).
      if (s.kind == Kind::Timeline)
        return index >= 0 && size_t(index) < s.ext.size() && menus_ext::timeline_travel(s.ext_page, s.ext[size_t(index)].raw);
      if (s.kind == Kind::Map) return menus_ext::map_travel(s.ext_page);
      return false;
    case Act::Title:
    case Act::TitleCall: {
      // Title: entry `index` of kTitleCmds. TitleCall (the lab): the delegate at offset `index`, if its
      // function is one of the view model's known ones.
      if (s.kind != Kind::Title) return false;
      const uintptr_t vm = hptr(s.page + kPageVm);
      if (!vm || vt_rva(vm) != kTitleVmVt) return false;
      size_t off = 0;
      uintptr_t want = 0;
      if (a == Act::Title) {
        if (index < 0 || size_t(index) >= std::size(kTitleCmds)) return false;
        off = kTitleCmds[index].off, want = kTitleCmds[index].fn;
      } else {
        off = size_t(index);
        const uintptr_t f = title_fn(vm, off);
        for (const uintptr_t k : kTitleOther) want = f == b + k ? k : want;
        for (const auto& t : kTitleCmds) want = t.fn && f == b + t.fn ? t.fn : want;
      }
      const uintptr_t fn = title_fn(vm, off);
      if (!want || fn != b + want) return false;
      reinterpret_cast<VmFn>(fn)(vm);
      return true;
    }
    case Act::Row: {
      if (s.kind != Kind::Blade) return false;
      const uintptr_t vm = hptr(s.page + kPageVm);
      if (!vm || vt_rva(vm) != kBladeVmVt) return false;
      const uint32_t n = rd<uint32_t>(vm + kBladeItemsCount) >> 17;
      if (index < 0 || uint32_t(index) >= n) return false;
      const uintptr_t it = deref(rd<uintptr_t>(rd<uintptr_t>(vm + kBladeItems) + size_t(index) * 8));
      if (!it || vt_rva(it) != kBladeItemVt || !rd<uint8_t>(it + kBladeItemEnabled)) return false;
      reinterpret_cast<VmFn>(b + kBladeActivate)(it);
      return true;
    }
    case Act::Yes:
    case Act::No: {
      if (s.kind != Kind::Confirm) return false;
      const uintptr_t vm = hptr(s.page + kMsgPageVm);
      if (!vm || vt_rva(vm) != kMsgBoxVmVt) return false;
      const uint32_t bit = a == Act::Yes ? 1 : 2;
      if (!(rd<uint32_t>(vm + kMsgButtons) & bit)) return false;
      reinterpret_cast<VmFn>(b + (a == Act::Yes ? kMsgButton1 : kMsgButton2))(vm);
      return true;
    }
    case Act::PauseCmd20: {
      // The lab only: the delegate must hold the expected function.
      if (s.kind != Kind::Pause) return false;
      const uintptr_t vm = hptr(s.page + kPageVm);
      if (!vm || vt_rva(vm) != kPauseVmVt || title_fn(vm, kPauseCmd20Off) != b + kPauseCmd20) return false;
      reinterpret_cast<VmFn>(b + kPauseCmd20)(vm);
      return true;
    }
    case Act::QuitTour:
    case Act::QuitDesktop:
    case Act::Options: {
      if (s.kind == Kind::Blade && a == Act::QuitDesktop) {
        const uintptr_t vm = hptr(s.page + kPageVm);
        if (!vm || vt_rva(vm) != kBladeVmVt) return false;
        reinterpret_cast<VmFn>(b + kPauseQuitDesktop)(vm);
        return true;
      }
      if (s.kind != Kind::Pause) return false;
      const uintptr_t vm = hptr(s.page + kPageVm);
      if (!vm || vt_rva(vm) != kPauseVmVt) return false;
      const uintptr_t fn = a == Act::QuitTour ? kPauseQuitTour : a == Act::QuitDesktop ? kPauseQuitDesktop : kPauseOptions;
      reinterpret_cast<VmFn>(b + fn)(vm);
      return true;
    }
    case Act::Sound: {
      // The lab: the game's generic accept (0) or denied (1) sound.
      const uint32_t ev = index ? ui_sound(kUiSoundDenied, 0x150) : ui_sound(kUiSoundAccept, 0x128);
      // The two switches 0x1825cb0 checks before it posts an event (static): sound on, and its
      // engine up. Without an audio device (the lab) either may be off.
      ACO_LOG("menus: [ui thread %lu] the game's %s sound, event %u (sound switches %u %u)", GetCurrentThreadId(),
              index ? "denied" : "accept", ev, rd<uint8_t>(b + 0x4feec00), rd<uint8_t>(b + 0x4fed973));
      return ev != 0;
    }
    default: return false;
  }
}

void hide_entity(uintptr_t entity, bool hide, int method) {
  if (method == 0) reinterpret_cast<SetHiddenFn>(base() + kSetHidden)(entity, hide, true);
  else if (method == 1) reinterpret_cast<SetVisibleFn>(base() + kSetVisible)(entity, !hide, true);
}

// The pages Aegis hid (UI thread): restored when they are no longer drawn over, forgotten when
// popped (their entity goes with them). A page under the top one stays hidden while the screens are
// on, so coming back to it (Options -> back to pause) doesn't flash the game's page.
struct Hidden {
  uintptr_t page, entity;
  int method;
};
std::vector<Hidden> g_hidden;
std::atomic<bool> g_cards_active{false};  // the screens are on (the option and the phone, or forced)

void apply_hiding(const std::vector<StackPage>& st, const Snap& s) {
  const int force = g_hide_force.load();
  const uintptr_t want_top = s.page && s.state == 3 && (force == 1 || (force < 0 && g_hide_want.load() == s.page &&
                                                                       g_undrivable.load() != s.page))
                                 ? s.page
                                 : 0;
  const bool keep_below = force == 1 || (force < 0 && g_cards_active.load());
  for (size_t i = 0; i < g_hidden.size();) {
    const Hidden h = g_hidden[i];
    bool in_stack = false;
    for (const auto& p : st) in_stack = in_stack || p.page == h.page;
    const bool want = in_stack && (h.page == want_top || (h.page != s.page && keep_below));
    if (want) {
      ++i;
      continue;
    }
    if (in_stack) {
      hide_entity(h.entity, false, h.method);
      ACO_LOG("menus: [ui thread %lu] the game's page shown again", GetCurrentThreadId());
    }
    g_hidden.erase(g_hidden.begin() + long(i));
  }
  if (!want_top) return;
  for (const auto& h : g_hidden)
    if (h.page == want_top) return;
  const uintptr_t entity = rd<uintptr_t>(want_top + kPageEntity);
  if (!entity) return;
  const int method = g_hide_cover.load() ? 2 : g_hide_method.load();
  hide_entity(entity, true, method);
  g_hidden.push_back({want_top, entity, method});
  ACO_LOG("menus: [ui thread %lu] the game's page hidden (entity %llx, method %d)", GetCurrentThreadId(),
          static_cast<unsigned long long>(entity), method);
}

void __fastcall mgr_update_hook(uintptr_t mgr) {
  g_mgr_update(mgr);
  g_updates.fetch_add(1, std::memory_order_relaxed);
  g_ui_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
  if (mgr != rd<uintptr_t>(base() + kMenuManagerPtr)) return;
  const std::vector<StackPage> st = read_stacks(hub());
  if (g_options_full.load()) {
    bool there = false;
    for (const auto& p : st) there = there || (p.page == g_options_full_page && p.vt == kOptionsPageVt);
    if (!there) g_options_full.store(false), g_options_full_page = 0;
  }
  {
    bool options = false;
    for (const auto& p : st) options = options || p.vt == kOptionsPageVt;
    if (!options) g_opt_section.store(-1), g_options_full_page = 0;
    else if (!g_options_full_page && !st.empty() && st.back().vt == kOptionsPageVt) g_options_full_page = st.back().page;
  }
  if (const int64_t want = g_opt_section_want.exchange(-2); want != -2) {
    if (want < 0) {
      g_opt_section.store(-1);
    } else {
      for (const auto& p : st)
        if (p.vt == kOptionsPageVt)
          if (const uintptr_t vm = hptr(p.page + kPageVm)) g_opt_section.store(section_index(vm, uint32_t(want)));
    }
  }
  take_snapshot(st);
  Snap s;
  {
    std::lock_guard lk(g_snap_mu);
    s = g_snap;
  }
  Pending p;
  {
    std::lock_guard lk(g_act_mu);
    p = g_pending;
    g_pending = {};
  }
  if (p.act != Act::None && p.t > 0 && now_s() - p.t > 2.0) {
    // The menu update didn't run for a while (a load): a late tap would surprise, so it's dropped.
    ACO_LOG("menus: [ui thread %lu] %s from %.1f s ago dropped", GetCurrentThreadId(), act_name(p.act), now_s() - p.t);
    p.act = Act::None;
    g_act_result.store(-1);
  }
  if (p.act != Act::None) {
    g_refused_by_design = false;
    const bool ok = (!p.serial || p.serial == s.serial) && run_action(p.act, p.index, s);
    ACO_LOG("menus: [ui thread %lu] %s on serial %llu: %s", GetCurrentThreadId(), act_name(p.act),
            static_cast<unsigned long long>(s.serial), ok ? "done" : "refused");
    g_act_result.store(ok ? 1 : -1);
    // The safety net: Aegis can't drive this page, so the person gets the game's own back at once
    // (shown again below, and not drawn over until it leaves the top), never a screen that does nothing.
    // (Only for the phone's taps: the lab's verbs probe pages and expect refusals.)
    // A refusal by design (a locked character: the game's own list refuses it too) isn't one.
    if (!ok && !g_refused_by_design && s.page && p.serial && p.serial == s.serial &&
        g_undrivable.exchange(s.page) != s.page) {
      g_hide_want.store(0);
      ACO_LOG("menus: [ui thread %lu] the game's own page takes over (%s refused)", GetCurrentThreadId(),
              act_name(p.act));
    }
  }
  apply_option_sets(s);
  apply_hiding(st, s);
  menus_ext::on_ui_thread();
}

bool hook_update() {
  auto* slot = reinterpret_cast<uintptr_t*>(base() + kMenuManagerGameVt + kMgrUpdateSlot * 8);
  if (!readable(reinterpret_cast<uintptr_t>(slot), 8) || *slot != base() + kMgrUpdate) {
    ACO_LOG("menus: MenuManagerGame update slot mismatch: off");
    return false;
  }
  g_mgr_update = reinterpret_cast<UpdateFn>(*slot);
  DWORD old;
  if (!VirtualProtect(slot, 8, PAGE_READWRITE, &old)) return false;
  *slot = reinterpret_cast<uintptr_t>(&mgr_update_hook);
  VirtualProtect(slot, 8, old, &old);
  return true;
}

void install_hooks() {
  if (g_hooked.load()) return;
  static unsigned tries = 0;
  if (++tries % 60) return;
  if (!sigs_ok()) return;
  const uintptr_t mgr = rd<uintptr_t>(base() + kMenuManagerPtr);
  if (!mgr || rd<uintptr_t>(mgr) != base() + kMenuManagerGameVt) return;
  const bool ok = hook_update();
  g_hooked.store(true);  // one attempt: a mismatch stays off
  ACO_LOG("menus: MenuManagerGame update hook %s", ok ? "on" : "off");
  if (!ok) g_mgr_update = nullptr;
}
bool hooked() { return g_hooked.load() && g_mgr_update; }

// Keys the game's page still takes while Aegis draws over it (the tour menu isn't hidden, only
// covered): Esc closes or goes back, Q/E change tabs. SendInput, as the walk's keys; held 80 ms
// (the game samples keys once a frame).
void key_tap(WORD vk, int times = 1) {
  std::thread([vk, times] {
    for (int i = 0; i < times; ++i) {
      INPUT in[1]{};
      in[0].type = INPUT_KEYBOARD;
      in[0].ki.wVk = vk;
      in[0].ki.wScan = WORD(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
      in[0].ki.dwFlags = KEYEVENTF_SCANCODE;
      SendInput(1, in, sizeof(INPUT));
      Sleep(80);
      in[0].ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP;
      SendInput(1, in, sizeof(INPUT));
      Sleep(120);
    }
  }).detach();
}

// Queue an action for the UI thread and wait for it (the lab verb).
std::string act_and_wait(Act a, uint64_t serial, bool& ok, int index = 0) {
  if (!hooked()) return lab_error(ok, "the menu update is not hooked");
  g_act_result.store(0);
  {
    std::lock_guard lk(g_act_mu);
    g_pending = {a, index, serial};
  }
  for (int i = 0; i < 150 && g_act_result.load() == 0; ++i) Sleep(10);
  const int r = g_act_result.load();
  if (!r) {
    std::lock_guard lk(g_act_mu);
    g_pending = {};
    return lab_error(ok, "the menu manager did not update");
  }
  if (r < 0) return lab_error(ok, std::string(act_name(a)) + " refused for the top page");
  return "{\"done\":" + json_str(act_name(a)) + "}";
}

// ---- the game's pictures, taken from its own draws (render and drawing threads) ----
// The screen wants some pictures (PicRef: a view and its texture, found on the UI thread). The
// sprite sink sees every UI sprite draw's t69/t70 views; a wanted view whose resource is the wanted
// texture is AddRef'd there and copied at the next Present into an atlas (BC7, the format of the
// game's photos, emblems and portraits), which ui::render samples. A texture is never touched unless
// the game is drawing it in that frame.
std::mutex g_pic_mu;  // g_pic_want, g_pic_seen
struct Want {
  PicRef ref;
  bool have = false;  // in the atlas, or taken at a draw and waiting for the copy
};
std::vector<Want> g_pic_want;
struct Seen {
  PicRef ref;
  ID3D11Texture2D* tex;  // AddRef'd at the draw
};
std::vector<Seen> g_pic_seen;
std::atomic<bool> g_pic_any{false};
// The title's backdrop layers as the game draws them (g_bg_want), in draw order; under g_pic_mu.
PicRef g_bg_refs[2];
int g_bg_n = 0;
bool is_desc(ID3D11ShaderResourceView* v, UINT w, UINT h, DXGI_FORMAT f, UINT mips, uintptr_t* tex) {
  ID3D11Resource* res = nullptr;
  v->GetResource(&res);
  if (!res) return false;
  *tex = reinterpret_cast<uintptr_t>(res);
  ID3D11Texture2D* t = nullptr;
  D3D11_TEXTURE2D_DESC d{};
  if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t)))) {
    t->GetDesc(&d);
    t->Release();
  }
  res->Release();
  return d.Width == w && d.Height == h && d.Format == f && (!mips || d.MipLevels == mips);
}

// Lab recording of the draws themselves (`menu draws`).
std::mutex g_spr_mu;
std::atomic<int> g_spr_state{0};  // 1 armed (from the next Present), 2 recording, 0 off
struct SprRec {
  uintptr_t srv[2], tex[2];
  D3D11_TEXTURE2D_DESC d[2];
  unsigned first, n;
};
std::vector<SprRec> g_spr_log;
unsigned g_spr_seq = 0;

void record_sprite(ID3D11ShaderResourceView* t69, ID3D11ShaderResourceView* t70) {
  SprRec r{};
  ID3D11ShaderResourceView* v[2] = {t69, t70};
  for (int i = 0; i < 2; ++i) {
    r.srv[i] = reinterpret_cast<uintptr_t>(v[i]);
    if (!v[i]) continue;
    ID3D11Resource* res = nullptr;
    v[i]->GetResource(&res);
    if (!res) continue;
    r.tex[i] = reinterpret_cast<uintptr_t>(res);
    ID3D11Texture2D* t = nullptr;
    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t)))) {
      t->GetDesc(&r.d[i]);
      t->Release();
    }
    res->Release();
  }
  std::lock_guard lk(g_spr_mu);
  const unsigned seq = g_spr_seq++;
  for (auto& e : g_spr_log)
    if (e.srv[1] == r.srv[1] && e.srv[0] == r.srv[0]) {
      ++e.n;
      return;
    }
  if (g_spr_log.size() >= 256) return;
  r.first = seq, r.n = 1;
  g_spr_log.push_back(r);
}

void sprite_sink(ID3D11ShaderResourceView* t69, ID3D11ShaderResourceView* t70) {
  if (g_spr_state.load(std::memory_order_relaxed) == 2) record_sprite(t69, t70);
  if (g_bg_want.load(std::memory_order_relaxed) && t69 && t70) {
    uintptr_t tex69 = 0, tex70 = 0;
    if (is_desc(t69, 4, 4, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, 0, &tex69) &&
        is_desc(t70, 2048, 1024, DXGI_FORMAT_BC7_UNORM, 1, &tex70)) {
      const PicRef r{reinterpret_cast<uintptr_t>(t70), tex70};
      std::lock_guard lk(g_pic_mu);
      bool known = false;
      for (int i = 0; i < g_bg_n; ++i) known = known || g_bg_refs[i] == r;
      if (!known && g_bg_n < 2) g_bg_refs[g_bg_n++] = r;
    }
  }
  if (!g_pic_any.load(std::memory_order_relaxed)) return;
  for (ID3D11ShaderResourceView* v : {t69, t70}) {
    if (!v) continue;
    std::lock_guard lk(g_pic_mu);
    for (auto& w : g_pic_want) {
      if (w.have || w.ref.srv != reinterpret_cast<uintptr_t>(v)) continue;
      ID3D11Resource* res = nullptr;
      v->GetResource(&res);
      ID3D11Texture2D* t = nullptr;
      if (res && reinterpret_cast<uintptr_t>(res) == w.ref.tex &&
          SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t)))) {
        g_pic_seen.push_back({w.ref, t});  // keeps the QueryInterface reference
        w.have = true;
      }
      if (res) res->Release();
      break;
    }
  }
}

// The atlas (render thread): shelves of pictures, 4 texels apart (BC blocks).
constexpr int kAtlasW = 4096, kAtlasH = 4096, kAtlasPad = 4;  // 16 MB, only while menus show
struct Cell {
  PicRef ref;
  int x, y, w, h;
};
struct Atlas {
  ID3D11Texture2D* tex = nullptr;
  ID3D11ShaderResourceView* srv = nullptr;
  std::vector<Cell> cells;
  int sx = 0, sy = 0, sh = 0;  // the open shelf
  std::vector<PicRef> want;    // the last set asked for
  unsigned idle = 0;           // Presents with nothing wanted
  unsigned copies = 0, fails = 0;
} g_atlas;
std::atomic<unsigned> g_pic_stat_want{0}, g_pic_stat_cells{0}, g_pic_stat_copies{0}, g_pic_stat_fails{0};

void atlas_release() {
  if (g_atlas.srv) g_atlas.srv->Release();
  if (g_atlas.tex) g_atlas.tex->Release();
  g_atlas = {};
}
bool atlas_place(int w, int h, int* x, int* y) {
  Atlas& A = g_atlas;
  if (A.sx + w > kAtlasW) A.sy += A.sh + kAtlasPad, A.sx = 0, A.sh = 0;
  if (A.sy + h > kAtlasH || w > kAtlasW) return false;
  *x = A.sx, *y = A.sy;
  A.sx += w + kAtlasPad;
  A.sh = std::max(A.sh, h);
  return true;
}
bool bc7(DXGI_FORMAT f) {
  return f == DXGI_FORMAT_BC7_UNORM || f == DXGI_FORMAT_BC7_UNORM_SRGB || f == DXGI_FORMAT_BC7_TYPELESS;
}

// Asks for `want` (in any order, no duplicates needed) and copies what the game drew since.
void pics_update(ID3D11Device* dev, ID3D11DeviceContext* imm, std::vector<PicRef> want) {
  Atlas& A = g_atlas;
  std::sort(want.begin(), want.end(), [](const PicRef& a, const PicRef& b) {
    return a.srv != b.srv ? a.srv < b.srv : a.tex < b.tex;
  });
  want.erase(std::unique(want.begin(), want.end()), want.end());
  auto wanted = [&](const PicRef& r) { return std::find(want.begin(), want.end(), r) != want.end(); };
  std::vector<Seen> seen;
  {
    std::lock_guard lk(g_pic_mu);
    if (want != A.want) {
      // A new set: forget pictures no longer shown (their textures may be freed and their
      // addresses reused), keep the rest, and wait for the game to draw the new ones.
      A.cells.erase(std::remove_if(A.cells.begin(), A.cells.end(), [&](const Cell& c) { return !wanted(c.ref); }),
                    A.cells.end());
      for (auto& s : g_pic_seen)
        if (!wanted(s.ref)) s.tex->Release(), s.tex = nullptr;
      g_pic_seen.erase(std::remove_if(g_pic_seen.begin(), g_pic_seen.end(), [](const Seen& s) { return !s.tex; }),
                       g_pic_seen.end());
      g_pic_want.clear();
      for (const auto& r : want) {
        bool have = false;
        for (const auto& c : A.cells) have = have || c.ref == r;
        for (const auto& s : g_pic_seen) have = have || s.ref == r;
        g_pic_want.push_back({r, have});
      }
      A.want = want;
      g_pic_any.store(!want.empty());
    }
    seen.swap(g_pic_seen);
  }
  A.idle = want.empty() ? A.idle + 1 : 0;
  g_pic_stat_want.store(unsigned(want.size()));
  g_pic_stat_cells.store(unsigned(A.cells.size()));
  g_pic_stat_copies.store(A.copies);
  g_pic_stat_fails.store(A.fails);
  if (A.idle > 300 && A.tex) {
    atlas_release();  // ten seconds without menus: give the memory back
    return;
  }
  if (seen.empty()) return;
  if (!A.tex) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = kAtlasW, d.Height = kAtlasH, d.MipLevels = 1, d.ArraySize = 1;
    d.Format = DXGI_FORMAT_BC7_TYPELESS;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = DXGI_FORMAT_BC7_UNORM;  // the stored values as they are: display values, as the photo's
    v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    v.Texture2D.MipLevels = 1;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &A.tex)) || FAILED(dev->CreateShaderResourceView(A.tex, &v, &A.srv))) {
      ACO_LOG("menus: the picture atlas could not be made");
      atlas_release();
      for (auto& s : seen) s.tex->Release();
      return;
    }
    ACO_LOG("menus: picture atlas %dx%d", kAtlasW, kAtlasH);
  }
  bool full = false;
  for (auto& s : seen) {
    D3D11_TEXTURE2D_DESC d{};
    s.tex->GetDesc(&d);
    int x = 0, y = 0;
    const bool fits = bc7(d.Format) && d.SampleDesc.Count == 1 && d.ArraySize == 1 && d.Width % 4 == 0 &&
                      d.Height % 4 == 0 && d.Width >= 4 && d.Height >= 4;
    if (fits && !full && atlas_place(int(d.Width), int(d.Height), &x, &y)) {
      imm->CopySubresourceRegion(A.tex, 0, UINT(x), UINT(y), 0, s.tex, 0, nullptr);
      A.cells.push_back({s.ref, x, y, int(d.Width), int(d.Height)});
      ++A.copies;
    } else if (fits) {
      full = true;
    } else {
      ++A.fails;
    }
    s.tex->Release();
  }
  if (full) {
    // Out of room: start again; the game draws them again within a frame.
    ACO_LOG("menus: picture atlas full (%zu pictures): reset", A.cells.size());
    A.cells.clear();
    A.sx = A.sy = A.sh = 0;
    std::lock_guard lk(g_pic_mu);
    for (auto& w : g_pic_want) w.have = false;
    for (auto& s : g_pic_seen) s.tex->Release();
    g_pic_seen.clear();
  }
}

// Where a picture is in the atlas (none until the game has drawn it).
ui::MenuPic pic_for(const PicRef& r, float focus_y = 0.5f, float focus_x = 0.5f) {
  ui::MenuPic p;
  if (!r.ok() || !g_atlas.srv) return p;
  for (const auto& c : g_atlas.cells)
    if (c.ref == r) {
      // Half a texel in from the edges: bilinear sampling stays inside the picture. The game's UI
      // textures are stored bottom row first (live r47: photos and emblems came out upside down).
      p.uv[0] = (float(c.x) + 0.5f) / kAtlasW, p.uv[3] = (float(c.y) + 0.5f) / kAtlasH;
      p.uv[2] = (float(c.x + c.w) - 0.5f) / kAtlasW, p.uv[1] = (float(c.y + c.h) - 0.5f) / kAtlasH;
      p.aspect = float(c.w) / float(c.h);
      p.focus_y = focus_y, p.focus_x = focus_x;
      break;
    }
  return p;
}

// ---- the screen (render thread) ----
std::atomic<int> g_force{-1};  // lab: 1 cards without a phone, 0 never, -1 the option and the phone
struct Drawn {
  uint64_t serial = 0;  // the snapshot drawn (0 = nothing)
  struct Key {
    std::string key;
    Act act;
    int index;
    float value = 0;  // Act::Set: the value to set (index = the option's label id)
  };
  std::vector<Key> keys;  // item key -> action
  ui::Scroller scroll;
  float map[4] = {0, 0, 1, 1};  // the frame in the video
  float k = 1, frame_h = 1, frame_w = 1;  // px per pt, the frame's size
  ui::Rect list;                 // the list's viewport, frame pixels
  struct Slider {
    std::string key;
    ui::Rect r;          // the item, frame pixels
    uint32_t label;
    float min, max, step;
  };
  std::vector<Slider> sliders;
};
std::mutex g_drawn_mu;
Drawn g_drawn;
int g_selected = 0;              // a tour list's selected row (Aegis's own), under g_drawn_mu
uint64_t g_selected_serial = 0;  // the list it belongs to
std::atomic<bool> g_cards_on{false};
std::atomic<bool> g_cards_confirm{false};  // the drawn screen is a Yes/No
ui::DrawList g_list;
struct Status {
  bool active = false, drawn = false;
  std::string why = "off", regions, screen;
  uint64_t serial = 0;
  float px_per_pt = 0;
} g_status;
std::mutex g_status_mu;

double now_s() {
  static LARGE_INTEGER f{};
  if (!f.QuadPart) QueryPerformanceFrequency(&f);
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return double(c.QuadPart) / double(f.QuadPart);
}

bool cards_wanted(const TouchView* v, std::string* why) {
  const int f = g_force.load();
  if (f == 0) return *why = "forced off", false;
  if (!sigs_ok() || !hooked()) return *why = "not hooked", false;
  if (!ui::fonts_ready()) return *why = "no fonts", false;
  if (stereo_active()) return *why = "stereo", false;
  if (f == 1) return *why = "forced on", true;
  if (!config().touch_menu_cards) return *why = "[touch] menu_cards=off", false;
  if (!v || v->orientation.empty()) return *why = "no phone", false;
  if (!v->items) return *why = "the phone does not press items", false;
  if (!v->groups) return *why = "the phone does not scroll groups", false;
  return *why = "on", true;
}

// Where the frame sits in the phone's video (fractions), and the metrics (as the dialogue cards).
ui::Metrics metrics_for(const TouchView* v, float W, float H, float* map) {
  map[0] = map[1] = 0, map[2] = map[3] = 1;
  if (!v || v->orientation.empty() || !(v->video[2] > 0) || !(v->video[3] > 0))
    return ui::default_metrics(W, H, H > W, false);
  const float va = v->video[2] / v->video[3], fa = W / H;
  if (fa >= va) map[2] = 1, map[3] = va / fa, map[1] = (1 - map[3]) * 0.5f;
  else map[3] = 1, map[2] = fa / va, map[0] = (1 - map[2]) * 0.5f;
  ui::Metrics m;
  m.frame_w = W;
  m.frame_h = H;
  m.px_per_pt = H / (v->video[3] * map[3]);
  m.portrait = H > W;
  m.left_hand = v->hand == "left";
  auto fx = [&](float pt) { return ((pt - v->video[0]) / v->video[2] - map[0]) / map[2]; };
  auto fy = [&](float pt) { return ((pt - v->video[1]) / v->video[3] - map[1]) / map[3]; };
  float x0 = std::clamp(fx(v->safe[0]), 0.0f, 1.0f), x1 = std::clamp(fx(v->safe[0] + v->safe[2]), 0.0f, 1.0f);
  float y0 = std::clamp(fy(v->safe[1]), 0.0f, 1.0f), y1 = std::clamp(fy(v->safe[1] + v->safe[3]), 0.0f, 1.0f);
  if (!(v->safe[2] > 0) || x1 <= x0 || y1 <= y0) x0 = y0 = 0, x1 = y1 = 1;
  m.safe = {x0 * W, y0 * H, (x1 - x0) * W, (y1 - y0) * H};
  return m;
}

void region(std::string& out, const char* kind, const ui::Rect& r, float W, float H, const float* mp,
            const std::string& extra) {
  float x = mp[0] + r.x / W * mp[2], y = mp[1] + r.y / H * mp[3], w = r.w / W * mp[2], h = r.h / H * mp[3];
  x = std::clamp(x, 0.0f, 1.0f), y = std::clamp(y, 0.0f, 1.0f);
  w = std::clamp(w, 0.0f, 1.0f - x), h = std::clamp(h, 0.0f, 1.0f - y);
  char b[160];
  snprintf(b, sizeof(b), "%s{\"kind\":\"%s\",\"x\":%.5f,\"y\":%.5f,\"w\":%.5f,\"h\":%.5f", out.empty() ? "" : ",", kind,
           x, y, w, h);
  out += b;
  out += extra + "}";
}

constexpr uint32_t kOptionsPageHash = 0xde9bfe2f, kCreditsPageHash = 0x3157ebf1;  // CRC32 of the type names
// A label by its string id, or English when the lookup gives nothing.
std::u32string loc_or(uint32_t id, const char32_t* fallback) {
  const std::u32string t = u32(loc_text(id));
  return t.empty() ? std::u32string(fallback) : t;
}

// The tour menu's tabs, in the game's order (Q/E step through them); Controls is the phone's help.
template <typename Keys>
void add_tabs(ui::MenuScreen& s, Keys& keys, int tab, const std::string& pre) {
  s.tabs = {U"Map", loc_or(kLocTours, U"Tours"), U"Characters", U"Timeline", U"Help"};
  s.tab = tab, s.tab_prefix = pre + "t";
  for (int t = 0; t < 5; ++t) keys.push_back({"t." + std::to_string(t), Act::Tab, t - tab});
}

// The phone's controls in the Discovery Tour (layout revision 22, dist/touch/5059/README.md).
const char32_t* kHelp[][2] = {
    {U"Tap the ground", U"Walk there; tap a person or object to go up to it"},
    {U"Drag", U"Look around"},
    {U"Map", U"Pinch to zoom, drag to move, double tap to zoom in; long press a tour to go there"},
    {U"Tours", U"The tour menu: tours, characters, the timeline"},
    {U"Conversations", U"Tap a card to answer; Skip and Close are at the top"},
    {U"Learn More", U"Scroll the text; Transcript, Listen and Photo under your thumb"},
    {U"Photo mode, Torch, Meditate, Ikaros", U"Buttons at the edge of the screen while exploring"},
    {U"Menus", U"Big rows like these; lists scroll under your finger"},
};

// The English labels of the tour's pause rows, until their string ids are known (docs/MENUS.md).
// The third ends the tour (kPauseQuitTour): the game then shows the story's end screen, not the title.
const char32_t* kPauseLabels[] = {U"Resume", U"Options", U"Quit Tour", U"Quit to Desktop"};

void draw_screen(IDXGISwapChain* sc) {
  TouchView view;
  const bool have_view = quiver_touch_view(&view);
  std::string why;
  const bool active = cards_wanted(have_view ? &view : nullptr, &why);
  Snap snap;
  {
    std::lock_guard lk(g_snap_mu);
    snap = g_snap;
  }
  const bool supported = snap.kind != Kind::None && snap.state == 3 && snap.page != g_undrivable.load();
  // Text the fonts can't draw (a CJK or Arabic game language) keeps the game's own UI.
  const bool covered = ui::fonts_cover(u32(snap.title)) && ui::fonts_cover(u32(snap.body));
  DXGI_SWAP_CHAIN_DESC d{};
  sc->GetDesc(&d);
  UINT rw = d.BufferDesc.Width, rh = d.BufferDesc.Height;
  if (vswap_active()) vswap_real_size(sc, &rw, &rh);
  // A portrait phone showing the 16:9 frame (the layout's "rotation": "fit") gets the game's own
  // page until menus have their portrait framing (docs/MENUS.md).
  const bool band = have_view && view.orientation == "portrait" && rw > rh;
  // The Map tab is Aegis's in portrait too (docs/MENUS.md, "The map in portrait"); the lab's
  // `menu pmap game` gives it back to the game there, as before.
  const bool map_portrait =
      snap.kind == Kind::Map && g_pmap_force.load() == 0 && (rh > rw || (have_view && view.orientation == "portrait"));
  const bool draw = active && supported && covered && !band && !map_portrait;
  g_map_drawn.store(draw && snap.kind == Kind::Map);
  if (!(draw && snap.kind == Kind::Map)) map_touch_sheet(0, 0);
  // Under Aegis's bar the game's own tab bar and header and its key hints are cut off the map tab
  // (core/screen.h, screen_clip_band; docs/MENUS.md, "The map's chrome"). The game lays its map page
  // out again for a portrait frame, so the band there is its own. While dialogue's pan still shows
  // the game a 16:9 frame (just after the Tours tab), the frame is landscape.
  const bool game_tall = rh > rw && !vswap_active();
  g_map_tall.store(draw && snap.kind == Kind::Map && game_tall);
  // Travel's Yes/No over the portrait map keeps the portrait frame (dialog_pan stays off for it:
  // menus_portrait_map_confirm), so the map behind it doesn't change. Not the map's cut: it would
  // also cut the game's shade behind the Yes/No, leaving bright strips (aegis-touch2 r43); the
  // dimmed tabs show instead, as in landscape.
  g_confirm_on_map.store(draw && snap.kind == Kind::Confirm && snap.over_map && rh > rw);
  if (draw && snap.kind == Kind::Map && game_tall) screen_clip_band(g_pmap_top.load(), g_pmap_bottom.load());
  else if (draw && snap.kind == Kind::Map) screen_clip_band(menus_ext::kMapChromeTop, menus_ext::kMapChromeBottom);
  else screen_clip_band(0, 1);
  // M-C1: with a tour's card up, Aegis draws it at the side away from the thumb and the game's card
  // (beside the tapped icon) is dropped at the draw (menus_ext::skip_game_card). It stays
  // dropped while the card closes (the view model empties first), until the game shows a card that
  // isn't a tour's (a site's, which stays the game's) or the map tab goes.
  {
    static bool tour_last = false;
    const bool map_drawn = draw && snap.kind == Kind::Map;
    if (!map_drawn) tour_last = false;
    else if (!snap.ext.empty()) tour_last = snap.ext[0].travel;
    else if (menus_ext::map_card_up()) tour_last = false;  // a card Aegis doesn't read
    // (no card: closing, keep what the last one was)
    menus_ext::skip_game_card(map_drawn && tour_last);
  }
  g_cards_active.store(active && !band);
  // Covered, not hidden: the tour menu (its keys must work) and the title (its backdrop is taken
  // from its own draws).
  g_hide_cover.store(snap.kind == Kind::Tours || snap.kind == Kind::TourList || snap.kind == Kind::Custom ||
                     snap.kind == Kind::Controls || snap.kind == Kind::Title || snap.kind == Kind::Timeline ||
                     snap.kind == Kind::Map);
  // The title's art, also behind a Yes/No it asks (Quit to Desktop, New Game).
  const bool title_art = draw && (snap.kind == Kind::Title || (snap.kind == Kind::Confirm && snap.over_title));
  if (g_bg_want.exchange(title_art) != title_art) {
    std::lock_guard lk(g_pic_mu);
    g_bg_n = 0;  // a new title screen: find its backdrop again
  }
  g_hide_want.store(draw ? snap.page : 0);
  g_cards_confirm.store(draw && snap.kind == Kind::Confirm);
  g_cards_on.store(draw);
  const float W = float(rw), H = float(rh);
  float mp[4];
  const ui::Metrics m = metrics_for(have_view ? &view : nullptr, W, H, mp);
  // The pictures this screen shows, taken from the game's draws of them (pics_update).
  {
    std::vector<PicRef> want;
    if (draw) {
      for (const auto* v : {&snap.thumbs, &snap.pics})
        for (const auto& r : *v)
          if (r.ok()) want.push_back(r);
      if (snap.detail.ok()) want.push_back(snap.detail);
      if (title_art) {
        std::lock_guard lk(g_pic_mu);
        for (int i = 0; i < g_bg_n; ++i) want.push_back(g_bg_refs[i]);
      }
    }
    ID3D11Device* dev = nullptr;
    if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) && dev) {
      ID3D11DeviceContext* imm = nullptr;
      dev->GetImmediateContext(&imm);
      if (imm) pics_update(dev, imm, std::move(want)), imm->Release();
      dev->Release();
    }
  }
  // The title's art (its layers in draw order, landscape moved a fifth of the width away from the
  // column so its figures stay in view) over a dark backdrop.
  auto title_backdrop = [&] {
    PicRef bg[2];
    int nbg = 0;
    {
      std::lock_guard lk(g_pic_mu);
      nbg = g_bg_n;
      for (int i = 0; i < nbg; ++i) bg[i] = g_bg_refs[i];
    }
    g_list.panel({0, 0, W, H}, 0, ui::rgba(16, 19, 24), ui::rgba(7, 8, 11));
    const float shift = m.portrait ? 0 : (m.left_hand ? 0.2f : -0.2f) * W;
    for (int i = 0; i < nbg; ++i) ui::draw_picture(g_list, {shift, 0, W, H}, pic_for(bg[i]));
  };
  auto thumb = [&](size_t i) { return i < snap.thumbs.size() ? pic_for(snap.thumbs[i]) : ui::MenuPic{}; };
  auto pic = [&](size_t i, float focus = 0.5f) { return i < snap.pics.size() ? pic_for(snap.pics[i], focus) : ui::MenuPic{}; };
  g_list.clear();
  std::string regions, screen = "none";
  std::vector<Drawn::Key> keys;
  const std::string pre = "mnu." + std::to_string(snap.serial) + ".";
  if (draw && W > 0 && H > 0) {
    ui::MenuPlaced placed;
    std::lock_guard lk(g_drawn_mu);
    if (g_drawn.serial != snap.serial) g_drawn.scroll.reset();
    g_drawn.scroll.tick(now_s());
    if (snap.kind == Kind::Confirm) {
      screen = "confirm";
      ui::ConfirmScreen c;
      c.title = u32(snap.title);
      c.body = u32(snap.body);
      c.yes_id = pre + "y", c.no_id = pre + "n";
      c.has_no = snap.buttons & 2;
      // The game's own labels are in its layout, not the view model: English until their ids are found.
      if (snap.over_title) title_backdrop();  // the title's own widgets stay covered
      placed = ui::draw_confirm(g_list, m, c, view.hand == "both");
      keys = {{"y", Act::Yes, 0}, {"n", Act::No, 0}};
    } else if (snap.kind == Kind::Pause) {
      screen = "pause";
      // The game's page is hidden; its backdrop picture stays behind a light veil.
      g_list.panel({0, 0, W, H}, 0, ui::rgba(4, 5, 7, 0.35f), ui::rgba(4, 5, 7, 0.5f));
      ui::MenuScreen s;
      s.kicker = U"Paused", s.title = U"Discovery Tour";
      s.bottom_up = true;
      ui::MenuRow r;
      r.title = kPauseLabels[1], r.icon = ui::MenuRow::Icon::Gear, r.chevron = true, r.id = pre + "r1";
      s.rows.push_back(r);
      r = {};
      r.title = kPauseLabels[2], r.id = pre + "r2";
      r.sub = U"Ends this tour and shows its end screen";
      s.rows.push_back(r);
      s.list_id = pre + "l";
      s.primary = kPauseLabels[0], s.primary_id = pre + "p";
      s.ghost = kPauseLabels[3], s.ghost_id = pre + "g";
      keys = {{"p", Act::Back, 0}, {"r1", Act::Options, 0}, {"r2", Act::QuitTour, 0}, {"g", Act::QuitDesktop, 0}};
      placed = ui::draw_menu(g_list, m, s, g_drawn.scroll.offset(), g_drawn.scroll.moving());
      g_drawn.scroll.set_range(std::max(0.0f, placed.content_pt - placed.view_pt));
    } else if (snap.kind == Kind::Tours) {
      screen = "tours";
      // The game's page stays (its keys must work): an opaque backdrop covers it.
      g_list.panel({0, 0, W, H}, 0, ui::rgba(16, 19, 24), ui::rgba(7, 8, 11));
      ui::MenuScreen s;
      s.kicker = loc_or(kLocDiscoveryTour, U"Discovery Tour");
      s.title = loc_or(kLocTours, U"Tours");
      int done = 0, total = 0;
      for (size_t i = 0; i < snap.rows.size(); ++i) {
        const Row& w = snap.rows[i];
        ui::MenuRow r;
        r.title = u32(w.label);
        r.chevron = true;
        r.id = pre + "r" + std::to_string(i);
        r.icon = ui::MenuRow::Icon::Emblem;
        // The tile's photo with its emblem over the corner, as the game's tiles.
        r.thumb = thumb(i), r.picture = pic(i);
        if (r.thumb.ok() || r.picture.ok()) r.icon = ui::MenuRow::Icon::Picture;
        if (w.type == 1) {
          r.kicker = loc_or(kLocSuggested, U"Suggested");
          r.sub = u32(w.sub);
          r.gold = true;
        } else if (w.type == 2) {
          char b[32];
          snprintf(b, sizeof(b), "%d/%d", w.done, w.total);
          r.sub = ui::utf32(b);
          r.progress = w.total > 0 ? float(w.done) / float(w.total) : 0;
          done += w.done, total += w.total;
        } else if (w.type == 3) {
          r.title = loc_or(kLocOptions, U"Options");
          r.icon = ui::MenuRow::Icon::Gear;
        }
        keys.push_back({"r" + std::to_string(i), Act::Item, int(i)});
        s.rows.push_back(r);
      }
      char b[32];
      snprintf(b, sizeof(b), "%d/%d", done, total);
      s.right = ui::utf32(b);
      // Landscape's far side: the suggested tour, with its photo.
      if (!snap.rows.empty() && snap.rows[0].type == 1) {
        s.detail_kicker = loc_or(kLocSuggested, U"Suggested");
        s.detail_title = u32(snap.rows[0].label);
        s.detail_body = u32(snap.rows[0].sub);
        if (!m.portrait) s.detail_pic = thumb(0);  // portrait: no banner, the row shows it
      }
      s.list_id = pre + "l";
      s.lead = ui::MenuScreen::Lead::Close, s.lead_id = pre + "b";
      keys.push_back({"b", Act::Esc, 0});
      // The tabs Aegis offers: the map and the tours, characters and timeline (not the keyboard's controls).
      add_tabs(s, keys, snap.tab, pre);
      placed = ui::draw_menu(g_list, m, s, g_drawn.scroll.offset(), g_drawn.scroll.moving());
      g_drawn.scroll.set_range(std::max(0.0f, placed.content_pt - placed.view_pt));
    } else if (snap.kind == Kind::TourList) {
      screen = "tour list";
      g_list.panel({0, 0, W, H}, 0, ui::rgba(16, 19, 24), ui::rgba(7, 8, 11));
      const bool entries = !snap.rows.empty() && snap.rows[0].type != 4;  // characters or mounts
      auto is_chosen = [&](size_t i) { return i < snap.chosen.size() && snap.chosen[i]; };
      if (g_selected_serial != snap.serial) {
        // Start on the first tour not done yet; in a character or mount list on the current one.
        g_selected = 0;
        for (size_t i = 0; i < snap.rows.size(); ++i)
          if (entries ? is_chosen(i) : !snap.rows[i].done) {
            g_selected = int(i);
            break;
          }
        g_selected_serial = snap.serial;
      }
      g_selected = std::clamp(g_selected, 0, std::max(0, int(snap.rows.size()) - 1));
      // A Select that just applied: its row glows for 0.8 s.
      const double since = g_applied_serial.load() == snap.serial ? now_s() - g_applied_t.load() : 1e9;
      const int flashed = since < 0.8 ? g_applied_index.load() : -1;
      // A Select the UI thread hasn't run yet (it runs at the next menu update).
      bool busy = false;
      {
        std::lock_guard la(g_act_mu);
        busy = g_pending.act == Act::Item && g_pending.serial == snap.serial && g_pending.t > 0 &&
               now_s() - g_pending.t > 0.12;
      }
      ui::MenuScreen s;
      s.kicker = snap.tab == 2 ? std::u32string(U"Characters") : loc_or(kLocTours, U"Tours");
      s.title = u32(snap.title);
      int done = 0, unlocked = 0;
      for (size_t i = 0; i < snap.rows.size(); ++i) {
        const Row& w = snap.rows[i];
        ui::MenuRow r;
        r.title = u32(w.label);
        r.icon = w.type != 4 ? ui::MenuRow::Icon::None : w.done ? ui::MenuRow::Icon::EmblemDone : ui::MenuRow::Icon::Emblem;
        // The game's emblem (a tour's category) or portrait (a character, a mount).
        r.picture = pic(i, 0.3f);
        if (r.picture.ok()) r.icon = ui::MenuRow::Icon::Picture;
        r.check = w.done;
        // The highlighted row (a tap) and, distinct from it, the game's current choice (read back).
        r.selected = int(i) == g_selected;
        r.chosen = entries && is_chosen(i);
        if (r.chosen) r.tag = U"Current";
        if (int(i) == flashed) r.flash = float(1.0 - since / 0.8);
        // A locked one: dimmed with a lock, and an item the phone answers with its "can't".
        r.locked = w.locked, r.enabled = !w.locked;
        r.id = pre + "r" + std::to_string(i);
        if (!w.locked) keys.push_back({"r" + std::to_string(i), Act::None, int(i)});
        s.rows.push_back(r);
        done += w.done ? 1 : 0;
        unlocked += w.locked ? 0 : 1;
      }
      char b[48];
      // As the game's header for characters: "8/35 Unlocked"; tours done for a tour list.
      if (entries) snprintf(b, sizeof(b), "%d/%zu Unlocked", unlocked, snap.rows.size());
      else snprintf(b, sizeof(b), "%d/%zu", done, snap.rows.size());
      s.right = ui::utf32(b);
      if (!snap.rows.empty()) {
        const Row& sel = snap.rows[size_t(g_selected)];
        const bool sel_chosen = entries && is_chosen(size_t(g_selected));
        s.detail_kicker = sel_chosen ? std::u32string(U"Current") : entries && sel.locked ? std::u32string(U"Locked") : s.title;
        s.detail_title = u32(sel.label);
        // A tour's: its category's photo, whose left part the game's own list darkens. A character's
        // or mount's: its portrait, small (the game's is 128 px).
        if (snap.rows[0].type == 4) {
          // Only its right 62%: the game darkens the rest for its list (live r50).
          s.detail_pic = pic_for(snap.detail);
          if (s.detail_pic.ok()) {
            s.detail_pic.uv[0] += (s.detail_pic.uv[2] - s.detail_pic.uv[0]) * 0.38f;
            s.detail_pic.aspect *= 0.62f;
          }
        } else {
          s.detail_pic = pic(size_t(g_selected), 0.3f);
          s.detail_pic_w = 128;
        }
        s.primary = snap.rows[0].type == 4 ? U"Go to tour" : U"Select", s.primary_id = pre + "p";
        s.primary_icon = snap.rows[0].type == 4 ? ui::MenuScreen::PrimaryIcon::Play : ui::MenuScreen::PrimaryIcon::Check;
        if (entries && sel.locked) {
          s.primary = U"Locked", s.primary_icon = ui::MenuScreen::PrimaryIcon::Lock, s.primary_enabled = false;
        } else if (sel_chosen) {
          s.primary = U"Selected", s.primary_enabled = false;  // already the current one
        } else if (busy) {
          s.primary = U"Selecting", s.primary_icon = ui::MenuScreen::PrimaryIcon::None, s.primary_enabled = false;
        }
        if (s.primary_enabled) keys.push_back({"p", Act::Item, g_selected});
      }
      s.list_id = pre + "l";
      s.lead = ui::MenuScreen::Lead::Back, s.lead_id = pre + "b";
      keys.push_back({"b", Act::Esc, 0});
      add_tabs(s, keys, snap.tab, pre);
      placed = ui::draw_menu(g_list, m, s, g_drawn.scroll.offset(), g_drawn.scroll.moving());
      g_drawn.scroll.set_range(std::max(0.0f, placed.content_pt - placed.view_pt));
      // A new list starts scrolled to its selection (plain rows: 56 pt and an 8 pt gap).
      if (g_drawn.serial != snap.serial)
        g_drawn.scroll.reveal(float(g_selected) * 64.0f, float(g_selected) * 64.0f + 56.0f, placed.view_pt);
    } else if (snap.kind == Kind::Options) {
      screen = "options";
      g_list.panel({0, 0, W, H}, 0, ui::rgba(4, 5, 7, 0.55f), ui::rgba(4, 5, 7, 0.7f));
      ui::MenuScreen s;
      s.title = loc_or(kLocOptionsTitle, U"Options");
      if (snap.tab >= 0) s.kicker = s.title, s.title = u32(snap.title);
      std::vector<Drawn::Slider> sliders;
      bool links = false;
      for (size_t i = 0; i < snap.rows.size(); ++i) {
        const Row& w = snap.rows[i];
        const float v = i < snap.vals.size() ? snap.vals[i] : 0;
        if (w.type == 0x80) {
          // A section link: its full list.
          if (!links) {
            ui::MenuRow h;
            h.kind = ui::MenuRow::Kind::Section;
            h.title = U"More";
            s.rows.push_back(h);
            links = true;
          }
          ui::MenuRow r;
          r.title = u32(w.label);
          r.chevron = true;
          r.id = pre + "r" + std::to_string(i);
          keys.push_back({"r" + std::to_string(i), Act::Section, int(w.id)});
          s.rows.push_back(r);
          continue;
        }
        if (!w.sub.empty()) {
          ui::MenuRow h;
          h.kind = ui::MenuRow::Kind::Section;
          h.title = u32(w.sub);
          s.rows.push_back(h);
        }
        ui::MenuRow r;
        r.title = u32(w.label);
        const std::string key = "r" + std::to_string(i);
        r.id = pre + key;
        switch (OptFamily(w.type)) {
          case OptFamily::Bool:
            r.kind = ui::MenuRow::Kind::Toggle, r.on = v != 0;
            keys.push_back({key, Act::Set, int(w.id), r.on ? 0.0f : 1.0f});
            break;
          case OptFamily::List: {
            r.kind = ui::MenuRow::Kind::Stepper;
            r.count = int(w.choices.size());
            r.index = std::clamp(int(std::lround(v)), 0, std::max(0, r.count - 1));
            r.value = r.count ? u32(w.choices[size_t(r.index)]) : U"";
            keys.push_back({key + ".dec", Act::Set, int(w.id), float(r.index - 1)});
            keys.push_back({key + ".inc", Act::Set, int(w.id), float(r.index + 1)});
            break;
          }
          default: {
            // A slider over the option's range; the phone ticks on its steps (2..101).
            r.kind = ui::MenuRow::Kind::Slider;
            const float span = std::max(1e-6f, w.max - w.min);
            r.fraction = std::clamp((v - w.min) / span, 0.0f, 1.0f);
            const int steps = w.step > 0 ? int(std::lround(span / w.step)) + 1 : 0;
            r.count = steps >= 2 && steps <= 101 ? steps : 0;
            char b[32];
            if (w.max <= 1.0f && w.min >= 0) snprintf(b, sizeof(b), "%d %%", int(std::lround(v * 100)));
            else snprintf(b, sizeof(b), "%d", int(std::lround(v)));
            r.value = ui::utf32(b);
            sliders.push_back({key, {}, w.id, w.min, w.max, w.step});
            break;
          }
        }
        s.rows.push_back(r);
      }
      ui::MenuRow full;
      full.title = U"All game options";
      full.chevron = true, full.icon = ui::MenuRow::Icon::Gear;
      full.id = pre + "all";
      keys.push_back({"all", Act::Full, 0});
      s.rows.push_back(full);
      s.list_id = pre + "l";
      s.lead = ui::MenuScreen::Lead::Back, s.lead_id = pre + "b";
      // From a section, Back returns to the quick list (Aegis's own); from the list, it leaves.
      keys.push_back({"b", snap.tab >= 0 ? Act::Section : Act::Back, -1});
      placed = ui::draw_menu(g_list, m, s, g_drawn.scroll.offset(), g_drawn.scroll.moving());
      g_drawn.scroll.set_range(std::max(0.0f, placed.content_pt - placed.view_pt));
      for (auto& sl : sliders)
        for (const auto& it : placed.items)
          if (it.id == pre + sl.key) sl.r = it.r;
      g_drawn.sliders = sliders;
    } else if (snap.kind == Kind::Custom || snap.kind == Kind::Controls) {
      screen = snap.kind == Kind::Custom ? "characters" : "help";
      g_list.panel({0, 0, W, H}, 0, ui::rgba(16, 19, 24), ui::rgba(7, 8, 11));
      ui::MenuScreen s;
      s.kicker = loc_or(kLocDiscoveryTour, U"Discovery Tour");
      if (snap.kind == Kind::Custom) {
        s.title = U"Characters";
        for (size_t i = 0; i < snap.rows.size(); ++i) {
          ui::MenuRow r;
          r.title = u32(snap.rows[i].label);
          r.thumb = thumb(i);
          r.thumb.focus_y = 0.2f;  // a figure standing: keep the head
          r.chevron = true;
          r.id = pre + "r" + std::to_string(i);
          keys.push_back({"r" + std::to_string(i), Act::Item, int(i)});
          s.rows.push_back(r);
        }
      } else {
        s.title = U"Playing on a phone";
        for (const auto& h : kHelp) {
          ui::MenuRow r;
          r.title = h[0], r.sub = h[1];
          s.rows.push_back(r);  // text only: no item
        }
      }
      s.list_id = pre + "l";
      s.lead = ui::MenuScreen::Lead::Close, s.lead_id = pre + "b";
      keys.push_back({"b", Act::Esc, 0});
      add_tabs(s, keys, snap.tab, pre);
      placed = ui::draw_menu(g_list, m, s, g_drawn.scroll.offset(), g_drawn.scroll.moving());
      g_drawn.scroll.set_range(std::max(0.0f, placed.content_pt - placed.view_pt));
    } else if (snap.kind == Kind::Title) {
      screen = "title";
      // The game's own title art (its layers in draw order), else a dark backdrop, and a veil that
      // darkens toward the column.
      title_backdrop();
      g_list.panel({0, 0, W, H}, 0, ui::rgba(4, 5, 7, 0.3f), ui::rgba(4, 5, 7, 0.55f));
      if (!m.portrait) {
        const bool lh = m.left_hand;
        g_list.band({lh ? 0 : W * 0.45f, 0, W * 0.55f, H}, ui::rgba(4, 5, 7, 0.62f), lh ? 0 : W * 0.2f, lh ? W * 0.2f : 0);
      } else {
        g_list.band({0, H * 0.35f, W, H * 0.65f}, ui::rgba(4, 5, 7, 0.62f), 0, 0, H * 0.12f);
      }
      ui::MenuScreen s;
      s.kicker = U"Assassin's Creed";
      s.title = U"ODYSSEY";
      s.title_pt = m.portrait ? 40 : 36, s.title_track = 0.16f;
      s.bottom_up = m.portrait;
      // Every entry the game offers as an equal row, in its order. No primary button: no entry is
      // put above the others (role 1, a row the game shows focused, would be gold: none is).
      for (size_t i = 0; i < snap.rows.size() && i < std::size(kTitleCmds); ++i) {
        if (kTitleCmds[i].role == 2 || !snap.rows[i].enabled) continue;
        ui::MenuRow r;
        const std::u32string t = u32(snap.rows[i].label);
        r.title = t.empty() ? std::u32string(kTitleCmds[i].name) : t;
        r.chevron = kTitleCmds[i].chevron;
        r.gold = kTitleCmds[i].role == 1;
        r.id = pre + "r" + std::to_string(i);
        keys.push_back({"r" + std::to_string(i), Act::Title, int(i)});
        s.rows.push_back(r);
      }
      s.list_id = pre + "l";
      for (size_t i = 0; i < snap.rows.size() && i < std::size(kTitleCmds); ++i) {
        if (!snap.rows[i].enabled) continue;
        const std::u32string t = u32(snap.rows[i].label);
        const std::u32string label = t.empty() ? std::u32string(kTitleCmds[i].name) : t;
        if (kTitleCmds[i].role == 2) {
          s.ghost = label, s.ghost_id = pre + "g";
          keys.push_back({"g", Act::Title, int(i)});
        }
      }
      placed = ui::draw_menu(g_list, m, s, g_drawn.scroll.offset(), g_drawn.scroll.moving());
      g_drawn.scroll.set_range(std::max(0.0f, placed.content_pt - placed.view_pt));
    } else if (snap.kind == Kind::Timeline || snap.kind == Kind::Map) {
      // world/menus_ext.h builds these; the bar's Close and the tabs are added here, as above.
      std::vector<menus_ext::Key> ek;
      ui::MenuScreen s;
      if (snap.kind == Kind::Timeline) {
        screen = "timeline";
        g_list.panel({0, 0, W, H}, 0, ui::rgba(16, 19, 24), ui::rgba(7, 8, 11));
        if (g_selected_serial != snap.serial) {
          // Start on the first tour not done yet.
          g_selected = 0;
          for (size_t i = 0; i < snap.ext.size(); ++i)
            if (!snap.ext[i].done) {
              g_selected = int(i);
              break;
            }
          g_selected_serial = snap.serial;
        }
        g_selected = std::clamp(g_selected, 0, std::max(0, int(snap.ext.size()) - 1));
        std::vector<ui::MenuPic> pics;
        for (size_t i = 0; i < snap.ext.size(); ++i) pics.push_back(thumb(i).ok() ? thumb(i) : pic(i));
        float sel_top = 0;
        s = menus_ext::timeline_screen(snap.ext, snap.eras, g_selected, pics, pre, m.portrait, &ek, &sel_top);
        add_tabs(s, keys, snap.tab, pre);
        keys.push_back({"b", Act::Esc, 0});
        for (const auto& k : ek) keys.push_back({k.key, ext_act(k.what), k.index});
        placed = ui::draw_menu(g_list, m, s, g_drawn.scroll.offset(), g_drawn.scroll.moving());
        g_drawn.scroll.set_range(std::max(0.0f, placed.content_pt - placed.view_pt));
        if (g_drawn.serial != snap.serial) g_drawn.scroll.reveal(sel_top, sel_top + 56.0f, placed.view_pt);
      } else {
        screen = "map";
        // No backdrop: the game's map and its icons stay; a tour's card is Aegis's (menus_map.cpp).
        const menus_ext::Entry* card = snap.ext.empty() ? nullptr : &snap.ext[0];
        s = menus_ext::map_screen(card, thumb(0), pic(0), pre, &ek);
        if (snap.tab >= 0) add_tabs(s, keys, snap.tab, pre);
        keys.push_back({"b", Act::Esc, 0});
        for (const auto& k : ek) keys.push_back({k.key, ext_act(k.what), k.index});
        placed = ui::draw_menu(g_list, m, s, 0);
        // Portrait: the bottom sheet's top, so the map keeps the card's icon above it (map_touch).
        float sheet = 0;
        if (m.portrait && s.card.on)
          for (const auto& it : placed.items)
            if (it.id == s.card.id) sheet = it.r.y / H;
        unsigned sheet_card = 0;
        if (sheet > 0) sheet_card = unsigned(std::hash<std::u16string>{}(card->title)) | 1u;
        map_touch_sheet(sheet, sheet_card);
      }
    } else if (snap.kind == Kind::Blade) {
      screen = "pause";
      g_list.panel({0, 0, W, H}, 0, ui::rgba(4, 5, 7, 0.35f), ui::rgba(4, 5, 7, 0.5f));
      ui::MenuScreen s;
      s.title = loc_or(kLocDiscoveryTour, U"Discovery Tour");
      s.bottom_up = true;
      for (size_t i = 0; i < snap.rows.size(); ++i) {
        ui::MenuRow r;
        r.title = u32(snap.rows[i].label);
        r.enabled = snap.rows[i].enabled;
        r.chevron = snap.rows[i].page_hash == kOptionsPageHash || snap.rows[i].page_hash == kCreditsPageHash;
        if (snap.rows[i].page_hash == kOptionsPageHash) r.icon = ui::MenuRow::Icon::Gear;
        r.id = pre + "r" + std::to_string(i);
        keys.push_back({"r" + std::to_string(i), Act::Row, int(i)});
        s.rows.push_back(r);
      }
      s.list_id = pre + "l";
      s.primary = loc_or(kLocContinue, U"Resume"), s.primary_id = pre + "p";
      s.ghost = loc_or(kLocQuitDesktop, U"Quit to Desktop"), s.ghost_id = pre + "g";
      keys.push_back({"p", Act::Back, 0});
      keys.push_back({"g", Act::QuitDesktop, 0});
      placed = ui::draw_menu(g_list, m, s, g_drawn.scroll.offset(), g_drawn.scroll.moving());
      g_drawn.scroll.set_range(std::max(0.0f, placed.content_pt - placed.view_pt));
    }
    for (const auto& g : placed.groups)
      region(regions, "group", g.r, W, H, mp,
             ",\"id\":" + json_str(g.id) + ",\"axis\":\"y\"" + (g.moving ? ",\"moving\":true" : ""));
    char rad[48];
    snprintf(rad, sizeof(rad), ",\"radius\":%.4f", std::clamp(placed.radius_px / H * mp[3], 0.0f, 0.5f));
    for (const auto& it : placed.items) {
      std::string extra = ",\"id\":" + json_str(it.id) + rad;
      if (!it.group.empty()) extra += ",\"group\":" + json_str(it.group);
      if (it.stream) extra += ",\"stream\":true";
      if (it.stream && it.steps) extra += ",\"steps\":" + std::to_string(it.steps);
      if (!it.enabled) extra += ",\"enabled\":false";
      region(regions, "item", it.r, W, H, mp, extra);
    }
    if (snap.kind != Kind::Options) g_drawn.sliders.clear();
    g_drawn.serial = snap.serial;
    g_drawn.keys = keys;
    memcpy(g_drawn.map, mp, sizeof(mp));
    g_drawn.k = m.px_per_pt;
    g_drawn.frame_h = H;
    g_drawn.frame_w = W;
    g_drawn.list = placed.list;
  } else {
    std::lock_guard lk(g_drawn_mu);
    g_drawn.serial = 0;
    g_drawn.keys.clear();
  }
  quiver_touch_ui_set("menu", regions);
  if (!g_list.empty()) {
    if (ID3D11Texture2D* bb = vswap_frame(sc)) {
      ID3D11Device* dev = nullptr;
      bb->GetDevice(&dev);
      ID3D11DeviceContext* imm = nullptr;
      if (dev) dev->GetImmediateContext(&imm);
      if (imm) ui::render(dev, imm, bb, g_list, 0, g_atlas.srv);
      if (imm) imm->Release();
      if (dev) dev->Release();
      bb->Release();
    }
  }
  std::lock_guard lk(g_status_mu);
  const bool changed = g_status.active != active || g_status.drawn != draw || g_status.serial != snap.serial;
  g_status.active = active, g_status.drawn = draw, g_status.why = why, g_status.regions = regions;
  g_status.screen = screen, g_status.serial = snap.serial, g_status.px_per_pt = m.px_per_pt;
  if (changed)
    ACO_LOG("menus: cards %s (%s), %s %s, serial %llu", active ? "on" : "off", why.c_str(), draw ? "drawn" : "not drawn",
            screen.c_str(), static_cast<unsigned long long>(snap.serial));
}

// ---- the phone: taps on items (Press, Release) and the list's drag stream (SDK thread) ----
bool on_action(const char* id, int phase, float, float x, float y) {
  if (strncmp(id, "mnu.", 4) != 0) return false;
  char* e = nullptr;
  const unsigned long long serial = strtoull(id + 4, &e, 10);
  if (!e || *e != '.') return true;
  const std::string key = e + 1;
  std::lock_guard lk(g_drawn_mu);
  if (!serial || serial != g_drawn.serial) {
    if (phase == 2) ACO_LOG("menus: %s dropped (the screen is %llu)", id, static_cast<unsigned long long>(g_drawn.serial));
    return true;
  }
  for (const auto& sl : g_drawn.sliders) {
    if (sl.key != key || x < 0) continue;
    // The touch point -> the track (inset 18 pt each side) -> a value on the option's steps.
    const float fx = (x - g_drawn.map[0]) / g_drawn.map[2] * g_drawn.frame_w;
    const float inset = 18 * g_drawn.k;
    const float t = std::clamp((fx - sl.r.x - inset) / std::max(1.0f, sl.r.w - 2 * inset), 0.0f, 1.0f);
    float v = sl.min + t * (sl.max - sl.min);
    if (sl.step > 0) v = sl.min + std::round((v - sl.min) / sl.step) * sl.step;
    std::lock_guard ls(g_set_mu);
    if (!g_sets.empty() && g_sets.back().first == sl.label) g_sets.back().second = v;
    else g_sets.push_back({sl.label, v});
    return true;
  }
  if (key == "l") {
    // The list's drag: y in video fractions -> points in the frame.
    const double t = now_s();
    const float ypt = y >= 0 ? (y - g_drawn.map[1]) / g_drawn.map[3] * g_drawn.frame_h / g_drawn.k : 0;
    if (phase == 1) {
      if (g_drawn.scroll.moving()) g_drawn.scroll.catch_();
      g_drawn.scroll.press(ypt, t);
    } else if (phase == 3) {
      g_drawn.scroll.move(ypt, t);
    } else if (phase == 2) {
      g_drawn.scroll.release(t);
    }
    return true;
  }
  if (phase != 2) return true;
  for (const auto& k : g_drawn.keys)
    if (k.key == key) {
      if (k.act == Act::Set) {
        std::lock_guard ls(g_set_mu);
        g_sets.push_back({uint32_t(k.index), k.value});
        ACO_LOG("menus: tap %s -> option %d = %.3f", id, k.index, k.value);
        return true;
      }
      if (k.act == Act::Section) {
        // index: a section's title id, or -1 for the quick list. The UI thread resolves the title.
        g_opt_section_want.store(k.index);
        ACO_LOG("menus: tap %s -> options section %d", id, k.index);
        return true;
      }
      if (k.act == Act::Full) {
        g_options_full.store(true);
        ACO_LOG("menus: tap %s -> the game's own options", id);
        return true;
      }
      if (k.act == Act::Marker) {
        map_touch_clear_marker();  // the Map tab's Clear marker (world/map_touch.cpp)
        ACO_LOG("menus: tap %s -> clear the map's marker", id);
        return true;
      }
      if (k.act == Act::None) {
        // A tour list's row: select it (the primary button goes there).
        g_selected = k.index;
        ACO_LOG("menus: tap %s -> select %d", id, k.index);
        return true;
      }
      if (k.act == Act::Esc || k.act == Act::Tab) {
        // Tab: index = signed steps (E right, Q left).
        if (k.act == Act::Esc) key_tap(VK_ESCAPE);
        else if (k.index) key_tap(k.index > 0 ? 'E' : 'Q', std::abs(k.index));
        ACO_LOG("menus: tap %s -> %s %d", id, act_name(k.act), k.index);
        return true;
      }
      std::lock_guard la(g_act_mu);
      g_pending = {k.act, k.index, serial, now_s()};
      ACO_LOG("menus: tap %s -> %s %d", id, act_name(k.act), k.index);
      return true;
    }
  ACO_LOG("menus: tap %s: not a target (disabled)", id);
  return true;
}

// While Aegis's screen replaces the game's page, `menu` becomes `menu_cards` and `confirm` becomes
// `confirm_cards,menu_cards`: the layout's menu and confirm layers (their Back, Yes and No buttons,
// their clicks) don't match then, and its menu-cards layer leaves every touch to the items.
// Whatever the detector reads: a hidden page takes its signals with it, so the pause read `dialog`
// and the story's "Exit story?" read `tour_info` by the end screen's backdrop behind it (the
// person's phone, 2026-11-26), which put the dialogue's or Learn More's buttons over Aegis's screen.
// The story's end screen (UGCQuestResultPage, the game's own) is `story_end`: its backdrop reads
// `tour_info`, whose buttons (Q, F, E, Space) do nothing there; the layout gives it Esc, F1 and F2.
std::string context_filter(const std::string& d) {
  // The Map tab: the layout's map-cards layer keeps the map's gestures without the map layer's Back
  // and Go to Tour buttons (Aegis draws its own bar and Go to Tour); world/map_touch.cpp takes
  // map_cards as the map.
  if (g_cards_on.load() && g_map_drawn.load()) return "map_cards";
  if (g_cards_on.load()) return g_cards_confirm.load() ? "confirm_cards,menu_cards" : "menu_cards";
  if (g_top_vt.load() == kStoryResultVt && d != "loading") return "story_end";
  return d;
}

// ---- the verb ----
std::string stacks_json() {
  const uintptr_t h = hub();
  if (!h) return "null";
  std::string out = "[";
  const auto st = read_stacks(h);
  for (size_t i = 0; i < st.size(); ++i) {
    const char* n = type_name(st[i].vt);
    char b[256];
    snprintf(b, sizeof(b), "%s{\"stack\":%d,\"page\":\"%llx\",\"vt\":\"%llx\",\"type\":%s,\"state\":%d,\"entity\":\"%llx\"}",
             i ? "," : "", st[i].stack, static_cast<unsigned long long>(st[i].page),
             static_cast<unsigned long long>(st[i].vt), n ? json_str(n).c_str() : "null",
             rd<int32_t>(st[i].page + kPageState), static_cast<unsigned long long>(rd<uintptr_t>(st[i].page + kPageEntity)));
    out += b;
  }
  char c[128];
  snprintf(c, sizeof(c), "],\"counts\":[%u,%u]", rd<uint32_t>(h + kStackACount) >> 17, rd<uint32_t>(h + kStackBCount) >> 17);
  return out + c;
}

std::string bindable_json(uintptr_t s) {
  uint32_t id = 0;
  const std::u16string t = bindable(s, &id);
  return "{\"id\":" + std::to_string(id) + ",\"text\":" + json_str(utf8(t)) + "}";
}

std::string top_json() {
  const auto st = read_stacks(hub());
  if (st.empty()) return "null";
  const uintptr_t page = st.back().page, vt = st.back().vt;
  std::string out = "{\"vt\":\"" + std::to_string(vt) + "\"";
  char b[200];
  snprintf(b, sizeof(b), "{\"page\":\"%llx\",\"vt\":\"%llx\",\"back_slot\":\"%llx\"", static_cast<unsigned long long>(page),
           static_cast<unsigned long long>(vt),
           static_cast<unsigned long long>(rd<uintptr_t>(rd<uintptr_t>(page) + kPageBackSlot * 8) - base()));
  out = b;
  if (vt == kMsgBoxPageVt) {
    const uintptr_t vm = hptr(page + kMsgPageVm);
    snprintf(b, sizeof(b), ",\"vm\":\"%llx\",\"vm_vt\":\"%llx\",\"buttons\":%u", static_cast<unsigned long long>(vm),
             static_cast<unsigned long long>(vm ? vt_rva(vm) : 0), rd<uint32_t>(vm + kMsgButtons));
    out += b;
    if (vm && vt_rva(vm) == kMsgBoxVmVt) {
      out += ",\"title\":" + bindable_json(vm + kMsgTitle) + ",\"body\":" + bindable_json(vm + kMsgBody);
      // The button command objects: their first bindable strings, if any, for the labels.
      out += ",\"button_strings\":[";
      const size_t offs[] = {0x28, 0x60, 0x98, 0xd0};
      for (size_t i = 0; i < 4; ++i) out += (i ? "," : "") + bindable_json(vm + offs[i]);
      out += "]";
    }
  } else if (vt == kPausePageVt) {
    const uintptr_t vm = hptr(page + kPageVm);
    snprintf(b, sizeof(b), ",\"vm\":\"%llx\",\"vm_vt\":\"%llx\",\"flag_100\":%u", static_cast<unsigned long long>(vm),
             static_cast<unsigned long long>(vm ? vt_rva(vm) : 0), rd<uint8_t>(vm + 0x100));
    out += b;
  }
  return out + "}";
}

// The Discovery Tour's categories and tours, from DiscoveryModeManager (phase 0: the layout).
std::string tours_json() {
  const uintptr_t dm = rd<uintptr_t>(base() + kDiscoveryManagerPtr);
  if (!dm || vt_rva(dm) != kDiscoveryManagerVt) return "null";
  std::string out = "{\"categories\":[";
  const uintptr_t cats = rd<uintptr_t>(dm + kDmCategories);
  const uint32_t nc = rd<uint32_t>(dm + kDmCategoriesCount) >> 17;
  char b[200];
  for (uint32_t i = 0; cats && i < nc && i < 32; ++i) {
    const uintptr_t c = deref(rd<uintptr_t>(cats + i * 8));
    const uint32_t tid = rd<uint32_t>(c + 0x50), did = rd<uint32_t>(c + 0x54);
    snprintf(b, sizeof(b), "%s{\"at\":\"%llx\",\"vt\":\"%llx\",\"title_id\":%u,\"desc_id\":%u,", i ? "," : "",
             static_cast<unsigned long long>(c), static_cast<unsigned long long>(c ? vt_rva(c) : 0), tid, did);
    out += b;
    out += "\"title\":" + json_str(loc_text_utf8(tid)) + ",\"desc\":" + json_str(loc_text_utf8(did)) + "}";
  }
  out += "],\"tours\":[";
  const uintptr_t tours = rd<uintptr_t>(dm + kDmTours);
  const uint32_t nt = rd<uint32_t>(dm + kDmToursCount) >> 17;
  for (uint32_t i = 0; tours && i < nt && i < 64; ++i) {
    const uintptr_t t = deref(rd<uintptr_t>(tours + i * 8));
    const uintptr_t data = hptr(t + 0x18);
    const uint32_t tid = rd<uint32_t>(data + 0x20);
    const uintptr_t cat = hptr(data + 0x18);
    snprintf(b, sizeof(b), "%s{\"at\":\"%llx\",\"data\":\"%llx\",\"title_id\":%u,\"done\":%u,\"n\":%d,\"category\":%u,",
             i ? "," : "", static_cast<unsigned long long>(t), static_cast<unsigned long long>(data), tid,
             rd<uint8_t>(t + 0x5c), rd<int32_t>(t + 0x58), rd<uint32_t>(cat + 0x50));
    out += b;
    out += "\"title\":" + json_str(loc_text_utf8(tid)) + "}";
  }
  snprintf(b, sizeof(b), "],\"counts\":[%u,%u],\"current\":\"%llx\"}", nc, nt,
           static_cast<unsigned long long>(hptr(dm + kDmCurrentTour)));
  return out + b;
}

// Every text component on the heap (VisualTextComponent, vtable 0x40c7258) with its string holder
// (vtable 0x40c7558 at +0xe0) and the string id beside it (+0x124, unconfirmed): the labels the
// game's layout supplies (pause rows, YES/NO). Heuristic: any qword of the holder that points to
// printable UTF-16 is shown. Phase 0 (docs/MENUS.md); `filter` keeps texts containing it.
std::string texts_json(const std::string& filter) {
  const uintptr_t vt = base() + 0x40c7258;
  std::string out = "[";
  size_t n = 0;
  std::vector<uint64_t> buf(1 << 16);
  uintptr_t a = 0x10000;
  MEMORY_BASIC_INFORMATION mbi;
  while (n < 400 && a < 0x7fffffff0000ull && VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi))) {
    const uintptr_t rb = reinterpret_cast<uintptr_t>(mbi.BaseAddress), re = rb + mbi.RegionSize;
    if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE) {
      for (uintptr_t p = rb; p < re && n < 400; p += buf.size() * 8) {
        const size_t len = std::min<uintptr_t>(buf.size() * 8, re - p);
        SIZE_T got = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(p), buf.data(), len, &got)) continue;
        for (size_t i = 0; i < got / 8 && n < 400; i += 2) {
          if (buf[i] != vt) continue;
          const uintptr_t comp = p + i * 8, holder = comp + 0xe0;
          std::string text;
          for (int q = 1; q < 6 && text.empty(); ++q) {
            const uintptr_t sp = rd<uintptr_t>(holder + q * 8);
            const std::u16string w = utf16z(sp, 256);
            bool printable = w.size() >= 1;
            for (char16_t c : w) printable = printable && (c >= 0x20 || c == '\n');
            if (printable) text = utf8(w);
          }
          const uint32_t sid = rd<uint32_t>(comp + 0x124);
          const std::string lt = sid && sid != 0xffffffffu ? loc_text_utf8(sid) : std::string();
          for (char16_t c : utf16z(rd<uintptr_t>(holder + 8), 4))
            if (c >= 0x2000) text.clear();
          if (!lt.empty()) text = lt;
          if (text.empty() || (!filter.empty() && text.find(filter) == std::string::npos)) continue;
          char b[160];
          snprintf(b, sizeof(b), "%s{\"at\":\"%llx\",\"holder_vt\":\"%llx\",\"id\":%u,\"text\":", n ? "," : "",
                   static_cast<unsigned long long>(comp), static_cast<unsigned long long>(vt_rva(holder)),
                   rd<uint32_t>(comp + 0x124));
          out += b + json_str(text) + "}";
          ++n;
        }
      }
    }
    a = re;
  }
  return out + "]";
}

// The tour menu's container (SuperPage) and its child page, raw (phase 0: the layout, docs/MENUS.md).
std::string super_json() {
  const auto st = read_stacks(hub());
  uintptr_t sp = 0;
  for (const auto& p : st)
    if (p.vt == 0x4432c80 || p.vt == 0x4432ea0) sp = p.page;  // SuperPage, or the tour menu (MainMenuPage, live r33)
  if (!sp) return "null";
  char b[512];
  const uintptr_t vm = hptr(sp + 0x120) ? hptr(sp + 0x120) : deref(sp + 0x120), strip_s = rd<uintptr_t>(sp + 0x108), strip_p = rd<uintptr_t>(sp + 0x110);
  const uintptr_t child = hptr(sp + 0x178);
  snprintf(b, sizeof(b),
           "{\"page\":\"%llx\",\"vm\":\"%llx\",\"vm_vt\":\"%llx\",\"section\":[%d,%d],\"target\":[%d,%d],"
           "\"section_strip\":{\"at\":\"%llx\",\"sel\":%d,\"focus\":%d},\"page_strip\":{\"at\":\"%llx\",\"sel\":%d,\"focus\":%d},"
           "\"last_page_id\":%u,\"child\":\"%llx\",\"child_vt\":\"%llx\",\"child_type\":%s",
           static_cast<unsigned long long>(sp), static_cast<unsigned long long>(vm),
           static_cast<unsigned long long>(vm ? vt_rva(vm) : 0), rd<int32_t>(sp + 0x168), rd<int32_t>(sp + 0x170),
           rd<int32_t>(sp + 0x160), rd<int32_t>(sp + 0x164), static_cast<unsigned long long>(strip_s),
           rd<int32_t>(strip_s + 0x2c8), rd<int32_t>(strip_s + 0x2cc), static_cast<unsigned long long>(strip_p),
           rd<int32_t>(strip_p + 0x2c8), rd<int32_t>(strip_p + 0x2cc), rd<uint32_t>(base() + 0x5b06404),
           static_cast<unsigned long long>(child), static_cast<unsigned long long>(child ? vt_rva(child) : 0),
           child && type_name(vt_rva(child)) ? json_str(type_name(vt_rva(child))).c_str() : "null");
  std::string out = b;
  // The section view models: their label ids and text.
  if (vm) {
    const uintptr_t arr = rd<uintptr_t>(vm + 0x20);
    const uint32_t n = rd<uint32_t>(vm + 0x28) >> 17;
    out += ",\"sections\":[";
    for (uint32_t i = 0; arr && i < n && i < 16; ++i) {
      const uintptr_t s = rd<uintptr_t>(arr + i * 8);
      const uint32_t id = rd<uint32_t>(s + 0x58);
      snprintf(b, sizeof(b), "%s{\"at\":\"%llx\",\"vt\":\"%llx\",\"label_id\":%u,\"label\":", i ? "," : "",
               static_cast<unsigned long long>(s), static_cast<unsigned long long>(s ? vt_rva(s) : 0), id);
      out += b + json_str(loc_text_utf8(id)) + "}";
    }
    out += "]";
  }
  return out + "}";
}

// Every option of the Options page on the stack: section, label, family, value and range (phase 0).
std::string options_json() {
  uintptr_t page = 0;
  for (const auto& p : read_stacks(hub()))
    if (p.vt == kOptionsPageVt) page = p.page;
  if (!page) return "null";
  const uintptr_t vm = hptr(page + kPageVm);
  if (!vm || vt_rva(vm) != kOptionsVmVt) return "{\"error\":\"no options view model\"}";
  std::string out = "{\"current\":" + std::to_string(rd<int32_t>(vm + 0x264)) + ",\"sections\":[";
  const uintptr_t secs = rd<uintptr_t>(vm + kOvSections);
  const uint32_t ns = rd<uint32_t>(vm + kOvSectionsCount) >> 17;
  char b[512];
  auto opt_json = [&](uintptr_t o, bool first) {
    const uintptr_t v = vt_rva(o);
    const OptFamily f = opt_family(v);
    const uint32_t lid = rd<uint32_t>(o + kOpLabel);
    snprintf(b, sizeof(b), "%s{\"at\":\"%llx\",\"vt\":\"%llx\",\"family\":%d,\"label_id\":%u,\"desc_id\":%u,"
             "\"deferred\":%u,\"hidden\":%u,", first ? "" : ",", static_cast<unsigned long long>(o),
             static_cast<unsigned long long>(v), int(f), lid, rd<uint32_t>(o + kOpDesc), rd<uint8_t>(o + kOpDeferred),
             rd<uint8_t>(o + kOpHidden));
    std::string j = b + std::string("\"label\":") + json_str(loc_text_utf8(lid));
    switch (f) {
      case OptFamily::Bool: snprintf(b, sizeof(b), ",\"value\":%u", rd<uint8_t>(o + 0x2bc)); break;
      case OptFamily::Float:
        snprintf(b, sizeof(b), ",\"value\":%.3f,\"min\":%.3f,\"max\":%.3f,\"step\":%.3f", rd<float>(o + 0x298),
                 rd<float>(o + 0x29c), rd<float>(o + 0x2a0), rd<float>(o + 0x2a4));
        break;
      case OptFamily::Byte:
        snprintf(b, sizeof(b), ",\"value\":%u,\"min\":%u,\"max\":%u", rd<uint8_t>(o + 0x298), rd<uint8_t>(o + 0x299),
                 rd<uint8_t>(o + 0x29a));
        break;
      case OptFamily::Int:
        snprintf(b, sizeof(b), ",\"value\":%d,\"min\":%d,\"max\":%d", rd<int32_t>(o + 0x298), rd<int32_t>(o + 0x29c),
                 rd<int32_t>(o + 0x2a0));
        break;
      case OptFamily::List: {
        const uint32_t n = rd<uint32_t>(o + 0x2cc) >> 17;
        snprintf(b, sizeof(b), ",\"value\":%d,\"choices\":[", rd<int32_t>(o + 0x2c0));
        std::string c = b;
        const uintptr_t arr = rd<uintptr_t>(o + 0x2c4);
        for (uint32_t i = 0; arr && i < n && i < 32; ++i) {
          const uintptr_t ch = deref(rd<uintptr_t>(arr + i * 8));
          c += (i ? "," : "") + json_str(ch ? utf8(bindable(ch + 0x20)) : std::string());
        }
        j += c + "]";
        b[0] = 0;
        break;
      }
      default: b[0] = 0;
    }
    return j + b + "}";
  };
  for (uint32_t i = 0; secs && i < ns && i < 16; ++i) {
    const uintptr_t sec = deref(rd<uintptr_t>(secs + i * 8));
    if (!sec) continue;
    const uint32_t tid = rd<uint32_t>(sec + kOsTitle);
    snprintf(b, sizeof(b), "%s{\"title_id\":%u,\"title\":", i ? "," : "", tid);
    out += b + json_str(loc_text_utf8(tid)) + ",\"options\":[";
    bool first = true;
    const uintptr_t opts = rd<uintptr_t>(sec + kOsOptions);
    const uint32_t no = rd<uint32_t>(sec + kOsOptionsCount) >> 17;
    for (uint32_t k = 0; opts && k < no && k < 64; ++k) {
      const uintptr_t o = deref(rd<uintptr_t>(opts + k * 8));
      if (o) out += opt_json(o, first), first = false;
    }
    const uintptr_t subs = rd<uintptr_t>(sec + kOsSubs);
    const uint32_t nsub = rd<uint32_t>(sec + kOsSubsCount) >> 17;
    for (uint32_t k = 0; subs && k < nsub && k < 16; ++k) {
      const uintptr_t sub = deref(rd<uintptr_t>(subs + k * 8));
      const uintptr_t so = sub ? rd<uintptr_t>(sub + 0x20) : 0;
      const uint32_t sn = sub ? rd<uint32_t>(sub + 0x28) >> 17 : 0;
      for (uint32_t m = 0; so && m < sn && m < 64; ++m) {
        const uintptr_t o = deref(rd<uintptr_t>(so + m * 8));
        if (o) out += opt_json(o, first), first = false;
      }
    }
    out += "]}";
  }
  return out + "]}";
}

std::string cards_json() {
  std::lock_guard lk(g_status_mu);
  char b[256];
  snprintf(b, sizeof(b), "{\"active\":%s,\"why\":%s,\"drawn\":%s,\"screen\":%s,\"serial\":%llu,\"px_per_pt\":%.3f,\"force\":%d,",
           g_status.active ? "true" : "false", json_str(g_status.why).c_str(), g_status.drawn ? "true" : "false",
           json_str(g_status.screen).c_str(), static_cast<unsigned long long>(g_status.serial), g_status.px_per_pt,
           g_force.load());
  char p[160];
  snprintf(p, sizeof(p), "\"pictures\":{\"want\":%u,\"in_atlas\":%u,\"copies\":%u,\"not_bc7\":%u},", g_pic_stat_want.load(),
           g_pic_stat_cells.load(), g_pic_stat_copies.load(), g_pic_stat_fails.load());
  char u[64];
  snprintf(u, sizeof(u), "\"undrivable\":\"%llx\",", static_cast<unsigned long long>(g_undrivable.load()));
  return std::string(b) + p + u + "\"regions\":[" + g_status.regions + "]}";
}

std::string draws_json() {
  {
    std::lock_guard lk(g_spr_mu);
    g_spr_log.clear();
    g_spr_seq = 0;
  }
  g_spr_state.store(1);
  wait_presents(4, 5000);
  g_spr_state.store(0);
  std::lock_guard lk(g_spr_mu);
  std::string out = "[";
  for (const auto& e : g_spr_log) {
    char b[400];
    snprintf(b, sizeof(b),
             "%s{\"first\":%u,\"n\":%u,\"t69\":{\"srv\":\"%llx\",\"tex\":\"%llx\",\"wh\":[%u,%u],\"fmt\":%d,\"mips\":%u},"
             "\"t70\":{\"srv\":\"%llx\",\"tex\":\"%llx\",\"wh\":[%u,%u],\"fmt\":%d,\"mips\":%u,\"use\":%d}}",
             out.size() > 1 ? "," : "", e.first, e.n, (unsigned long long)e.srv[0], (unsigned long long)e.tex[0],
             e.d[0].Width, e.d[0].Height, int(e.d[0].Format), e.d[0].MipLevels, (unsigned long long)e.srv[1],
             (unsigned long long)e.tex[1], e.d[1].Width, e.d[1].Height, int(e.d[1].Format), e.d[1].MipLevels,
             int(e.d[1].Usage));
    out += b;
  }
  return out + "]";
}
// The items behind the current screen's rows, raw (lab: `menu items`): where the photos may be.
std::string items_json() {
  Snap s;
  {
    std::lock_guard lk(g_snap_mu);
    s = g_snap;
  }
  std::vector<uintptr_t> items;
  if (s.kind == Kind::TourList || s.kind == Kind::Custom) items = screen_items(s.kind, s.page);
  else if (s.kind == Kind::Tours) {
    const uintptr_t child = hptr(s.page + kTmChild);
    const uintptr_t vm = child ? rd<uintptr_t>(child + kToursVm) : 0;
    if (vm && vt_rva(vm) == kToursVmVt) {
      if (const uintptr_t f = hptr(vm + kTvFeatured)) items.push_back(f);
      const uintptr_t arr = rd<uintptr_t>(vm + kTvItems);
      const uint32_t n = rd<uint32_t>(vm + kTvItemsCount) >> 17;
      for (uint32_t i = 0; arr && i < n && i < 16; ++i)
        if (const uintptr_t it = deref(rd<uintptr_t>(arr + i * 8))) items.push_back(it);
    }
  }
  std::string out = "{\"kind\":" + std::to_string(int(s.kind)) + ",\"items\":[";
  for (size_t i = 0; i < items.size(); ++i) {
    const uintptr_t it = items[i];
    char b[300];
    snprintf(b, sizeof(b), "%s{\"at\":\"%llx\",\"vt\":\"%llx\",\"title\":%u,\"flags\":%u,\"q30\":\"%llx\",\"q38\":\"%llx\",\"h30\":\"%llx\",\"h38\":\"%llx\"}",
             i ? "," : "", (unsigned long long)it, (unsigned long long)vt_rva(it), rd<uint32_t>(it + kItTitle),
             rd<uint8_t>(it + kItFlags), (unsigned long long)rd<uintptr_t>(it + 0x30), (unsigned long long)rd<uintptr_t>(it + 0x38),
             (unsigned long long)hptr(it + 0x30), (unsigned long long)hptr(it + 0x38));
    out += b;
  }
  return out + "]}";
}

std::string verb(const std::vector<std::string>& a, bool& ok) {
  if (!sigs_ok()) return lab_error(ok, "ACOdyssey.exe 1.5.6 signatures do not match");
  const std::string sub = a.empty() ? "" : a[0];
  if (sub == "tours") return tours_json();
  if (sub == "super") return super_json();
  if (sub == "texts") return texts_json(a.size() >= 2 ? a[1] : "");
  if (sub == "options") return options_json();
  if (sub == "draws") return draws_json();
  if (sub == "title" && a.size() >= 3 && a[1] == "call")
    return act_and_wait(Act::TitleCall, 0, ok, int(strtol(a[2].c_str(), nullptr, 16)));
  if (sub == "items") return items_json();
  if (sub == "sound") return act_and_wait(Act::Sound, 0, ok, a.size() >= 2 && a[1] == "denied" ? 1 : 0);
  if (sub == "timeline" || sub == "map" || sub == "entity") {
    const auto st = read_stacks(hub());
    const uintptr_t top = st.empty() ? 0 : st.back().page;
    const uintptr_t child = top && st.back().vt == kTourMenuVt ? hptr(top + kTmChild) : 0;
    return menus_ext::verb(a, child, top, ok);
  }
  if (sub == "back") return act_and_wait(Act::Back, 0, ok);
  if (sub == "row" && a.size() >= 2) return act_and_wait(Act::Row, 0, ok, atoi(a[1].c_str()));
  if (sub == "item" && a.size() >= 2) return act_and_wait(Act::Item, 0, ok, atoi(a[1].c_str()));
  if (sub == "answer" && a.size() >= 2) return act_and_wait(a[1] == "yes" ? Act::Yes : Act::No, 0, ok);
  if (sub == "pause" && a.size() >= 2) {
    // quit_title: the old name of quit_tour.
    const Act pa = a[1] == "quit_desktop"                       ? Act::QuitDesktop
                   : a[1] == "options"                          ? Act::Options
                   : a[1] == "cmd20"                            ? Act::PauseCmd20
                   : a[1] == "quit_tour" || a[1] == "quit_title" ? Act::QuitTour
                                                                : Act::None;
    if (pa == Act::None) return lab_error(ok, "menu pause options|quit_tour|quit_desktop|cmd20");
    return act_and_wait(pa, 0, ok);
  }
  if (sub == "hide") {
    if (a.size() >= 2) g_hide_force.store(a[1] == "on" ? 1 : a[1] == "off" ? 0 : -1);
    if (a.size() >= 3) g_hide_method.store(a[2] == "setvisible" ? 1 : a[2] == "none" ? 2 : 0);
    wait_presents(3, 3000);
    return "{\"hide\":" + std::to_string(g_hide_force.load()) + ",\"method\":" + std::to_string(g_hide_method.load()) + "}";
  }
  if (sub == "pmap") {
    // menu pmap [aegis|game] [<top> <bottom>]: the portrait map tab, and the game's UI band kept there.
    const bool mode = a.size() >= 2 && (a[1] == "aegis" || a[1] == "game");
    if (mode) g_pmap_force.store(a[1] == "game" ? 0 : -1);
    const size_t i = mode ? 2 : 1;
    if (a.size() >= i + 2) g_pmap_top.store(std::stof(a[i])), g_pmap_bottom.store(std::stof(a[i + 1]));
    else if (a.size() > i) return lab_error(ok, "menu pmap [aegis|game] [<top> <bottom>]");
    if (a.size() >= 2) wait_presents(3, 3000);
    char b[160];
    snprintf(b, sizeof(b), "{\"pmap\":\"%s\",\"top\":%.3f,\"bottom\":%.3f,\"tall\":%s}",
             g_pmap_force.load() == 0 ? "game" : "aegis", g_pmap_top.load(), g_pmap_bottom.load(),
             g_map_tall.load() ? "true" : "false");
    return b;
  }
  if (sub == "cards") {
    if (a.size() >= 2 && (a[1] == "on" || a[1] == "off" || a[1] == "auto")) g_force.store(a[1] == "on" ? 1 : a[1] == "off" ? 0 : -1);
    else if (a.size() >= 3 && a[1] == "tap") {
      std::string id;
      {
        std::lock_guard lk(g_drawn_mu);
        id = "mnu." + std::to_string(g_drawn.serial) + "." + a[2];
      }
      on_action(id.c_str(), 1, 0, -1, -1);
      on_action(id.c_str(), 2, 0, -1, -1);
    } else if (a.size() >= 2) {
      return lab_error(ok, "menu cards [on|off|auto | tap <key>]");
    }
    if (a.size() >= 2) wait_presents(3, 3000);
    return cards_json();
  }
  if (!sub.empty()) return lab_error(ok, "menu [tours | super | texts [filter] | back | row <n> | item <n> | answer yes|no | pause options|quit_tour|quit_desktop|cmd20 | hide on|off|auto [flag|setvisible|none] | cards ... | pmap ...]");
  Snap s;
  {
    std::lock_guard lk(g_snap_mu);
    s = g_snap;
  }
  char b[200];
  snprintf(b, sizeof(b), "{\"hooked\":%s,\"updates\":%u,\"ui_thread\":%lu,\"serial\":%llu,\"kind\":%d,\"hide\":%d,",
           hooked() ? "true" : "false", g_updates.load(), g_ui_thread.load(), static_cast<unsigned long long>(s.serial),
           int(s.kind), g_hide_force.load());
  return std::string(b) + "\"stacks\":" + stacks_json() + ",\"top\":" + top_json() + ",\"cards\":" + cards_json() + "}";
}

}  // namespace

void menus_init() {
  quiver_touch_on_action(on_action);
  screen_set_sprite_sink(sprite_sink);
  screen_set_context_filter(context_filter);
  if (lab_active()) lab_verb("menu", verb);
}

bool menus_portrait_map_confirm() { return g_confirm_on_map.load(); }

void menus_on_present(IDXGISwapChain* sc) {
  if (g_spr_state.load() == 1) g_spr_state.store(2);
  // The hook goes in once the option is on (or in the lab); it only reads, hides and calls the
  // game's own functions on its UI thread.
  if (!lab_active() && !config().touch_menu_cards && !g_hooked.load()) return;
  install_hooks();
  if (!hooked()) return;
  draw_screen(sc);
}

}  // namespace aco
