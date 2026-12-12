#ifdef SIMULATOR
#include "FlashcardsSmokeTest.h"

#include <Logging.h>

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>

#include "CrossPointSettings.h"
#include "Memory.h"
#include "activities/ActivityManager.h"
#include "activities/dictionary/DictionaryBrowseActivity.h"
#include "activities/flashcards/FlashcardsActivity.h"
#include "activities/reader/DictionaryDefinitionActivity.h"
#include "util/Dictionary.h"
#include "util/FlashcardStore.h"

extern ActivityManager activityManager;
extern GfxRenderer renderer;
extern MappedInputManager mappedInputManager;

// End-to-end flashcards flow against a seeded deck on the simulator SD:
// Home -> deck list -> study (reveal, cycle grade, grade) -> complete ->
// back to deck list, with reviews.tsv/state persistence and export.tsv
// verified on disk. Screenshots (PGM) go to
// CROSSINK_SIMULATOR_SMOKE_STATUS_BAR_CAPTURES when set. Driven by
// scripts/run_simulator_smoke_test.py --flashcards.
struct FlashcardsSmokeTest {
  static constexpr const char* kDeckDir = "fs_/.crosspoint/flashcards/CoreJapanese";

  static void require(const bool ok, const char* message) {
    if (ok) return;
    LOG_ERR("SMOKE", "Flashcards: %s", message);
    std::_Exit(2);
  }

  template <typename T>
  static T& current() {
    auto* activity = dynamic_cast<T*>(activityManager.simulatorCurrentActivity());
    require(activity != nullptr, "unexpected activity");
    return *activity;
  }

  static void render() {
    require(activityManager.requestUpdateAndWait() == RequestUpdateResult::Rendered, "render failed");
  }

  static void capture(const char* name) {
    const char* output = std::getenv("CROSSINK_SIMULATOR_SMOKE_STATUS_BAR_CAPTURES");
    if (!output) return;
    RenderLock lock;
    std::filesystem::create_directories(output);
    const auto path = std::filesystem::path(output) / (std::string(name) + ".pgm");
    FILE* image = std::fopen(path.c_str(), "wb");
    require(image != nullptr, "capture failed");
    std::fprintf(image, "P5\n%d %d\n255\n", renderer.getScreenWidth(), renderer.getScreenHeight());
    for (int y = 0; y < renderer.getScreenHeight(); ++y) {
      for (int x = 0; x < renderer.getScreenWidth(); ++x) {
        std::fputc(renderer.isPixelBlack(x, y) ? 0 : 255, image);
      }
    }
    std::fclose(image);
  }

  static void pressButton(const MappedInputManager::Button button) {
    auto* activity = activityManager.simulatorCurrentActivity();
    require(activity != nullptr, "no current activity for button press");
    mappedInputManager.simulatorInjectPress(button);
    activity->loop();
    mappedInputManager.simulatorClearInputFrame();
    mappedInputManager.simulatorInjectRelease(button);
    activity->loop();
    mappedInputManager.simulatorClearInputFrame();
  }

  static void writeFile(const std::filesystem::path& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    require(static_cast<bool>(out), "fixture write open failed");
    out << content;
    out.close();
    require(static_cast<bool>(out), "fixture write failed");
  }

