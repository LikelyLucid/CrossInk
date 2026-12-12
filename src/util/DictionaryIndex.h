#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Category browsing over a StarDict dictionary's .idx (see
// DictionaryBrowseActivity). Categories are the gojuon rows for
// kana-initial headwords, one bucket for kanji-initial headwords, one
// for Latin-initial, and a catch-all. Headwords are stored sorted, so
// each category is one or a few contiguous byte ranges in .idx; a scan
// records those ranges and caches them on SD keyed by dictionary path +
// index size, so reopening the browser does not rescan a multi-MB index.

namespace DictionaryIndex {

constexpr uint8_t kCatARow = 0;
constexpr uint8_t kCatKRow = 1;
constexpr uint8_t kCatSRow = 2;
constexpr uint8_t kCatTRow = 3;
constexpr uint8_t kCatNRow = 4;
constexpr uint8_t kCatHRow = 5;
constexpr uint8_t kCatMRow = 6;
constexpr uint8_t kCatYRow = 7;
constexpr uint8_t kCatRRow = 8;
constexpr uint8_t kCatWRow = 9;
constexpr uint8_t kCatKanji = 10;
constexpr uint8_t kCatLatin = 11;
constexpr uint8_t kCatOther = 12;
constexpr uint8_t kCategoryCount = 13;

struct Range {
  uint32_t startOffset = 0;  // byte offset of first entry in .idx
  uint32_t count = 0;
};

struct Category {
  uint8_t id = 0;
  std::vector<Range> ranges;
  uint32_t total() const {
    uint32_t n = 0;
    for (const Range& r : ranges) n += r.count;
    return n;
  }
};

struct Entry {
  std::string headword;
  uint32_t offset = 0;
  uint32_t size = 0;
};

// Categories with ranges for every bucket (zero-count buckets included
// with no ranges). Uses the on-SD cache when the index size matches.
bool loadCategories(const std::string& folderPath, std::vector<Category>& out);

// Reads up to maxCount entries starting at absolute index startIndex
// within the category (0-based across its ranges).
bool readCategoryPage(const std::string& folderPath, const Category& category, uint32_t startIndex, uint32_t maxCount,
                      std::vector<Entry>& out);

uint8_t categoryForCodepoint(uint32_t cp);

}  // namespace DictionaryIndex
