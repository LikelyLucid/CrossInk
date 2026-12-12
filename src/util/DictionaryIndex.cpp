#include "DictionaryIndex.h"

#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <Utf8.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "Dictionary.h"

using namespace DictionaryIndex;

namespace {
constexpr const char* kTag = "DIDX";

// Buffered .idx reader. Entries are word\0 followed by a big-endian
// offset+size suffix (8 bytes for 32-bit indexes, 12 for 64-bit).
struct IdxReader {
  HalFile file;
  std::unique_ptr<char[]> buf;
  size_t bufPos = 0;
  size_t bufLen = 0;
  uint64_t bufStart = 0;
  uint64_t consumed = 0;  // bytes delivered to callers from entry scans

  bool open(const std::string& path) {
    if (!Storage.openFileForRead(kTag, path, file)) return false;
    buf = makeUniqueNoThrow<char[]>(1024);
    if (!buf) {
      file.close();
      return false;
    }
    return true;
  }
  bool seekTo(const uint64_t offset) {
    if (!file.seek(static_cast<size_t>(offset))) return false;
    bufPos = bufLen = 0;
    bufStart = offset;
    consumed = offset;
    return true;
  }
  int nextByte() {
    if (bufPos >= bufLen) {
      bufStart += bufLen;
      bufPos = 0;
      const int n = file.read(buf.get(), 1024);
      if (n <= 0) return -1;
      bufLen = static_cast<size_t>(n);
    }
    ++consumed;
    return static_cast<unsigned char>(buf[bufPos++]);
  }
  // Reads one entry; on success entryStart is its byte offset in .idx.
  bool nextEntry(std::string& word, uint32_t& offset, uint32_t& size, const bool bits64, uint64_t& entryStart) {
    entryStart = consumed;
    word.clear();
    int c = nextByte();
    while (c > 0) {
      if (word.size() >= 512) return false;
      word.push_back(static_cast<char>(c));
      c = nextByte();
    }
    if (c < 0 || word.empty()) return false;
    uint8_t suffix[12] = {};
    const size_t suffixLen = bits64 ? 12 : 8;
    for (size_t i = 0; i < suffixLen; ++i) {
      const int b = nextByte();
      if (b < 0) return false;
      suffix[i] = static_cast<uint8_t>(b);
    }
    if (bits64) {
      const uint64_t off64 = (static_cast<uint64_t>(suffix[0]) << 56) | (static_cast<uint64_t>(suffix[1]) << 48) |
                             (static_cast<uint64_t>(suffix[2]) << 40) | (static_cast<uint64_t>(suffix[3]) << 32) |
                             (static_cast<uint64_t>(suffix[4]) << 24) | (static_cast<uint64_t>(suffix[5]) << 16) |
                             (static_cast<uint64_t>(suffix[6]) << 8) | suffix[7];
      if (off64 > 0xFFFFFFFFull) return false;
      offset = static_cast<uint32_t>(off64);
      size = (static_cast<uint32_t>(suffix[8]) << 24) | (static_cast<uint32_t>(suffix[9]) << 16) |
             (static_cast<uint32_t>(suffix[10]) << 8) | suffix[11];
    } else {
      offset = (static_cast<uint32_t>(suffix[0]) << 24) | (static_cast<uint32_t>(suffix[1]) << 16) |
               (static_cast<uint32_t>(suffix[2]) << 8) | suffix[3];
      size = (static_cast<uint32_t>(suffix[4]) << 24) | (static_cast<uint32_t>(suffix[5]) << 16) |
             (static_cast<uint32_t>(suffix[6]) << 8) | suffix[7];
    }
    return true;
  }
  void close() {
    if (file) file.close();
  }
  uint64_t fileSize() { return file.fileSize64(); }
};

uint64_t fnv64(const std::string& text) {
  uint64_t hash = 14695981039346656037ULL;
  for (const unsigned char c : text) {
    hash ^= c;
    hash *= 1099511628211ULL;
  }
  return hash;
}

uint32_t kanaRow(uint32_t cp) {
  // Katakana folds onto its hiragana row (same gojuon order).
  if (cp >= 0x30A1 && cp <= 0x30FF) cp -= 0x60;
  if (cp < 0x3041 || cp > 0x3096) return kCategoryCount;  // not kana
  if (cp >= 0x3041 && cp <= 0x304A) return kCatARow;
  if (cp >= 0x304B && cp <= 0x3054) return kCatKRow;
  if (cp == 0x3095 || cp == 0x3096) return kCatKRow;
  if (cp >= 0x3055 && cp <= 0x305E) return kCatSRow;
  if (cp >= 0x305F && cp <= 0x3069) return kCatTRow;
  if (cp >= 0x306A && cp <= 0x306E) return kCatNRow;
  if (cp >= 0x306F && cp <= 0x307D) return kCatHRow;
  if (cp >= 0x307E && cp <= 0x3082) return kCatMRow;
  if (cp == 0x3083 || cp == 0x3085 || cp == 0x3086 || cp == 0x3087 || cp == 0x3088) return kCatYRow;
  if (cp >= 0x3089 && cp <= 0x308D) return kCatRRow;
  return kCatWRow;  // わ行: わゐゑをん (and any kana not matched above)
}

std::string cachePathFor(const std::string& folderPath, const uint64_t idxSize) {
  char name[80];
  std::snprintf(name, sizeof(name), "%016llx-%llu.bin", static_cast<unsigned long long>(fnv64(folderPath)),
                static_cast<unsigned long long>(idxSize));
  return std::string("/.crosspoint/flashcards/dictcache/") + name;
}

bool readCache(const std::string& path, std::vector<DictionaryIndex::Category>& out) {
  HalFile file;
  if (!Storage.openFileForRead(kTag, path, file)) return false;
  std::string line;
  line.reserve(64);
  bool ok = true;
  // Byte-wise line scan (cache files are tiny: one line per range).
  std::vector<DictionaryIndex::Category> cats(kCategoryCount);
  for (uint8_t i = 0; i < kCategoryCount; ++i) cats[i].id = i;
  int ch = file.read();
  std::string cur;
  const auto flushLine = [&]() {
    if (cur.empty()) return;
    unsigned cat = 0, start = 0, count = 0;
    if (std::sscanf(cur.c_str(), "%u\t%u\t%u", &cat, &start, &count) == 3 && cat < kCategoryCount) {
      cats[cat].ranges.push_back(DictionaryIndex::Range{start, count});
    } else {
      ok = false;
    }
    cur.clear();
  };
  while (ch >= 0) {
    if (ch == '\n') {
      flushLine();
    } else if (ch != '\r') {
      cur.push_back(static_cast<char>(ch));
      if (cur.size() > 128) ok = false;
    }
    ch = file.read();
  }
  flushLine();
  file.close();
  if (ok) out = std::move(cats);
  return ok;
}

bool writeCache(const std::string& path, const std::vector<DictionaryIndex::Category>& cats) {
  const size_t slash = path.find_last_of('/');
  if (slash != std::string::npos) {
    Storage.ensureDirectoryExists(path.substr(0, slash).c_str());
  }
  HalFile file;
  if (!Storage.openFileForWrite(kTag, path, file)) return false;
  bool ok = true;
  for (const auto& cat : cats) {
    for (const auto& range : cat.ranges) {
      char line[48];
      const int len = std::snprintf(line, sizeof(line), "%u\t%u\t%u\n", cat.id, range.startOffset, range.count);
      ok = ok && len > 0 && file.write(line, static_cast<size_t>(len)) == static_cast<size_t>(len);
    }
  }
  const bool synced = ok && file.sync();
  const bool closed = file.close();
  return synced && closed;
}

}  // namespace

