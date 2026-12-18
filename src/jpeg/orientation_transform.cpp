#include "jpegtool/orientation_transform.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>

namespace jpegtool {
namespace {

constexpr std::array<std::uint8_t, 6> kExifSignature{'E', 'x', 'i', 'f', 0, 0};
constexpr std::uint16_t kOrientationTag = 0x0112;
constexpr std::uint16_t kYcbcrPositioningTag = 0x0213;

struct Matrix {
  std::int8_t xx;
  std::int8_t xy;
  std::int8_t yx;
  std::int8_t yy;

  friend bool operator==(const Matrix&, const Matrix&) = default;
};

constexpr std::array<Matrix, 8> kTransformMatrices{{
    {1, 0, 0, 1},    // 1: identity
    {-1, 0, 0, 1},   // 2: horizontal reflection
    {-1, 0, 0, -1},  // 3: half turn
    {1, 0, 0, -1},   // 4: vertical reflection
    {0, 1, 1, 0},    // 5: main-diagonal transpose
    {0, -1, 1, 0},   // 6: clockwise quarter turn
    {0, -1, -1, 0},  // 7: anti-diagonal transverse
    {0, 1, -1, 0},   // 8: counter-clockwise quarter turn
}};

DirectionTransformError make_error(DirectionTransformErrorCode code,
                                   std::string message,
                                   std::optional<std::uint16_t> tag = {}) {
  return DirectionTransformError{.code = code,
                                 .message = std::move(message),
                                 .exif_field_tag = tag};
}

bool fits(std::size_t size, std::size_t offset, std::size_t count) {
  return offset <= size && count <= size - offset;
}

std::optional<std::uint16_t> read_u16(std::span<const std::uint8_t> data,
                                     std::size_t offset, bool little_endian) {
  if (!fits(data.size(), offset, 2)) {
    return std::nullopt;
  }
  if (little_endian) {
    return static_cast<std::uint16_t>(data[offset]) |
           static_cast<std::uint16_t>(data[offset + 1] << 8);
  }
  return static_cast<std::uint16_t>(data[offset] << 8) |
         static_cast<std::uint16_t>(data[offset + 1]);
}

std::optional<std::uint32_t> read_u32(std::span<const std::uint8_t> data,
                                     std::size_t offset, bool little_endian) {
  if (!fits(data.size(), offset, 4)) {
    return std::nullopt;
  }
  if (little_endian) {
    return static_cast<std::uint32_t>(data[offset]) |
           (static_cast<std::uint32_t>(data[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(data[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(data[offset + 3]) << 24);
  }
  return (static_cast<std::uint32_t>(data[offset]) << 24) |
         (static_cast<std::uint32_t>(data[offset + 1]) << 16) |
         (static_cast<std::uint32_t>(data[offset + 2]) << 8) |
         static_cast<std::uint32_t>(data[offset + 3]);
}

struct ParsedExifFields {
  std::optional<std::uint16_t> orientation;
  std::optional<std::uint16_t> ycbcr_positioning;
};

std::expected<ParsedExifFields, DirectionTransformError> parse_exif_segment(
    const JpegMarker& marker) {
  if (marker.original_data_length != marker.data.size()) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::invalid_exif_metadata,
        "EXIF APP1 payload length does not match the captured bytes."));
  }
  const std::span<const std::uint8_t> payload(marker.data);
  if (!fits(payload.size(), kExifSignature.size(), 8)) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::invalid_exif_metadata,
        "EXIF TIFF header is truncated."));
  }

