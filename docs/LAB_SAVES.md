# Lab saves

Which save fixtures the lab has per game, what each gives the renderer to do, and why shared saves
from the internet don't fill the gaps. Surveyed 2026-12-27. The saves themselves are never
committed. "Seen loading" means a run or a picture taken in the game shows it; everything else is
**not seen loading**.

## Shared saves from the internet: none usable

No public save was downloaded or imported in this survey. In all seven games the save data is
encrypted with a key made from the Ubisoft account ID, so another player's file has to be decrypted
and re-encrypted for our account first. We don't do that to saves, so they are dropped.

How this was established:

- **Documented by a third party:** the README of [ACSaveTool](https://github.com/linuslin0/ACST),
  the converter the save sites point to, lists Resynced, Shadows, Mirage, Valhalla, Odyssey,
  Origins, Syndicate and Unity with key type "Account ID". Its FAQ says the key is derived from
  that ID. Download pages say the same for
  [Resynced](https://vgtimes.ru/games/assassins-creed-black-flag-resynced/files/96341-sokhranenie-v-nachale-pochti-kazhdogo.html)
  and name the converter for [Unity](https://www.gamepressure.com/download/assassins-creed-unity-100-save-mod/z914301).
  Many other pages don't mention it.
- **Static, our own files:** the Origins, Odyssey, Valhalla, Syndicate and Unity fixtures checked
  have a readable header and then high-entropy data (7.4 to 8.0 bits per byte), which fits
  encrypted or compressed contents. No Mirage, Shadows or Resynced file was examined.
- **Not tested live:** no other account's save was loaded to watch it being refused. Unity r83 is
  not proof: the public file it used (`public-ms-seq3-candidate`) lacks the standard header that
  our Unity saves have, so the game may have ignored it for that reason.

The store matters too: save folders differ between Steam and Ubisoft Connect (Shadows 1081 / 8006,
Resynced 66088 / 65043, Unity 857 / 720, Odyssey 5092 / 5059, Mirage 6101 on one page / 6100 here).

## Fixtures we have

Made by the game in our labs or imported from our earlier ones. F = framework, R = rayblaster.

| Game | Fixture | Where | What it shows | Seen loading |
|---|---|---|---|---|
| Origins | `story-alexandria-port` | F, R | dense harbour market | yes (ENGINE_NOTES) |
| Origins | `story-siwa` | F, R | village, temple avenue | yes (ENGINE_NOTES) |
| Origins | `story-cyrene` | F, R | city street towards the hippodrome; two quest givers ("!") on the compass, one about 179 m straight ahead, near -5600 3744 (worked out from the picture) | saved in the game (picture) |
| Origins | `story-krokodilopolis` | F, R | street at a building site | saved in the game (picture) |
| Origins | `story-memphis-temple`, `story-faiyum-dionysias` | F, R | temples (from the names) | not checked here |
| Odyssey | `odyssey-atlantis-bow` | F | rocky coast, open sea, islands far off, level 52 loadout | **no**: on rayblaster (aegis-entry r1, r2, 2026-12-28) the main menu had no Continue; use the shortcut below |
| Odyssey | `odyssey-fort-nisaia` | F | the gate of the fort "Port of Nisaia", soldiers of level 48 and a captain close by, level 52 | loaded with Continue on aegis-entry r6, r7 and r8 (rayblaster, 2026-12-28 and 29), in the world 2 min 25 s after the launch; saved on r5 the same day (also on the laptop). A minute of fighting without blocking is death; Space reloads |
| Odyssey | `akropolis-first-station` | F | Discovery Tour station with photo and caption | saved in the game (picture) |
| Odyssey | `odyssey-tour-baseline` | F | before the built-in level 52 start; menu | saved at the menu (picture) |
| Valhalla | `ravensthorpe-stereo-baseline` | F | autumn foliage by day; Continue lands in the longhouse interior (FSR.md) | yes |
| Valhalla | `fornburg-predator-bow` | F | dim interior with fire light, dialogue prompt | saved in the game (picture) |
| Syndicate | `seq4-evie` | F, R | Whitechapel alley by day | yes (GASLIGHT.md) |
| Unity | `lab-versailles-cold-r111` | R | Versailles gallery interior | yes (LUMIERE.md) |
| Unity | `lab-courtyard-cold-r102` | R | courtyard duel, combat | yes (LUMIERE.md) |
| Unity | `lab-prologue-vault` | R | after the vault scene | a sibling from the same point was |
| Resynced | `opening-ship` | R | the burning ship at night in rain, before "Take the wheel" | yes, more than ten times ([BLACK_FLAG_RESYNCED.md](BLACK_FLAG_RESYNCED.md)) |
| Mirage, Shadows | none | | | |

Rollback fixtures (`before-*`, `pharos-*-baseline`, `fire-study-*`) are left out: they restore an
instance and aren't scenes. The six Origins story fixtures have nearly the same file sizes, so they
are probably one point in the story at six places, not six stages of it (inferred).

## Gaps, and how to fill them without anyone else's save

| Game | Missing |
|---|---|
| Mirage, Shadows | everything |
| Resynced | everything but one ship at night: below |
| Valhalla | snow, longship at sea, night, battle, long views |
| Odyssey | city by day and night in the story, own ship, cave, battle |
| Origins | night, cave or tomb, boat, combat, later story |
| Syndicate | night, Thames, train, interior, combat |
| Unity | open Paris with crowds, night, rain |

The games' own starting points, each to be saved once with `lab fixture save`:

- **Mirage:** New Game offers Valley of Memory directly, with no save, some skills unlocked and
  upgrade materials ([Ubisoft](https://www.ubisoft.com/en-us/game/assassins-creed/news/1EHq0SDtNRHXNSGL9JQsoI/how-to-play-assassins-creed-mirage-valley-of-memory)). Not tried in the lab.
- **Shadows:** no shortcut found. Claws of Awaji needs the main story arcs finished
  ([Ubisoft](https://news.ubisoft.com/en-us/article/5WaeARPKlj58ud36cVfsy7/assassins-creed-shadows-claws-of-awaji-expansion-out-now)), so start with New Game.
- **Resynced:** no shortcut to a town found; the places are listed below. Its Skip Time button switches between day and night outside
  combat ([Ubisoft](https://news.ubisoft.com/en-us/article/gz5OxDe3cnPasLRvCLLup/assassins-creed-black-flag-resynced-deep-dive-expanding-on-the-original)), so one place can give two fixtures.
- **Odyssey:** The Fate of Atlantis in the main menu creates a level 52 save (seen live:
  `odyssey-atlantis-bow` was made that way). From the title it takes about 90 s: The Fate of Atlantis, Shortcut, Space, the hero, Space
  (aegis-entry r1, r2). The map then has fast travel points in Athens: hold the right button on one.
- **Origins, Valhalla:** guides describe a level 45 start for The Curse of the Pharaohs and a new
  save for Dawn of Ragnarök. They disagree on the conditions; not tried in the lab.
- **Origins:** `quiver lab teleport` also covers places in the Discovery Tour without any save.

```sh
# After a manual save in the game (a fixture holds the files as of the last save):
quiver --machine rayblaster lab fixture save <instance> <game>-<place>-<condition> --note "..."
# With the game stopped, to go back to it:
quiver --machine rayblaster lab fixture install <instance> <fixture>
```

## Resynced: what the lab save can reach (2026-12-28)

The save stands on the ship before "Take the wheel". Only the first three rows have been seen by us. The story's order is from two walkthroughs ([1](https://allthings.how/assassin-s-creed-black-flag-resynced-edward-kenway-walkthrough-prologue/),
[2](https://consolepulse.com/multiplatform/assassins-creed/guides/assassins-creed-black-flag-resynced-guide-sequence-1-walkthrough)); they give no times and don't say whether it is day.

| Place | From the save | How | Established |
|---|---|---|---|
| Cutscene in the world, night | none: New Game, about 20 s after the last page, 35 s long | New Game overwrites the autosave; put the fixture back | live, r3 |
| Ship's deck, night, rain, lanterns | at once | Continue, 11 s | live, r3 to r19 |
| Ship battle, night | about 2 minutes | to the wheel by pad (r3), then "Sink enemy ships". The mission has a clock: r3 ran out of time once, about 2.5 minutes after it began. Whether it stops in photo mode isn't known | live, r3; the battle was not won |
| Under water | after four ships are sunk and a cutscene; 5 to 15 minutes, if our aiming script works (guess) | swim and dive under burning wrecks | walkthroughs |
| Beach, then jungle | right after it | the chase across Cape Bonavista: trees, huts, a viewpoint | walkthroughs |
| Town, shops, interiors | after the chase, a duel, five soldiers and a trip by sea | Havana, in the next mission, "Lively Havana" | walkthroughs. **Not quick:** the duel and the soldiers need real play, which a script can't do reliably |
| Day and night at one place | after that | hold right on the D-pad, standing, not in a mission or a fight | [public](https://www.powerpyx.com/assassins-creed-4-black-flag-resynced-how-to-skip-time/) |

**The shortest way to other places may be the game's own benchmark.** It is in the main menu under System (live, r1: seen, never started) and needs no play.

- A review calls it a camera flight ([Gizbot](https://www.gizbot.com/gaming/assassins-creed-black-flag-resynced-pc-performance-review-127197.html)). It takes about 2 minutes 20 seconds, calculated from a picture in [Wccftech's test](https://wccftech.com/how-to/assassins-creed-black-flag-resynced-pc-performance-analysis-tuning-guide-how-to-get-best-experience-on-pc/): 11,781 frames at 86 a second.
- **Which places it shows isn't known.** No page we could read says it, and the report's template names none (static).
- The same flight each time also makes it a fair test of the frame rate. Whether photo mode opens in it isn't known.

**New Game+** is in the main menu too. What it asks for isn't in Ubisoft's [patch notes](https://news.ubisoft.com/en-us/article/5Z1RxwznM6CcrkSEVoibmh); not tried.

**To get fixtures** (agreed, for the day after start A, daylight included): one start of the unmodified game from `opening-ship`. First the benchmark, to see which places it shows and that it runs by itself; then win the battle, and after each autosave that lands in a new place stop the game and save the fixture. The battle has been tried only for its memory use, so give up after 12 minutes.
