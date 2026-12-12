# Japanese Flashcards (fork feature) — design

Status: **implemented and simulator-verified** (study flow, Anki import/export
loop against a synthetic `.apkg`, dictionary save-to-deck). Remaining: real-Anki
validation with her deck (phase 2) and on-device hardware testing.
This document is the contract for the fork branch `feat/japanese-flashcards`
in [LikelyLucid/CrossInk](https://github.com/LikelyLucid/CrossInk). It is a
personal fork feature, not an upstream proposal: upstream `SCOPE.md` lists
interactive apps as out of scope, so expect to maintain this diff downstream.

## Decisions (settled)

| Question | Decision |
|---|---|
| Device | Xteink **X4 Classic v2** (ESP32-S3, touch). Build envs: `x4-classic` (device), `x4-classic-simulator` (`platformio.ini:393-401`, also matches subagent-confirmed env names) |
| Anki workflow | **Import `.apkg`, review on device, export progress merged back into a copy of the `.apkg`.** No AnkiWeb sync. Conversion runs on a PC (`scripts/anki_apkg_tools.py`), never on the ESP32 — the firmware has no SQLite (confirmed: zero `sqlite` hits in `src/`, `lib/`, `platformio.ini` lib_deps) |
| Card direction | Japanese front → reveal → grade **Again / Hard / Good / Easy**. No typing Japanese on-device (no CJK IME in MVP) |
| Reading | **Strictly additive.** Books read exactly as stock CrossInk. Flashcards add one Home entry, one Settings section, and (phase 3) one optional button on the existing dictionary screen. Nothing in `lib/Epub` changes, so no EPUB cache invalidation |

## Why conversion lives on the PC

A `.apkg` is a ZIP containing `collection.anki2` (SQLite) plus a `media`
JSON map and numbered media files. The firmware's ZIP reader
(`lib/ZipFile/ZipFile.h:125-162`, miniz inflate, no ZIP64, 255-byte entry
names) could stream those entries, but parsing SQLite B-trees on an
ESP32-C3/S3 is a new, risky subsystem. The PC already has Anki and Python's
stdlib `sqlite3`, so:

```
Anki desktop ──export .apkg (tick "Support older Anki versions")──▶ PC converter
PC converter ──import──▶ /.crosspoint/flashcards/<Deck>/ {deck,cards,state}.tsv + media/
Reader       ──study──▶ reviews appended live; state.tsv rewritten atomically at session end
Reader       ──export──▶ export.tsv  (File Transfer web portal)
PC converter ──merge-back──▶ deck-updated.apkg ──▶ re-import in Anki
```

Known converter limits (MVP, documented rather than hidden):

- Legacy schema-11 packages only (`collection.anki2`). Packages with only a
  zstd-compressed `collection.anki21*` database are rejected with
  instructions to re-export with "Support older Anki versions".
- Anki templates: subset renderer (`{{Field}}`, `{{#Field}}`, `{{^Field}}`,
  `{{cloze:...}}` blanked to `[…]` with the answer moved to the example
  slot). Filters (`{{type:Front}}` etc.) degrade to the raw field.
- HTML becomes plain text; `<img>` becomes a `[image:name]` token and the
  file is copied to `media/` for a later rendering phase. `[sound:...]` is
  dropped (no audio in MVP).
- Scheduling migration uses day *differences* for review cards
  (`due_day - today`), so Anki's day-rollover offset cancels out.

The reverse direction (`merge-back`) updates `cards` rows (type/due/ivl/
factor/reps/lapses) and appends `revlog` rows (ids made unique even when
several reviews share a second), preserving every other ZIP entry
byte-for-byte.

## On-device deck format (v1)

All under `/.crosspoint/flashcards/<DeckName>/` (convention: `docs/data-cache.md:10`
— app state lives in `/.crosspoint/`; atomic publish via
`lib/Serialization/AtomicFile.cpp` tmp→bak→promote):

| File | Contents |
|---|---|
| `deck.tsv` | `key<TAB>value` metadata: format version, source `.apkg`, import epoch, card count |
| `cards.tsv` | `card_id<TAB>note_guid<TAB>front<TAB>reading<TAB>back<TAB>example<TAB>example_reading<TAB>mediaRefs` |
| `state.tsv` | `card_id<TAB>dueEpoch<TAB>intervalMinutes<TAB>easeX1000<TAB>reps<TAB>lapses<TAB>state` (state mirrors Anki card types 0–3) |
| `reviews.tsv` | append-only review log, one line per grade, written **immediately** (a dead battery mid-session loses nothing already graded) |
| `export.tsv` | written on demand by "Export progress": `card_id<TAB>dueEpoch<TAB>intervalMinutes<TAB>easeX1000<TAB>reps<TAB>lapses<TAB>lastGrade<TAB>reviewEpoch` — the exact input `merge-back` consumes |
| `media/` | image files copied from the `.apkg` (rendering is a later phase) |

Fields escape `\`, TAB, newline as `\\`, `\t`, `\n` (converter implements
both directions; firmware must match). Long Japanese text is fine: lines
stream from SD, nothing loads a whole deck into RAM.

Session loading (ESP32-safe): one streaming pass over `state.tsv` collects
due cards (cap 200/session) storing `{cardId, cardLineByteOffset}` (8 B/card
reserved vector); `cards.tsv` is then read by seeking to the offset, one
open file at a time (hardware SdFat allows one reader per path —
`.claude/CONTEXT.md:22-23`). Learning-step cards graded Again/Hard/Good
below graduation are re-queued in-session.

## Scheduler (`src/util/FlashcardScheduler.h`, done, host-tested)

Header-only, Arduino/HAL-free (same pattern as `FrontlightSchedule.h` and
`lib/LibraryIndex/LibraryFormat.h:3-7`), `std::array` previews so the study
screen labels its buttons with the exact intervals that will be applied.

SM-2-lite rules (documented divergence from Anki, deliberately):

- New: Again→learning 10m, Hard→learning 20m, Good→review 1d, Easy→review 4d (ease +150)
- Learning/relearning: Again→10m, Hard→×1.5, Good→×2, Easy→×3 (graduates at ≥1d; Easy always graduates)
- Review: Again→relearning 10m (lapses+1, ease −200), Hard→×1.2 (ease −150),
  Good→×ease, Easy→×ease×1.3 (ease +150); ease clamped 1300–3200, interval ≤ ~5 years
- No fuzz: deterministic intervals keep device ↔ `.apkg` round-trips identical

## Firmware implementation (phase 1, built)

Verified against the current tree; nothing here touches reading.

1. **Home entry.** `HomeMenuItem::FLASHCARDS` (`src/activities/ActivityManager.h:55`);
   `goToFlashcards()` next to `goToLibrary` (`ActivityManager.cpp:1085`, alloc-checked
   `makeUniqueNoThrow` + `replaceActivity`); `"Flashcards"` name mapping in `goHome`
   (`ActivityManager.cpp:1224-1241`). In `HomeActivity`: enum (`HomeActivity.cpp:56-65`),
   **bump `kCapacity` 8→9 (`:74` — overflow is silently dropped today)**,
   push in `appendHomeMenuItems` (`:235-252`, gated by a new setting, §3),
   dispatch (`:1694-1721`), opener (`:2306-2312`). Also add to the Minimal menu
   (`buildMinimalMenuItems:260-280`). **CoverGrid's fixed 5-tab bar is deferred**
   (`src/components/CoverGridHomeUi.cpp:246-277`) — the one known MVP gap: under
   CoverGrid home there is no Flashcards tab yet.
2. **Activity.** New `src/activities/flashcards/FlashcardsActivity.{h,cpp}` (+ a
   study-session activity, or screens inside one activity via `loop()` state —
   decide during implementation; `DetailsActivity` is the template: buttons+touch
   paging `DetailsActivity.cpp:106-133`, header/footer render `:134-145`).
   Screens: deck picker (name, due count, new count) → study (front large,
   Confirm/tap to reveal reading+back+example, then grade row) → complete
   summary. Input mapping (logical `MappedInputManager::Button::*` only):
   reveal = Confirm/tap card; grades = touch row **Again / Hard / Good / Easy**
   mirrored on buttons **Left / Down / Confirm / Right**; Back exits the
   session (state already durable via `reviews.tsv`).
3. **Settings.** Append-only fields at the end of `CrossPointSettings`
   (after `trackReadingStats`, `CrossPointSettings.h:745`):
   `bool flashcardsShowOnHome = true` (the additive off-switch),
   `uint16_t flashcardDailyNewLimit` / `flashcardDailyReviewLimit` (0 = unlimited),
   `char flashcardsDeckDir[64]` (default `/.crosspoint/flashcards`).
   Register in `src/SettingsList.cpp` with the `SettingInfo` factories and bump
   `BASE_SETTINGS_CAPACITY` (`src/SettingsList.h:618-622`); omit the category or
   use a new `STR_CAT_FLASHCARDS` section. Missing keys in old settings files
   keep defaults (`CrossPointSettings.cpp:620-640`) — upgrading is invisible.
4. **i18n/icons.** New keys only in `lib/I18n/translations/english.yaml`
   (`STR_FLASHCARDS`, grade/reveal labels, `_FORMAT` keys for counts);
   generated headers are rebuilt by `scripts/gen_i18n.py`, never hand-edited.
   Icon: append `Flashcards` to `UIIcon`, add Lucide `layers` to
   `src/components/icons/listIcons.manifest`, regenerate, add `LyraTheme::iconForName`
   cases. (Cheap MVP alternative: reuse `Book`.)
5. **Fonts.** Built-in UI fonts have no CJK glyphs. Study text must use the SD
   font path (same machinery as dictionary fonts,
   `SdCardFontSystem::activateDictionaryFont`, `src/SdCardFontSystem.cpp:389-490`)
   with a CJK `.cpfont`, or `.ttf/.otf` on X4 Classic. Deck names with Japanese
   in the picker rely on the UI Fallback Font (available on X4 Classic).
   Because card text uses the dictionary font, choosing a handwritten
   Japanese font there (e.g. Yomogi) as the Dictionary Font gives cards a
   notes-like look — fronts and readings are large handwritten, while
   English glosses on the back/examples stay in the normal UI font
   (mixed-script runs) at the trade-off that dictionary definitions render
   in the handwritten font too. The simulator smoke test demonstrates this
   with a subset Yomogi TTF.
6. **Import/export transport.** In: copy the converter's deck folder to SD, or
   upload via the existing File Transfer web upload (`POST /upload`,
   `src/network/CrossPointWebServer.cpp:534-540`) into
   `/.crosspoint/flashcards/<Deck>/`. Out: "Export progress" writes
   `export.tsv`; fetch it from the same web portal. A dedicated
   `/api/flashcards/upload` endpoint (cloned from the font-upload pattern,
   `CrossPointWebServer.cpp:2716-2868`) is a later convenience, not MVP.

## Dictionary integration (phase 3)

Reading must not change; this phase only *adds* to the dictionary screen:

- **Save to Flashcards** button on `DictionaryDefinitionActivity`, mirroring the
  existing stacked footer buttons (`DictionaryDefinitionActivity.cpp:533-556`
  hit-rects, `:1403-1413` tap handling, `:1724-1747` render; the `? 2 : 1`
  multipliers become `? 3 : 1`). Tap appends
  `headword<TAB>definition<TAB>epoch` to
  `/.crosspoint/flashcards/reading/mined.tsv`; a generated **Reading deck**
  (front = dictionary headword `foundLocation.headword`, back = plain-text
  definition) becomes a normal deck in the picker. Definition text via a new
  `Dictionary::readDefinitionAt(foundLocation)` that goes through
  `DictionaryDefinitionSource::open` (required for `.dict.dz` temp extraction;
  `Dictionary::lookup` re-resolves and can mismatch after a dictionary switch).
- Known gap: furigana (`<ruby>`) is rendered in books but word-select does not
  carry it into lookup (`DictionaryWordSelectActivity.cpp:562-563`). Threading
  `getRubyTexts()[wordIndex]` through additively is phase 3b; until then saved
  cards have no reading for the tapped word beyond the dictionary headword.
- **Standalone dictionary screen (phase 4a, cheap):** a Home-level entry that
  reuses `LookedUpWordsActivity`'s pattern — own a `DictionaryLookupController`,
  `startLookup(word)`, launch non-modal `DictionaryDefinitionActivity`
  (`cachePath=""` is safe). Honest limit: text search needs the on-device
  keyboard, which has no Japanese IME; JMdict-style StarDict headwords are
  kana/kanji, so standalone search is MVP-useful mainly for browsing lookup
  history/clippings and Latin headwords. In-book lookup (already stock) remains
  the real dictionary; a Japanese IME is a separate workstream.

## Phases & acceptance

| Phase | Deliverable | Verification |
|---|---|---|
| 0 | `scripts/anki_apkg_tools.py` import + merge-back | ✅ Synthetic `.apkg` round-trip test (`test/flashcards_anki_tools/`, stdlib unittest): cloze blanking, media copy, review/learning migration, merge updates cards+revlog, untouched ZIP entries byte-identical |
| 0 | `src/util/FlashcardScheduler.h` | ✅ `FlashcardSchedulerTest` (7 cases) built host-side with g++ + fetched googletest. Full `ctest` configure currently blocked on this Windows box by missing EXPAT for an unrelated target (`preview_block_locator`) — rerun `ctest -R FlashcardScheduler` where EXPAT exists |
| 1 | FlashcardsActivity study MVP (above) | ✅ Built `pio run -e x4-pro-simulator` and `-e x4-classic-simulator`; simulator smoke (`--flashcards`, seeded deck) captures Home/deck-list/study-front/revealed/complete and asserts grading + persistence + export. Default runner flow re-run as regression. Hardware still to verify: Home entry under Classic/Lyra/Minimal, grade a card, power-cycle, confirm state persisted; read a book before/after — identical flow, cache untouched |
| 2 | Real-Anki validation | Her actual `.apkg` (older-version export): import → study → merge-back → re-import in Anki desktop; confirm scheduling survives. **This is the riskiest assumption; test before daily use** |
| 3 | Save-to-deck from dictionary screen; Reading deck | ✅ "Save to Flashcards" footer button (touch modal) + Right-button shortcut (standalone/button devices) on `DictionaryDefinitionActivity`; mined words generate/extend the Reading deck incrementally. Simulator-verified (seeded StarDict → definition → save → mined.tsv → Reading deck). Furigana threading (3b) still open |
| 4 | Standalone dictionary browser (categories → word list → definition/save); `[image:]` rendering; optional browser-package converter via a `plugin.js` (browser has JSZip/sql.js, uploads via `api.fetchToSd`) | ✅ Browser built (`DictionaryBrowseActivity` + `DictionaryIndex` with SD category cache) and simulator-verified; typed search still future work (needs a Japanese IME) |

## Fork maintenance

Keep the diff surface exactly: `src/activities/flashcards/`,
`src/util/FlashcardScheduler.h`, slices of `ActivityManager.*`,
`HomeActivity.*`, `CrossPointSettings.h`, `SettingsList.*`, `english.yaml`,
icon manifest/regenerated headers, phase-3 slice of
`DictionaryDefinitionActivity.*` + `Dictionary.h`, `docs/flashcards.md`,
`CHANGELOG.md`, `scripts/anki_apkg_tools.py`, tests. Rebase `feat/japanese-flashcards`
onto upstream `main` regularly; never merge upstream into the feature branch.
