#include "FlashcardsActivity.h"

#include <I18n.h>
#include <Logging.h>
#include <SdCardFontSystem.h>
#include <Utf8.h>

#include <algorithm>
#include <cstdio>
#include <utility>

#include "components/TouchHeaderBackButton.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace {
constexpr const char* kTag = "FCARD";

bool isCjkCodepoint(const uint32_t cp) {
  return (cp >= 0x3000 && cp <= 0x30FF) || (cp >= 0x31F0 && cp <= 0x31FF) || (cp >= 0x3400 && cp <= 0x9FFF) ||
         (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFF66 && cp <= 0xFF9D) || (cp >= 0x20000 && cp <= 0x2FA1F);
}

void appendCodepoint(std::string& out, const uint32_t cp) {
  if (cp < 0x80) {
    out += static_cast<char>(cp);
  } else if (cp < 0x800) {
    out += static_cast<char>(0xC0 | (cp >> 6));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    out += static_cast<char>(0xE0 | (cp >> 12));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else {
    out += static_cast<char>(0xF0 | (cp >> 18));
    out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  }
}
}  // namespace

FlashcardsActivity::FlashcardsActivity(GfxRenderer& renderer, MappedInputManager& input)
    : Activity("Flashcards", renderer, input) {}

void FlashcardsActivity::activateCardFonts() {
  // Card text uses the dictionary SD font (same activation contract as
  // DictionaryDefinitionActivity): empty setting falls back to the reader
  // font, restored again in onExit. The front is the card, so it gets its
  // own larger registration of the same family while readings/backs/
  // examples stay at a comfortable base size. Keeping answers at base size
  // is what lets a revealed card fit without hiding the meaning below the
  // fold; landscape (half the height) drops both sizes accordingly.
  const bool landscape = renderer.getScreenWidth() > renderer.getScreenHeight();
  // Landscape has half the vertical room: cap the base size there so a
  // revealed card (front + reading + answer) still fits above the buttons.
  const uint8_t baseSize = landscape ? std::min<uint8_t>(std::max<uint8_t>(SETTINGS.dictionaryFontPointSize, 16), 20)
                                     : std::max<uint8_t>(SETTINGS.dictionaryFontPointSize, 28);
  const DictionaryFontActivation activation =
      sdFontSystem.activateDictionaryFont(renderer, SETTINGS.dictionarySdFontFamilyName, baseSize);
  cardFontId_ = activation.fontId != 0 ? activation.fontId : SETTINGS.getReaderFontId();
  frontFontId_ = cardFontId_;
  const uint8_t frontSize = std::min<uint8_t>(std::max<uint8_t>(baseSize, landscape ? 32 : 44), 48);
  if (frontSize != baseSize) {
    const DictionaryFontActivation big =
        sdFontSystem.activateDictionaryFont(renderer, SETTINGS.dictionarySdFontFamilyName, frontSize);
    if (big.usingDictionaryFont && big.fontId != 0) frontFontId_ = big.fontId;
    // Restore the base size as the manager's active size; both registrations
    // stay in the renderer's font map and are drawn by explicit fontId.
    sdFontSystem.activateDictionaryFont(renderer, SETTINGS.dictionarySdFontFamilyName, baseSize);
  }
  for (const int fontId : {cardFontId_, frontFontId_}) {
    if (fontId != 0 && renderer.isSdCardFont(fontId)) {
      renderer.releaseSdCardFontForLowMemory(fontId, /*preserveAdvanceTable=*/true);
    }
  }
}

void FlashcardsActivity::onEnter() {
  Activity::onEnter();
  activateCardFonts();
  screen = Screen::DeckList;
  loadDecks();
  layout();
  requestUpdate();
}

void FlashcardsActivity::onExit() {
  session.clear();
  std::vector<FlashcardStore::SessionEntry>().swap(session);
  decks.clear();
  std::vector<FlashcardStore::DeckInfo>().swap(decks);
  sdFontSystem.restoreReaderFont(renderer);
  Activity::onExit();
}

TouchActionButtons::Layout FlashcardsActivity::horizontalButtons(const Rect& area, const uint8_t count) {
  TouchActionButtons::Layout result;
  result.container = area;
  result.count = std::min<uint8_t>(count, TouchActionButtons::kMaxButtons);
  if (result.count == 0 || area.width <= 0) return result;
  const int gap = 12;
  const int totalGap = gap * (result.count - 1);
  const int width = std::max(1, (area.width - totalGap) / result.count);
  for (uint8_t i = 0; i < result.count; ++i) {
    result.buttons[i] = Rect{area.x + i * (width + gap), area.y, width, area.height};
  }
  return result;
}

