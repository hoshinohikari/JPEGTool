#include "jpegtool/auto_chroma.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <new>
#include <utility>

namespace jpegtool {
namespace {

constexpr std::size_t kMaximumCandidateTablesPerComponent = 12;
constexpr std::size_t kMaximumCandidatePairs =
    kMaximumCandidateTablesPerComponent * kMaximumCandidateTablesPerComponent;
constexpr std::size_t kMaximumCountOnlyTrials = 8;

constexpr std::array<std::uint8_t, 64> kZigZagToNatural{
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

AutoChromaError error(AutoChromaErrorCode code, std::string message) {
  return AutoChromaError{.code = code, .message = std::move(message)};
}

bool contains_q100_source(const ChromaCandidateAssessment& candidate) {
  return std::any_of(candidate.sources.begin(), candidate.sources.end(),
                     [](const ChromaCandidateSource& source) {
                       return source.kind == ChromaCandidateSourceKind::q100;
                     });
}

bool is_q100_table(const JpegQuantizationTable& table) {
  return std::all_of(table.values.begin(), table.values.end(),
                     [](std::uint16_t value) { return value == 1; });
}

std::uint8_t magnitude_category(std::int32_t value) {
  std::uint32_t magnitude = static_cast<std::uint32_t>(
      value < 0 ? -static_cast<std::int64_t>(value) : value);
  std::uint8_t category = 0;
  while (magnitude != 0) {
    ++category;
    magnitude >>= 1;
  }
  return category;
}

bool add_cost(std::uint64_t& total, std::uint64_t addition) {
  if (total > std::numeric_limits<std::uint64_t>::max() - addition) {
    return false;
  }
  total += addition;
  return true;
}

std::expected<std::uint64_t, AutoChromaError> estimate_entropy_cost(
    const JpegComponent& component) {
  std::uint64_t cost = 0;
  std::int32_t previous_dc = 0;
  for (const JpegBlock& block : component.blocks) {
    const std::int32_t dc_difference =
        static_cast<std::int32_t>(block[0]) - previous_dc;
    previous_dc = block[0];
    if (!add_cost(cost, 4 + magnitude_category(dc_difference))) {
      return std::unexpected(error(
          AutoChromaErrorCode::numeric_failure,
          "The DC entropy-cost estimate exceeds the supported range."));
    }

    std::uint32_t zero_run = 0;
    for (std::size_t zigzag_index = 1; zigzag_index < kZigZagToNatural.size();
         ++zigzag_index) {
      const std::int32_t coefficient = block[kZigZagToNatural[zigzag_index]];
      if (coefficient == 0) {
        ++zero_run;
        continue;
      }
      while (zero_run >= 16) {
        if (!add_cost(cost, 4)) {
          return std::unexpected(error(
              AutoChromaErrorCode::numeric_failure,
              "The AC entropy-cost estimate exceeds the supported range."));
        }
        zero_run -= 16;
      }
      if (!add_cost(cost, 4 + magnitude_category(coefficient))) {
        return std::unexpected(error(
            AutoChromaErrorCode::numeric_failure,
            "The AC entropy-cost estimate exceeds the supported range."));
      }
      zero_run = 0;
    }
    if (zero_run != 0 && !add_cost(cost, 4)) {
      return std::unexpected(error(
          AutoChromaErrorCode::numeric_failure,
          "The AC entropy-cost estimate exceeds the supported range."));
    }
  }
  return cost;
}

struct QualifiedComponentCandidate {
  std::size_t candidate_index{};
  std::uint64_t estimated_cost{};
  bool is_q100{};
};

std::expected<std::vector<QualifiedComponentCandidate>, AutoChromaError>
qualifying_component_candidates(
    const ChromaComponentQuantizationBasis& basis,
    const ChromaComponentCandidateSearch& candidates) {
  std::vector<QualifiedComponentCandidate> output;
  try {
    for (std::size_t candidate_index = 0;
         candidate_index < candidates.candidates.size(); ++candidate_index) {
      const ChromaCandidateAssessment& candidate =
          candidates.candidates[candidate_index];
      if (!candidate.qualifies) {
        continue;
      }
      auto component = quantize_chroma_basis(basis, candidate.table);
      if (!component) {
        return std::unexpected(error(
            AutoChromaErrorCode::quantization_failure,
            "Unable to estimate a candidate's quantized coefficients: " +
                component.error().message));
      }
      auto cost = estimate_entropy_cost(*component);
      if (!cost) {
        return std::unexpected(cost.error());
      }
      output.push_back(QualifiedComponentCandidate{
          .candidate_index = candidate_index,
          .estimated_cost = *cost,
          .is_q100 = contains_q100_source(candidate) &&
                     is_q100_table(candidate.table),
      });
    }
  } catch (const std::bad_alloc&) {
    return std::unexpected(error(
        AutoChromaErrorCode::allocation_failure,
        "Unable to allocate qualifying chroma candidate estimates."));
  }
  return output;
}

bool metrics_are_valid(const AutoChromaCandidatePair& pair) {
  for (const ChromaCandidateErrorMetrics& metric : pair.metrics) {
    if (!std::isfinite(metric.rmse) || metric.rmse < 0.0 ||
        !std::isfinite(metric.maximum_sample_error_increment)) {
      return false;
    }
  }
  return true;
}

std::uint64_t volume_band_maximum(std::uint64_t minimum_bytes) {
  const std::uint64_t increase = minimum_bytes / 100;
  if (minimum_bytes > std::numeric_limits<std::uint64_t>::max() - increase) {
    return std::numeric_limits<std::uint64_t>::max();
  }
  return minimum_bytes + increase;
}

bool is_better_in_volume_band(const AutoChromaCandidatePair& left,
                              std::uint64_t left_bytes,
                              const AutoChromaCandidatePair& right,
                              std::uint64_t right_bytes) {
  const double left_max_rmse =
      std::max(left.metrics[0].rmse, left.metrics[1].rmse);
  const double right_max_rmse =
      std::max(right.metrics[0].rmse, right.metrics[1].rmse);
  if (left_max_rmse != right_max_rmse) {
    return left_max_rmse < right_max_rmse;
  }

  const double left_mean_rmse =
      (left.metrics[0].rmse + left.metrics[1].rmse) / 2.0;
  const double right_mean_rmse =
      (right.metrics[0].rmse + right.metrics[1].rmse) / 2.0;
  if (left_mean_rmse != right_mean_rmse) {
    return left_mean_rmse < right_mean_rmse;
  }

  const double left_max_sample_increment = std::max(
      left.metrics[0].maximum_sample_error_increment,
      left.metrics[1].maximum_sample_error_increment);
  const double right_max_sample_increment = std::max(
      right.metrics[0].maximum_sample_error_increment,
      right.metrics[1].maximum_sample_error_increment);
  if (left_max_sample_increment != right_max_sample_increment) {
    return left_max_sample_increment < right_max_sample_increment;
  }
  if (left_bytes != right_bytes) {
    return left_bytes < right_bytes;
  }
  return left.generation_order < right.generation_order;
}

}  // namespace

std::expected<std::vector<AutoChromaCandidatePair>, AutoChromaError>
generate_auto_chroma_candidate_pairs(
    const ChromaQuantizationBasis& basis,
    const ChromaCandidateSearchResult& candidates) {
  auto cb_candidates = qualifying_component_candidates(
      basis.components[0], candidates.components[0]);
  if (!cb_candidates) {
    return std::unexpected(cb_candidates.error());
  }
  auto cr_candidates = qualifying_component_candidates(
      basis.components[1], candidates.components[1]);
  if (!cr_candidates) {
    return std::unexpected(cr_candidates.error());
  }
  if (cb_candidates->size() > kMaximumCandidateTablesPerComponent ||
      cr_candidates->size() > kMaximumCandidateTablesPerComponent) {
    return std::unexpected(error(
        AutoChromaErrorCode::invalid_candidate_search,
        "Candidate search returned more than twelve qualifying tables for a component."));
  }

  try {
    std::vector<AutoChromaCandidatePair> pairs;
    pairs.reserve(std::min(kMaximumCandidatePairs,
                           cb_candidates->size() * cr_candidates->size()));
    for (const QualifiedComponentCandidate& cb : *cb_candidates) {
      const ChromaCandidateAssessment& cb_assessment =
          candidates.components[0].candidates[cb.candidate_index];
      for (const QualifiedComponentCandidate& cr : *cr_candidates) {
        const ChromaCandidateAssessment& cr_assessment =
            candidates.components[1].candidates[cr.candidate_index];
        if (cb.estimated_cost >
            std::numeric_limits<std::uint64_t>::max() - cr.estimated_cost) {
          return std::unexpected(error(
              AutoChromaErrorCode::numeric_failure,
              "The combined entropy-cost estimate exceeds the supported range."));
        }
        pairs.push_back(AutoChromaCandidatePair{
            .generation_order = pairs.size(),
            .cb_candidate_index = cb.candidate_index,
            .cr_candidate_index = cr.candidate_index,
            .tables = {cb_assessment.table, cr_assessment.table},
            .metrics = {cb_assessment.metrics, cr_assessment.metrics},
            .estimated_entropy_cost =
                cb.estimated_cost + cr.estimated_cost,
            .is_q100 = cb.is_q100 && cr.is_q100,
        });
      }
    }
    if (std::none_of(pairs.begin(), pairs.end(),
                     [](const AutoChromaCandidatePair& pair) {
                       return pair.is_q100;
                     })) {
      return std::unexpected(error(
          AutoChromaErrorCode::missing_q100,
          "The qualified candidate tables do not contain the Q100 pair."));
    }
    return pairs;
  } catch (const std::bad_alloc&) {
    return std::unexpected(error(
        AutoChromaErrorCode::allocation_failure,
        "Unable to allocate the qualified chroma candidate pairs."));
  }
}

std::expected<std::vector<std::size_t>, AutoChromaError>
plan_auto_chroma_trials(std::span<const AutoChromaCandidatePair> pairs,
                        std::size_t maximum_count_only_trials) {
  if (maximum_count_only_trials == 0 ||
      maximum_count_only_trials > kMaximumCountOnlyTrials) {
    return std::unexpected(error(
        AutoChromaErrorCode::invalid_trial_budget,
        "The auto chroma count-only trial budget must be between one and eight."));
  }
  std::size_t q100_index = pairs.size();
  for (std::size_t index = 0; index < pairs.size(); ++index) {
    if (!pairs[index].is_q100) {
      continue;
    }
    if (q100_index != pairs.size()) {
      return std::unexpected(error(
          AutoChromaErrorCode::invalid_candidate_search,
          "The candidate pair list contains more than one Q100 pair."));
    }
    q100_index = index;
  }
  if (q100_index == pairs.size()) {
    return std::unexpected(error(
        AutoChromaErrorCode::missing_q100,
        "The candidate pair list does not contain Q100."));
  }

  std::vector<std::size_t> remaining;
  try {
    remaining.reserve(pairs.size() - 1);
    for (std::size_t index = 0; index < pairs.size(); ++index) {
      if (index != q100_index) {
        remaining.push_back(index);
      }
    }
    std::stable_sort(remaining.begin(), remaining.end(),
                     [pairs](std::size_t left, std::size_t right) {
                       if (pairs[left].estimated_entropy_cost !=
                           pairs[right].estimated_entropy_cost) {
                         return pairs[left].estimated_entropy_cost <
                                pairs[right].estimated_entropy_cost;
                       }
                       return pairs[left].generation_order <
                              pairs[right].generation_order;
                     });
    std::vector<std::size_t> selected;
    selected.reserve(std::min(maximum_count_only_trials, pairs.size()));
    selected.push_back(q100_index);
    for (const std::size_t index : remaining) {
      if (selected.size() == maximum_count_only_trials) {
        break;
      }
      selected.push_back(index);
    }
    return selected;
  } catch (const std::bad_alloc&) {
    return std::unexpected(error(
        AutoChromaErrorCode::allocation_failure,
        "Unable to allocate the deterministic auto chroma trial plan."));
  }
}

std::expected<AutoChromaSelection, AutoChromaError>
select_auto_chroma_candidate(
    std::span<const AutoChromaCandidatePair> pairs,
    std::span<const AutoChromaTrialResult> trials) {
  if (trials.empty() || trials.size() > kMaximumCountOnlyTrials) {
    return std::unexpected(error(
        AutoChromaErrorCode::invalid_trial_results,
        "Auto chroma selection requires one to eight completed count-only trials."));
  }

  std::vector<std::optional<std::uint64_t>> measured_bytes;
  try {
    measured_bytes.resize(pairs.size());
  } catch (const std::bad_alloc&) {
    return std::unexpected(error(
        AutoChromaErrorCode::allocation_failure,
        "Unable to allocate the auto chroma measurement records."));
  }

  std::size_t q100_index = pairs.size();
  for (std::size_t index = 0; index < pairs.size(); ++index) {
    if (!pairs[index].is_q100) {
      continue;
    }
    if (q100_index != pairs.size()) {
      return std::unexpected(error(
          AutoChromaErrorCode::invalid_candidate_search,
          "The candidate pair list contains more than one Q100 pair."));
    }
    q100_index = index;
  }
  if (q100_index == pairs.size()) {
    return std::unexpected(error(
        AutoChromaErrorCode::missing_q100,
        "The candidate pair list does not contain Q100."));
  }

  for (const AutoChromaTrialResult& trial : trials) {
    if (trial.pair_index >= pairs.size() || trial.encoded_bytes == 0 ||
        measured_bytes[trial.pair_index].has_value() ||
        !metrics_are_valid(pairs[trial.pair_index])) {
      return std::unexpected(error(
          AutoChromaErrorCode::invalid_trial_results,
          "An auto chroma count-only result is invalid or duplicated."));
    }
    measured_bytes[trial.pair_index] = trial.encoded_bytes;
  }
  if (!measured_bytes[q100_index].has_value()) {
    return std::unexpected(error(
        AutoChromaErrorCode::invalid_trial_results,
        "Q100 must have a complete count-only measurement before selection."));
  }

  const std::uint64_t q100_bytes = *measured_bytes[q100_index];
  std::uint64_t minimum_bytes = q100_bytes;
  for (const AutoChromaTrialResult& trial : trials) {
    if (trial.pair_index != q100_index && trial.encoded_bytes < q100_bytes) {
      minimum_bytes = std::min(minimum_bytes, trial.encoded_bytes);
    }
  }
  const std::uint64_t maximum_volume_band_bytes =
      volume_band_maximum(minimum_bytes);

  std::vector<std::size_t> volume_band_indices;
  try {
    for (const AutoChromaTrialResult& trial : trials) {
      const bool eligible = trial.pair_index == q100_index ||
                            trial.encoded_bytes < q100_bytes;
      if (eligible && trial.encoded_bytes <= maximum_volume_band_bytes) {
        volume_band_indices.push_back(trial.pair_index);
      }
    }
  } catch (const std::bad_alloc&) {
    return std::unexpected(error(
        AutoChromaErrorCode::allocation_failure,
        "Unable to allocate the auto chroma volume band."));
  }
  if (volume_band_indices.empty()) {
    return std::unexpected(error(
        AutoChromaErrorCode::invalid_trial_results,
        "No eligible auto chroma result belongs to the measured volume band."));
  }

  std::size_t selected_index = volume_band_indices.front();
  for (const std::size_t candidate_index : volume_band_indices) {
    if (is_better_in_volume_band(
            pairs[candidate_index], *measured_bytes[candidate_index],
            pairs[selected_index], *measured_bytes[selected_index])) {
      selected_index = candidate_index;
    }
  }
  return AutoChromaSelection{
      .pair_index = selected_index,
      .minimum_measured_bytes = minimum_bytes,
      .q100_bytes = q100_bytes,
      .volume_band_pair_indices = std::move(volume_band_indices),
  };
}

std::expected<JpegImage, AutoChromaError> make_auto_chroma_candidate_image(
    const JpegImage& metadata_prepared_q100_image,
    const ChromaQuantizationBasis& basis,
    const AutoChromaCandidatePair& pair) {
  const std::uint8_t y_table_id =
      metadata_prepared_q100_image.components[0].quantization_table_id;
  if (y_table_id >= metadata_prepared_q100_image.quantization_tables.size()) {
    return std::unexpected(error(
        AutoChromaErrorCode::invalid_candidate_search,
        "The metadata-prepared Y component references an invalid quantization table."));
  }

  std::array<std::uint8_t, 2> chroma_table_ids{};
  std::size_t next_id = 0;
  for (std::uint8_t table_id = 0;
       table_id < metadata_prepared_q100_image.quantization_tables.size();
       ++table_id) {
    if (table_id == y_table_id) {
      continue;
    }
    if (next_id < chroma_table_ids.size()) {
      chroma_table_ids[next_id++] = table_id;
    }
  }
  if (next_id < chroma_table_ids.size()) {
    return std::unexpected(error(
        AutoChromaErrorCode::invalid_candidate_search,
        "The output has too few quantization table slots for independent chroma tables."));
  }
  if (pair.tables[0].values == pair.tables[1].values) {
    chroma_table_ids[1] = chroma_table_ids[0];
  }

  try {
    JpegImage output = metadata_prepared_q100_image;
    output.info.sampling = JpegSampling::yuv420;
    output.components[0].horizontal_sampling_factor = 2;
    output.components[0].vertical_sampling_factor = 2;

    for (std::size_t index = 0; index < pair.tables.size(); ++index) {
      JpegQuantizationTable table = pair.tables[index];
      table.id = chroma_table_ids[index];
      auto component = quantize_chroma_basis(basis.components[index], table);
      if (!component) {
        return std::unexpected(error(
            AutoChromaErrorCode::quantization_failure,
            "Unable to quantize the selected chroma coefficients: " +
                component.error().message));
      }
      output.components[index + 1] = std::move(*component);
      output.quantization_tables[table.id] = table;
    }

    std::array<bool, 4> table_is_used{};
    for (const JpegComponent& component : output.components) {
      if (component.quantization_table_id >= table_is_used.size()) {
        return std::unexpected(error(
            AutoChromaErrorCode::invalid_candidate_search,
            "An output component references an invalid quantization table."));
      }
      table_is_used[component.quantization_table_id] = true;
    }
    for (std::size_t table_id = 0; table_id < table_is_used.size();
         ++table_id) {
      if (!table_is_used[table_id]) {
        output.quantization_tables[table_id].reset();
      }
    }
    return output;
  } catch (const std::bad_alloc&) {
    return std::unexpected(error(
        AutoChromaErrorCode::allocation_failure,
        "Unable to allocate the selected 4:2:0 candidate image."));
  }
}

}  // namespace jpegtool
