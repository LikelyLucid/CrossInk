#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "activities/Activity.h"
#include "components/themes/BaseTheme.h"
#include "util/ButtonNavigator.h"
#include "util/DictionaryIndex.h"

// Standalone dictionary browser (fork feature, docs/flashcards.md):
// browse the configured StarDict dictionary by category (gojuon rows,
// kanji-initial, A-Z, other), page through headwords with definition
// snippets, open the full definition, or save a word straight to the
// flashcards Reading deck with the Right button. Reading flow is
// untouched; this is entered from Home and uses the same dictionary
// font activation contract as DictionaryDefinitionActivity.
class DictionaryBrowseActivity final : public Activity {
 public:
  DictionaryBrowseActivity(GfxRenderer& renderer, MappedInputManager& input);
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

#ifdef SIMULATOR
  int simulatorScreen() const { return static_cast<int>(screen); }
  size_t simulatorCategoryCount() const { return categories_.size(); }
  uint32_t simulatorWordTotal() const {
    return selectedCat_ < categories_.size() ? categories_[selectedCat_].total() : 0;
  }
  std::string simulatorSelectedWord() const {
    if (screen != Screen::Words || pageEntries_.empty()) return "";
    const size_t i = selectedWord_ - pageStart_;
    return i < pageEntries_.size() ? pageEntries_[i].entry.headword : "";
  }
#endif

 private:
  enum class Screen : int { Categories = 0, Words = 1, Message = 2 };

  struct PageEntry {
    DictionaryIndex::Entry entry;
    std::string snippet;
  };

  Screen screen = Screen::Categories;
  std::string folderPath_;
  std::vector<DictionaryIndex::Category> categories_;
  size_t selectedCat_ = 0;
  size_t topCat_ = 0;
  uint32_t selectedWord_ = 0;
  uint32_t pageStart_ = 0;
  uint32_t pageSize_ = 8;
  std::vector<PageEntry> pageEntries_;
  bool savedFlash_ = false;

  int fontId_ = 0;
  std::vector<std::string> messageLines_;

  int width = 0, height = 0;
  GfxRenderer::Orientation orientation = GfxRenderer::Orientation::Portrait;
  Rect header, body;
  int catRowH_ = 56;
  int wordRowH_ = 84;
  ButtonNavigator navigator;

  void layout();
  void loadPage();
  void openSelectedWord();
  void saveSelectedWord();
  void moveCategory(int direction);
  void moveWord(int direction);
  const char* categoryLabel(uint8_t id);
  void wrapLines(const std::string& text, int fontId, int maxWidth, std::vector<std::string>& lines);
};