void FlashcardsActivity::layout() {
  width = renderer.getScreenWidth();
  height = renderer.getScreenHeight();
  orientation = renderer.getOrientation();
  auto& theme = UITheme::getInstance();
  const auto& metrics = theme.getMetrics();
  const Rect safe = theme.getScreenSafeArea(renderer, !mappedInput.hasTouch(), false);
  header = TouchHeaderBackButton::headerRect(renderer, mappedInput);
  const Rect actionsArea{safe.x + metrics.contentSidePadding,
                         safe.y + safe.height - metrics.verticalSpacing - TouchActionButtons::kDefaultHeight,
                         std::max(1, safe.width - 2 * metrics.contentSidePadding), TouchActionButtons::kDefaultHeight};
  body = Rect{actionsArea.x, header.y + header.height + metrics.verticalSpacing, actionsArea.width,
              std::max(1, actionsArea.y - header.y - header.height - 2 * metrics.verticalSpacing)};

  gradeButtons = horizontalButtons(actionsArea, 4);
  revealButton = horizontalButtons(actionsArea, 1);
  bottomButtons = horizontalButtons(actionsArea, screen == Screen::Complete ? 2 : 1);

  // Deck minicards (card-stack design): one column in portrait, two in
  // landscape. deckTopIndex is a row index into this grid.
  deckCells.clear();
  {
    const bool landscape = body.width > body.height;
    const int cols = landscape ? 2 : 1;
    const int gapX = 18, gapY = 16;
    const int cellH = landscape ? 116 : 124;
    const int cellW = std::max(1, (body.width - gapX * (cols - 1)) / cols);
    const int visibleRows = std::max(1, body.height / (cellH + gapY));
    const size_t selRow = cols > 0 ? selectedDeck / static_cast<size_t>(cols) : 0;
    if (selRow < deckTopIndex) deckTopIndex = selRow;
    if (selRow >= deckTopIndex + static_cast<size_t>(visibleRows)) {
      deckTopIndex = selRow - static_cast<size_t>(visibleRows) + 1;
    }
    deckCells.reserve(static_cast<size_t>(visibleRows * cols));
    for (int row = 0; row < visibleRows; ++row) {
      for (int col = 0; col < cols; ++col) {
        const size_t idx =
            (deckTopIndex + static_cast<size_t>(row)) * static_cast<size_t>(cols) + static_cast<size_t>(col);
        if (idx >= decks.size()) break;
        deckCells.push_back(Rect{body.x + col * (cellW + gapX), body.y + row * (cellH + gapY), cellW, cellH});
      }
    }
  }
  if (decks.empty()) {
    wrapInto(tr(STR_FLASHCARD_NO_DECKS), UI_10_FONT_ID, body.width, emptyLines, 6);
  }
}

int FlashcardsActivity::mixedTextWidth(const std::string& text, const int latinFontId, const int cjkFontId) {
  int width = 0;
  std::string run;
  bool runIsCjk = false;
  const auto flush = [&]() {
    if (!run.empty()) {
      width += renderer.getTextWidth(runIsCjk ? cjkFontId : latinFontId, run.c_str());
      run.clear();
    }
  };
  const unsigned char* p = reinterpret_cast<const unsigned char*>(text.c_str());
  uint32_t cp = 0;
  while ((cp = utf8NextCodepoint(&p)) != 0) {
    const bool cjk = cjkFontId != 0 && isCjkCodepoint(cp);
    if (!run.empty() && cjk != runIsCjk) flush();
    runIsCjk = cjk;
    appendCodepoint(run, cp);
  }
  flush();
  return width;
}

std::string FlashcardsActivity::truncateMixed(const std::string& text, const int maxWidth, const int latinFontId,
                                              const int cjkFontId) {
  if (mixedTextWidth(text, latinFontId, cjkFontId) <= maxWidth) return text;
  const std::string ellipsis = "…";
  const int ellipsisW = mixedTextWidth(ellipsis, latinFontId, cjkFontId);
  std::string out;
  const unsigned char* p = reinterpret_cast<const unsigned char*>(text.c_str());
  uint32_t cp = 0;
  while ((cp = utf8NextCodepoint(&p)) != 0) {
    std::string ch;
    appendCodepoint(ch, cp);
    if (mixedTextWidth(out + ch, latinFontId, cjkFontId) + ellipsisW > maxWidth) break;
    out += ch;
  }
  return out + ellipsis;
}

void FlashcardsActivity::drawMixedText(const int x, const int y, const std::string& text, const int latinFontId,
                                       const int cjkFontId, const bool black, const EpdFontFamily::Style style) {
  int cursorX = x;
  std::string run;
  bool runIsCjk = false;
  const auto flush = [&]() {
    if (run.empty()) return;
    const int fontId = runIsCjk ? cjkFontId : latinFontId;
    renderer.drawText(fontId, cursorX, y, run.c_str(), black, style);
    cursorX += renderer.getTextWidth(fontId, run.c_str(), style);
    run.clear();
  };
  const unsigned char* p = reinterpret_cast<const unsigned char*>(text.c_str());
  uint32_t cp = 0;
  while ((cp = utf8NextCodepoint(&p)) != 0) {
    const bool cjk = cjkFontId != 0 && isCjkCodepoint(cp);
    if (!run.empty() && cjk != runIsCjk) flush();
    runIsCjk = cjk;
    appendCodepoint(run, cp);
  }
  flush();
}

