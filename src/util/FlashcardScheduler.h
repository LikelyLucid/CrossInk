#pragma once

#include <array>
#include <cstdint>

// SM-2-lite scheduling for the Japanese flashcards fork.
//
// Deliberately free of HalStorage/Arduino so the study logic is host-testable
// (test/flashcard_scheduler) and identical between simulator and device.
// This is a documented simplification of Anki's scheduler, not a clone:
//   * four grades (Again/Hard/Good/Easy), intervals previewed before grading
//   * learning steps double instead of following Anki's configurable steps
//   * ease moves in fixed +-150/200 (x1000) steps, clamped 1300..3200
//   * fuzz (random interval jitter) is intentionally absent: deterministic
//     intervals make the on-device session and the PC-side .apkg merge-back
//     identical and testable. Revisit only with real usage data.
//
// Card states mirror Anki card types so the PC converter
// (scripts/anki_apkg_tools.py) can round-trip scheduling without a mapping
// table: 0=new, 1=learning, 2=review, 3=relearning.

namespace FlashcardScheduler {

constexpr uint32_t kMinutesPerDay = 24 * 60;
constexpr uint32_t kAgainMinutes = 10;
constexpr uint32_t kNewHardMinutes = 20;
constexpr uint32_t kMinReviewMinutes = kMinutesPerDay;
constexpr uint32_t kEasyNewMinutes = 4 * kMinutesPerDay;
constexpr uint32_t kMaxIntervalMinutes = 5 * 365 * kMinutesPerDay;  // ~5 years

constexpr int32_t kDefaultEaseX1000 = 2500;
constexpr int32_t kMinEaseX1000 = 1300;
constexpr int32_t kMaxEaseX1000 = 3200;
constexpr int32_t kAgainEasePenaltyX1000 = 200;
constexpr int32_t kHardEasePenaltyX1000 = 150;
constexpr int32_t kEasyEaseBonusX1000 = 150;

constexpr uint8_t kStateNew = 0;
constexpr uint8_t kStateLearning = 1;
constexpr uint8_t kStateReview = 2;
constexpr uint8_t kStateRelearning = 3;

constexpr uint8_t kGradeAgain = 1;
constexpr uint8_t kGradeHard = 2;
constexpr uint8_t kGradeGood = 3;
constexpr uint8_t kGradeEasy = 4;

struct CardState {
  uint32_t dueEpochSec = 0;
  uint32_t intervalMinutes = 0;
  int32_t easeX1000 = kDefaultEaseX1000;
  uint16_t reps = 0;
  uint16_t lapses = 0;
  uint8_t state = kStateNew;
};

constexpr int32_t clampEase(const int32_t easeX1000) {
  if (easeX1000 < kMinEaseX1000) return kMinEaseX1000;
  if (easeX1000 > kMaxEaseX1000) return kMaxEaseX1000;
  return easeX1000;
}

constexpr uint32_t capInterval(const uint64_t minutes) {
  return minutes > kMaxIntervalMinutes ? kMaxIntervalMinutes : static_cast<uint32_t>(minutes);
}

constexpr uint16_t bumpReps(const uint16_t reps) {
  return reps == 0xFFFF ? reps : static_cast<uint16_t>(reps + 1);
}

constexpr uint16_t bumpLapses(const uint16_t lapses) {
  return lapses == 0xFFFF ? lapses : static_cast<uint16_t>(lapses + 1);
}

// Interval (minutes) `next` will carry after grading with `grade`, in the
// order Again, Hard, Good, Easy. Lets the study screen label its buttons
// ("<10m", "1d", "4d", "7d") with the same numbers the scheduler applies.
inline std::array<uint32_t, 4> previewIntervals(const CardState& card);
inline CardState applyGrade(const CardState& card, const uint8_t grade, const uint32_t nowEpochSec);

inline CardState applyGrade(const CardState& card, const uint8_t grade, const uint32_t nowEpochSec) {
  CardState next = card;
  if (next.easeX1000 == 0) next.easeX1000 = kDefaultEaseX1000;
  const uint64_t prevMinutes = next.intervalMinutes > 0 ? next.intervalMinutes : kMinReviewMinutes;
  const uint64_t ease = static_cast<uint64_t>(clampEase(next.easeX1000));

  switch (next.state) {
    case kStateNew:
      switch (grade) {
        case kGradeAgain:
          next.state = kStateLearning;
          next.intervalMinutes = kAgainMinutes;
          break;
        case kGradeHard:
          next.state = kStateLearning;
          next.intervalMinutes = kNewHardMinutes;
          break;
        case kGradeEasy:
          next.state = kStateReview;
          next.intervalMinutes = kEasyNewMinutes;
          next.easeX1000 = clampEase(next.easeX1000 + kEasyEaseBonusX1000);
          next.reps = bumpReps(next.reps);
          break;
        case kGradeGood:
        default:
          next.state = kStateReview;
          next.intervalMinutes = kMinReviewMinutes;
          next.reps = bumpReps(next.reps);
          break;
      }
      break;

    case kStateLearning:
    case kStateRelearning: {
      const bool relearning = next.state == kStateRelearning;
      uint64_t minutes = kAgainMinutes;
      bool graduate = false;
      switch (grade) {
        case kGradeAgain:
          if (relearning) next.lapses = bumpLapses(next.lapses);
          break;
        case kGradeHard:
          minutes = prevMinutes * 3 / 2;
          if (minutes < 15) minutes = 15;
          graduate = minutes >= kMinReviewMinutes;
          break;
        case kGradeEasy:
          minutes = prevMinutes * 3;
          graduate = true;
          next.easeX1000 = clampEase(next.easeX1000 + kEasyEaseBonusX1000);
          break;
        case kGradeGood:
        default:
          minutes = prevMinutes * 2;
          graduate = minutes >= kMinReviewMinutes;
          break;
      }
      if (graduate) {
        next.state = kStateReview;
        next.intervalMinutes = capInterval(minutes < kMinReviewMinutes ? kMinReviewMinutes : minutes);
        next.reps = bumpReps(next.reps);
      } else {
        next.state = relearning ? kStateRelearning : kStateLearning;
        next.intervalMinutes = capInterval(minutes);
      }
      break;
    }

    case kStateReview:
    default:
      switch (grade) {
        case kGradeAgain:
          next.state = kStateRelearning;
          next.lapses = bumpLapses(next.lapses);
          next.easeX1000 = clampEase(next.easeX1000 - kAgainEasePenaltyX1000);
          next.intervalMinutes = kAgainMinutes;
          break;
        case kGradeHard:
          next.state = kStateReview;
          next.intervalMinutes = capInterval(prevMinutes * 6 / 5);
          next.easeX1000 = clampEase(next.easeX1000 - kHardEasePenaltyX1000);
          next.reps = bumpReps(next.reps);
          break;
        case kGradeEasy:
          next.state = kStateReview;
          next.intervalMinutes = capInterval(prevMinutes * ease * 13 / 10000);
          if (next.intervalMinutes < kMinReviewMinutes) next.intervalMinutes = kMinReviewMinutes;
          next.easeX1000 = clampEase(next.easeX1000 + kEasyEaseBonusX1000);
          next.reps = bumpReps(next.reps);
          break;
        case kGradeGood:
        default:
          next.state = kStateReview;
          next.intervalMinutes = capInterval(prevMinutes * ease / 1000);
          if (next.intervalMinutes < kMinReviewMinutes) next.intervalMinutes = kMinReviewMinutes;
          next.reps = bumpReps(next.reps);
          break;
      }
      break;
  }

  const uint64_t due = static_cast<uint64_t>(nowEpochSec) + static_cast<uint64_t>(next.intervalMinutes) * 60;
  next.dueEpochSec = due > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(due);
  return next;
}

inline std::array<uint32_t, 4> previewIntervals(const CardState& card) {
  std::array<uint32_t, 4> out{};
  for (uint8_t grade = kGradeAgain; grade <= kGradeEasy; ++grade) {
    out[grade - 1] = applyGrade(card, grade, 0).intervalMinutes;
  }
  return out;
}

constexpr bool isDue(const CardState& card, const uint32_t nowEpochSec) {
  return card.dueEpochSec <= nowEpochSec;
}

}  // namespace FlashcardScheduler
