#include "FlashcardStore.h"

#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <OwnedFileSwap.h>
#include <TrustedTime.h>

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "CrossPointSettings.h"

namespace {
constexpr const char* kTag = "FCARD";
constexpr const char* kCardsFile = "cards.tsv";
constexpr const char* kStateFile = "state.tsv";
constexpr const char* kDeckFile = "deck.tsv";
constexpr const char* kReviewsFile = "reviews.tsv";
constexpr const char* kExportFile = "export.tsv";
constexpr const char* kStateHeaderPrefix = "#crossink-flashcards";
constexpr const char* kReadingDeckDir = "Reading";

// Buffered line reader over HalFile. Firmware paths open one file at a time
// per scan; the 1 KiB buffer is one allocation reused for every line.
struct LineReader {
  HalFile file;
  std::unique_ptr<char[]> buf;
  size_t bufPos = 0;
  size_t bufLen = 0;
  uint64_t bufStart = 0;  // file offset of buf[0]

  bool open(const std::string& path) {
    if (!Storage.openFileForRead(kTag, path, file)) return false;
    buf = makeUniqueNoThrow<char[]>(1024);
    if (!buf) {
      file.close();
      LOG_ERR(kTag, "Cannot allocate line buffer for: %s", path.c_str());
      return false;
    }
    return true;
  }
  bool openAt(const std::string& path, uint32_t offset) {
    if (!open(path)) return false;
    if (offset > 0 && !file.seek(offset)) {
      close();
      return false;
    }
    bufStart = offset;
    return true;
  }
  // Returns false at EOF. lineStart (when given) is the byte offset of the
  // first byte of the returned line. A trailing CR is stripped (CRLF decks
  // copied from Windows stay readable); raw CRs inside fields are escaped
  // by the converter format, so this cannot corrupt card text.
  bool next(std::string& out, uint64_t* lineStart = nullptr) {
    out.clear();
    bool any = false;
    uint64_t start = 0;
    while (true) {
      if (bufPos >= bufLen) {
        bufStart += bufLen;
        bufPos = 0;
        const int n = file.read(buf.get(), 1024);
        if (n <= 0) {
          if (any && lineStart) *lineStart = start;
          return any;
        }
        bufLen = static_cast<size_t>(n);
      }
      const char c = buf[bufPos++];
      if (!any) {
        any = true;
        start = bufStart + bufPos - 1;
      }
      if (c == '\n') break;
      if (c == '\r') continue;
      out.push_back(c);
    }
    if (lineStart) *lineStart = start;
    return true;
  }
  void close() {
    if (file) file.close();
  }
};

std::vector<std::string> splitTabs(const std::string& line) {
  std::vector<std::string> fields;
  fields.reserve(8);
  size_t begin = 0;
  while (true) {
    const size_t tab = line.find('\t', begin);
    if (tab == std::string::npos) {
      fields.push_back(line.substr(begin));
      break;
    }
    fields.push_back(line.substr(begin, tab - begin));
    begin = tab + 1;
  }
  return fields;
}

bool parseU32(const std::string& text, uint32_t& out) {
  if (text.empty()) {
    out = 0;
    return true;
  }
  char* end = nullptr;
  const unsigned long value = std::strtoul(text.c_str(), &end, 10);
  if (end == text.c_str() || *end != '\0') return false;
  out = static_cast<uint32_t>(value);
  return true;
}

bool parseStateFields(const std::vector<std::string>& f, FlashcardScheduler::CardState& state) {
  if (f.size() < 7) return false;
  uint32_t ease = 0, reps = 0, lapses = 0, st = 0;
  if (!parseU32(f[1], state.dueEpochSec) || !parseU32(f[2], state.intervalMinutes) || !parseU32(f[3], ease) ||
      !parseU32(f[4], reps) || !parseU32(f[5], lapses) || !parseU32(f[6], st)) {
    return false;
  }
  state.easeX1000 = static_cast<int32_t>(ease);
  state.reps = static_cast<uint16_t>(std::min<uint32_t>(reps, 0xFFFF));
  state.lapses = static_cast<uint16_t>(std::min<uint32_t>(lapses, 0xFFFF));
  state.state = static_cast<uint8_t>(std::min<uint32_t>(st, 3));
  return true;
}

std::string stateLine(const std::string& cardId, const FlashcardScheduler::CardState& state) {
  std::string line = cardId;
  line += '\t';
  line += std::to_string(state.dueEpochSec);
  line += '\t';
  line += std::to_string(state.intervalMinutes);
  line += '\t';
  line += std::to_string(state.easeX1000);
  line += '\t';
  line += std::to_string(state.reps);
  line += '\t';
  line += std::to_string(state.lapses);
  line += '\t';
  line += std::to_string(static_cast<unsigned>(state.state));
  return line;
}

struct Baseline {
  bool hasHeader = false;
  uint32_t incorporatedReviews = 0;
};

struct ReviewOverlay {
  std::unordered_map<std::string, FlashcardScheduler::CardState> states;    // last after-state per card
  std::unordered_map<std::string, std::pair<uint8_t, uint32_t>> lastGrade;  // grade, epoch
  uint32_t totalReviewLines = 0;
  bool discardReviews = false;  // fresh converter import: reviews.tsv is stale
};

bool readBaseline(const std::string& deckPath, Baseline& baseline) {
  LineReader reader;
  if (!reader.open(deckPath + "/" + kStateFile)) return false;
  std::string line;
  const bool read = reader.next(line);
  reader.close();
  if (read && line.rfind(kStateHeaderPrefix, 0) == 0) {
    baseline.hasHeader = true;
    const auto fields = splitTabs(line);
    if (fields.size() >= 3) parseU32(fields[2], baseline.incorporatedReviews);
  }
  return true;
}

// Replays reviews.tsv onto baseline states. The after-state stored in each
// review line is authoritative (it was computed from the previous line's
// after-state at grade time), so replay is "last line per card wins".
bool replayReviews(const std::string& deckPath, const Baseline& baseline, ReviewOverlay& overlay) {
  overlay = ReviewOverlay{};
  if (!baseline.hasHeader) {
    overlay.discardReviews = Storage.exists((deckPath + "/" + kReviewsFile).c_str());
    return true;
  }
  LineReader reader;
  if (!reader.open(deckPath + "/" + kReviewsFile)) return true;  // no reviews yet
  std::string line;
  uint32_t lineNo = 0;
  while (reader.next(line)) {
    ++lineNo;
    if (lineNo <= baseline.incorporatedReviews) continue;
    const auto f = splitTabs(line);
    // cardId, grade, epoch, ivlBefore, ivlAfter, easeAfter, repsAfter, lapsesAfter, stateAfter, dueAfter
    if (f.size() < 10 || f[0].empty()) continue;
    uint32_t grade = 0, epoch = 0, ivlAfter = 0, ease = 0, reps = 0, lapses = 0, st = 0, due = 0;
    if (!parseU32(f[1], grade) || !parseU32(f[2], epoch) || !parseU32(f[4], ivlAfter) || !parseU32(f[5], ease) ||
        !parseU32(f[6], reps) || !parseU32(f[7], lapses) || !parseU32(f[8], st) || !parseU32(f[9], due)) {
      continue;
    }
    FlashcardScheduler::CardState state;
    state.dueEpochSec = due;
    state.intervalMinutes = ivlAfter;
    state.easeX1000 = static_cast<int32_t>(ease);
    state.reps = static_cast<uint16_t>(std::min<uint32_t>(reps, 0xFFFF));
    state.lapses = static_cast<uint16_t>(std::min<uint32_t>(lapses, 0xFFFF));
    state.state = static_cast<uint8_t>(std::min<uint32_t>(st, 3));
    overlay.states[f[0]] = state;
    overlay.lastGrade[f[0]] = {static_cast<uint8_t>(std::min<uint32_t>(grade, 4)), epoch};
  }
  reader.close();
  overlay.totalReviewLines = lineNo;
  return true;
}

// Rewrites state.tsv with the overlay applied and the header count moved to
// `incorporatedTotal`, then truncates reviews.tsv. Safe to interrupt: the
// header (published first) makes the next replay skip the folded lines.
bool compactState(const std::string& deckPath, const ReviewOverlay& overlay, uint32_t incorporatedTotal) {
  const std::string statePath = deckPath + "/" + kStateFile;
  if (!OwnedFileSwap::recover(statePath)) return false;
  const std::string tmpPath = statePath + ".tmp";
  HalFile out;
  if (!Storage.openFileForWrite(kTag, tmpPath, out)) return false;
  bool ok = true;
  std::string header = kStateHeaderPrefix;
  header += "\t1\t";
  header += std::to_string(incorporatedTotal);
  header += '\n';
  ok = out.write(header.c_str(), header.size()) == header.size();

  std::unordered_set<std::string> seen;
  seen.reserve(overlay.states.size() * 2 + 16);
  LineReader reader;
  if (ok && reader.open(statePath)) {
    std::string line;
    while (ok && reader.next(line)) {
      if (line.empty() || line[0] == '#') continue;
      const auto f = splitTabs(line);
      if (f.size() < 7) continue;
      seen.insert(f[0]);
      const auto it = overlay.states.find(f[0]);
      const std::string& toWrite = it == overlay.states.end() ? line : stateLine(f[0], it->second);
      ok = out.write(toWrite.c_str(), toWrite.size()) == toWrite.size() && out.write("\n", 1) == 1;
    }
    reader.close();
  }
  // Cards present only in the overlay (should not happen) keep their state.
  for (const auto& [id, state] : overlay.states) {
    if (!ok || seen.count(id)) continue;
    const std::string line = stateLine(id, state);
    ok = out.write(line.c_str(), line.size()) == line.size() && out.write("\n", 1) == 1;
  }
  const bool synced = ok && out.sync();
  const bool closed = out.close();
  if (!ok || !synced || !closed || !OwnedFileSwap::publish(statePath, tmpPath)) {
    LOG_ERR(kTag, "Compaction publish failed: %s", statePath.c_str());
    Storage.remove(tmpPath.c_str());
    return false;
  }
  Storage.remove((deckPath + "/" + kReviewsFile).c_str());
  return true;
}

FlashcardScheduler::CardState effectiveState(const std::string& cardId, const FlashcardScheduler::CardState& base,
                                             const ReviewOverlay& overlay) {
  const auto it = overlay.states.find(cardId);
  return it == overlay.states.end() ? base : it->second;
}

bool appendTsvLine(const std::string& path, const std::string& line) {
  HalFile file = Storage.open(path.c_str(), O_WRONLY | O_CREAT | O_AT_END);
  if (!file) {
    LOG_ERR(kTag, "Failed to open for append: %s", path.c_str());
    return false;
  }
  const bool ok = file.write(line.c_str(), line.size()) == line.size() && file.write("\n", 1) == 1;
  const bool synced = ok && file.sync();
  const bool closed = file.close();
  if (!ok || !synced || !closed) LOG_ERR(kTag, "Failed to append: %s", path.c_str());
  return ok && synced && closed;
}

uint64_t fnv64(const std::string& text) {
  uint64_t hash = 14695981039346656037ULL;
  for (const unsigned char c : text) {
    hash ^= c;
    hash *= 1099511628211ULL;
  }
  return hash;
}

}  // namespace