  const std::size_t tiff_start = kExifSignature.size();
  const auto tiff = payload.subspan(tiff_start);
  const bool little_endian = tiff[0] == 'I' && tiff[1] == 'I';
  const bool big_endian = tiff[0] == 'M' && tiff[1] == 'M';
  if (!little_endian && !big_endian) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::invalid_exif_metadata,
        "EXIF TIFF byte order is invalid."));
  }
  if (read_u16(tiff, 2, little_endian) != 42) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::invalid_exif_metadata,
        "EXIF TIFF magic value is invalid."));
  }
  const auto ifd_offset = read_u32(tiff, 4, little_endian);
  if (!ifd_offset || *ifd_offset < 8 || *ifd_offset > tiff.size() ||
      !fits(tiff.size(), *ifd_offset, 2)) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::invalid_exif_metadata,
        "EXIF IFD0 offset is outside the TIFF payload."));
  }

  const auto entry_count = read_u16(tiff, *ifd_offset, little_endian);
  if (!entry_count) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::invalid_exif_metadata,
        "EXIF IFD0 entry count is truncated."));
  }
  const std::size_t entries_start = static_cast<std::size_t>(*ifd_offset) + 2;
  const std::size_t entries_size = static_cast<std::size_t>(*entry_count) * 12;
  if (!fits(tiff.size(), entries_start, entries_size + 4)) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::invalid_exif_metadata,
        "EXIF IFD0 entries are truncated."));
  }

  ParsedExifFields fields;
  for (std::size_t i = 0; i < *entry_count; ++i) {
    const std::size_t entry = entries_start + i * 12;
    const auto tag = read_u16(tiff, entry, little_endian);
    if (!tag || (*tag != kOrientationTag && *tag != kYcbcrPositioningTag)) {
      continue;
    }
    const auto type = read_u16(tiff, entry + 2, little_endian);
    const auto count = read_u32(tiff, entry + 4, little_endian);
    std::optional<std::uint32_t> value;
    if (type == 3) {
      value = read_u16(tiff, entry + 8, little_endian);
    } else if (*tag == kOrientationTag && type == 9) {
      value = read_u32(tiff, entry + 8, little_endian);
    }
    if (count != 1 || !value || *value > 65535) {
      return std::unexpected(make_error(
          DirectionTransformErrorCode::invalid_exif_metadata,
          "EXIF orientation or YCbCrPositioning has an unsupported type or count.",
          *tag));
    }

    auto& target = *tag == kOrientationTag ? fields.orientation
                                           : fields.ycbcr_positioning;
    if (target.has_value() && *target != *value) {
      return std::unexpected(make_error(
          DirectionTransformErrorCode::invalid_exif_metadata,
          "EXIF contains conflicting values for a direction field.", *tag));
    }
    target = static_cast<std::uint16_t>(*value);
  }

  if (fields.orientation.has_value() &&
      (*fields.orientation < 1 || *fields.orientation > 8)) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::invalid_exif_metadata,
        "EXIF Orientation must be in the range 1 through 8.",
        kOrientationTag));
  }
  if (fields.ycbcr_positioning.has_value() &&
      (*fields.ycbcr_positioning < 1 || *fields.ycbcr_positioning > 2)) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::invalid_exif_metadata,
        "EXIF YCbCrPositioning must be 1 (centered) or 2 (co-sited).",
        kYcbcrPositioningTag));
  }
  return fields;
}

Matrix matrix_for(DirectionTransform transform) {
  const auto value = static_cast<std::uint8_t>(transform);
  return kTransformMatrices[value - 1];
}

std::optional<DirectionTransform> transform_for(Matrix matrix) {
  for (std::size_t i = 0; i < kTransformMatrices.size(); ++i) {
    if (kTransformMatrices[i] == matrix) {
      return static_cast<DirectionTransform>(i + 1);
    }
  }
  return std::nullopt;
}

Matrix multiply(Matrix outer, Matrix inner) {
  return Matrix{
      static_cast<std::int8_t>(outer.xx * inner.xx + outer.xy * inner.yx),
      static_cast<std::int8_t>(outer.xx * inner.xy + outer.xy * inner.yy),
      static_cast<std::int8_t>(outer.yx * inner.xx + outer.yy * inner.yx),
      static_cast<std::int8_t>(outer.yx * inner.xy + outer.yy * inner.yy),
  };
}

