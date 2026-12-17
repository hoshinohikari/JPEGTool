#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <vector>

#include "jpegtool/jpeg_reader.hpp"

namespace jpegtool {

enum class CoefficientIncomparableReason {
  image_dimensions_mismatch,
  component_id_mismatch,
  sampling_grid_mismatch,
  sample_dimensions_mismatch,
  block_grid_mismatch,
};

enum class CoefficientComparisonErrorCode {
  invalid_image_dimensions,
  invalid_component_geometry,
  effective_block_count_mismatch,
  missing_quantization_table,
};

struct CoefficientComparisonError {
  CoefficientComparisonErrorCode code{};
  bool is_right_image{};
  std::uint8_t component_index{};
  std::string message;
};

struct CoefficientDifference {
  std::uint32_t block_x{};
  std::uint32_t block_y{};
  std::uint8_t frequency_u{};
  std::uint8_t frequency_v{};
  std::int16_t left_value{};
  std::int16_t right_value{};
};

struct QuantizationTableDifference {
  std::uint8_t frequency_u{};
  std::uint8_t frequency_v{};
  std::uint16_t left_value{};
  std::uint16_t right_value{};
};

struct QuantizationTableComparison {
  std::uint32_t differing_entry_count{};
  std::optional<QuantizationTableDifference> first_difference;
};

struct ComponentCoefficientComparison {
  std::uint8_t component_id{};
  bool coefficients_comparable{};
  // Empty when the coefficient grids cannot be aligned.
  std::optional<std::uint64_t> differing_coefficient_count;
  std::optional<CoefficientDifference> first_difference;
  std::vector<CoefficientIncomparableReason> incomparable_reasons;
  // Quantization tables are compared by their 64 values, not by table ID.
  std::optional<QuantizationTableComparison> quantization_table;
};

enum class IccProfileComparisonStatus { identical, different, unavailable };

struct IccProfileComparison {
  // Identity is byte-exact after APP2 fragments are reassembled by sequence.
  // Two images with no ICC profile have identical profile identity.
  IccProfileComparisonStatus status{IccProfileComparisonStatus::identical};
  std::optional<std::string> left_unavailable_reason;
  std::optional<std::string> right_unavailable_reason;
};

struct CoefficientComparison {
  bool image_dimensions_match{};
  std::array<ComponentCoefficientComparison, 3> components;
  IccProfileComparison icc_profile;
};

// Compares two already-read JPEG values. This function performs no file I/O,
// does not compare MCU padding, and does not apply orientation transforms.
[[nodiscard]] std::expected<CoefficientComparison,
                            CoefficientComparisonError>
compare_coefficients(const JpegImage& left, const JpegImage& right);

}  // namespace jpegtool