  static std::string readFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    require(static_cast<bool>(in), "verify read open failed");
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }

  static void seedDeck() {
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    std::filesystem::create_directories(kDeckDir);
    writeFile(std::filesystem::path(kDeckDir) / "deck.tsv",
              "format\t1\nname\tCore Japanese\nsource_apkg\tcore.apkg\nimported_epoch\t" + std::to_string(now) +
                  "\ncards\t4\n");
    writeFile(std::filesystem::path(kDeckDir) / "cards.tsv",
              "101\tguidA\t食べる\tたべる\tto eat\tご飯を食べる。\t\t\n"
              "102\tguidB\t学生\tがくせい\tstudent\t彼は学生です。\t\t\n"
              "103\tguidC\t走る\tはしる\tto run\t駅まで走る。\t\t\n"
              "104\tguidD\t猫\tねこ\tcat\t猫がいる。\t\t\n");
    writeFile(std::filesystem::path(kDeckDir) / "state.tsv", "101\t" + std::to_string(now) +
                                                                 "\t0\t2500\t0\t0\t0\n"
                                                                 "102\t" +
                                                                 std::to_string(now - 86400) +
                                                                 "\t14400\t2500\t5\t1\t2\n"
                                                                 "103\t" +
                                                                 std::to_string(now - 60) +
                                                                 "\t10\t2500\t1\t0\t1\n"
                                                                 "104\t" +
                                                                 std::to_string(now) + "\t0\t2500\t0\t0\t0\n");
  }

  static bool tick() {
    if (!std::getenv("CROSSINK_SIMULATOR_SMOKE_FLASHCARDS")) return false;
    static unsigned phase = 0;
    switch (phase++) {
      case 0: {
        seedDeck();
        SETTINGS.flashcardsShowOnHome = 1;
        // Card fronts render through the dictionary SD font; the runner
        // seeds a subset Noto Sans JP family via --font-dir when present.
        std::snprintf(SETTINGS.dictionarySdFontFamilyName, sizeof(SETTINGS.dictionarySdFontFamilyName), "Yomogi");
        SETTINGS.dictionaryFontPointSize = 24;
        activityManager.goHome();
        break;
      }
      case 1: {
        render();
        capture("flashcards-01-home");
        activityManager.goToFlashcards();
        break;
      }
      case 2: {
        render();
        auto& flashcards = current<FlashcardsActivity>();
        require(flashcards.simulatorScreen() == 0, "deck list is not the first screen");
        require(flashcards.simulatorDeckCount() == 1, "seeded deck not discovered");
        capture("flashcards-02-decklist");
        pressButton(MappedInputManager::Button::Confirm);
        break;
      }
      case 3: {
        render();
        auto& flashcards = current<FlashcardsActivity>();
        require(flashcards.simulatorScreen() == 1, "study screen did not open");
        require(!flashcards.simulatorRevealed(), "card starts revealed");
        require(flashcards.simulatorSessionRemaining() == 4, "session should hold all 4 seeded cards");
        require(flashcards.simulatorCurrentCard().front == "走る", "learning card should be first");
        capture("flashcards-03-study-front");
        pressButton(MappedInputManager::Button::Confirm);
        break;
      }
      case 4: {
        render();
        auto& flashcards = current<FlashcardsActivity>();
        require(flashcards.simulatorRevealed(), "Confirm did not reveal the answer");
        capture("flashcards-04-study-revealed");
        // Cycle the grade selector Good -> Easy -> Hard -> Good via next/prev.
        pressButton(MappedInputManager::Button::Right);
        require(flashcards.simulatorGradeSel() == FlashcardScheduler::kGradeEasy, "next did not move grade to Easy");
        pressButton(MappedInputManager::Button::Left);
        pressButton(MappedInputManager::Button::Left);
        require(flashcards.simulatorGradeSel() == FlashcardScheduler::kGradeHard, "prev did not move grade to Hard");
        pressButton(MappedInputManager::Button::Confirm);  // apply Hard to the learning card (requeues)
        break;
      }
      case 5: {
        render();
        auto& flashcards = current<FlashcardsActivity>();
        require(flashcards.simulatorScreen() == 1, "session should still be running");
        require(flashcards.simulatorCurrentCard().front == "学生", "review card should be second");
        pressButton(MappedInputManager::Button::Confirm);  // reveal
        render();
        capture("flashcards-05-review-revealed");
        // Grade everything remaining with the default Good until the queue
        // drains (learning requeues graduate through repeated Good grades).
        for (int steps = 0; steps < 64 && flashcards.simulatorScreen() == 1; ++steps) {
          if (!flashcards.simulatorRevealed()) pressButton(MappedInputManager::Button::Confirm);
          pressButton(MappedInputManager::Button::Confirm);
        }
        require(flashcards.simulatorScreen() == 2, "session never completed");
        require(flashcards.simulatorGraded(FlashcardScheduler::kGradeHard) == 1, "Hard grade was not recorded");
        require(flashcards.simulatorGraded(FlashcardScheduler::kGradeGood) >= 4, "Good grades not recorded");
        break;
      }
      case 6: {
        render();
        capture("flashcards-06-complete");
        const std::string reviews = readFile(std::filesystem::path(kDeckDir) / "reviews.tsv");
        int reviewLines = 0;
        for (const char c : reviews) {
          if (c == '\n') ++reviewLines;
        }
        require(reviewLines >= 10, "reviews.tsv should hold one line per grade");
        // Export must reflect the replayed overlay (card 102: Good on a 10d
        // interval at ease 2.5 -> 25d = 36000 minutes, grade 3).
        std::string exportPath;
        require(FlashcardStore::exportProgress("/.crosspoint/flashcards/CoreJapanese", FlashcardStore::nowEpoch(),
                                               exportPath),
                "exportProgress failed");
        const std::string exported = readFile(std::filesystem::path(kDeckDir) / "export.tsv");
        require(exported.find("102\t") != std::string::npos, "export missing review card");
        require(exported.find("\t36000\t2500\t6\t1\t3\t") != std::string::npos,
                "export does not carry the graded 25d state for card 102");
        pressButton(MappedInputManager::Button::Back);  // complete -> deck list
        break;
      }
      case 7: {
        render();
        auto& flashcards = current<FlashcardsActivity>();
        require(flashcards.simulatorScreen() == 0, "Back from complete should return to deck list");
        capture("flashcards-07-decklist-after");
        break;
      }
      case 8: {
        // Dictionary save path: seed a one-word StarDict, open the real
        // definition activity from it, and save the word with Right.
        const std::string definition = "to test; example meaning";
        std::string index = "testword";
        index.push_back('\0');
        const auto be32 = [](const uint32_t value) {
          std::string bytes;
          bytes.push_back(static_cast<char>((value >> 24) & 0xFF));
          bytes.push_back(static_cast<char>((value >> 16) & 0xFF));
          bytes.push_back(static_cast<char>((value >> 8) & 0xFF));
          bytes.push_back(static_cast<char>(value & 0xFF));
          return bytes;
        };
        index += be32(0);
        index += be32(static_cast<uint32_t>(definition.size()));
        const std::filesystem::path dictDir = "fs_/dictionary-smoke";
        std::filesystem::create_directories(dictDir);
        writeFile(dictDir / "dict.idx", index);
        writeFile(dictDir / "dict.dict", definition);
        writeFile(dictDir / "dict.ifo",
                  "StarDict's dict ifo file\nversion=2.4.2\nbookname=Smoke\nwordcount=1\nidxfilesize=" +
                      std::to_string(index.size()) + "\nsametypesequence=m\n");
        Dictionary::setLookupDictPathOverride("/dictionary-smoke/dict");
        const DictLocation loc = Dictionary::locate("testword");
        require(loc.found, "seeded dictionary locate failed");
        auto activity = makeUniqueNoThrow<DictionaryDefinitionActivity>(renderer, mappedInputManager, loc.headword, loc,
                                                                        false, "", false);
        require(activity != nullptr, "definition activity allocation failed");
        activityManager.pushActivity(std::move(activity));
        break;
      }
      case 9: {
        render();
        require(activityManager.isCurrentActivityNamed("DictionaryDefinition"), "definition activity did not open");
        capture("flashcards-08-dictionary");
        pressButton(MappedInputManager::Button::Right);  // Save to Flashcards
        break;
      }
      case 10: {
        render();
        capture("flashcards-09-dictionary-saved");
        const std::string mined = readFile(std::filesystem::path("fs_/.crosspoint/flashcards/Reading/mined.tsv"));
        require(mined.find("testword") != std::string::npos, "mined.tsv missing saved headword");
        require(mined.find("to test; example meaning") != std::string::npos, "mined.tsv missing saved definition");
        bool hasReadingDeck = false;
        for (const auto& deck : FlashcardStore::listDecks(FlashcardStore::nowEpoch())) {
          if (deck.name == "Reading" && deck.newCount >= 1) hasReadingDeck = true;
        }
        require(hasReadingDeck, "Reading deck was not generated from the mined word");
        Dictionary::clearLookupDictPathOverride();
        break;
      }
      case 11: {
        // Landscape: rotate to the native 800x480 orientation and re-enter
        // the study flow; layout must follow the oriented safe area.
        {
          RenderLock lock;
          renderer.setOrientation(GfxRenderer::Orientation::LandscapeCounterClockwise);
        }
        activityManager.goToFlashcards();
        break;
      }
      case 12: {
        render();
        auto& flashcards = current<FlashcardsActivity>();
        require(flashcards.simulatorScreen() == 0, "landscape deck list did not open");
        require(renderer.getScreenWidth() > renderer.getScreenHeight(), "landscape orientation not applied");
        capture("flashcards-10-landscape-decklist");
        // The Core deck is exhausted by now; the Reading deck (next in sorted
        // order) still holds the mined word as a new card.
        pressButton(MappedInputManager::Button::Right);
        pressButton(MappedInputManager::Button::Confirm);
        break;
      }
      case 13: {
        render();
        auto& flashcards = current<FlashcardsActivity>();
        require(flashcards.simulatorScreen() == 1, "landscape study screen did not open");
        capture("flashcards-11-landscape-front");
        pressButton(MappedInputManager::Button::Confirm);
        break;
      }
      case 14: {
        render();
        auto& flashcards = current<FlashcardsActivity>();
        require(flashcards.simulatorRevealed(), "landscape reveal failed");
        capture("flashcards-12-landscape-revealed");
        {
          RenderLock lock;
          renderer.setOrientation(GfxRenderer::Orientation::Portrait);
        }
        flashcards.loop();  // relayout for the restored orientation
        render();
        require(flashcards.simulatorScreen() == 1, "study screen lost after rotating back");
        break;
      }
      case 15: {
        // Dictionary browser: seeded StarDict holds one Latin word.
        Dictionary::setLookupDictPathOverride("/dictionary-smoke/dict");
        activityManager.goToDictionaryBrowse();
        break;
      }
      case 16: {
        render();
        auto& browse = current<DictionaryBrowseActivity>();
        require(browse.simulatorScreen() == 0, "dictionary categories did not open");
        require(browse.simulatorCategoryCount() == 13, "category index incomplete");
        require(browse.simulatorWordTotal() == 1, "selected category should hold the seeded word");
        capture("flashcards-13-dict-categories");
        pressButton(MappedInputManager::Button::Confirm);
        break;
      }
      case 17: {
        render();
        auto& browse = current<DictionaryBrowseActivity>();
        require(browse.simulatorScreen() == 1, "dictionary word list did not open");
        require(browse.simulatorSelectedWord() == "testword", "seeded word not listed first");
        capture("flashcards-14-dict-words");
        pressButton(MappedInputManager::Button::Right);  // save to flashcards
        break;
      }
      case 18: {
        render();
        capture("flashcards-15-dict-saved");
        const std::string mined = readFile(std::filesystem::path("fs_/.crosspoint/flashcards/Reading/mined.tsv"));
        require(mined.find("testword") != std::string::npos, "browser save missing from mined.tsv");
        Dictionary::clearLookupDictPathOverride();
        LOG_INF("SMOKE",
                "Simulator smoke test passed: flashcards deck list, study, grading, persistence, export, "
                "dictionary save, landscape, dictionary browse");
        std::_Exit(0);
      }
    }
    return true;
  }
};

bool tickFlashcardsSmokeTest() { return FlashcardsSmokeTest::tick(); }

#endif