bool valid_transform(DirectionTransform transform) {
  return direction_transform_is_valid(transform);
}

bool has_unrepresentable_chroma_position(
    JpegSampling sampling, std::optional<std::uint16_t> ycbcr_positioning,
    DirectionTransform transform) {
  return sampling == JpegSampling::yuv420 && ycbcr_positioning == 2 &&
         transform != DirectionTransform::identity &&
         transform != DirectionTransform::transpose;
}

struct BlockCoordinate {
  std::uint32_t x;
  std::uint32_t y;
};

BlockCoordinate map_block(DirectionTransform transform, std::uint32_t x,
                          std::uint32_t y, std::uint32_t columns,
                          std::uint32_t rows) {
  switch (transform) {
    case DirectionTransform::identity:
      return {x, y};
    case DirectionTransform::flip_horizontal:
      return {columns - 1 - x, y};
    case DirectionTransform::rotate_180:
      return {columns - 1 - x, rows - 1 - y};
    case DirectionTransform::flip_vertical:
      return {x, rows - 1 - y};
    case DirectionTransform::transpose:
      return {y, x};
    case DirectionTransform::rotate_90_cw:
      return {rows - 1 - y, x};
    case DirectionTransform::transverse:
      return {rows - 1 - y, columns - 1 - x};
    case DirectionTransform::rotate_270_cw:
      return {y, columns - 1 - x};
  }
  return {x, y};
}

std::int32_t transform_coefficient(DirectionTransform transform,
                                   std::uint32_t u, std::uint32_t v,
                                   const JpegBlock& source) {
  const bool exchange_frequency_axes =
      direction_transform_swaps_axes(transform);
  const std::uint32_t source_u = exchange_frequency_axes ? v : u;
  const std::uint32_t source_v = exchange_frequency_axes ? u : v;
  std::int32_t value = source[source_v * 8 + source_u];
  bool negate = false;
  switch (transform) {
    case DirectionTransform::flip_horizontal:
    case DirectionTransform::rotate_90_cw:
      negate = (u & 1U) != 0;
      break;
    case DirectionTransform::flip_vertical:
    case DirectionTransform::rotate_270_cw:
      negate = (v & 1U) != 0;
      break;
    case DirectionTransform::rotate_180:
    case DirectionTransform::transverse:
      negate = ((u + v) & 1U) != 0;
      break;
    case DirectionTransform::identity:
    case DirectionTransform::transpose:
      break;
  }
  return negate ? -value : value;
}

JpegQuantizationTable transpose_table(const JpegQuantizationTable& source) {
  JpegQuantizationTable result = source;
  for (std::size_t v = 0; v < 8; ++v) {
    for (std::size_t u = 0; u < 8; ++u) {
      result.values[v * 8 + u] = source.values[u * 8 + v];
    }
  }
  return result;
}

std::expected<void, DirectionTransformError> validate_component(
    const JpegImage& image, std::size_t index) {
  const auto& component = image.components[index];
  if (component.sample_width == 0 || component.sample_height == 0 ||
      component.horizontal_sampling_factor == 0 ||
      component.vertical_sampling_factor == 0) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::invalid_component_geometry,
        "Direction transform requires non-zero component dimensions and sampling factors."));
  }
  const std::uint64_t expected_columns =
      component.sample_width / 8 + (component.sample_width % 8 != 0);
  const std::uint64_t expected_rows =
      component.sample_height / 8 + (component.sample_height % 8 != 0);
  const std::uint64_t expected_block_count =
      static_cast<std::uint64_t>(component.block_columns) *
      component.block_rows;
  if (component.block_columns != expected_columns ||
      component.block_rows != expected_rows ||
      expected_block_count != component.blocks.size()) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::invalid_component_geometry,
        "Component effective block grid does not match its visible sample dimensions."));
  }
  const std::size_t table_id = component.quantization_table_id;
  if (table_id >= image.quantization_tables.size() ||
      !image.quantization_tables[table_id].has_value()) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::invalid_component_geometry,
        "Component references a missing quantization table."));
  }
  return {};
}

