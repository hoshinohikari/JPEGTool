#include "jpegtool/coefficient_compare.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace jpegtool {
namespace {

constexpr std::array<std::uint8_t, 11> kIccProfileSignature{
    'I', 'C', 'C', '_', 'P', 'R', 'O', 'F', 'I', 'L', 'E'};

std::uint32_t blocks_for_samples(std::uint32_t samples) {
  return samples / 8 + static_cast<std::uint32_t>(samples % 8 != 0);
}

std::optional<CoefficientComparisonError> validate_image(
    const JpegImage& image, bool is_right_image) {
  if (image.info.width == 0 || image.info.height == 0) {
    return CoefficientComparisonError{
        .code = CoefficientComparisonErrorCode::invalid_image_dimensions,
        .is_right_image = is_right_image,
        .component_index = 0,
        .message = "JPEG image dimensions must be non-zero.",
    };
  }

  for (std::size_t index = 0; index < image.components.size(); ++index) {
    const auto& component = image.components[index];
    std::uint32_t expected_sample_width = image.info.width;
    std::uint32_t expected_sample_height = image.info.height;
    std::uint8_t expected_horizontal_factor = 1;
    std::uint8_t expected_vertical_factor = 1;
    if (image.info.sampling == JpegSampling::yuv420) {
      if (index == 0) {
        expected_horizontal_factor = 2;
        expected_vertical_factor = 2;
      } else {
        expected_sample_width =
            image.info.width / 2 + image.info.width % 2;
        expected_sample_height =
            image.info.height / 2 + image.info.height % 2;
      }
    } else if (image.info.sampling != JpegSampling::yuv444) {
      return CoefficientComparisonError{
          .code = CoefficientComparisonErrorCode::invalid_component_geometry,
          .is_right_image = is_right_image,
          .component_index = static_cast<std::uint8_t>(index),
          .message = "JPEG sampling mode is not supported by the reader.",
      };
    }
    if (component.sample_width == 0 || component.sample_height == 0 ||
        component.sample_width != expected_sample_width ||
        component.sample_height != expected_sample_height ||
        component.horizontal_sampling_factor != expected_horizontal_factor ||
        component.vertical_sampling_factor != expected_vertical_factor ||
        component.block_columns != blocks_for_samples(component.sample_width) ||
        component.block_rows != blocks_for_samples(component.sample_height)) {
      return CoefficientComparisonError{
          .code = CoefficientComparisonErrorCode::invalid_component_geometry,
          .is_right_image = is_right_image,
          .component_index = static_cast<std::uint8_t>(index),
          .message = "Component sample dimensions and effective block grid "
                     "are inconsistent.",
      };
    }

    const std::uint64_t expected_blocks =
        static_cast<std::uint64_t>(component.block_columns) *
        component.block_rows;
    if (expected_blocks != component.blocks.size()) {
      return CoefficientComparisonError{
          .code =
              CoefficientComparisonErrorCode::effective_block_count_mismatch,
          .is_right_image = is_right_image,
          .component_index = static_cast<std::uint8_t>(index),
          .message = "Component block data must contain exactly the effective "
                     "blocks in its visible grid.",
      };
    }

    const std::size_t table_id = component.quantization_table_id;
    if (table_id >= image.quantization_tables.size() ||
        !image.quantization_tables[table_id].has_value()) {
      return CoefficientComparisonError{
          .code =
              CoefficientComparisonErrorCode::missing_quantization_table,
          .is_right_image = is_right_image,
          .component_index = static_cast<std::uint8_t>(index),
          .message = "Component references a missing quantization table.",
      };
    }
  }
  return std::nullopt;
}

QuantizationTableComparison compare_tables(const JpegImage& left,
                                           const JpegComponent& left_component,
                                           const JpegImage& right,
                                           const JpegComponent& right_component) {
  const auto& left_table =
      *left.quantization_tables[left_component.quantization_table_id];
  const auto& right_table =
      *right.quantization_tables[right_component.quantization_table_id];

  QuantizationTableComparison result;
  for (std::size_t index = 0; index < left_table.values.size(); ++index) {
    if (left_table.values[index] == right_table.values[index]) {
      continue;
    }

    ++result.differing_entry_count;
    if (!result.first_difference.has_value()) {
      result.first_difference = QuantizationTableDifference{
          .frequency_u = static_cast<std::uint8_t>(index % 8),
          .frequency_v = static_cast<std::uint8_t>(index / 8),
          .left_value = left_table.values[index],
          .right_value = right_table.values[index],
      };
    }
  }
  return result;
}

std::expected<std::optional<std::vector<std::uint8_t>>, std::string>
read_icc_profile(const std::vector<JpegMarker>& markers) {
  std::array<std::optional<std::vector<std::uint8_t>>, 256> fragments;
  std::optional<std::uint8_t> declared_fragment_count;
  bool saw_icc_segment = false;

  for (const auto& marker : markers) {
    if (marker.code != 0xE2 ||
        marker.data.size() < kIccProfileSignature.size() ||
        !std::equal(kIccProfileSignature.begin(), kIccProfileSignature.end(),
                    marker.data.begin())) {
      continue;
    }

    if (marker.data.size() == kIccProfileSignature.size()) {
      saw_icc_segment = true;
      return std::unexpected("ICC APP2 segment is missing its fragment header.");
    }
    if (marker.data[kIccProfileSignature.size()] != 0) {
      continue;
    }

    saw_icc_segment = true;
    constexpr std::size_t kIccFragmentHeaderSize = 14;
    if (marker.data.size() < kIccFragmentHeaderSize) {
      return std::unexpected("ICC APP2 segment is missing its fragment header.");
    }
    if (marker.original_data_length != marker.data.size()) {
      return std::unexpected("ICC APP2 segment payload is incomplete.");
    }

    const std::uint8_t sequence = marker.data[12];
    const std::uint8_t fragment_count = marker.data[13];
    if (sequence == 0 || fragment_count == 0 || sequence > fragment_count) {
      return std::unexpected("ICC APP2 segment has an invalid fragment number.");
    }
    if (declared_fragment_count.has_value() &&
        *declared_fragment_count != fragment_count) {
      return std::unexpected("ICC APP2 segments declare conflicting fragment counts.");
    }
    declared_fragment_count = fragment_count;

    if (fragments[sequence].has_value()) {
      return std::unexpected("ICC APP2 profile contains a duplicate fragment.");
    }
    fragments[sequence].emplace(marker.data.begin() + kIccFragmentHeaderSize,
                                marker.data.end());
  }

  if (!saw_icc_segment) {
    return std::optional<std::vector<std::uint8_t>>{};
  }
  if (!declared_fragment_count.has_value()) {
    return std::unexpected("ICC profile has no valid fragment header.");
  }

  std::size_t profile_size = 0;
  for (std::uint16_t sequence = 1; sequence <= *declared_fragment_count;
       ++sequence) {
    if (!fragments[sequence].has_value()) {
      return std::unexpected("ICC profile is missing a fragment.");
    }
    if (fragments[sequence]->size() >
        std::numeric_limits<std::size_t>::max() - profile_size) {
      return std::unexpected("ICC profile size overflows the addressable range.");
    }
    profile_size += fragments[sequence]->size();
  }

  std::vector<std::uint8_t> profile;
  profile.reserve(profile_size);
  for (std::uint16_t sequence = 1; sequence <= *declared_fragment_count;
       ++sequence) {
    const auto& fragment = *fragments[sequence];
    profile.insert(profile.end(), fragment.begin(), fragment.end());
  }
  return std::optional<std::vector<std::uint8_t>>{std::move(profile)};
}

IccProfileComparison compare_icc_profiles(const JpegImage& left,
                                         const JpegImage& right) {
  const auto left_profile = read_icc_profile(left.markers);
  const auto right_profile = read_icc_profile(right.markers);
  if (!left_profile.has_value() || !right_profile.has_value()) {
    return IccProfileComparison{
        .status = IccProfileComparisonStatus::unavailable,
        .left_unavailable_reason = left_profile.has_value()
                                       ? std::nullopt
                                       : std::optional<std::string>{
                                             left_profile.error()},
        .right_unavailable_reason = right_profile.has_value()
                                        ? std::nullopt
                                        : std::optional<std::string>{
                                              right_profile.error()},
    };
  }

  const auto& left_data = *left_profile;
  const auto& right_data = *right_profile;
  if (!left_data.has_value() && !right_data.has_value()) {
    return IccProfileComparison{.status =
                                    IccProfileComparisonStatus::identical};
  }
  if (!left_data.has_value() || !right_data.has_value()) {
    return IccProfileComparison{.status =
                                    IccProfileComparisonStatus::different};
  }
  return IccProfileComparison{
      .status = *left_data == *right_data
                    ? IccProfileComparisonStatus::identical
                    : IccProfileComparisonStatus::different,
  };
}

void compare_component_blocks(const JpegComponent& left,
                              const JpegComponent& right,
                              ComponentCoefficientComparison& result) {
  result.coefficients_comparable = true;
  std::uint64_t difference_count = 0;
  for (std::size_t block_index = 0; block_index < left.blocks.size();
       ++block_index) {
    const auto& left_block = left.blocks[block_index];
    const auto& right_block = right.blocks[block_index];
    for (std::size_t frequency_index = 0;
         frequency_index < left_block.size(); ++frequency_index) {
      if (left_block[frequency_index] == right_block[frequency_index]) {
        continue;
      }

      ++difference_count;
      if (!result.first_difference.has_value()) {
        result.first_difference = CoefficientDifference{
            .block_x = static_cast<std::uint32_t>(block_index % left.block_columns),
            .block_y = static_cast<std::uint32_t>(block_index / left.block_columns),
            .frequency_u = static_cast<std::uint8_t>(frequency_index % 8),
            .frequency_v = static_cast<std::uint8_t>(frequency_index / 8),
            .left_value = left_block[frequency_index],
            .right_value = right_block[frequency_index],
        };
      }
    }
  }
  result.differing_coefficient_count = difference_count;
}

}  // namespace

