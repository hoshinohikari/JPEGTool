#include "jpegtool/candidate_search.hpp"

#include <Eigen/Core>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <new>
#include <tuple>
#include <utility>
#include <vector>

namespace jpegtool {
namespace {

constexpr std::size_t kBlockSize = 8;
constexpr std::array<double, 4> kSourceScales{0.125, 0.25, 0.5, 1.0};

using Matrix8d = Eigen::Matrix<double, 8, 8>;

[[nodiscard]] ChromaCandidateSearchError error(
    ChromaCandidateSearchErrorCode code, std::string message) {
  return ChromaCandidateSearchError{.code = code, .message = std::move(message)};
}

[[nodiscard]] const Matrix8d& dct_matrix() {
  static const Matrix8d matrix = [] {
    Matrix8d result;
    constexpr double kPi = 3.141592653589793238462643383279502884;
    const double base_scale = std::sqrt(2.0 / 8.0);
    const double dc_scale = 1.0 / std::sqrt(8.0);
    for (std::size_t frequency = 0; frequency < kBlockSize; ++frequency) {
      for (std::size_t sample = 0; sample < kBlockSize; ++sample) {
        result(static_cast<Eigen::Index>(frequency),
               static_cast<Eigen::Index>(sample)) =
            frequency == 0
                ? dc_scale
                : base_scale * std::cos(
                                    kPi * (static_cast<double>(sample) + 0.5) *
                                    static_cast<double>(frequency) / 8.0);
      }
    }
    return result;
  }();
  return matrix;
}

[[nodiscard]] bool valid_basis(
    const ChromaComponentQuantizationBasis& basis) noexcept {
  if (basis.sample_width == 0 || basis.sample_height == 0) {
    return false;
  }
  const std::uint32_t expected_columns =
      basis.sample_width / 8 + (basis.sample_width % 8 != 0 ? 1u : 0u);
  const std::uint32_t expected_rows =
      basis.sample_height / 8 + (basis.sample_height % 8 != 0 ? 1u : 0u);
  if (basis.block_columns != expected_columns ||
      basis.block_rows != expected_rows) {
    return false;
  }
  const std::uint64_t expected_count =
      static_cast<std::uint64_t>(expected_columns) * expected_rows;
  if (expected_count >
      static_cast<std::uint64_t>(basis.unquantized_blocks.max_size()) ||
      basis.unquantized_blocks.size() != expected_count) {
    return false;
  }
  for (const ChromaDctBlock& block : basis.unquantized_blocks) {
    for (const double coefficient : block) {
      if (!std::isfinite(coefficient)) {
        return false;
      }
    }
  }
  return true;
}

[[nodiscard]] bool valid_table(const JpegQuantizationTable& table) noexcept {
  return std::all_of(table.values.begin(), table.values.end(),
                     [](std::uint16_t step) { return step != 0; });
}

[[nodiscard]] JpegQuantizationTable q100_table(std::uint8_t id) noexcept {
  JpegQuantizationTable table;
  table.id = id;
  table.values.fill(1);
  return table;
}

[[nodiscard]] JpegQuantizationTable scaled_source_table(
    const JpegQuantizationTable& source, double scale) noexcept {
  JpegQuantizationTable table;
  table.id = source.id;
  for (std::size_t index = 0; index < source.values.size(); ++index) {
    const double rounded =
        std::floor(static_cast<double>(source.values[index]) * scale + 0.5);
    table.values[index] = static_cast<std::uint16_t>(
        std::clamp(rounded, 1.0, 255.0));
  }
  return table;
}

[[nodiscard]] std::expected<std::int16_t, ChromaCandidateSearchError>
quantize_coefficient(double coefficient, std::uint16_t step) {
  const double scaled = coefficient / static_cast<double>(step);
  if (!std::isfinite(scaled)) {
    return std::unexpected(error(ChromaCandidateSearchErrorCode::numeric_failure,
                                 "Candidate quantization produced a non-finite coefficient."));
  }
  const double magnitude = std::floor(std::abs(scaled) + 0.5);
  if (magnitude > static_cast<double>(std::numeric_limits<std::int16_t>::max()) +
                      (std::signbit(scaled) ? 1.0 : 0.0)) {
    return std::unexpected(error(
        ChromaCandidateSearchErrorCode::coefficient_overflow,
        "A candidate coefficient exceeds the JPEG coefficient range."));
  }
  const double signed_value = std::signbit(scaled) ? -magnitude : magnitude;
  if (signed_value < std::numeric_limits<std::int16_t>::min() ||
      signed_value > std::numeric_limits<std::int16_t>::max()) {
    return std::unexpected(error(
        ChromaCandidateSearchErrorCode::coefficient_overflow,
        "A candidate coefficient exceeds the JPEG coefficient range."));
  }
  return static_cast<std::int16_t>(signed_value);
}

[[nodiscard]] std::expected<ChromaCandidateErrorMetrics,
                            ChromaCandidateSearchError>
measure_candidate(const ChromaComponentQuantizationBasis& basis,
                  const JpegQuantizationTable& table,
                  const ChromaCandidateSearchLimits& limits) {
  const Matrix8d& matrix = dct_matrix();
  double squared_error = 0.0;
  double q100_squared_error = 0.0;
  double maximum_sample_increment = -std::numeric_limits<double>::infinity();
  double maximum_block_increment = -std::numeric_limits<double>::infinity();
  std::uint64_t visible_sample_count = 0;

  for (std::uint32_t block_y = 0; block_y < basis.block_rows; ++block_y) {
    for (std::uint32_t block_x = 0; block_x < basis.block_columns; ++block_x) {
      const std::size_t block_index =
          static_cast<std::size_t>(block_y) * basis.block_columns + block_x;
      const ChromaDctBlock& unquantized = basis.unquantized_blocks[block_index];
      Matrix8d target_coefficients;
      Matrix8d q100_coefficients;
      Matrix8d candidate_coefficients;
      for (std::size_t row = 0; row < kBlockSize; ++row) {
        for (std::size_t column = 0; column < kBlockSize; ++column) {
          const std::size_t coefficient_index = row * kBlockSize + column;
          const double coefficient = unquantized[coefficient_index];
          target_coefficients(static_cast<Eigen::Index>(row),
                              static_cast<Eigen::Index>(column)) = coefficient;
          auto q100 = quantize_coefficient(coefficient, 1);
          if (!q100) {
            return std::unexpected(q100.error());
          }
          auto quantized = quantize_coefficient(
              coefficient, table.values[coefficient_index]);
          if (!quantized) {
            return std::unexpected(quantized.error());
          }
          q100_coefficients(static_cast<Eigen::Index>(row),
                            static_cast<Eigen::Index>(column)) = *q100;
          candidate_coefficients(static_cast<Eigen::Index>(row),
                                 static_cast<Eigen::Index>(column)) =
              static_cast<double>(*quantized) *
              static_cast<double>(table.values[coefficient_index]);
        }
      }
      Matrix8d q100_samples;
      Matrix8d candidate_samples;
      Matrix8d target_samples;
      target_samples.noalias() = matrix.transpose() * target_coefficients * matrix;
      q100_samples.noalias() = matrix.transpose() * q100_coefficients * matrix;
      candidate_samples.noalias() = matrix.transpose() * candidate_coefficients * matrix;

      const std::uint32_t visible_height = std::min(
          static_cast<std::uint32_t>(kBlockSize),
          basis.sample_height - block_y * static_cast<std::uint32_t>(kBlockSize));
      const std::uint32_t visible_width = std::min(
          static_cast<std::uint32_t>(kBlockSize),
          basis.sample_width - block_x * static_cast<std::uint32_t>(kBlockSize));
      double q100_block_maximum = 0.0;
      double candidate_block_maximum = 0.0;
      for (std::uint32_t sample_y = 0; sample_y < visible_height; ++sample_y) {
        for (std::uint32_t sample_x = 0; sample_x < visible_width; ++sample_x) {
          const Eigen::Index y = static_cast<Eigen::Index>(sample_y);
          const Eigen::Index x = static_cast<Eigen::Index>(sample_x);
          const double reference = target_samples(y, x);
          const double q100_error = std::abs(q100_samples(y, x) - reference);
          const double candidate_error =
              std::abs(candidate_samples(y, x) - reference);
          if (!std::isfinite(reference) || !std::isfinite(q100_error) ||
              !std::isfinite(candidate_error)) {
            return std::unexpected(error(
                ChromaCandidateSearchErrorCode::numeric_failure,
                "Candidate IDCT produced a non-finite sample."));
          }
          squared_error += candidate_error * candidate_error;
          q100_squared_error += q100_error * q100_error;
          maximum_sample_increment = std::max(
              maximum_sample_increment, candidate_error - q100_error);
          q100_block_maximum = std::max(q100_block_maximum, q100_error);
          candidate_block_maximum =
              std::max(candidate_block_maximum, candidate_error);
          ++visible_sample_count;
        }
      }
      maximum_block_increment = std::max(
          maximum_block_increment,
          candidate_block_maximum - q100_block_maximum);
    }
  }

  if (visible_sample_count == 0 || !std::isfinite(squared_error) ||
      !std::isfinite(q100_squared_error)) {
    return std::unexpected(error(ChromaCandidateSearchErrorCode::numeric_failure,
                                 "Candidate error metrics are not finite."));
  }
  const double inverse_count = 1.0 / static_cast<double>(visible_sample_count);
  ChromaCandidateErrorMetrics metrics{
      .rmse = std::sqrt(squared_error * inverse_count),
      .q100_rmse = std::sqrt(q100_squared_error * inverse_count),
      .maximum_block_error_increment = maximum_block_increment,
      .maximum_sample_error_increment = maximum_sample_increment,
  };
  if (!std::isfinite(metrics.rmse) || !std::isfinite(metrics.q100_rmse) ||
      !std::isfinite(metrics.maximum_block_error_increment) ||
      !std::isfinite(metrics.maximum_sample_error_increment)) {
    return std::unexpected(error(ChromaCandidateSearchErrorCode::numeric_failure,
                                 "Candidate error metrics are not finite."));
  }
  (void)limits;
  return metrics;
}

[[nodiscard]] bool qualifies(const ChromaCandidateErrorMetrics& metrics,
                             const ChromaCandidateSearchLimits& limits) noexcept {
  return metrics.rmse <= metrics.q100_rmse + limits.rmse_slack &&
         metrics.maximum_block_error_increment <= limits.block_max_slack &&
         metrics.maximum_sample_error_increment <=
             *limits.sample_error_increment_limit;
}

struct Interval {
  double left_scale{};
  double right_scale{};
  std::size_t left_candidate{};
  std::size_t right_candidate{};
  std::size_t depth{};
};

[[nodiscard]] bool same_values(const JpegQuantizationTable& left,
                               const JpegQuantizationTable& right) noexcept {
  return left.values == right.values;
}

[[nodiscard]] ChromaCandidateSource source_scale(double scale) noexcept {
  return ChromaCandidateSource{
      .kind = ChromaCandidateSourceKind::source_scale,
      .scale = scale,
      .quality = 0,
  };
}

[[nodiscard]] std::expected<ChromaComponentCandidateSearch,
                            ChromaCandidateSearchError>
search_component(const ChromaComponentQuantizationBasis& basis,
                 const JpegQuantizationTable& source_table,
                 const ChromaCandidateSearchLimits& limits) {
  ChromaComponentCandidateSearch result;
  const auto insert = [&](JpegQuantizationTable candidate_table,
                          ChromaCandidateSource source,
                          ChromaComponentCandidateSearch& output)
      -> std::expected<std::pair<std::size_t, bool>, ChromaCandidateSearchError> {
    for (std::size_t index = 0; index < output.candidates.size(); ++index) {
      if (same_values(output.candidates[index].table, candidate_table)) {
        output.candidates[index].sources.push_back(source);
        return std::pair{index, false};
      }
    }
    auto metrics = measure_candidate(basis, candidate_table, limits);
    if (!metrics) {
      return std::unexpected(metrics.error());
    }
    const bool accepted = qualifies(*metrics, limits);
    output.candidates.push_back(ChromaCandidateAssessment{
        .table = std::move(candidate_table),
        .sources = {source},
        .metrics = *metrics,
        .qualifies = accepted,
    });
    return std::pair{output.candidates.size() - 1, true};
  };

  auto q100 = insert(
      q100_table(source_table.id),
      ChromaCandidateSource{.kind = ChromaCandidateSourceKind::q100,
                            .scale = 0.0,
                            .quality = 100},
      result);
  if (!q100) {
    return std::unexpected(q100.error());
  }

  std::vector<std::pair<double, std::size_t>> scale_points;
  scale_points.reserve(12);
  for (const double scale : kSourceScales) {
    auto candidate = insert(scaled_source_table(source_table, scale),
                            source_scale(scale), result);
    if (!candidate) {
      return std::unexpected(candidate.error());
    }
    scale_points.emplace_back(scale, candidate->first);
  }

  for (const std::uint8_t quality : {std::uint8_t{99}, std::uint8_t{98}}) {
    auto table = standard_chroma_quantization_table(quality, source_table.id);
    if (!table) {
      return std::unexpected(error(
          ChromaCandidateSearchErrorCode::invalid_quantization_table,
          table.error().message));
    }
    auto candidate = insert(
        std::move(*table),
        ChromaCandidateSource{
            .kind = ChromaCandidateSourceKind::standard_quality,
            .scale = 0.0,
            .quality = quality,
        },
        result);
    if (!candidate) {
      return std::unexpected(candidate.error());
    }
  }
  result.initial_candidate_count = result.candidates.size();

  std::vector<Interval> intervals;
  intervals.reserve(16);
  for (std::size_t index = 1; index < scale_points.size(); ++index) {
    intervals.push_back(Interval{
        .left_scale = scale_points[index - 1].first,
        .right_scale = scale_points[index].first,
        .left_candidate = scale_points[index - 1].second,
        .right_candidate = scale_points[index].second,
        .depth = 0,
    });
  }

  while (result.refined_candidate_count < 5 && !intervals.empty()) {
    std::sort(intervals.begin(), intervals.end(), [&](const Interval& left,
                                                       const Interval& right) {
      const bool left_mixed =
          result.candidates[left.left_candidate].qualifies !=
          result.candidates[left.right_candidate].qualifies;
      const bool right_mixed =
          result.candidates[right.left_candidate].qualifies !=
          result.candidates[right.right_candidate].qualifies;
      return std::tuple{left.depth, !left_mixed,
                        -(left.right_scale - left.left_scale), left.left_scale} <
             std::tuple{right.depth, !right_mixed,
                        -(right.right_scale - right.left_scale), right.left_scale};
    });

    std::vector<Interval> next_intervals;
    next_intervals.reserve(intervals.size() * 2);
    for (const Interval& interval : intervals) {
      if (result.refined_candidate_count >= 5) {
        next_intervals.push_back(interval);
        continue;
      }
      const JpegQuantizationTable left_table =
          scaled_source_table(source_table, interval.left_scale);
      const JpegQuantizationTable right_table =
          scaled_source_table(source_table, interval.right_scale);
      if (same_values(left_table, right_table)) {
        continue;
      }
      const double middle_scale = std::midpoint(interval.left_scale,
                                                interval.right_scale);
      if (middle_scale == interval.left_scale ||
          middle_scale == interval.right_scale) {
        continue;
      }
      auto middle = insert(scaled_source_table(source_table, middle_scale),
                           source_scale(middle_scale), result);
      if (!middle) {
        return std::unexpected(middle.error());
      }
      if (middle->second) {
        ++result.refined_candidate_count;
      }
      next_intervals.push_back(Interval{
          .left_scale = interval.left_scale,
          .right_scale = middle_scale,
          .left_candidate = interval.left_candidate,
          .right_candidate = middle->first,
          .depth = interval.depth + 1,
      });
      next_intervals.push_back(Interval{
          .left_scale = middle_scale,
          .right_scale = interval.right_scale,
          .left_candidate = middle->first,
          .right_candidate = interval.right_candidate,
          .depth = interval.depth + 1,
      });
    }
    intervals = std::move(next_intervals);
  }
  return result;
}

}  // namespace

std::expected<ChromaCandidateSearchResult, ChromaCandidateSearchError>
search_chroma_candidates(
    const ChromaQuantizationBasis& basis,
    const std::array<JpegQuantizationTable, 2>& source_tables,
    const ChromaCandidateSearchLimits& limits) {
  if (!std::isfinite(limits.rmse_slack) || limits.rmse_slack < 0.0 ||
      !std::isfinite(limits.block_max_slack) || limits.block_max_slack < 0.0 ||
      !limits.sample_error_increment_limit.has_value() ||
      !std::isfinite(*limits.sample_error_increment_limit) ||
      *limits.sample_error_increment_limit < 0.0) {
    return std::unexpected(error(
        ChromaCandidateSearchErrorCode::invalid_limits,
        "Candidate limits must be finite, non-negative, and include the sample error threshold."));
  }
  for (std::size_t index = 0; index < basis.components.size(); ++index) {
    if (!valid_basis(basis.components[index])) {
      return std::unexpected(error(
          ChromaCandidateSearchErrorCode::invalid_basis,
          "Candidate search requires complete finite visible component DCT blocks."));
    }
    if (!valid_table(source_tables[index])) {
      return std::unexpected(error(
          ChromaCandidateSearchErrorCode::invalid_quantization_table,
          "Candidate search source tables must contain only positive entries."));
    }
  }

  try {
    ChromaCandidateSearchResult result;
    for (std::size_t component = 0; component < basis.components.size();
         ++component) {
      auto searched = search_component(basis.components[component],
                                       source_tables[component], limits);
      if (!searched) {
        return std::unexpected(searched.error());
      }
      result.components[component] = std::move(*searched);
    }
    return result;
  } catch (const std::bad_alloc&) {
    return std::unexpected(error(
        ChromaCandidateSearchErrorCode::allocation_failure,
        "Unable to allocate candidate search results."));
  }
}

std::expected<ChromaCandidateErrorMetrics, ChromaCandidateSearchError>
measure_chroma_candidate_error(
    const ChromaComponentQuantizationBasis& basis,
    const JpegQuantizationTable& table) {
  if (!valid_basis(basis)) {
    return std::unexpected(error(
        ChromaCandidateSearchErrorCode::invalid_basis,
        "Candidate error measurement requires complete finite visible DCT blocks."));
  }
  if (!valid_table(table)) {
    return std::unexpected(error(
        ChromaCandidateSearchErrorCode::invalid_quantization_table,
        "Candidate error measurement requires a positive quantization table."));
  }
  const ChromaCandidateSearchLimits limits{
      .rmse_slack = 0.0,
      .block_max_slack = 0.0,
      .sample_error_increment_limit = 0.0,
  };
  return measure_candidate(basis, table, limits);
}

}  // namespace jpegtool
