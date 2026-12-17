#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jpegtool/coefficient_compare.hpp"
#include "jpegtool/jpeg_reader.hpp"

namespace jpegtool {

// These values use the EXIF Orientation numbering and describe transforms from
// the stored raster to the transformed raster.
enum class DirectionTransform : std::uint8_t {
  identity = 1,
  flip_horizontal = 2,
  rotate_180 = 3,
  flip_vertical = 4,
  transpose = 5,
  rotate_90_cw = 6,
  transverse = 7,
  rotate_270_cw = 8,
};

[[nodiscard]] constexpr bool direction_transform_is_valid(
    DirectionTransform transform) noexcept {
  const auto value = static_cast<std::uint8_t>(transform);
  return value >= static_cast<std::uint8_t>(DirectionTransform::identity) &&
         value <= static_cast<std::uint8_t>(DirectionTransform::rotate_270_cw);
}

[[nodiscard]] constexpr bool direction_transform_swaps_axes(
    DirectionTransform transform) noexcept {
  const auto value = static_cast<std::uint8_t>(transform);
  return value >= static_cast<std::uint8_t>(DirectionTransform::transpose) &&
         value <= static_cast<std::uint8_t>(DirectionTransform::rotate_270_cw);
}

[[nodiscard]] constexpr std::string_view direction_transform_name(
    DirectionTransform transform) noexcept {
  switch (transform) {
    case DirectionTransform::identity:
      return "identity";
    case DirectionTransform::flip_horizontal:
      return "flip_horizontal";
    case DirectionTransform::rotate_180:
      return "rotate_180";
    case DirectionTransform::flip_vertical:
      return "flip_vertical";
    case DirectionTransform::transpose:
      return "transpose";
    case DirectionTransform::rotate_90_cw:
      return "rotate_90_cw";
    case DirectionTransform::transverse:
      return "transverse";
    case DirectionTransform::rotate_270_cw:
      return "rotate_270_cw";
  }
  return "unknown";
}

enum class DirectionReference { display, stored };

enum class DirectionTransformErrorCode {
  invalid_image_dimensions,
  invalid_exif_metadata,
  invalid_transform,
  misaligned_transform,
  chroma_position_conflict,
  invalid_component_geometry,
  coefficient_overflow,
  plan_image_mismatch,
};

struct DirectionTransformError {
  DirectionTransformErrorCode code{};
  std::string message;
  std::optional<std::uint32_t> actual_edge_size;
  std::optional<std::uint32_t> required_multiple;
  std::optional<std::uint16_t> exif_field_tag;
};

struct ExifOrientationMetadata {
  // Missing Orientation is represented as 1, the EXIF default.
  std::uint16_t orientation{1};
  bool orientation_present{};
  std::optional<std::uint16_t> ycbcr_positioning;
};

struct DirectionRequest {
  DirectionReference reference{DirectionReference::display};
  // Operations are applied in order, each in the coordinate system produced
  // by the previous operation.
  std::vector<DirectionTransform> operations;
};

struct DirectionTransformPlan {
  DirectionTransform transform{DirectionTransform::identity};
  DirectionReference reference{DirectionReference::display};
  std::uint32_t input_width{};
  std::uint32_t input_height{};
  std::uint32_t output_width{};
  std::uint32_t output_height{};
  std::uint16_t source_orientation{1};
};

struct DirectionComparisonError {
  std::optional<DirectionTransformError> transform_error;
  std::optional<CoefficientComparisonError> comparison_error;
};

// Reads EXIF Orientation and YCbCrPositioning without changing marker bytes.
[[nodiscard]] std::expected<ExifOrientationMetadata, DirectionTransformError>
read_exif_orientation_metadata(const JpegImage& image);

// Composes the selected reference frame and ordered operations, then checks
// only the final transform against the input iMCU alignment.
[[nodiscard]] std::expected<DirectionTransformPlan, DirectionTransformError>
plan_direction_transform(const JpegImage& image,
                         const DirectionRequest& request);

// Applies a previously validated plan to visible coefficients and quantization
// tables. Captured marker payloads remain byte-for-byte unchanged for the
// metadata stage to update later.
[[nodiscard]] std::expected<JpegImage, DirectionTransformError>
apply_direction_transform(const JpegImage& image,
                          const DirectionTransformPlan& plan);

[[nodiscard]] std::expected<JpegImage, DirectionTransformError>
transform_jpeg_image(const JpegImage& image,
                     const DirectionRequest& request);

// The request describes the expected mapping from left to right. The right
// image is transformed by the inverse mapping before coefficient comparison.
[[nodiscard]] std::expected<CoefficientComparison, DirectionComparisonError>
compare_coefficients_after_inverse_transform(
    const JpegImage& left, const JpegImage& right,
    const DirectionRequest& left_to_right);

}  // namespace jpegtool
