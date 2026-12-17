#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace jpegtool {

enum class MemoryStage {
  reader,
  transform,
  chroma_conversion,
  candidate_search,
  encoding,
  analysis,
  verification,
};

enum class MemoryBudgetErrorCode {
  invalid_limit,
  resource_limit,
  overflow,
  allocation_failure,
};

struct MemoryAllocationEstimate {
  std::string_view name;
  std::uint64_t bytes{};
};

struct MemoryStageRequest {
  MemoryStage stage{};
  // Each entry is an allocation that is live at the same time in this stage.
  std::span<const MemoryAllocationEstimate> live_allocations;
};

struct MemoryStageEstimate {
  MemoryStage stage{};
  std::uint64_t estimated_memory_bytes{};
};

struct MemoryBudgetPlan {
  std::vector<MemoryStageEstimate> stages;
  std::optional<MemoryStage> peak_stage;
  std::uint64_t peak_memory_bytes{};
  std::optional<std::uint64_t> memory_limit_bytes;
};

struct MemoryBudgetError {
  MemoryBudgetErrorCode code{};
  std::string_view message;
  std::optional<MemoryStage> stage;
  std::uint64_t estimated_memory_bytes{};
  std::optional<std::uint64_t> memory_limit_bytes;
};

[[nodiscard]] std::string_view memory_stage_name(MemoryStage stage) noexcept;

// Converts a positive integer MiB value to bytes without wrapping.
[[nodiscard]] std::expected<std::uint64_t, MemoryBudgetError>
memory_limit_bytes_from_mib(std::uint64_t mib);

// Sums one stage's concurrently live allocations with overflow checking.
[[nodiscard]] std::expected<MemoryStageEstimate, MemoryBudgetError>
estimate_memory_stage(MemoryStage stage,
                      std::span<const MemoryAllocationEstimate> allocations);

// Estimates every stage and returns its peak. A limit is optional; when
// present it is a positive integer MiB value. Allocation sizes within each
// stage must describe allocations that are simultaneously live.
[[nodiscard]] std::expected<MemoryBudgetPlan, MemoryBudgetError>
plan_memory_budget(std::span<const MemoryStageRequest> stages,
                   std::optional<std::uint64_t> limit_mib = std::nullopt);

}  // namespace jpegtool