void FlashcardsActivity::wrapInto(const std::string& text, const int fontId, const int maxWidth,
                                  std::vector<std::string>& lines, const size_t maxLines, const int cjkFontId) {
  lines.clear();
  if (maxLines == 0 || maxWidth <= 0) return;
  lines.reserve(std::min<size_t>(maxLines, 12));
  std::string cur;
  size_t lastSpace = std::string::npos;
  const auto pushLine = [&](std::string line) {
    while (!line.empty() && line.back() == ' ') line.pop_back();
    if (!line.empty()) lines.push_back(std::move(line));
  };
  size_t i = 0;
  while (i < text.size() && lines.size() < maxLines) {
    const unsigned char lead = static_cast<unsigned char>(text[i]);
    size_t clen = 1;
    if ((lead & 0xE0) == 0xC0)
      clen = 2;
    else if ((lead & 0xF0) == 0xE0)
      clen = 3;
    else if ((lead & 0xF8) == 0xF0)
      clen = 4;
    if (i + clen > text.size()) clen = text.size() - i;
    const std::string ch = text.substr(i, clen);
    i += clen;
    if (ch == "\n") {
      pushLine(cur);
      cur.clear();
      lastSpace = std::string::npos;
      continue;
    }
    const std::string candidate = cur + ch;
    const int candidateWidth = cjkFontId != 0 ? mixedTextWidth(candidate, fontId, cjkFontId)
                                              : renderer.getTextWidth(fontId, candidate.c_str());
    if (!cur.empty() && candidateWidth > maxWidth) {
      if (lastSpace != std::string::npos && lastSpace > 0) {
        pushLine(cur.substr(0, lastSpace));
        cur = cur.substr(lastSpace + 1) + ch;
        lastSpace = ch == " " ? cur.size() - 1 : std::string::npos;
      } else {
        pushLine(cur);
        cur = ch;
        lastSpace = ch == " " ? 0 : std::string::npos;
      }
    } else {
      if (ch == " ") lastSpace = candidate.size() - 1;
      cur = candidate;
    }
  }
  if (lines.size() < maxLines) pushLine(cur);
}

void FlashcardsActivity::formatInterval(const uint32_t minutes, char* buf, const size_t bufSize) {
  if (minutes < 60) {
    std::snprintf(buf, bufSize, tr(STR_FLASHCARD_INTERVAL_MIN_FORMAT), static_cast<unsigned>(minutes));
  } else if (minutes < FlashcardScheduler::kMinutesPerDay) {
    std::snprintf(buf, bufSize, tr(STR_FLASHCARD_INTERVAL_HOUR_FORMAT), static_cast<unsigned>((minutes + 30) / 60));
  } else {
    std::snprintf(buf, bufSize, tr(STR_FLASHCARD_INTERVAL_DAY_FORMAT),
                  static_cast<unsigned>(std::max<uint32_t>(1, minutes / FlashcardScheduler::kMinutesPerDay)));
  }
}

const char* FlashcardsActivity::gradeName(const uint8_t grade) {
  switch (grade) {
    case FlashcardScheduler::kGradeAgain:
      return tr(STR_FLASHCARD_AGAIN);
    case FlashcardScheduler::kGradeHard:
      return tr(STR_FLASHCARD_HARD);
    case FlashcardScheduler::kGradeEasy:
      return tr(STR_FLASHCARD_EASY);
    case FlashcardScheduler::kGradeGood:
    default:
      return tr(STR_FLASHCARD_GOOD);
  }
}

void FlashcardsActivity::loadDecks() {
  decks = FlashcardStore::listDecks(FlashcardStore::nowEpoch());
  if (selectedDeck >= decks.size()) selectedDeck = decks.empty() ? 0 : decks.size() - 1;
  deckTopIndex = 0;  // layout() scrolls the selected deck's row into view
}

void FlashcardsActivity::layoutCardText() {
  frontLines.clear();
  readingLines.clear();
  backLines.clear();
  exampleLines.clear();
  if (!haveCard) return;
  const int fontId = cardFontId_ != 0 ? cardFontId_ : UI_10_FONT_ID;
  if (frontFontId_ == 0) frontFontId_ = fontId;  // sized up at activation time in onEnter()
  // Card surface insets (card border + stack offsets + padding) narrow the
  // text column; wrap to it so lines never spill over the card edge.
  const int contentW = std::max(80, body.width - 64);
  wrapInto(currentCard.front, frontFontId_, contentW, frontLines, 4);
  wrapInto(currentCard.reading, fontId, contentW, readingLines, 2);
  // English glosses stay in the normal UI font; CJK runs (cloze backs,
  // example sentences) fall back to the card font via cjkFontId.
  wrapInto(currentCard.back, UI_12_FONT_ID, contentW, backLines, 12, fontId);
  wrapInto(currentCard.example, UI_12_FONT_ID, contentW, exampleLines, 4, fontId);

  if (sessionPos < session.size()) {
    const auto preview = FlashcardScheduler::previewIntervals(session[sessionPos].state);
    for (uint8_t grade = 1; grade <= 4; ++grade) {
      char interval[16];
      formatInterval(preview[grade - 1], interval, sizeof(interval));
      if (grade == FlashcardScheduler::kGradeAgain && preview[grade - 1] < 60) {
        std::snprintf(gradeLabels[grade - 1], sizeof(gradeLabels[grade - 1]), "%s <%s", gradeName(grade), interval);
      } else {
        std::snprintf(gradeLabels[grade - 1], sizeof(gradeLabels[grade - 1]), "%s %s", gradeName(grade), interval);
      }
    }
    std::snprintf(confirmLabelBuf, sizeof(confirmLabelBuf), "%s", gradeLabels[gradeSel - 1]);
  }
}

