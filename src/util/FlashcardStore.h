#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "FlashcardScheduler.h"

// On-device storage for the Japanese flashcards fork (docs/flashcards.md).
//
// Deck layout under SETTINGS.flashcardsDeckDir (default
// /.crosspoint/flashcards): one subfolder per deck, written by the PC
// converter scripts/anki_apkg_tools.py -- deck.tsv / cards.tsv / state.tsv,
// plus firmware-owned reviews.tsv (append-only grade log) and export.tsv.
//
// Durability protocol (power loss must not lose or double-apply a grade):
//   * every grade appends one line to reviews.tsv immediately;
//   * state.tsv may carry a header line
//     "#crossink-flashcards<TAB>1<TAB><incorporatedReviewLines>" recording
//     how many leading reviews.tsv lines are already folded into it;
//   * session build replays reviews beyond that count onto the states,
//     then compacts (rewrites state.tsv with the new count, truncates
//     reviews.tsv). A crash between the two publishes replays nothing
//     twice because the header count still skips the folded lines;
//   * a state.tsv without the header is a fresh converter import: any
//     reviews.tsv beside it is stale and is discarded at build time.
// All state files publish via OwnedFileSwap (tmp -> bak -> promote).

class FlashcardStore {
 public:
  struct DeckInfo {
    std::string dirName;
    std::string path;  // deck folder, e.g. /.crosspoint/flashcards/Core
    std::string name;  // display name (deck.tsv "name" override, else folder)
    uint32_t dueCount = 0;
    uint32_t newCount = 0;
    uint32_t cardCount = 0;
  };

  struct Card {
    std::string id;
    std::string front;
    std::string reading;
    std::string back;
    std::string example;
    std::string exampleReading;
    std::string media;  // comma-separated media refs ("[image:name]" tokens may appear in text)
  };

  struct SessionEntry {
    std::string cardId;
    uint32_t cardOffset = 0;  // byte offset of the card's line in cards.tsv
    FlashcardScheduler::CardState state;
  };

  static constexpr size_t kMaxSessionCards = 200;
  static constexpr size_t kMaxDecks = 16;

  // Trustworthy epoch seconds for scheduling (persisted-clock floor first,
  // system clock as fallback for the simulator/host where TrustedTime has
  // no NVS floor). 0 only when no clock was ever set.
  static uint32_t nowEpoch();

  static std::string rootDir();
  static std::string deckDisplayNameFallback(const std::string& dirName);

  // Decks with a cards.tsv, with due/new counts as of `now`. The Reading
  // deck is generated from mined.tsv first when mined words exist.
  static std::vector<DeckInfo> listDecks(uint32_t now);

  // Builds the study queue: appended reviews are replayed and compacted
  // first. Order: due learning/relearning, then due reviews (capped by
  // reviewLimit when non-zero), then new (capped by newLimit when
  // non-zero); total capped at kMaxSessionCards. False when no cards due.
  static bool buildSession(const std::string& deckPath, uint32_t now, uint16_t newLimit, uint16_t reviewLimit,
                           std::vector<SessionEntry>& out);

  static bool loadCardAt(const std::string& deckPath, uint32_t offset, Card& out);

  // Appends one grade to reviews.tsv (called per grade, before the next card).
  static bool appendReview(const std::string& deckPath, const std::string& cardId, uint8_t grade, uint32_t epoch,
                           const FlashcardScheduler::CardState& before, const FlashcardScheduler::CardState& after);

  // Writes export.tsv (converter merge-back input) with reviews replayed as
  // an overlay; state.tsv/reviews.tsv are left untouched. Returns the path.
  static bool exportProgress(const std::string& deckPath, uint32_t now, std::string& outPath);

  // Dictionary "Save to Flashcards": appends one mined word. The Reading
  // deck is (re)generated incrementally from mined.tsv by listDecks().
  static bool appendMinedWord(const std::string& headword, const std::string& definition, uint32_t epoch);
  static bool ensureReadingDeck();

  // Field escaping shared by every TSV written here; must match
  // scripts/anki_apkg_tools.py escape_field/unescape_field.
  static std::string escapeField(const std::string& text);
  static std::string unescapeField(const std::string& text);
};
