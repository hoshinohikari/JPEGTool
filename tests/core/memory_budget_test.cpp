#include <array>
#include <cstdint>
#include <limits>

#include <gtest/gtest.h>

#include "jpegtool/memory_budget.hpp"

namespace {

constexpr std::uint64_t kMiB = 1024U * 1024U;

TEST(MemoryBudget, ConvertsPositiveMiBWithoutTruncation) {
  const auto result = jpegtool::memory_limit_bytes_from_mib(1);

  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(*result, kMiB);

  const std::uint64_t maximum_mib =
      std::numeric_limits<std::uint64_t>::max() / kMiB;
  const auto maximum = jpegtool::memory_limit_bytes_from_mib(maximum_mib);
  ASSERT_TRUE(maximum.has_value());
  EXPECT_EQ(*maximum, maximum_mib * kMiB);
}

TEST(MemoryBudget, RejectsZeroMiBAndReportsConversionOverflow) {
  const auto zero = jpegtool::memory_limit_bytes_from_mib(0);
  ASSERT_FALSE(zero.has_value());
  EXPECT_EQ(zero.error().code,
            jpegtool::MemoryBudgetErrorCode::invalid_limit);

  const auto too_large = jpegtool::memory_limit_bytes_from_mib(
      std::numeric_limits<std::uint64_t>::max());
  ASSERT_FALSE(too_large.has_value());
  EXPECT_EQ(too_large.error().code,
            jpegtool::MemoryBudgetErrorCode::overflow);
}

TEST(MemoryBudget, PlanRejectsAZeroMiBLimit) {
  const std::array<jpegtool::MemoryStageRequest, 1> stages{{
      {.stage = jpegtool::MemoryStage::reader, .live_allocations = {}},
  }};

  const auto plan = jpegtool::plan_memory_budget(stages, 0);

  ASSERT_FALSE(plan.has_value());
  EXPECT_EQ(plan.error().code,
            jpegtool::MemoryBudgetErrorCode::invalid_limit);
}

TEST(MemoryBudget, AcceptsAStageThatExactlyMatchesTheLimit) {
  const std::array<jpegtool::MemoryAllocationEstimate, 2> allocations{{
      {.name = "retained source", .bytes = kMiB - 64},
      {.name = "stage workspace", .bytes = 64},
  }};
  const std::array<jpegtool::MemoryStageRequest, 1> stages{{
      {.stage = jpegtool::MemoryStage::chroma_conversion,
       .live_allocations = allocations},
  }};

  const auto plan = jpegtool::plan_memory_budget(stages, 1);

  ASSERT_TRUE(plan.has_value()) << plan.error().message;
  ASSERT_EQ(plan->stages.size(), 1U);
  EXPECT_EQ(plan->stages[0].estimated_memory_bytes, kMiB);
  EXPECT_EQ(plan->peak_memory_bytes, kMiB);
  ASSERT_TRUE(plan->peak_stage.has_value());
  EXPECT_EQ(*plan->peak_stage,
            jpegtool::MemoryStage::chroma_conversion);
  EXPECT_EQ(plan->memory_limit_bytes, kMiB);
}

TEST(MemoryBudget, FindsThePeakAcrossOperationStages) {
  const std::array<jpegtool::MemoryAllocationEstimate, 1> reader_allocations{{
      {.name = "reader", .bytes = kMiB},
  }};
  const std::array<jpegtool::MemoryAllocationEstimate, 2> encode_allocations{{
      {.name = "source", .bytes = kMiB},
      {.name = "output", .bytes = kMiB},
  }};
  const std::array<jpegtool::MemoryAllocationEstimate, 1> verify_allocations{{
      {.name = "verification", .bytes = kMiB + 1},
  }};
  const std::array<jpegtool::MemoryStageRequest, 3> stages{{
      {.stage = jpegtool::MemoryStage::reader,
       .live_allocations = reader_allocations},
      {.stage = jpegtool::MemoryStage::encoding,
       .live_allocations = encode_allocations},
      {.stage = jpegtool::MemoryStage::verification,
       .live_allocations = verify_allocations},
  }};

  const auto plan = jpegtool::plan_memory_budget(stages);

  ASSERT_TRUE(plan.has_value()) << plan.error().message;
  ASSERT_EQ(plan->stages.size(), 3U);
  EXPECT_EQ(plan->peak_memory_bytes, kMiB * 2);
  ASSERT_TRUE(plan->peak_stage.has_value());
  EXPECT_EQ(*plan->peak_stage, jpegtool::MemoryStage::encoding);
}

TEST(MemoryBudget, ReportsTheStageThatExceedsTheLimit) {
  const std::array<jpegtool::MemoryAllocationEstimate, 1> reader_allocations{{
      {.name = "reader peak", .bytes = kMiB + 128},
  }};
  const std::array<jpegtool::MemoryAllocationEstimate, 2> verify_allocations{{
      {.name = "reader peak", .bytes = kMiB},
      {.name = "compressed output", .bytes = 1},
  }};
  const std::array<jpegtool::MemoryAllocationEstimate, 1> analysis_allocations{{
      {.name = "analysis workspace", .bytes = kMiB * 2},
  }};
  const std::array<jpegtool::MemoryStageRequest, 3> stages{{
      {.stage = jpegtool::MemoryStage::reader,
       .live_allocations = reader_allocations},
      {.stage = jpegtool::MemoryStage::verification,
       .live_allocations = verify_allocations},
      {.stage = jpegtool::MemoryStage::analysis,
       .live_allocations = analysis_allocations},
  }};

  const auto plan = jpegtool::plan_memory_budget(stages, 1);

  ASSERT_FALSE(plan.has_value());
  EXPECT_EQ(plan.error().code,
            jpegtool::MemoryBudgetErrorCode::resource_limit);
  EXPECT_EQ(plan.error().stage, jpegtool::MemoryStage::analysis);
  EXPECT_EQ(plan.error().estimated_memory_bytes, kMiB * 2);
  EXPECT_EQ(plan.error().memory_limit_bytes, kMiB);
}

TEST(MemoryBudget, ReportsStageSumOverflow) {
  const std::array<jpegtool::MemoryAllocationEstimate, 2> allocations{{
      {.name = "first", .bytes = std::numeric_limits<std::uint64_t>::max()},
      {.name = "second", .bytes = 1},
  }};
  const std::array<jpegtool::MemoryStageRequest, 1> stages{{
      {.stage = jpegtool::MemoryStage::reader,
       .live_allocations = allocations},
  }};

  const auto plan = jpegtool::plan_memory_budget(stages);

  ASSERT_FALSE(plan.has_value());
  EXPECT_EQ(plan.error().code, jpegtool::MemoryBudgetErrorCode::overflow);
  EXPECT_EQ(plan.error().stage, jpegtool::MemoryStage::reader);
}

TEST(MemoryBudget, ReaderPeakSumsTheKnownLiveAllocations) {
  const std::array<jpegtool::MemoryAllocationEstimate, 7> allocations{{
      {.name = "compressed input", .bytes = 2},
      {.name = "libjpeg marker payloads", .bytes = 3},
      {.name = "retained marker payloads", .bytes = 3},
      {.name = "marker nodes", .bytes = 5},
      {.name = "libjpeg coefficients", .bytes = 7},
      {.name = "returned coefficient copy", .bytes = 7},
      {.name = "fixed overhead", .bytes = 17},
  }};

  const auto estimate = jpegtool::estimate_memory_stage(
      jpegtool::MemoryStage::reader, allocations);

  ASSERT_TRUE(estimate.has_value()) << estimate.error().message;
  EXPECT_EQ(estimate->estimated_memory_bytes, 44U);
}

TEST(MemoryBudget, CandidateAnalysisAndVerificationStagesHonorExactLimits) {
  for (const jpegtool::MemoryStage stage :
       {jpegtool::MemoryStage::candidate_search,
        jpegtool::MemoryStage::analysis,
        jpegtool::MemoryStage::verification}) {
    SCOPED_TRACE(jpegtool::memory_stage_name(stage));
    std::array<jpegtool::MemoryAllocationEstimate, 2> allocations{{
        {.name = "retained inputs", .bytes = kMiB - 128},
        {.name = "stage workspace", .bytes = 128},
    }};
    const std::array<jpegtool::MemoryStageRequest, 1> stages{{
        {.stage = stage, .live_allocations = allocations},
    }};

    const auto exact = jpegtool::plan_memory_budget(stages, 1);
    ASSERT_TRUE(exact.has_value())
        << (exact.has_value() ? "" : exact.error().message);
    ASSERT_EQ(exact->stages.size(), 1U);
    EXPECT_EQ(exact->stages[0].estimated_memory_bytes, kMiB);
    ASSERT_TRUE(exact->peak_stage.has_value());
    EXPECT_EQ(*exact->peak_stage, stage);

    allocations[1].bytes = 129;
    const auto over = jpegtool::plan_memory_budget(stages, 1);
    ASSERT_FALSE(over.has_value());
    EXPECT_EQ(over.error().code,
              jpegtool::MemoryBudgetErrorCode::resource_limit);
    EXPECT_EQ(over.error().stage, stage);
    EXPECT_EQ(over.error().estimated_memory_bytes, kMiB + 1);
  }
}

}  // namespace