void FlashcardsActivity::showMessage(std::string text, const Screen returnTo) {
  messageText = std::move(text);
  messageReturn = returnTo;
  screen = Screen::Message;
  layout();
  wrapInto(messageText, UI_10_FONT_ID, body.width, messageLines, 12);
  requestUpdate();
}

void FlashcardsActivity::startSession(const size_t deckIndex) {
  if (deckIndex >= decks.size()) return;
  currentDeckPath = decks[deckIndex].path;
  currentDeckName = decks[deckIndex].name;
  if (!FlashcardStore::buildSession(currentDeckPath, FlashcardStore::nowEpoch(), SETTINGS.flashcardDailyNewLimit,
                                    SETTINGS.flashcardDailyReviewLimit, session)) {
    session.clear();
    showMessage(tr(STR_FLASHCARD_NONE_DUE), Screen::DeckList);
    return;
  }
  sessionPos = 0;
  sessionSteps = 0;
  sessionTotal0 = session.size();
  for (auto& g : graded) g = 0;
  screen = Screen::Study;
  layout();
  loadCurrentCard();
}

void FlashcardsActivity::loadCurrentCard() {
  haveCard = false;
  while (sessionPos < session.size()) {
    FlashcardStore::Card card;
    if (FlashcardStore::loadCardAt(currentDeckPath, session[sessionPos].cardOffset, card)) {
      currentCard = std::move(card);
      haveCard = true;
      break;
    }
    LOG_ERR(kTag, "Cannot load card %s at %u", session[sessionPos].cardId.c_str(),
            static_cast<unsigned>(session[sessionPos].cardOffset));
    ++sessionPos;
  }
  if (!haveCard) {
    screen = Screen::Complete;
    layout();
    requestUpdate();
    return;
  }
  revealed = false;
  gradeSel = FlashcardScheduler::kGradeGood;
  layout();
  layoutCardText();
  requestUpdate();
}

void FlashcardsActivity::reveal() {
  if (screen != Screen::Study || revealed || !haveCard) return;
  revealed = true;
  layout();
  requestUpdate();
}

void FlashcardsActivity::applyGrade(const uint8_t grade) {
  if (screen != Screen::Study || !revealed || !haveCard || sessionPos >= session.size()) return;
  const uint32_t now = FlashcardStore::nowEpoch();
  const FlashcardScheduler::CardState before = session[sessionPos].state;
  const FlashcardScheduler::CardState after = FlashcardScheduler::applyGrade(before, grade, now);
  // Durable first: the grade is on SD before the next card is shown.
  FlashcardStore::appendReview(currentDeckPath, session[sessionPos].cardId, grade, now, before, after);
  if (grade >= 1 && grade <= 4) graded[grade]++;
  ++sessionSteps;
  session[sessionPos].state = after;
  if ((after.state == FlashcardScheduler::kStateLearning || after.state == FlashcardScheduler::kStateRelearning) &&
      sessionSteps < kMaxSessionSteps) {
    FlashcardStore::SessionEntry again = session[sessionPos];
    session.push_back(std::move(again));
  }
  ++sessionPos;
  loadCurrentCard();
}

void FlashcardsActivity::exportCurrentDeck(const std::string& deckPath) {
  std::string outPath;
  if (FlashcardStore::exportProgress(deckPath, FlashcardStore::nowEpoch(), outPath)) {
    showMessage(std::string(tr(STR_FLASHCARD_EXPORTED)) + "\n" + outPath, screen);
  } else {
    LOG_ERR(kTag, "Export failed for deck: %s", deckPath.c_str());
    showMessage(deckPath + "/export.tsv", screen);
  }
}