std::expected<CoefficientComparison, CoefficientComparisonError>
compare_coefficients(const JpegImage& left, const JpegImage& right) {
  if (auto error = validate_image(left, false); error.has_value()) {
    return std::unexpected(std::move(*error));
  }
  if (auto error = validate_image(right, true); error.has_value()) {
    return std::unexpected(std::move(*error));
  }

  CoefficientComparison result;
  result.image_dimensions_match = left.info.width == right.info.width &&
                                  left.info.height == right.info.height;
  for (std::size_t index = 0; index < result.components.size(); ++index) {
    const auto& left_component = left.components[index];
    const auto& right_component = right.components[index];
    auto& component_result = result.components[index];
    component_result.component_id = left_component.component_id;

    if (!result.image_dimensions_match) {
      component_result.incomparable_reasons.push_back(
          CoefficientIncomparableReason::image_dimensions_mismatch);
    }
    if (left_component.component_id != right_component.component_id) {
      component_result.incomparable_reasons.push_back(
          CoefficientIncomparableReason::component_id_mismatch);
    } else {
      component_result.quantization_table =
          compare_tables(left, left_component, right, right_component);
    }

    if (index != 0 &&
        (left.info.sampling != right.info.sampling ||
         left_component.horizontal_sampling_factor !=
             right_component.horizontal_sampling_factor ||
         left_component.vertical_sampling_factor !=
             right_component.vertical_sampling_factor)) {
      component_result.incomparable_reasons.push_back(
          CoefficientIncomparableReason::sampling_grid_mismatch);
    }
    if (left_component.sample_width != right_component.sample_width ||
        left_component.sample_height != right_component.sample_height) {
      component_result.incomparable_reasons.push_back(
          CoefficientIncomparableReason::sample_dimensions_mismatch);
    }
    if (left_component.block_columns != right_component.block_columns ||
        left_component.block_rows != right_component.block_rows) {
      component_result.incomparable_reasons.push_back(
          CoefficientIncomparableReason::block_grid_mismatch);
    }

    if (component_result.incomparable_reasons.empty()) {
      compare_component_blocks(left_component, right_component,
                               component_result);
    }
  }
  result.icc_profile = compare_icc_profiles(left, right);
  return result;
}

}  // namespace jpegtool