DirectionTransform inverse_transform(DirectionTransform transform) {
  switch (transform) {
    case DirectionTransform::rotate_90_cw:
      return DirectionTransform::rotate_270_cw;
    case DirectionTransform::rotate_270_cw:
      return DirectionTransform::rotate_90_cw;
    case DirectionTransform::identity:
    case DirectionTransform::flip_horizontal:
    case DirectionTransform::rotate_180:
    case DirectionTransform::flip_vertical:
    case DirectionTransform::transpose:
    case DirectionTransform::transverse:
      return transform;
  }
  return DirectionTransform::identity;
}

std::expected<void, DirectionTransformError> check_alignment(
    const JpegImage& image, DirectionTransform transform) {
  const std::uint32_t mcu_width =
      image.info.sampling == JpegSampling::yuv420 ? 16 : 8;
  const std::uint32_t mcu_height = mcu_width;
  const bool needs_width =
      transform == DirectionTransform::flip_horizontal ||
      transform == DirectionTransform::rotate_180 ||
      transform == DirectionTransform::transverse ||
      transform == DirectionTransform::rotate_270_cw;
  const bool needs_height =
      transform == DirectionTransform::rotate_180 ||
      transform == DirectionTransform::flip_vertical ||
      transform == DirectionTransform::rotate_90_cw ||
      transform == DirectionTransform::transverse;
  if (needs_width && image.info.width % mcu_width != 0) {
    auto error = make_error(
        DirectionTransformErrorCode::misaligned_transform,
        "Final transform requires the stored width to be aligned to the input iMCU width.");
    error.actual_edge_size = image.info.width;
    error.required_multiple = mcu_width;
    return std::unexpected(std::move(error));
  }
  if (needs_height && image.info.height % mcu_height != 0) {
    auto error = make_error(
        DirectionTransformErrorCode::misaligned_transform,
        "Final transform requires the stored height to be aligned to the input iMCU height.");
    error.actual_edge_size = image.info.height;
    error.required_multiple = mcu_height;
    return std::unexpected(std::move(error));
  }
  return {};
}

}  // namespace

std::expected<ExifOrientationMetadata, DirectionTransformError>
read_exif_orientation_metadata(const JpegImage& image) {
  ExifOrientationMetadata result;
  for (const auto& marker : image.markers) {
    if (marker.code != 0xE1 || marker.data.size() < kExifSignature.size() ||
        !std::equal(kExifSignature.begin(), kExifSignature.end(),
                    marker.data.begin())) {
      continue;
    }
    const auto fields = parse_exif_segment(marker);
    if (!fields) {
      return std::unexpected(fields.error());
    }
    if (fields->orientation.has_value()) {
      if (result.orientation_present &&
          result.orientation != *fields->orientation) {
        return std::unexpected(make_error(
            DirectionTransformErrorCode::invalid_exif_metadata,
            "EXIF APP1 segments contain conflicting Orientation values.",
            kOrientationTag));
      }
      result.orientation = *fields->orientation;
      result.orientation_present = true;
    }
    if (fields->ycbcr_positioning.has_value()) {
      if (result.ycbcr_positioning.has_value() &&
          result.ycbcr_positioning != fields->ycbcr_positioning) {
        return std::unexpected(make_error(
            DirectionTransformErrorCode::invalid_exif_metadata,
            "EXIF APP1 segments contain conflicting YCbCrPositioning values.",
            kYcbcrPositioningTag));
      }
      result.ycbcr_positioning = fields->ycbcr_positioning;
    }
  }
  return result;
}