void FlashcardsActivity::loop() {
  if (width != renderer.getScreenWidth() || height != renderer.getScreenHeight() ||
      orientation != renderer.getOrientation()) {
    RenderLock lock;
    activateCardFonts();  // landscape uses smaller card sizes (see activateCardFonts)
    layout();
    if (screen == Screen::Study && haveCard) layoutCardText();
    requestUpdate();
  }

  const bool backReleased = mappedInput.wasReleased(MappedInputManager::Button::Back);
  const bool headerTapped = TouchHeaderBackButton::wasTapped(mappedInput, header);

  switch (screen) {
    case Screen::Message: {
      int x = 0, y = 0;
      if (backReleased || headerTapped || mappedInput.wasScreenTapped(x, y)) {
        screen = messageReturn;
        if (screen == Screen::DeckList) loadDecks();
        layout();
        requestUpdate();
      }
      return;
    }
    case Screen::DeckList: {
      if (backReleased || headerTapped) {
        finish();
        return;
      }
      if (!decks.empty()) {
        navigator.onPreviousRelease([this] {
          selectedDeck = ButtonNavigator::previousIndex(static_cast<int>(selectedDeck), static_cast<int>(decks.size()));
          layout();
          requestUpdate();
        });
        navigator.onNextRelease([this] {
          selectedDeck = ButtonNavigator::nextIndex(static_cast<int>(selectedDeck), static_cast<int>(decks.size()));
          layout();
          requestUpdate();
        });
        if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
          startSession(selectedDeck);
          return;
        }
        if (mappedInput.wasSwipe() == MappedInputManager::SwipeDir::Up) {
          exportCurrentDeck(decks[selectedDeck].path);
          return;
        }
        int x = 0, y = 0;
        if (mappedInput.wasScreenTapped(x, y)) {
          if (TouchActionButtons::indexAt(bottomButtons, x, y) == 0) {
            exportCurrentDeck(decks[selectedDeck].path);
            return;
          }
          const size_t cols = body.width > body.height ? 2 : 1;
          for (size_t i = 0; i < deckCells.size(); ++i) {
            const Rect& cell = deckCells[i];
            if (x < cell.x || x >= cell.x + cell.width || y < cell.y || y >= cell.y + cell.height) continue;
            const size_t idx = deckTopIndex * cols + i;
            if (idx >= decks.size()) break;
            if (idx == selectedDeck) {
              startSession(selectedDeck);
            } else {
              selectedDeck = idx;
              layout();
              requestUpdate();
            }
            return;
          }
        }
      }
      return;
    }
    case Screen::Study: {
      if (backReleased || headerTapped) {
        screen = Screen::DeckList;
        loadDecks();
        layout();
        requestUpdate();
        return;
      }
      if (!haveCard) return;
      if (!revealed) {
        int x = 0, y = 0;
        const bool tapped = mappedInput.wasScreenTapped(x, y);
        if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) || tapped) {
          reveal();
        }
        return;
      }
      navigator.onPreviousRelease([this] {
        gradeSel = gradeSel > 1 ? gradeSel - 1 : 4;
        layoutCardText();
        requestUpdate();
      });
      navigator.onNextRelease([this] {
        gradeSel = gradeSel < 4 ? gradeSel + 1 : 1;
        layoutCardText();
        requestUpdate();
      });
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        applyGrade(gradeSel);
        return;
      }
      int x = 0, y = 0;
      if (mappedInput.wasScreenTapped(x, y)) {
        const int idx = TouchActionButtons::indexAt(gradeButtons, x, y);
        if (idx >= 0 && idx < 4) {
          applyGrade(static_cast<uint8_t>(idx + 1));
        } else {
          applyGrade(gradeSel);
        }
      }
      return;
    }
    case Screen::Complete: {
      if (backReleased || headerTapped) {
        screen = Screen::DeckList;
        loadDecks();
        layout();
        requestUpdate();
        return;
      }
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        screen = Screen::DeckList;
        loadDecks();
        layout();
        requestUpdate();
        return;
      }
      if (mappedInput.wasSwipe() == MappedInputManager::SwipeDir::Up) {
        exportCurrentDeck(currentDeckPath);
        return;
      }
      int x = 0, y = 0;
      if (mappedInput.wasScreenTapped(x, y)) {
        const int idx = TouchActionButtons::indexAt(bottomButtons, x, y);
        if (idx == 0) {
          exportCurrentDeck(currentDeckPath);
        } else if (idx == 1) {
          screen = Screen::DeckList;
          loadDecks();
          layout();
          requestUpdate();
        }
      }
      return;
    }
  }
}

void FlashcardsActivity::drawRoundButton(const Rect& rect, const char* label, const bool selected) {
  if (rect.width <= 0 || rect.height <= 0) return;
  if (selected) {
    renderer.fillRoundedRect(rect.x, rect.y, rect.width, rect.height, 12, Color::Black);
  } else {
    renderer.fillRoundedRect(rect.x, rect.y, rect.width, rect.height, 12, Color::White);
    renderer.drawRoundedRect(rect.x, rect.y, rect.width, rect.height, 2, 12, true);
  }
  const int lineH = renderer.getLineHeight(UI_10_FONT_ID);
  const int w = renderer.getTextWidth(UI_10_FONT_ID, label, EpdFontFamily::BOLD);
  renderer.drawText(UI_10_FONT_ID, rect.x + std::max(0, (rect.width - w) / 2),
                    rect.y + std::max(0, (rect.height - lineH) / 2), label, !selected, EpdFontFamily::BOLD);
}