uint32_t FlashcardStore::nowEpoch() {
  const int64_t trusted = trustedtime::trustedNow();
  if (trusted > 0) return static_cast<uint32_t>(trusted);
  const time_t system = std::time(nullptr);
  return system > 0 ? static_cast<uint32_t>(system) : 0;
}

std::string FlashcardStore::rootDir() {
  std::string root = SETTINGS.flashcardsDeckDir;
  while (root.size() > 1 && root.back() == '/') root.pop_back();
  if (root.empty() || root == "/") return "/.crosspoint/flashcards";
  return root;
}

std::string FlashcardStore::deckDisplayNameFallback(const std::string& dirName) { return dirName; }

std::string FlashcardStore::escapeField(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    if (c == '\\')
      out += "\\\\";
    else if (c == '\t')
      out += "\\t";
    else if (c == '\n')
      out += "\\n";
    else if (c == '\r')
      out += "\\n";
    else
      out += c;
  }
  return out;
}

std::string FlashcardStore::unescapeField(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\\' && i + 1 < text.size()) {
      const char next = text[++i];
      out += next == 'n' ? '\n' : next == 't' ? '\t' : next == '\\' ? '\\' : next;
    } else {
      out += text[i];
    }
  }
  return out;
}

std::vector<FlashcardStore::DeckInfo> FlashcardStore::listDecks(const uint32_t now) {
  ensureReadingDeck();
  std::vector<DeckInfo> decks;
  const std::string root = rootDir();
  auto rootDirFile = Storage.open(root.c_str());
  if (!rootDirFile || !rootDirFile.isDirectory()) {
    if (rootDirFile) rootDirFile.close();
    return decks;
  }
  rootDirFile.rewindDirectory();
  char name[256];
  for (auto entry = rootDirFile.openNextFile(); entry; entry = rootDirFile.openNextFile()) {
    entry.getName(name, sizeof(name));
    const bool isDir = entry.isDirectory();
    entry.close();
    if (!isDir || name[0] == '.' || decks.size() >= kMaxDecks) continue;
    DeckInfo info;
    info.dirName = name;
    info.path = root + "/" + name;
    if (!Storage.exists((info.path + "/" + kCardsFile).c_str())) continue;
    info.name = name;
    // Display name override from deck.tsv ("name" key), when present.
    LineReader meta;
    if (meta.open(info.path + "/" + kDeckFile)) {
      std::string line;
      while (meta.next(line)) {
        const auto f = splitTabs(line);
        if (f.size() >= 2 && f[0] == "name" && !f[1].empty()) info.name = f[1];
      }
      meta.close();
    }
    // Counts with the review overlay applied (no compaction here).
    Baseline baseline;
    ReviewOverlay overlay;
    if (readBaseline(info.path, baseline)) replayReviews(info.path, baseline, overlay);
    LineReader states;
    if (states.open(info.path + "/" + kStateFile)) {
      std::string line;
      while (states.next(line)) {
        if (line.empty() || line[0] == '#') continue;
        const auto f = splitTabs(line);
        FlashcardScheduler::CardState state;
        if (!parseStateFields(f, state)) continue;
        state = effectiveState(f[0], state, overlay);
        ++info.cardCount;
        if (state.state == FlashcardScheduler::kStateNew) {
          ++info.newCount;
        } else if (state.dueEpochSec <= now) {
          ++info.dueCount;
        }
      }
      states.close();
    }
    decks.push_back(std::move(info));
  }
  rootDirFile.close();
  std::sort(decks.begin(), decks.end(), [](const DeckInfo& a, const DeckInfo& b) { return a.name < b.name; });
  return decks;
}