std::expected<DirectionTransformPlan, DirectionTransformError>
plan_direction_transform(const JpegImage& image,
                         const DirectionRequest& request) {
  if (image.info.width == 0 || image.info.height == 0) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::invalid_image_dimensions,
        "Direction transforms require non-zero image dimensions."));
  }
  if (image.info.sampling != JpegSampling::yuv444 &&
      image.info.sampling != JpegSampling::yuv420) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::invalid_component_geometry,
        "Direction transforms support only 4:4:4 and 4:2:0 sampling."));
  }
  if (request.reference != DirectionReference::display &&
      request.reference != DirectionReference::stored) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::invalid_transform,
        "Direction reference must be display or stored."));
  }
  const auto metadata = read_exif_orientation_metadata(image);
  if (!metadata) {
    return std::unexpected(metadata.error());
  }

  Matrix composed = matrix_for(DirectionTransform::identity);
  if (request.reference == DirectionReference::display) {
    composed = matrix_for(
        static_cast<DirectionTransform>(metadata->orientation));
  }
  for (const auto operation : request.operations) {
    const auto value = static_cast<std::uint8_t>(operation);
    if (value < 1 || value > 8) {
      return std::unexpected(make_error(
          DirectionTransformErrorCode::invalid_transform,
          "Direction operation must be one of the eight supported mappings."));
    }
    composed = multiply(matrix_for(operation), composed);
  }
  const auto transform = transform_for(composed);
  if (!transform) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::invalid_transform,
        "Direction operations did not produce a valid D4 mapping."));
  }
  if (auto aligned = check_alignment(image, *transform); !aligned) {
    return std::unexpected(aligned.error());
  }
  if (has_unrepresentable_chroma_position(
          image.info.sampling, metadata->ycbcr_positioning, *transform)) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::chroma_position_conflict,
        "The final transform moves co-sited 4:2:0 chroma to a location that YCbCrPositioning cannot express.",
        kYcbcrPositioningTag));
  }

  const bool exchange_axes = direction_transform_swaps_axes(*transform);
  return DirectionTransformPlan{
      .transform = *transform,
      .reference = request.reference,
      .input_width = image.info.width,
      .input_height = image.info.height,
      .output_width = exchange_axes ? image.info.height : image.info.width,
      .output_height = exchange_axes ? image.info.width : image.info.height,
      .source_orientation = metadata->orientation,
  };
}

