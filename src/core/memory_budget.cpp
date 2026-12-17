#include "jpegtool/memory_budget.hpp"

#include <limits>
#include <new>
#include <stdexcept>

namespace jpegtool {

namespace {

constexpr std::uint64_t kBytesPerMiB = 1024U * 1024U;

MemoryBudgetError make_error(MemoryBudgetErrorCode code,
                             std::string_view message,
                             std::optional<MemoryStage> stage = std::nullopt,
                             std::uint64_t estimate = 0,
                             std::optional<std::uint64_t> limit =
                                 std::nullopt) noexcept {
  return MemoryBudgetError{
      .code = code,
      .message = message,
      .stage = stage,
      .estimated_memory_bytes = estimate,
      .memory_limit_bytes = limit,
  };
}

}  // namespace

std::string_view memory_stage_name(MemoryStage stage) noexcept {
  switch (stage) {
    case MemoryStage::reader:
      return "reader";
    case MemoryStage::transform:
      return "transform";
    case MemoryStage::chroma_conversion:
      return "chroma conversion";
    case MemoryStage::candidate_search:
      return "candidate search";
    case MemoryStage::encoding:
      return "encoding";
    case MemoryStage::analysis:
      return "analysis";
    case MemoryStage::verification:
      return "verification";
  }
  return "unknown";
}

std::expected<std::uint64_t, MemoryBudgetError> memory_limit_bytes_from_mib(
    std::uint64_t mib) {
  if (mib == 0) {
    return std::unexpected(make_error(
        MemoryBudgetErrorCode::invalid_limit,
        "Memory limit must be a positive integer MiB value."));
  }
  if (mib > std::numeric_limits<std::uint64_t>::max() / kBytesPerMiB) {
    return std::unexpected(make_error(
        MemoryBudgetErrorCode::overflow,
        "Memory limit does not fit in bytes."));
  }
  return mib * kBytesPerMiB;
}

std::expected<MemoryStageEstimate, MemoryBudgetError> estimate_memory_stage(
    MemoryStage stage,
    std::span<const MemoryAllocationEstimate> allocations) {
  std::uint64_t total = 0;
  for (const MemoryAllocationEstimate& allocation : allocations) {
    if (allocation.bytes > std::numeric_limits<std::uint64_t>::max() - total) {
      return std::unexpected(make_error(MemoryBudgetErrorCode::overflow,
                                        "Memory estimate overflowed.",
                                        stage));
    }
    total += allocation.bytes;
  }
  return MemoryStageEstimate{
      .stage = stage,
      .estimated_memory_bytes = total,
  };
}

std::expected<MemoryBudgetPlan, MemoryBudgetError> plan_memory_budget(
    std::span<const MemoryStageRequest> stages,
    std::optional<std::uint64_t> limit_mib) {
  std::optional<std::uint64_t> limit_bytes;
  if (limit_mib) {
    const auto converted_limit = memory_limit_bytes_from_mib(*limit_mib);
    if (!converted_limit) {
      return std::unexpected(converted_limit.error());
    }
    limit_bytes = *converted_limit;
  }

  MemoryBudgetPlan plan;
  plan.memory_limit_bytes = limit_bytes;
  try {
    plan.stages.reserve(stages.size());
    for (const MemoryStageRequest& stage_request : stages) {
      const auto estimate = estimate_memory_stage(
          stage_request.stage, stage_request.live_allocations);
      if (!estimate) {
        return std::unexpected(estimate.error());
      }
      if (limit_bytes && estimate->estimated_memory_bytes > *limit_bytes) {
        return std::unexpected(make_error(
            MemoryBudgetErrorCode::resource_limit,
            "Estimated stage peak exceeds the configured memory limit.",
            stage_request.stage, estimate->estimated_memory_bytes,
            limit_bytes));
      }

      plan.stages.push_back(*estimate);
      if (!plan.peak_stage ||
          estimate->estimated_memory_bytes > plan.peak_memory_bytes) {
        plan.peak_stage = stage_request.stage;
        plan.peak_memory_bytes = estimate->estimated_memory_bytes;
      }
    }
  } catch (const std::bad_alloc&) {
    return std::unexpected(make_error(
        MemoryBudgetErrorCode::allocation_failure,
        "Not enough memory to create the memory budget plan.", std::nullopt,
        0, limit_bytes));
  } catch (const std::length_error&) {
    return std::unexpected(make_error(
        MemoryBudgetErrorCode::overflow,
        "The memory budget plan exceeds addressable memory.", std::nullopt, 0,
        limit_bytes));
  }

  return plan;
}

}  // namespace jpegtool
