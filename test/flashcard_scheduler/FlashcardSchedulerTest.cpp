#include <gtest/gtest.h>

#include "FlashcardScheduler.h"

namespace {
using namespace FlashcardScheduler;

constexpr uint32_t kNow = 1767225600;  // 2026-01-01T00:00:00Z

CardState newCard() { return CardState{}; }

CardState reviewCard(const uint32_t intervalMinutes, const int32_t easeX1000 = 2500) {
  CardState card;
  card.state = kStateReview;
  card.intervalMinutes = intervalMinutes;
  card.easeX1000 = easeX1000;
  card.reps = 3;
  return card;
}
}  // namespace

TEST(FlashcardScheduler, NewCardGrades) {
  const CardState again = applyGrade(newCard(), kGradeAgain, kNow);
  EXPECT_EQ(again.state, kStateLearning);
  EXPECT_EQ(again.intervalMinutes, 10u);
  EXPECT_EQ(again.dueEpochSec, kNow + 10 * 60u);
  EXPECT_EQ(again.reps, 0);

  const CardState good = applyGrade(newCard(), kGradeGood, kNow);
  EXPECT_EQ(good.state, kStateReview);
  EXPECT_EQ(good.intervalMinutes, kMinutesPerDay);
  EXPECT_EQ(good.reps, 1);

  const CardState easy = applyGrade(newCard(), kGradeEasy, kNow);
  EXPECT_EQ(easy.state, kStateReview);
  EXPECT_EQ(easy.intervalMinutes, 4 * kMinutesPerDay);
  EXPECT_EQ(easy.easeX1000, 2650);
}

TEST(FlashcardScheduler, LearningStepsDoubleUntilGraduation) {
  CardState card = applyGrade(newCard(), kGradeAgain, kNow);
  card = applyGrade(card, kGradeGood, kNow);
  EXPECT_EQ(card.state, kStateLearning);
  EXPECT_EQ(card.intervalMinutes, 20u);

  card.intervalMinutes = 800;  // 13h20m step: doubling graduates at >= 1 day
  const CardState graduated = applyGrade(card, kGradeGood, kNow);
  EXPECT_EQ(graduated.state, kStateReview);
  EXPECT_EQ(graduated.intervalMinutes, 1600u);
  EXPECT_EQ(graduated.reps, 1);
}

TEST(FlashcardScheduler, ReviewGradesScaleByEase) {
  const CardState base = reviewCard(10 * kMinutesPerDay, 2500);

  const CardState good = applyGrade(base, kGradeGood, kNow);
  EXPECT_EQ(good.intervalMinutes, 25 * kMinutesPerDay);  // 10d * 2.5
  EXPECT_EQ(good.easeX1000, 2500);
  EXPECT_EQ(good.reps, 4);

  const CardState hard = applyGrade(base, kGradeHard, kNow);
  EXPECT_EQ(hard.intervalMinutes, 12 * kMinutesPerDay);  // 10d * 1.2
  EXPECT_EQ(hard.easeX1000, 2350);

  const CardState easy = applyGrade(base, kGradeEasy, kNow);
  EXPECT_EQ(easy.intervalMinutes, 32 * kMinutesPerDay + 720u);  // 10d * 2.5 * 1.3 = 32.5d
  EXPECT_EQ(easy.easeX1000, 2650);
}

TEST(FlashcardScheduler, ReviewAgainLapsesToRelearning) {
  const CardState card = applyGrade(reviewCard(30 * kMinutesPerDay, 2500), kGradeAgain, kNow);
  EXPECT_EQ(card.state, kStateRelearning);
  EXPECT_EQ(card.lapses, 1);
  EXPECT_EQ(card.easeX1000, 2300);
  EXPECT_EQ(card.intervalMinutes, 10u);
  EXPECT_EQ(card.dueEpochSec, kNow + 600u);
}

TEST(FlashcardScheduler, EaseAndIntervalAreClamped) {
  CardState card = reviewCard(kMaxIntervalMinutes, kMaxEaseX1000);
  card = applyGrade(card, kGradeEasy, kNow);
  EXPECT_EQ(card.intervalMinutes, kMaxIntervalMinutes);
  EXPECT_EQ(card.easeX1000, kMaxEaseX1000);

  card = reviewCard(kMinutesPerDay, kMinEaseX1000);
  card = applyGrade(card, kGradeAgain, kNow);
  EXPECT_EQ(card.easeX1000, kMinEaseX1000);
}

TEST(FlashcardScheduler, PreviewMatchesApplyGrade) {
  const CardState base = reviewCard(7 * kMinutesPerDay, 2600);
  const auto preview = previewIntervals(base);
  for (uint8_t grade = kGradeAgain; grade <= kGradeEasy; ++grade) {
    EXPECT_EQ(preview[grade - 1], applyGrade(base, grade, kNow).intervalMinutes) << "grade " << grade;
  }
  // New-card preview is the button labels from the design doc: <10m / 20m / 1d / 4d
  const auto fresh = previewIntervals(newCard());
  EXPECT_EQ(fresh[0], 10u);
  EXPECT_EQ(fresh[1], 20u);
  EXPECT_EQ(fresh[2], kMinutesPerDay);
  EXPECT_EQ(fresh[3], 4 * kMinutesPerDay);
}

TEST(FlashcardScheduler, DueComparison) {
  CardState card = newCard();
  card.dueEpochSec = kNow + 3600;
  EXPECT_FALSE(isDue(card, kNow));
  EXPECT_TRUE(isDue(card, kNow + 3600));
}
