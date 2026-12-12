#include "DictionaryBrowseActivity.h"

#include <I18n.h>
#include <Logging.h>
#include <SdCardFontSystem.h>

#include <algorithm>
#include <utility>

#include "CrossPointSettings.h"
#include "Memory.h"
#include "activities/reader/DictionaryDefinitionActivity.h"
#include "components/TouchHeaderBackButton.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/Dictionary.h"
#include "util/FlashcardStore.h"
#include "util/HtmlToPlainText.h"
#include "util/MixedText.h"

namespace {
constexpr const char* kTag = "DICTBROWSE";

std::string firstLineOf(const std::string& text) {
  std::string out;
  for (const char c : text) {
    if (c == '\n') break;
    out += c;
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

std::string plainDefinition(const DictLocation& loc) {
  std::string definition;
  if (!Dictionary::readDefinitionAt(loc, definition)) return "";
  std::string plain = htmlToPlainText(definition, ' ');
  constexpr size_t kMaxBytes = 2000;
  if (plain.size() > kMaxBytes) {
    plain.resize(kMaxBytes);
    while (!plain.empty() && (static_cast<unsigned char>(plain.back()) & 0xC0) == 0x80) plain.pop_back();
  }
  return plain;
}

DictLocation locationFor(const std::string& folderPath, const DictionaryIndex::Entry& entry) {
  DictLocation loc;
  loc.folderPath = folderPath;
  loc.headword = entry.headword;
  loc.offset = entry.offset;
  loc.size = entry.size;
  loc.found = true;
  return loc;
}
}  // namespace

DictionaryBrowseActivity::DictionaryBrowseActivity(GfxRenderer& renderer, MappedInputManager& input)
    : Activity("DictionaryBrowser", renderer, input) {}

void DictionaryBrowseActivity::onEnter() {
  Activity::onEnter();
  const DictionaryFontActivation activation = sdFontSystem.activateDictionaryFont(
      renderer, SETTINGS.dictionarySdFontFamilyName, SETTINGS.dictionaryFontPointSize);
  fontId_ = activation.fontId != 0 ? activation.fontId : SETTINGS.getReaderFontId();
  if (fontId_ != 0 && renderer.isSdCardFont(fontId_)) {
    renderer.releaseSdCardFontForLowMemory(fontId_, /*preserveAdvanceTable=*/true);
  }

  folderPath_ = Dictionary::readDictPath();
  if (folderPath_.empty() || !Dictionary::existsAt(folderPath_) ||
      !DictionaryIndex::loadCategories(folderPath_, categories_)) {
    screen = Screen::Message;
    layout();
    wrapLines(tr(STR_DICT_NO_DICTIONARY), UI_10_FONT_ID, body.width, messageLines_);
    requestUpdate();
    return;
  }
  screen = Screen::Categories;
  selectedCat_ = 0;
  for (size_t i = 0; i < categories_.size(); ++i) {
    if (categories_[i].total() > 0) {
      selectedCat_ = i;
      break;
    }
  }
  topCat_ = 0;
  layout();
  requestUpdate();
}

void DictionaryBrowseActivity::onExit() {
  categories_.clear();
  std::vector<DictionaryIndex::Category>().swap(categories_);
  pageEntries_.clear();
  std::vector<PageEntry>().swap(pageEntries_);
  sdFontSystem.restoreReaderFont(renderer);
  Activity::onExit();
}

void DictionaryBrowseActivity::layout() {
  width = renderer.getScreenWidth();
  height = renderer.getScreenHeight();
  orientation = renderer.getOrientation();
  auto& theme = UITheme::getInstance();
  const auto& metrics = theme.getMetrics();
  const Rect safe = theme.getScreenSafeArea(renderer, !mappedInput.hasTouch(), false);
  header = TouchHeaderBackButton::headerRect(renderer, mappedInput);
  body = Rect{safe.x + metrics.contentSidePadding, header.y + header.height + metrics.verticalSpacing,
              std::max(1, safe.width - 2 * metrics.contentSidePadding),
              std::max(1, safe.y + safe.height - (header.y + header.height + metrics.verticalSpacing) -
                              metrics.verticalSpacing)};

  const int headLineH = renderer.getLineHeight(fontId_ != 0 ? fontId_ : UI_10_FONT_ID);
  catRowH_ = std::max(56, headLineH + 16);
  wordRowH_ = std::max(64, headLineH + 16);
  pageSize_ = static_cast<uint32_t>(std::max(1, body.height / wordRowH_));

  const int visibleCats = std::max(1, body.height / catRowH_);
  if (selectedCat_ < topCat_) topCat_ = selectedCat_;
  if (selectedCat_ >= topCat_ + static_cast<size_t>(visibleCats)) {
    topCat_ = selectedCat_ - visibleCats + 1;
  }
}

void DictionaryBrowseActivity::wrapLines(const std::string& text, const int fontId, const int maxWidth,
                                         std::vector<std::string>& lines) {
  lines.clear();
  std::string cur;
  size_t lastSpace = std::string::npos;
  size_t i = 0;
  while (i < text.size()) {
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
      if (!cur.empty()) lines.push_back(cur);
      cur.clear();
      lastSpace = std::string::npos;
      continue;
    }
    const std::string candidate = cur + ch;
    if (!cur.empty() && renderer.getTextWidth(fontId, candidate.c_str()) > maxWidth) {
      if (lastSpace != std::string::npos && lastSpace > 0) {
        lines.push_back(cur.substr(0, lastSpace));
        cur = cur.substr(lastSpace + 1) + ch;
        lastSpace = ch == " " ? cur.size() - 1 : std::string::npos;
      } else {
        lines.push_back(cur);
        cur = ch;
        lastSpace = ch == " " ? 0 : std::string::npos;
      }
    } else {
      if (ch == " ") lastSpace = candidate.size() - 1;
      cur = candidate;
    }
  }
  if (!cur.empty()) lines.push_back(cur);
}

const char* DictionaryBrowseActivity::categoryLabel(const uint8_t id) {
  switch (id) {
    case DictionaryIndex::kCatARow:
      return tr(STR_DICT_CAT_A_ROW);
    case DictionaryIndex::kCatKRow:
      return tr(STR_DICT_CAT_K_ROW);
    case DictionaryIndex::kCatSRow:
      return tr(STR_DICT_CAT_S_ROW);
    case DictionaryIndex::kCatTRow:
      return tr(STR_DICT_CAT_T_ROW);
    case DictionaryIndex::kCatNRow:
      return tr(STR_DICT_CAT_N_ROW);
    case DictionaryIndex::kCatHRow:
      return tr(STR_DICT_CAT_H_ROW);
    case DictionaryIndex::kCatMRow:
      return tr(STR_DICT_CAT_M_ROW);
    case DictionaryIndex::kCatYRow:
      return tr(STR_DICT_CAT_Y_ROW);
    case DictionaryIndex::kCatRRow:
      return tr(STR_DICT_CAT_R_ROW);
    case DictionaryIndex::kCatWRow:
      return tr(STR_DICT_CAT_W_ROW);
    case DictionaryIndex::kCatKanji:
      return tr(STR_DICT_CAT_KANJI);
    case DictionaryIndex::kCatLatin:
      return tr(STR_DICT_CAT_LATIN);
    default:
      return tr(STR_DICT_CAT_OTHER);
  }
}

void DictionaryBrowseActivity::loadPage() {
  pageEntries_.clear();
  if (selectedCat_ >= categories_.size()) return;
  const DictionaryIndex::Category& cat = categories_[selectedCat_];
  if (cat.total() == 0) return;
  if (selectedWord_ >= cat.total()) selectedWord_ = cat.total() - 1;
  pageStart_ = pageSize_ > 0 ? (selectedWord_ / pageSize_) * pageSize_ : 0;
  std::vector<DictionaryIndex::Entry> raw;
  if (!DictionaryIndex::readCategoryPage(folderPath_, cat, pageStart_, pageSize_, raw)) return;
  pageEntries_.reserve(raw.size());
  for (const auto& entry : raw) {
    PageEntry page;
    page.entry = entry;
    page.snippet = firstLineOf(plainDefinition(locationFor(folderPath_, entry)));
    pageEntries_.push_back(std::move(page));
  }
}

void DictionaryBrowseActivity::moveCategory(const int direction) {
  if (categories_.empty()) return;
  const int total = static_cast<int>(categories_.size());
  int idx = static_cast<int>(selectedCat_);
  for (int steps = 0; steps < total; ++steps) {
    idx = (idx + direction + total) % total;
    if (categories_[idx].total() > 0) break;
  }
  selectedCat_ = static_cast<size_t>(idx);
  layout();
  requestUpdate();
}

void DictionaryBrowseActivity::moveWord(const int direction) {
  if (selectedCat_ >= categories_.size()) return;
  const uint32_t total = categories_[selectedCat_].total();
  if (total == 0) return;
  const int next = static_cast<int>(selectedWord_) + direction;
  selectedWord_ = static_cast<uint32_t>(std::max(0, std::min(next, static_cast<int>(total) - 1)));
  savedFlash_ = false;
  if (selectedWord_ < pageStart_ || selectedWord_ >= pageStart_ + pageEntries_.size()) loadPage();
  requestUpdate();
}

void DictionaryBrowseActivity::openSelectedWord() {
  if (selectedCat_ >= categories_.size()) return;
  const size_t i = selectedWord_ - pageStart_;
  if (i >= pageEntries_.size()) return;
  const DictLocation loc = locationFor(folderPath_, pageEntries_[i].entry);
  auto activity = makeUniqueNoThrow<DictionaryDefinitionActivity>(
      renderer, mappedInput, loc.headword, loc, false, "", false, loc.headword, LookupHistory::Status::Direct, nullptr,
      nullptr, SETTINGS.dictionarySdFontFamilyName, SETTINGS.dictionaryFontPointSize);
  if (!activity) {
    LOG_ERR(kTag, "OOM: DictionaryDefinitionActivity");
    return;
  }
  activityManager.pushActivity(std::move(activity));
}

void DictionaryBrowseActivity::saveSelectedWord() {
  if (selectedCat_ >= categories_.size()) return;
  const size_t i = selectedWord_ - pageStart_;
  if (i >= pageEntries_.size()) return;
  const DictLocation loc = locationFor(folderPath_, pageEntries_[i].entry);
  const std::string plain = plainDefinition(loc);
  if (plain.empty()) {
    LOG_ERR(kTag, "Cannot read definition for %s", loc.headword.c_str());
    return;
  }
  savedFlash_ = FlashcardStore::appendMinedWord(loc.headword, plain, FlashcardStore::nowEpoch());
  requestUpdate();
}

void DictionaryBrowseActivity::loop() {
  if (width != renderer.getScreenWidth() || height != renderer.getScreenHeight() ||
      orientation != renderer.getOrientation()) {
    RenderLock lock;
    layout();
    if (screen == Screen::Words) loadPage();
    requestUpdate();
  }

  const bool backReleased = mappedInput.wasReleased(MappedInputManager::Button::Back);
  const bool headerTapped = TouchHeaderBackButton::wasTapped(mappedInput, header);

  switch (screen) {
    case Screen::Message: {
      int x = 0, y = 0;
      if (backReleased || headerTapped || mappedInput.wasScreenTapped(x, y)) finish();
      return;
    }
    case Screen::Categories: {
      if (backReleased || headerTapped) {
        finish();
        return;
      }
      navigator.onPreviousRelease([this] { moveCategory(-1); });
      navigator.onNextRelease([this] { moveCategory(1); });
      const auto enterWords = [this]() {
        if (selectedCat_ >= categories_.size() || categories_[selectedCat_].total() == 0) return;
        screen = Screen::Words;
        selectedWord_ = 0;
        savedFlash_ = false;
        loadPage();
        layout();
        requestUpdate();
      };
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        enterWords();
        return;
      }
      int x = 0, y = 0;
      if (mappedInput.wasScreenTapped(x, y) && y >= body.y && catRowH_ > 0) {
        const size_t row = topCat_ + static_cast<size_t>((y - body.y) / catRowH_);
        if (row < categories_.size()) {
          if (row == selectedCat_) {
            enterWords();
          } else {
            selectedCat_ = row;
            layout();
            requestUpdate();
          }
        }
      }
      return;
    }
    case Screen::Words: {
      if (backReleased || headerTapped) {
        screen = Screen::Categories;
        layout();
        requestUpdate();
        return;
      }
      navigator.onPreviousRelease([this] { moveWord(-1); });
      navigator.onNextRelease([this] { moveWord(1); });
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        openSelectedWord();
        return;
      }
      if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
        saveSelectedWord();
        return;
      }
      int x = 0, y = 0;
      if (mappedInput.wasScreenTapped(x, y) && y >= body.y && wordRowH_ > 0) {
        const uint32_t tapped = pageStart_ + static_cast<uint32_t>((y - body.y) / wordRowH_);
        const uint32_t total = categories_[selectedCat_].total();
        if (tapped < total) {
          if (tapped == selectedWord_) {
            openSelectedWord();
          } else {
            selectedWord_ = tapped;
            savedFlash_ = false;
            requestUpdate();
          }
        }
      }
      return;
    }
  }
}