std::expected<JpegImage, DirectionTransformError> apply_direction_transform(
    const JpegImage& image, const DirectionTransformPlan& plan) {
  if (plan.input_width != image.info.width ||
      plan.input_height != image.info.height) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::plan_image_mismatch,
        "Direction transform plan dimensions do not match the supplied image."));
  }
  if (!valid_transform(plan.transform)) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::invalid_transform,
        "Direction transform plan contains an unsupported mapping."));
  }
  if (image.info.width == 0 || image.info.height == 0) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::invalid_image_dimensions,
        "Direction transforms require non-zero image dimensions."));
  }
  if (image.info.sampling != JpegSampling::yuv444 &&
      image.info.sampling != JpegSampling::yuv420) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::invalid_component_geometry,
        "Direction transforms support only 4:4:4 and 4:2:0 sampling."));
  }
  if (auto aligned = check_alignment(image, plan.transform); !aligned) {
    return std::unexpected(aligned.error());
  }
  const bool exchange_axes =
      direction_transform_swaps_axes(plan.transform);
  const std::uint32_t expected_output_width =
      exchange_axes ? image.info.height : image.info.width;
  const std::uint32_t expected_output_height =
      exchange_axes ? image.info.width : image.info.height;
  if (plan.output_width != expected_output_width ||
      plan.output_height != expected_output_height) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::plan_image_mismatch,
        "Direction transform plan output dimensions do not match its mapping."));
  }
  const auto metadata = read_exif_orientation_metadata(image);
  if (!metadata) {
    return std::unexpected(metadata.error());
  }
  if (has_unrepresentable_chroma_position(
          image.info.sampling, metadata->ycbcr_positioning, plan.transform)) {
    return std::unexpected(make_error(
        DirectionTransformErrorCode::chroma_position_conflict,
        "The final transform moves co-sited 4:2:0 chroma to a location that YCbCrPositioning cannot express.",
        kYcbcrPositioningTag));
  }
  for (std::size_t i = 0; i < image.components.size(); ++i) {
    if (auto valid = validate_component(image, i); !valid) {
      return std::unexpected(valid.error());
    }
  }

  JpegImage output = image;
  output.info.width = exchange_axes ? image.info.height : image.info.width;
  output.info.height = exchange_axes ? image.info.width : image.info.height;
  if (exchange_axes && output.info.has_jfif_marker) {
    std::swap(output.info.x_density, output.info.y_density);
  }

  if (exchange_axes) {
    for (auto& table : output.quantization_tables) {
      if (table.has_value()) {
        *table = transpose_table(*table);
      }
    }
  }

  for (std::size_t index = 0; index < output.components.size(); ++index) {
    const auto& source = image.components[index];
    auto& destination = output.components[index];
    const std::uint32_t output_columns =
        exchange_axes ? source.block_rows : source.block_columns;
    const std::uint32_t output_rows =
        exchange_axes ? source.block_columns : source.block_rows;
    std::vector<JpegBlock> blocks(
        static_cast<std::size_t>(output_columns) * output_rows);

    for (std::uint32_t y = 0; y < source.block_rows; ++y) {
      for (std::uint32_t x = 0; x < source.block_columns; ++x) {
        const auto target = map_block(plan.transform, x, y,
                                      source.block_columns, source.block_rows);
        const std::size_t source_index =
            static_cast<std::size_t>(y) * source.block_columns + x;
        const std::size_t target_index =
            static_cast<std::size_t>(target.y) * output_columns + target.x;
        const auto& source_block = source.blocks[source_index];
        auto& target_block = blocks[target_index];
        for (std::uint32_t v = 0; v < 8; ++v) {
          for (std::uint32_t u = 0; u < 8; ++u) {
            const std::int32_t value =
                transform_coefficient(plan.transform, u, v, source_block);
            if (value < std::numeric_limits<std::int16_t>::min() ||
                value > std::numeric_limits<std::int16_t>::max()) {
              return std::unexpected(make_error(
                  DirectionTransformErrorCode::coefficient_overflow,
                  "Direction transform negates a coefficient outside the supported 16-bit range."));
            }
            target_block[v * 8 + u] = static_cast<std::int16_t>(value);
          }
        }
      }
    }

    destination.blocks = std::move(blocks);
    destination.block_columns = output_columns;
    destination.block_rows = output_rows;
    if (exchange_axes) {
      std::swap(destination.sample_width, destination.sample_height);
      std::swap(destination.horizontal_sampling_factor,
                destination.vertical_sampling_factor);
    }
  }

  return output;
}

std::expected<JpegImage, DirectionTransformError> transform_jpeg_image(
    const JpegImage& image, const DirectionRequest& request) {
  const auto plan = plan_direction_transform(image, request);
  if (!plan) {
    return std::unexpected(plan.error());
  }
  return apply_direction_transform(image, *plan);
}

std::expected<CoefficientComparison, DirectionComparisonError>
compare_coefficients_after_inverse_transform(
    const JpegImage& left, const JpegImage& right,
    const DirectionRequest& left_to_right) {
  const auto forward_plan = plan_direction_transform(left, left_to_right);
  if (!forward_plan) {
    return std::unexpected(DirectionComparisonError{
        .transform_error = forward_plan.error()});
  }

  const DirectionRequest inverse_request{
      .reference = DirectionReference::stored,
      .operations = {inverse_transform(forward_plan->transform)},
  };
  const auto aligned_right = transform_jpeg_image(right, inverse_request);
  if (!aligned_right) {
    return std::unexpected(DirectionComparisonError{
        .transform_error = aligned_right.error()});
  }
  const auto comparison = compare_coefficients(left, *aligned_right);
  if (!comparison) {
    return std::unexpected(DirectionComparisonError{
        .comparison_error = comparison.error()});
  }
  return *comparison;
}

}  // namespace jpegtool