uint8_t DictionaryIndex::categoryForCodepoint(const uint32_t cp) {
  const uint32_t row = kanaRow(cp);
  if (row != kCategoryCount) return static_cast<uint8_t>(row);
  if ((cp >= 0x3400 && cp <= 0x9FFF) || (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0x20000 && cp <= 0x2FA1F)) {
    return kCatKanji;
  }
  if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') || (cp >= 0xFF21 && cp <= 0xFF3A) ||
      (cp >= 0xFF41 && cp <= 0xFF5A)) {
    return kCatLatin;
  }
  return kCatOther;
}

bool DictionaryIndex::loadCategories(const std::string& folderPath, std::vector<Category>& out) {
  out.clear();
  const DictInfo info = Dictionary::readInfo(folderPath.c_str());
  if (!info.valid) return false;
  const bool bits64 = info.idxoffsetbits == 64;
  const std::string idxPath = folderPath + ".idx";

  IdxReader probe;
  if (!probe.open(idxPath)) return false;
  const uint64_t idxSize = probe.fileSize();
  probe.close();
  if (idxSize == 0) return false;

  const std::string cache = cachePathFor(folderPath, idxSize);
  if (readCache(cache, out)) return true;

  std::vector<Category> cats(kCategoryCount);
  for (uint8_t i = 0; i < kCategoryCount; ++i) cats[i].id = i;
  IdxReader reader;
  if (!reader.open(idxPath)) return false;
  std::string word;
  uint32_t offset = 0, size = 0;
  uint64_t entryStart = 0;
  int currentCat = -1;
  while (reader.nextEntry(word, offset, size, bits64, entryStart)) {
    const unsigned char* p = reinterpret_cast<const unsigned char*>(word.c_str());
    const uint32_t cp = utf8NextCodepoint(&p);
    const uint8_t cat = categoryForCodepoint(cp);
    if (static_cast<int>(cat) != currentCat) {
      cats[cat].ranges.push_back(Range{static_cast<uint32_t>(entryStart), 1});
      currentCat = cat;
    } else {
      cats[cat].ranges.back().count++;
    }
  }
  reader.close();
  out = cats;
  writeCache(cache, out);
  return true;
}

bool DictionaryIndex::readCategoryPage(const std::string& folderPath, const Category& category,
                                       const uint32_t startIndex, const uint32_t maxCount, std::vector<Entry>& out) {
  out.clear();
  if (maxCount == 0) return true;
  const DictInfo info = Dictionary::readInfo(folderPath.c_str());
  const bool bits64 = info.idxoffsetbits == 64;
  uint32_t skip = startIndex;
  for (const Range& range : category.ranges) {
    if (skip >= range.count) {
      skip -= range.count;
      continue;
    }
    IdxReader reader;
    if (!reader.open(folderPath + ".idx")) return false;
    if (!reader.seekTo(range.startOffset)) {
      reader.close();
      return false;
    }
    const uint32_t want = std::min(maxCount, range.count - skip);
    std::string word;
    uint32_t offset = 0, size = 0;
    uint64_t entryStart = 0;
    uint32_t produced = 0;
    for (uint32_t i = 0; i < skip + want; ++i) {
      if (!reader.nextEntry(word, offset, size, bits64, entryStart)) break;
      if (i >= skip) {
        out.push_back(Entry{word, offset, size});
        ++produced;
      }
    }
    reader.close();
    if (produced >= maxCount) return true;
    skip = 0;
  }
  return !out.empty();
}