bool FlashcardStore::buildSession(const std::string& deckPath, const uint32_t now, const uint16_t newLimit,
                                  const uint16_t reviewLimit, std::vector<SessionEntry>& out) {
  out.clear();
  Baseline baseline;
  if (!readBaseline(deckPath, baseline)) return false;
  ReviewOverlay overlay;
  replayReviews(deckPath, baseline, overlay);
  if (!baseline.hasHeader || !overlay.states.empty() || overlay.discardReviews) {
    // Fold the log into state.tsv now so a power loss after grading starts
    // from a clean baseline; overlay stays authoritative for the passes
    // below either way. A fresh import (no header) always compacts here,
    // before any grade is appended: the header is what later distinguishes
    // this session's reviews.tsv from stale files beside a re-copied deck.
    // Fresh imports simply drop their stale reviews.tsv.
    if (!compactState(deckPath, overlay, overlay.totalReviewLines)) {
      LOG_ERR(kTag, "Session build compaction failed (continuing with overlay): %s", deckPath.c_str());
    }
  }

  const size_t reviewCap = reviewLimit > 0 ? reviewLimit : kMaxSessionCards;
  const size_t newCap = newLimit > 0 ? newLimit : kMaxSessionCards;
  const auto collectBucket = [&](const uint8_t wantedA, const uint8_t wantedB, const bool requireDue,
                                 const size_t cap) {
    if (out.size() >= kMaxSessionCards || cap == 0) return;
    LineReader states;
    if (!states.open(deckPath + "/" + kStateFile)) return;
    std::string line;
    size_t added = 0;
    while (states.next(line) && out.size() < kMaxSessionCards && added < cap) {
      if (line.empty() || line[0] == '#') continue;
      const auto f = splitTabs(line);
      FlashcardScheduler::CardState state;
      if (!parseStateFields(f, state)) continue;
      state = effectiveState(f[0], state, overlay);
      if (state.state != wantedA && state.state != wantedB) continue;
      if (requireDue && state.dueEpochSec > now) continue;
      SessionEntry entry;
      entry.cardId = f[0];
      entry.state = state;
      out.push_back(std::move(entry));
      ++added;
    }
    states.close();
  };
  collectBucket(FlashcardScheduler::kStateLearning, FlashcardScheduler::kStateRelearning, true, kMaxSessionCards);
  collectBucket(FlashcardScheduler::kStateReview, FlashcardScheduler::kStateReview, true, reviewCap);
  collectBucket(FlashcardScheduler::kStateNew, FlashcardScheduler::kStateNew, false, newCap);
  if (out.empty()) return false;

  // Resolve cards.tsv byte offsets in one streaming pass (ids are unique).
  std::unordered_map<std::string, size_t> indexById;
  indexById.reserve(out.size() * 2);
  for (size_t i = 0; i < out.size(); ++i) indexById[out[i].cardId] = i;
  std::vector<char> found(out.size(), 0);
  LineReader cards;
  if (!cards.open(deckPath + "/" + kCardsFile)) return false;
  std::string line;
  uint64_t offset = 0;
  while (cards.next(line, &offset)) {
    const size_t tab = line.find('\t');
    const std::string id = tab == std::string::npos ? line : line.substr(0, tab);
    const auto it = indexById.find(id);
    if (it != indexById.end()) {
      out[it->second].cardOffset = static_cast<uint32_t>(offset);
      found[it->second] = 1;
    }
  }
  cards.close();
  std::vector<SessionEntry> resolved;
  resolved.reserve(out.size());
  for (size_t i = 0; i < out.size(); ++i) {
    if (found[i]) resolved.push_back(std::move(out[i]));
  }
  if (resolved.size() != out.size()) {
    LOG_ERR(kTag, "Session dropped %u cards missing from cards.tsv",
            static_cast<unsigned>(out.size() - resolved.size()));
  }
  out = std::move(resolved);
  return !out.empty();
}

