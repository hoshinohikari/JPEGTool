#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <vector>

#include "jpegtool/chroma.hpp"

namespace jpegtool {

enum class ChromaCandidateSourceKind { q100, source_scale, standard_quality };

struct ChromaCandidateSource {
  ChromaCandidateSourceKind kind{};
  double scale{};
  std::uint8_t quality{};
};

struct ChromaCandidateErrorMetrics {
  double rmse{};
  double q100_rmse{};
  // Maximum, across visible 8x8 blocks, of candidate block max error minus
  // the corresponding Q100 block max error.
  double maximum_block_error_increment{};
  double maximum_sample_error_increment{};
};

struct ChromaCandidateAssessment {
  JpegQuantizationTable table;
  // Duplicate table contents retain every generation source and scale.
  std::vector<ChromaCandidateSource> sources;
  ChromaCandidateErrorMetrics metrics;
  bool qualifies{};
};

struct ChromaComponentCandidateSearch {
  std::vector<ChromaCandidateAssessment> candidates;
  std::size_t initial_candidate_count{};
  std::size_t refined_candidate_count{};
};

struct ChromaCandidateSearchLimits {
  double rmse_slack{};
  double block_max_slack{};
  // Deliberately required: ticket 17 calibrates this against reviewed samples.
  std::optional<double> sample_error_increment_limit;
};

enum class ChromaCandidateSearchErrorCode {
  invalid_basis,
  invalid_quantization_table,
  invalid_limits,
  numeric_failure,
  coefficient_overflow,
  allocation_failure,
};

struct ChromaCandidateSearchError {
  ChromaCandidateSearchErrorCode code{};
  std::string message;
};

// Measure coefficient quantization loss against the unquantized target plane.
// The result also includes the all-ones Q100 baseline for the same filter.
[[nodiscard]] std::expected<ChromaCandidateErrorMetrics,
                            ChromaCandidateSearchError>
measure_chroma_candidate_error(
    const ChromaComponentQuantizationBasis& basis,
    const JpegQuantizationTable& table);

struct ChromaCandidateSearchResult {
  std::array<ChromaComponentCandidateSearch, 2> components;
};

// Screen Cb and Cr independently. The supplied source tables must already be
// in the target orientation and natural frequency order.
[[nodiscard]] std::expected<ChromaCandidateSearchResult,
                            ChromaCandidateSearchError>
search_chroma_candidates(
    const ChromaQuantizationBasis& basis,
    const std::array<JpegQuantizationTable, 2>& source_tables,
    const ChromaCandidateSearchLimits& limits);

}  // namespace jpegtool
