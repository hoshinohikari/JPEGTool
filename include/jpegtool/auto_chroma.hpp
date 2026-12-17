#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <vector>

#include "jpegtool/candidate_search.hpp"

namespace jpegtool {

enum class AutoChromaErrorCode {
  invalid_candidate_search,
  missing_q100,
  invalid_trial_budget,
  invalid_trial_results,
  quantization_failure,
  numeric_failure,
  allocation_failure,
};

struct AutoChromaError {
  AutoChromaErrorCode code{};
  std::string message;
};

struct AutoChromaCandidatePair {
  std::size_t generation_order{};
  std::size_t cb_candidate_index{};
  std::size_t cr_candidate_index{};
  std::array<JpegQuantizationTable, 2> tables;
  std::array<ChromaCandidateErrorMetrics, 2> metrics;
  std::uint64_t estimated_entropy_cost{};
  bool is_q100{};
};

struct AutoChromaTrialResult {
  std::size_t pair_index{};
  std::uint64_t encoded_bytes{};
};

struct AutoChromaSelection {
  std::size_t pair_index{};
  std::uint64_t minimum_measured_bytes{};
  std::uint64_t q100_bytes{};
  std::vector<std::size_t> volume_band_pair_indices;
};

// Combines independently qualified Cb and Cr tables and estimates each
// pair's Huffman cost from its quantized DC/AC symbols.
[[nodiscard]] std::expected<std::vector<AutoChromaCandidatePair>,
                            AutoChromaError>
generate_auto_chroma_candidate_pairs(
    const ChromaQuantizationBasis& basis,
    const ChromaCandidateSearchResult& candidates);

// Always places Q100 first, then chooses the lowest estimated costs while
// preserving generation order for ties. The trial budget is capped at eight.
[[nodiscard]] std::expected<std::vector<std::size_t>, AutoChromaError>
plan_auto_chroma_trials(
    std::span<const AutoChromaCandidatePair> pairs,
    std::size_t maximum_count_only_trials = 8);

// Selects from complete count-only measurements. Q100 and only results
// strictly smaller than Q100 are eligible; the 1% band is based on the final
// minimum measured size and the five design ranking keys.
[[nodiscard]] std::expected<AutoChromaSelection, AutoChromaError>
select_auto_chroma_candidate(
    std::span<const AutoChromaCandidatePair> pairs,
    std::span<const AutoChromaTrialResult> trials);

// Rebuilds the candidate chroma coefficients from the shared basis while
// keeping the metadata-prepared Y component and markers unchanged.
[[nodiscard]] std::expected<JpegImage, AutoChromaError>
make_auto_chroma_candidate_image(
    const JpegImage& metadata_prepared_q100_image,
    const ChromaQuantizationBasis& basis,
    const AutoChromaCandidatePair& pair);

}  // namespace jpegtool