uint32_t FlashcardsActivity::previewIntervalsFor(const int index) {
  if (sessionPos >= session.size()) return 0;
  return FlashcardScheduler::previewIntervals(session[sessionPos].state)[index];
}

void FlashcardsActivity::render(RenderLock&&) {
  const auto& theme = UITheme::getInstance();
  const auto& metrics = theme.getMetrics();
  const int cardFont = cardFontId_ != 0 ? cardFontId_ : UI_10_FONT_ID;
  renderer.clearScreen();

  const char* title = tr(STR_FLASHCARDS);
  if (screen == Screen::Study || screen == Screen::Complete) title = currentDeckName.c_str();
  if (screen == Screen::Complete) title = tr(STR_FLASHCARD_COMPLETE);
  TouchHeaderBackButton::draw(renderer, header, title, false);

  if (screen == Screen::DeckList) {
    const int rowH = metrics.listWithSubtitleRowHeight > 0 ? metrics.listWithSubtitleRowHeight : 56;
    const int nameLineH = renderer.getLineHeight(UI_10_FONT_ID);
    const int subLineH = renderer.getLineHeight(SMALL_FONT_ID);
    if (decks.empty()) {
      int y = body.y + metrics.verticalSpacing;
      for (const auto& line : emptyLines) {
        renderer.drawText(UI_10_FONT_ID, body.x, y, line.c_str());
        y += nameLineH;
      }
      renderer.drawText(SMALL_FONT_ID, body.x, y + metrics.verticalSpacing, FlashcardStore::rootDir().c_str());
    } else {
      // Card-stack deck list: offset-outline minicards with a due badge.
      // Names use the mixed-script pair (UI font for Latin, card font for
      // CJK) so long handwritten names fit the card instead of truncating.
      const int nameLineH2 = renderer.getLineHeight(UI_12_FONT_ID) + 6;
      const size_t cols = body.width > body.height ? 2 : 1;
      for (size_t i = 0; i < deckCells.size(); ++i) {
        const size_t idx = deckTopIndex * cols + i;
        if (idx >= decks.size()) break;
        const Rect& cell = deckCells[i];
        const Rect card{cell.x, cell.y, std::max(1, cell.width - 8), std::max(1, cell.height - 8)};
        const bool selected = idx == selectedDeck;
        const auto& deck = decks[idx];
        renderer.drawRoundedRect(card.x + 6, card.y + 6, card.width, card.height, 2, 10, true);
        if (selected) {
          renderer.fillRoundedRect(card.x, card.y, card.width, card.height, 10, Color::Black);
        } else {
          renderer.fillRoundedRect(card.x, card.y, card.width, card.height, 10, Color::White);
          renderer.drawRoundedRect(card.x, card.y, card.width, card.height, 2, 10, true);
        }
        char badgeBuf[8];
        std::snprintf(badgeBuf, sizeof(badgeBuf), "%u",
                      static_cast<unsigned>(deck.dueCount > 0 ? deck.dueCount : deck.newCount));
        const int badgeD = 36;
        const Rect badge{card.x + card.width - badgeD + 8, card.y - 6, badgeD, badgeD};
        renderer.fillRoundedRect(badge.x, badge.y, badge.width, badge.height, badgeD / 2,
                                 selected ? Color::White : Color::Black);
        const int bw = renderer.getTextWidth(UI_10_FONT_ID, badgeBuf, EpdFontFamily::BOLD);
        renderer.drawText(UI_10_FONT_ID, badge.x + (badge.width - bw) / 2,
                          badge.y + (badge.height - renderer.getLineHeight(UI_10_FONT_ID)) / 2, badgeBuf, selected,
                          EpdFontFamily::BOLD);
        const std::string name =
            truncateMixed(deck.name, std::max(1, card.width - badgeD - 28), UI_12_FONT_ID, cardFont);
        drawMixedText(card.x + 14, card.y + 12, name, UI_12_FONT_ID, cardFont, !selected, EpdFontFamily::BOLD);
        char subtitle[48];
        std::snprintf(subtitle, sizeof(subtitle), tr(STR_FLASHCARD_DECK_DUE_FORMAT),
                      static_cast<unsigned>(deck.dueCount), static_cast<unsigned>(deck.newCount));
        renderer.drawText(SMALL_FONT_ID, card.x + 14, card.y + 12 + nameLineH2, subtitle, !selected);
      }
      (void)rowH;
      (void)nameLineH;
      (void)subLineH;
    }
    if (!decks.empty() && bottomButtons.count > 0) {
      drawRoundButton(bottomButtons.buttons[0], tr(STR_FLASHCARD_EXPORT), false);
    }
    const auto hints =
        mappedInput.mapLabels(tr(STR_BACK), tr(STR_FLASHCARD_STUDY), tr(STR_PREV_PAGE), tr(STR_NEXT_PAGE));
    GUI.drawButtonHints(renderer, hints.btn1, hints.btn2, hints.btn3, hints.btn4);
  } else if (screen == Screen::Study) {
    const int lineH = std::max(1, renderer.getLineHeight(cardFont));
    const int smallLineH = renderer.getLineHeight(SMALL_FONT_ID);
    std::snprintf(progressBuf, sizeof(progressBuf), tr(STR_FLASHCARD_CARD_OF_FORMAT),
                  static_cast<unsigned>(std::min(sessionPos + 1, sessionTotal0)), static_cast<unsigned>(sessionTotal0));
    const int frontFont = frontFontId_ != 0 ? frontFontId_ : cardFont;
    const int frontLineH = std::max(1, renderer.getLineHeight(frontFont));
    const int frontBlockH = static_cast<int>(frontLines.size()) * frontLineH;

    // Card-stack geometry: deck tab on the top edge, two offset outlines
    // behind the card surface, content inset from the card border.
    const int tabH = 30;
    const Rect cardRect{body.x + 12, body.y + tabH, std::max(1, body.width - 24), std::max(1, body.height - tabH - 14)};
    const int innerX = cardRect.x + 18;
    const int innerW = std::max(1, cardRect.width - 36);
    const int innerBottom = cardRect.y + cardRect.height - 14;

    // Deck tab + progress, above the card.
    {
      const std::string tab = renderer.truncatedText(
          UI_10_FONT_ID, currentDeckName.c_str(),
          std::max(1, body.width - renderer.getTextWidth(SMALL_FONT_ID, progressBuf) - 90), EpdFontFamily::BOLD);
      const int tabW = renderer.getTextWidth(UI_10_FONT_ID, tab.c_str(), EpdFontFamily::BOLD) + 24;
      renderer.fillRoundedRect(cardRect.x, body.y, tabW, tabH + 6, 8, Color::Black);
      renderer.drawText(UI_10_FONT_ID, cardRect.x + 12, body.y + (tabH - renderer.getLineHeight(UI_10_FONT_ID)) / 2,
                        tab.c_str(), false, EpdFontFamily::BOLD);
      const int pw = renderer.getTextWidth(SMALL_FONT_ID, progressBuf);
      renderer.drawText(SMALL_FONT_ID, body.x + body.width - pw, body.y + 6, progressBuf);
    }

    // Stack offsets, then the card surface.
    renderer.drawRoundedRect(cardRect.x + 12, cardRect.y + 12, cardRect.width, cardRect.height, 2, 12, true);
    renderer.drawRoundedRect(cardRect.x + 6, cardRect.y + 6, cardRect.width, cardRect.height, 2, 12, true);
    renderer.fillRoundedRect(cardRect.x, cardRect.y, cardRect.width, cardRect.height, 12, Color::White);
    renderer.drawRoundedRect(cardRect.x, cardRect.y, cardRect.width, cardRect.height, 3, 12, true);

    // Vertically center the content block inside the card.
    const int stackGap = body.height < 400 ? metrics.verticalSpacing : metrics.verticalSpacing * 2;
    int contentH = frontBlockH;
    if (revealed) {
      contentH += stackGap + static_cast<int>(readingLines.size()) * lineH + stackGap +
                  static_cast<int>(backLines.size()) * lineH;
      if (!exampleLines.empty()) contentH += metrics.verticalSpacing + static_cast<int>(exampleLines.size()) * lineH;
    }
    int cursor = cardRect.y + std::max(14, (cardRect.height - contentH) / 2);
    for (const auto& line : frontLines) {
      if (cursor + frontLineH > innerBottom) break;
      const int w = renderer.getTextWidth(frontFont, line.c_str());
      renderer.drawText(frontFont, innerX + std::max(0, (innerW - w) / 2), cursor, line.c_str());
      cursor += frontLineH;
    }
    if (revealed) {
      cursor += stackGap;
      for (const auto& line : readingLines) {
        if (cursor + lineH > innerBottom) break;
        const int w = renderer.getTextWidth(cardFont, line.c_str());
        renderer.drawText(cardFont, innerX + std::max(0, (innerW - w) / 2), cursor, line.c_str());
        cursor += lineH;
      }
      if (cursor + metrics.verticalSpacing < innerBottom) {
        const int ruleW = innerW * 3 / 5;
        renderer.fillRect(innerX + (innerW - ruleW) / 2, cursor + metrics.verticalSpacing / 2, ruleW, 1, true);
        cursor += stackGap;
      }
      for (const auto& line : backLines) {
        if (cursor + lineH > innerBottom) break;
        drawMixedText(innerX, cursor, line, UI_12_FONT_ID, cardFont, true, EpdFontFamily::REGULAR);
        cursor += lineH;
      }
      cursor += metrics.verticalSpacing;
      for (const auto& line : exampleLines) {
        if (cursor + lineH > innerBottom) break;
        drawMixedText(innerX, cursor, line, UI_12_FONT_ID, cardFont, true, EpdFontFamily::ITALIC);
        cursor += lineH;
      }
    }
    (void)smallLineH;

    if (revealed) {
      // Stamp-style grade buttons: rounded, selected inverted.
      static constexpr int kRadius = 12;
      for (int i = 0; i < gradeButtons.count && i < 4; ++i) {
        const Rect& r = gradeButtons.buttons[i];
        const bool sel = gradeSel == i + 1;
        if (sel) {
          renderer.fillRoundedRect(r.x, r.y, r.width, r.height, kRadius, Color::Black);
        } else {
          renderer.fillRoundedRect(r.x, r.y, r.width, r.height, kRadius, Color::White);
          renderer.drawRoundedRect(r.x, r.y, r.width, r.height, 2, kRadius, true);
        }
        char interval[16];
        char ivBuf[16];
        const auto preview = previewIntervalsFor(i);
        formatInterval(preview, ivBuf, sizeof(ivBuf));
        std::snprintf(interval, sizeof(interval), "%s", ivBuf);
        const int gLineH = renderer.getLineHeight(UI_10_FONT_ID);
        const int ivLineH = renderer.getLineHeight(SMALL_FONT_ID);
        const int totalH = gLineH + ivLineH + 2;
        int ty = r.y + std::max(0, (r.height - totalH) / 2);
        const char* gname = gradeName(static_cast<uint8_t>(i + 1));
        const int gw = renderer.getTextWidth(UI_10_FONT_ID, gname, EpdFontFamily::BOLD);
        renderer.drawText(UI_10_FONT_ID, r.x + std::max(0, (r.width - gw) / 2), ty, gname, !sel, EpdFontFamily::BOLD);
        ty += gLineH + 2;
        const int iw = renderer.getTextWidth(SMALL_FONT_ID, interval);
        renderer.drawText(SMALL_FONT_ID, r.x + std::max(0, (r.width - iw) / 2), ty, interval, !sel);
      }
      const auto hints = mappedInput.mapLabels(tr(STR_BACK), confirmLabelBuf, tr(STR_PREV_PAGE), tr(STR_NEXT_PAGE));
      GUI.drawButtonHints(renderer, hints.btn1, hints.btn2, hints.btn3, hints.btn4);
    } else {
      if (revealButton.count > 0) drawRoundButton(revealButton.buttons[0], tr(STR_FLASHCARD_REVEAL), true);
      const auto hints = mappedInput.mapLabels(tr(STR_BACK), tr(STR_FLASHCARD_REVEAL), "", "");
      GUI.drawButtonHints(renderer, hints.btn1, hints.btn2, hints.btn3, hints.btn4);
    }
  } else if (screen == Screen::Complete) {
    const int lineH = renderer.getLineHeight(UI_10_FONT_ID);
    // Completion stamp, centered high on the card-less stack surface.
    const char* stampText = "完了";
    const int stampW = renderer.getTextWidth(cardFont, stampText) + 48;
    const int stampH = renderer.getLineHeight(cardFont) + 28;
    const int stampX = body.x + std::max(0, (body.width - stampW) / 2);
    const int stampY = body.y + metrics.verticalSpacing * 2;
    renderer.drawRoundedRect(stampX, stampY, stampW, stampH, 3, 10, true);
    const int sw = renderer.getTextWidth(cardFont, stampText);
    renderer.drawText(cardFont, stampX + (stampW - sw) / 2, stampY + (stampH - renderer.getLineHeight(cardFont)) / 2,
                      stampText);
    int y = stampY + stampH + metrics.verticalSpacing * 2;
    for (uint8_t grade = 1; grade <= 4; ++grade) {
      char line[64];
      std::snprintf(line, sizeof(line), "%s: %u", gradeName(grade), static_cast<unsigned>(graded[grade]));
      const int w = renderer.getTextWidth(UI_10_FONT_ID, line);
      renderer.drawText(UI_10_FONT_ID, body.x + std::max(0, (body.width - w) / 2), y, line);
      y += lineH + metrics.verticalSpacing;
    }
    if (bottomButtons.count > 0) drawRoundButton(bottomButtons.buttons[0], tr(STR_FLASHCARD_EXPORT), false);
    if (bottomButtons.count > 1) drawRoundButton(bottomButtons.buttons[1], tr(STR_BACK), true);
    const auto hints = mappedInput.mapLabels(tr(STR_BACK), tr(STR_BACK), "", "");
    GUI.drawButtonHints(renderer, hints.btn1, hints.btn2, hints.btn3, hints.btn4);
  } else {  // Message
    const int lineH = renderer.getLineHeight(UI_10_FONT_ID);
    int y = body.y + metrics.verticalSpacing;
    for (const auto& line : messageLines) {
      renderer.drawText(UI_10_FONT_ID, body.x, y, line.c_str());
      y += lineH;
    }
    const auto hints = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, hints.btn1, hints.btn2, hints.btn3, hints.btn4);
  }

  renderer.displayBuffer();
}