bool FlashcardStore::loadCardAt(const std::string& deckPath, const uint32_t offset, Card& out) {
  LineReader reader;
  if (!reader.openAt(deckPath + "/" + kCardsFile, offset)) return false;
  std::string line;
  const bool read = reader.next(line);
  reader.close();
  if (!read) return false;
  const auto f = splitTabs(line);
  const auto field = [&f](const size_t i) { return i < f.size() ? f[i] : std::string{}; };
  out.id = field(0);
  out.front = unescapeField(field(2));
  out.reading = unescapeField(field(3));
  out.back = unescapeField(field(4));
  out.example = unescapeField(field(5));
  out.exampleReading = unescapeField(field(6));
  out.media = field(7);
  return true;
}

bool FlashcardStore::appendReview(const std::string& deckPath, const std::string& cardId, const uint8_t grade,
                                  const uint32_t epoch, const FlashcardScheduler::CardState& before,
                                  const FlashcardScheduler::CardState& after) {
  std::string line = cardId;
  line += '\t';
  line += std::to_string(static_cast<unsigned>(grade));
  line += '\t';
  line += std::to_string(epoch);
  line += '\t';
  line += std::to_string(before.intervalMinutes);
  line += '\t';
  line += std::to_string(after.intervalMinutes);
  line += '\t';
  line += std::to_string(after.easeX1000);
  line += '\t';
  line += std::to_string(after.reps);
  line += '\t';
  line += std::to_string(after.lapses);
  line += '\t';
  line += std::to_string(static_cast<unsigned>(after.state));
  line += '\t';
  line += std::to_string(after.dueEpochSec);
  return appendTsvLine(deckPath + "/" + kReviewsFile, line);
}

