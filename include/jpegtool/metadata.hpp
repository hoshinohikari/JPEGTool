#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <vector>

#include "jpegtool/jpeg_reader.hpp"
#include "jpegtool/orientation_transform.hpp"

namespace jpegtool {

enum class MetadataErrorCode {
  invalid_marker,
  invalid_exif,
  conflicting_exif,
  invalid_xmp,
  conflicting_xmp,
  invalid_icc,
  unsupported_layout_dependent_segment,
  thumbnail_cannot_be_removed_safely,
  resource_limit,
};

struct MetadataError {
  MetadataErrorCode code{};
  std::string message;
  std::optional<std::uint8_t> marker_code;
  std::optional<std::uint32_t> marker_sequence;
  std::optional<std::uint16_t> field_tag;
};

enum class MetadataWarningCode {
  unknown_app_segment,
  stale_thumbnail_removed,
};

struct MetadataWarning {
  MetadataWarningCode code{};
  std::uint8_t marker_code{};
  std::uint32_t marker_sequence{};
  std::string message;
};

struct MetadataChange {
  std::uint8_t marker_code{};
  std::uint32_t marker_sequence{};
  std::string field;
};

struct MetadataTransformRequest {
  DirectionTransform direction{DirectionTransform::identity};
  bool chroma_resampled{};
  // The user requested a direction operation even if its composed mapping is
  // identity, so stored display metadata must still be normalized.
  bool normalize_orientation{};
};

// Validates marker metadata and prepares the exact marker payloads the writer
// should emit. The source supplies the original marker bytes; transformed must
// contain the output dimensions, sampling, components and quantization tables.
struct MetadataPreparation {
  JpegImage image;
  std::vector<MetadataWarning> warnings;
  std::vector<MetadataChange> changes;
};

[[nodiscard]] std::expected<MetadataPreparation, MetadataError>
prepare_metadata_for_write(const JpegImage& source,
                           const JpegImage& transformed,
                           MetadataTransformRequest request = {});

}  // namespace jpegtool
