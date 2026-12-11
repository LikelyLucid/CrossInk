#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "activities/Activity.h"
#include "components/TouchActionButtons.h"
#include "util/ButtonNavigator.h"
#include "util/FlashcardStore.h"

// Japanese flashcards study flow (docs/flashcards.md): deck picker -> study
// (reveal, then grade) -> session summary, plus progress export for the
// PC-side Anki merge-back. Purely additive: entered from one Home entry,
// stores everything under /.crosspoint/flashcards, and never touches the
// reader, EPUB cache, or dictionary flows except activating the dictionary
// SD font for card text (restored in onExit, same contract as
// DictionaryDefinitionActivity).
//
// Input model (works touch-first and buttons-only):
//   Deck list: Up/Down (navigator) selects, Confirm studies, tap a row
//     selects (tap again starts), Export button / swipe up exports.
//   Study: Confirm/tap reveals. After reveal, Left/Right (navigator
//     previous/next) cycle the Again..Easy grade selection, Confirm applies
//     it, and tapping a grade button applies that grade directly.
//     Learning cards graded below graduation re-queue at the session end.
//   Back: Study -> deck list; deck list/complete -> Home; message -> back.
class FlashcardsActivity final : public Activity {
 public:
  FlashcardsActivity(GfxRenderer& renderer, MappedInputManager& input);
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

#ifdef SIMULATOR
  // Simulator smoke-test surface (FlashcardsSmokeTest drives the real loop
  // via injected input; these expose state for assertions/captures).
  const FlashcardStore::Card& simulatorCurrentCard() const { return currentCard; }
  bool simulatorRevealed() const { return revealed; }
  size_t simulatorSessionRemaining() const { return session.size() - sessionPos; }
  size_t simulatorGraded(uint8_t grade) const { return grade >= 1 && grade <= 4 ? graded[grade] : 0; }
  int simulatorScreen() const { return static_cast<int>(screen); }
  size_t simulatorDeckCount() const { return decks.size(); }
  uint8_t simulatorGradeSel() const { return gradeSel; }
#endif

 private:
  enum class Screen : int { DeckList = 0, Study = 1, Complete = 2, Message = 3 };
  static constexpr size_t kMaxSessionSteps = 1000;

  Screen screen = Screen::DeckList;
  Screen messageReturn = Screen::DeckList;

  std::vector<FlashcardStore::DeckInfo> decks;
  size_t selectedDeck = 0;
  size_t deckTopIndex = 0;

  std::string currentDeckPath;
  std::string currentDeckName;
  std::vector<FlashcardStore::SessionEntry> session;
  size_t sessionPos = 0;
  size_t sessionSteps = 0;
  size_t sessionTotal0 = 0;
  size_t graded[5] = {};
  FlashcardStore::Card currentCard;
  bool haveCard = false;
  bool revealed = false;
  uint8_t gradeSel = FlashcardScheduler::kGradeGood;

  std::string messageText;
  std::vector<std::string> messageLines;
  std::vector<std::string> emptyLines;

  int cardFontId_ = 0;
  int frontFontId_ = 0;  // cardFontId_ scaled up for the card front, when the font offers that size
  std::vector<std::string> frontLines, readingLines, backLines, exampleLines;
  char gradeLabels[4][40] = {};
  char confirmLabelBuf[48] = {};
  char progressBuf[64] = {};

  int width = 0, height = 0;
  GfxRenderer::Orientation orientation = GfxRenderer::Orientation::Portrait;
  Rect header, body;
  TouchActionButtons::Layout gradeButtons;   // study, revealed: 4 grades
  TouchActionButtons::Layout revealButton;   // study, hidden: 1 wide button
  TouchActionButtons::Layout bottomButtons;  // deck list: [Export]; complete: [Export, Done]
  ButtonNavigator navigator;

  void activateCardFonts();
  void layout();
  void layoutCardText();
  void loadDecks();
  void startSession(size_t deckIndex);
  void loadCurrentCard();
  void reveal();
  void applyGrade(uint8_t grade);
  void exportCurrentDeck(const std::string& deckPath);
  void showMessage(std::string text, Screen returnTo);
  void wrapInto(const std::string& text, int fontId, int maxWidth, std::vector<std::string>& lines, size_t maxLines,
                int cjkFontId = 0);
  // Mixed-script helpers for backs/examples: Latin runs in the normal UI
  // font, CJK runs in the (possibly handwritten) card font.
  int mixedTextWidth(const std::string& text, int latinFontId, int cjkFontId);
  std::string truncateMixed(const std::string& text, int maxWidth, int latinFontId, int cjkFontId);
  void drawMixedText(int x, int y, const std::string& text, int latinFontId, int cjkFontId, bool black,
                     EpdFontFamily::Style style);
  void formatInterval(uint32_t minutes, char* buf, size_t bufSize);
  const char* gradeName(uint8_t grade);
  TouchActionButtons::Layout horizontalButtons(const Rect& area, uint8_t count);
  void drawRoundButton(const Rect& rect, const char* label, bool selected);
  uint32_t previewIntervalsFor(int index);
  // Visible deck minicard rects for the current layout, in deck order from
  // deckTopIndex (a row index). Recomputed in layout(); render and touch
  // hit-testing share it so they cannot drift apart.
  std::vector<Rect> deckCells;
};