bool FlashcardStore::exportProgress(const std::string& deckPath, const uint32_t /*now*/, std::string& outPath) {
  Baseline baseline;
  if (!readBaseline(deckPath, baseline)) return false;
  ReviewOverlay overlay;
  replayReviews(deckPath, baseline, overlay);
  const std::string exportPath = deckPath + "/" + kExportFile;
  const std::string tmpPath = exportPath + ".tmp";
  if (!OwnedFileSwap::recover(exportPath)) return false;
  HalFile out;
  if (!Storage.openFileForWrite(kTag, tmpPath, out)) return false;
  bool ok = true;
  LineReader states;
  if (states.open(deckPath + "/" + kStateFile)) {
    std::string line;
    while (ok && states.next(line)) {
      if (line.empty() || line[0] == '#') continue;
      const auto f = splitTabs(line);
      FlashcardScheduler::CardState state;
      if (!parseStateFields(f, state)) continue;
      state = effectiveState(f[0], state, overlay);
      uint8_t grade = 0;
      uint32_t gradeEpoch = 0;
      const auto git = overlay.lastGrade.find(f[0]);
      if (git != overlay.lastGrade.end()) {
        grade = git->second.first;
        gradeEpoch = git->second.second;
      }
      std::string outLine = f[0];
      outLine += '\t';
      outLine += std::to_string(state.dueEpochSec);
      outLine += '\t';
      outLine += std::to_string(state.intervalMinutes);
      outLine += '\t';
      outLine += std::to_string(state.easeX1000);
      outLine += '\t';
      outLine += std::to_string(state.reps);
      outLine += '\t';
      outLine += std::to_string(state.lapses);
      outLine += '\t';
      outLine += std::to_string(static_cast<unsigned>(grade));
      outLine += '\t';
      outLine += std::to_string(gradeEpoch);
      outLine += '\n';
      ok = out.write(outLine.c_str(), outLine.size()) == outLine.size();
    }
    states.close();
  } else {
    ok = false;
  }
  const bool synced = ok && out.sync();
  const bool closed = out.close();
  if (!ok || !synced || !closed || !OwnedFileSwap::publish(exportPath, tmpPath)) {
    LOG_ERR(kTag, "Export publish failed: %s", exportPath.c_str());
    Storage.remove(tmpPath.c_str());
    return false;
  }
  outPath = exportPath;
  return true;
}