void DictionaryBrowseActivity::render(RenderLock&&) {
  const auto& theme = UITheme::getInstance();
  const auto& metrics = theme.getMetrics();
  const int headFont = fontId_ != 0 ? fontId_ : UI_10_FONT_ID;
  renderer.clearScreen();

  if (screen == Screen::Message) {
    TouchHeaderBackButton::draw(renderer, header, tr(STR_DICTIONARY), false);
    const int lineH = renderer.getLineHeight(UI_10_FONT_ID);
    int y = body.y + metrics.verticalSpacing;
    for (const auto& line : messageLines_) {
      renderer.drawText(UI_10_FONT_ID, body.x, y, line.c_str());
      y += lineH;
    }
    const auto hints = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, hints.btn1, hints.btn2, hints.btn3, hints.btn4);
    renderer.displayBuffer();
    return;
  }

  if (screen == Screen::Categories) {
    TouchHeaderBackButton::draw(renderer, header, tr(STR_DICTIONARY), false);
    const int visible = std::max(1, body.height / catRowH_);
    for (int i = 0; i < visible; ++i) {
      const size_t idx = topCat_ + static_cast<size_t>(i);
      if (idx >= categories_.size()) break;
      const int y = body.y + i * catRowH_;
      const bool selected = idx == selectedCat_;
      if (selected) renderer.fillRect(body.x, y, body.width, catRowH_, true);
      const char* label = categoryLabel(categories_[idx].id);
      mixedtext::drawText(renderer, body.x + 10, y + (catRowH_ - renderer.getLineHeight(headFont)) / 2, label,
                          UI_10_FONT_ID, headFont, !selected, EpdFontFamily::BOLD);
      char countBuf[32];
      const uint32_t total = categories_[idx].total();
      if (total == 1) {
        std::snprintf(countBuf, sizeof(countBuf), tr(STR_DICT_WORD_COUNT_ONE_FORMAT), static_cast<unsigned>(total));
      } else {
        std::snprintf(countBuf, sizeof(countBuf), tr(STR_DICT_WORD_COUNT_FORMAT), static_cast<unsigned>(total));
      }
      const int cw = renderer.getTextWidth(SMALL_FONT_ID, countBuf);
      renderer.drawText(SMALL_FONT_ID, body.x + body.width - cw - 10,
                        y + (catRowH_ - renderer.getLineHeight(SMALL_FONT_ID)) / 2, countBuf, !selected);
    }
    const auto hints = mappedInput.mapLabels(tr(STR_BACK), tr(STR_OPEN), tr(STR_PREV_PAGE), tr(STR_NEXT_PAGE));
    GUI.drawButtonHints(renderer, hints.btn1, hints.btn2, hints.btn3, hints.btn4);
    renderer.displayBuffer();
    return;
  }

  // Words
  {
    const char* label = selectedCat_ < categories_.size() ? categoryLabel(categories_[selectedCat_].id) : "";
    TouchHeaderBackButton::draw(renderer, header, label, false);
    const int headW = std::max(60, body.width * 2 / 5);
    for (size_t i = 0; i < pageEntries_.size(); ++i) {
      const int y = body.y + static_cast<int>(i) * wordRowH_;
      if (y + wordRowH_ > body.y + body.height) break;
      const bool selected = (pageStart_ + i) == selectedWord_;
      if (selected) renderer.fillRect(body.x, y, body.width, wordRowH_, true);
      const PageEntry& entry = pageEntries_[i];
      const std::string head = mixedtext::truncate(renderer, entry.entry.headword, headW - 20, UI_12_FONT_ID, headFont);
      mixedtext::drawText(renderer, body.x + 10, y + 6, head, UI_12_FONT_ID, headFont, !selected,
                          EpdFontFamily::REGULAR);
      const std::string snip =
          mixedtext::truncate(renderer, entry.snippet, std::max(40, body.width - headW - 24), UI_10_FONT_ID, headFont);
      mixedtext::drawText(renderer, body.x + headW + 6, y + 10, snip, UI_10_FONT_ID, headFont, !selected,
                          EpdFontFamily::REGULAR);
    }
    if (savedFlash_) {
      const char* saved = tr(STR_FLASHCARD_SAVED);
      const int w = renderer.getTextWidth(SMALL_FONT_ID, saved);
      renderer.drawText(SMALL_FONT_ID, body.x + body.width - w,
                        body.y + body.height - renderer.getLineHeight(SMALL_FONT_ID), saved);
    }
    const auto hints =
        mappedInput.mapLabels(tr(STR_BACK), tr(STR_OPEN), tr(STR_PREV_PAGE), tr(STR_FLASHCARD_SAVE_WORD));
    GUI.drawButtonHints(renderer, hints.btn1, hints.btn2, hints.btn3, hints.btn4);
  }
  renderer.displayBuffer();
}
