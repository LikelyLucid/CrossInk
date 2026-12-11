add_executable(FlashcardSchedulerTest
  FlashcardSchedulerTest.cpp
)

target_include_directories(FlashcardSchedulerTest PRIVATE
  ${REPO_ROOT}/src/util
)

target_link_libraries(FlashcardSchedulerTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(FlashcardSchedulerTest)