bool FlashcardStore::appendMinedWord(const std::string& headword, const std::string& definition, const uint32_t epoch) {
  if (headword.empty()) return false;
  const std::string readingDir = rootDir() + "/" + kReadingDeckDir;
  if (!Storage.ensureDirectoryExists(rootDir().c_str()) || !Storage.ensureDirectoryExists(readingDir.c_str())) {
    LOG_ERR(kTag, "Cannot create mined-words folder: %s", readingDir.c_str());
    return false;
  }
  std::string line = escapeField(headword);
  line += '\t';
  line += escapeField(definition);
  line += '\t';
  line += std::to_string(epoch);
  return appendTsvLine(readingDir + "/mined.tsv", line);
}

bool FlashcardStore::ensureReadingDeck() {
  const std::string readingDir = rootDir() + "/" + kReadingDeckDir;
  const std::string minedPath = readingDir + "/mined.tsv";
  if (!Storage.exists(minedPath.c_str())) return false;
  const std::string deckPath = readingDir;  // mined.tsv lives beside the deck files
  const std::string cardsPath = deckPath + "/" + kCardsFile;
  const std::string statePath = deckPath + "/" + kStateFile;

  uint32_t consumed = 0;
  std::unordered_set<std::string> knownIds;
  LineReader meta;
  if (Storage.exists(cardsPath.c_str()) && meta.open(deckPath + "/" + kDeckFile)) {
    std::string line;
    while (meta.next(line)) {
      const auto f = splitTabs(line);
      if (f.size() >= 2 && f[0] == "minedLines") parseU32(f[1], consumed);
    }
    meta.close();
    LineReader states;
    if (states.open(statePath)) {
      std::string line;
      while (states.next(line)) {
        if (line.empty() || line[0] == '#') continue;
        const size_t tab = line.find('\t');
        knownIds.insert(tab == std::string::npos ? line : line.substr(0, tab));
      }
      states.close();
    }
  }

  std::string newCards, newStates;
  uint32_t totalLines = 0;
  LineReader mined;
  if (!mined.open(minedPath)) return false;
  std::string line;
  while (mined.next(line)) {
    ++totalLines;
    if (totalLines <= consumed) continue;
    const auto f = splitTabs(line);
    if (f.size() < 2 || f[0].empty()) continue;
    const std::string headword = unescapeField(f[0]);
    const std::string definition = unescapeField(f[1]);
    uint32_t epoch = 0;
    if (f.size() >= 3) parseU32(f[2], epoch);
    const std::string id = "m" + std::to_string(fnv64(headword + "\t" + definition));
    if (knownIds.count(id)) continue;
    knownIds.insert(id);
    FlashcardScheduler::CardState state;
    state.dueEpochSec = epoch != 0 ? epoch : nowEpoch();
    state.state = FlashcardScheduler::kStateNew;
    newCards += id + "\t\t" + escapeField(headword) + "\t\t" + escapeField(definition) + "\t\t\t\n";
    newStates += stateLine(id, state) + "\n";
  }
  mined.close();
  if (newCards.empty() && Storage.exists(cardsPath.c_str())) return true;

  if (!Storage.ensureDirectoryExists(deckPath.c_str())) return false;
  const bool fresh = !Storage.exists(cardsPath.c_str());
  bool ok = true;
  if (fresh) {
    ok = Storage.writeFile(cardsPath.c_str(), String(newCards.c_str())) &&
         Storage.writeFile(statePath.c_str(), String(newStates.c_str()));
  } else {
    ok = appendTsvLine(cardsPath, newCards.substr(0, newCards.size() - 1)) &&
         appendTsvLine(statePath, newStates.substr(0, newStates.size() - 1));
  }
  if (!ok) {
    LOG_ERR(kTag, "Failed to write Reading deck");
    return false;
  }
  std::string deckMeta = "format\t1\nname\tReading\nsource\tmined\nminedLines\t";
  deckMeta += std::to_string(totalLines);
  deckMeta += "\n";
  return Storage.writeFile((deckPath + "/" + kDeckFile).c_str(), String(deckMeta.c_str()));
}
