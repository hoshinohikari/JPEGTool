#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace jpegtool {

enum class JpegSampling { yuv444, yuv420 };
enum class JpegEncoding { baseline, progressive };
enum class JpegReadErrorCode {
  invalid_input,
  unsupported_format,
  corrupt_input,
  resource_limit,
};

// Quantized DCT coefficients in natural (row-major frequency) order.
using JpegBlock = std::array<std::int16_t, 64>;

struct JpegComponent {
  std::uint8_t component_id{};
  std::uint8_t horizontal_sampling_factor{};
  std::uint8_t vertical_sampling_factor{};
  std::uint8_t quantization_table_id{};
  std::uint32_t sample_width{};
  std::uint32_t sample_height{};
  // Only blocks intersecting the visible component samples are present; MCU
  // padding blocks are omitted. Blocks are row-major by image position.
  std::uint32_t block_columns{};
  std::uint32_t block_rows{};
  std::vector<JpegBlock> blocks;
};

struct JpegQuantizationTable {
  std::uint8_t id{};
  // Quantization entries in natural frequency order.
  std::array<std::uint16_t, 64> values{};
};

struct JpegMarker {
  std::uint8_t code{};
  std::uint32_t sequence{};
  // Segment payload length before any save-marker truncation (none is applied
  // by this reader).
  std::uint32_t original_data_length{};
  // APPn/COM payload bytes, excluding the JPEG marker and length word.
  std::vector<std::uint8_t> data;
};

struct JpegImageInfo {
  std::uint32_t width{};
  std::uint32_t height{};
  std::uint8_t data_precision{};
  JpegSampling sampling{};
  JpegEncoding encoding{};
  bool has_jfif_marker{};
  std::uint8_t jfif_major_version{};
  std::uint8_t jfif_minor_version{};
  std::uint8_t density_unit{};
  std::uint16_t x_density{};
  std::uint16_t y_density{};
  bool has_adobe_marker{};
  std::uint8_t adobe_transform{};
};

struct JpegImage {
  JpegImageInfo info;
  std::array<std::optional<JpegQuantizationTable>, 4> quantization_tables;
  std::array<JpegComponent, 3> components;
  std::vector<JpegMarker> markers;
};

struct JpegReadOptions {
  // Optional peak-memory budget for the compressed bytes, captured markers,
  // coefficient arrays, and the retained coefficient copy.
  std::optional<std::uint64_t> memory_limit_bytes;
#ifdef JPEGTOOL_ENABLE_TEST_SEAMS
  // Exercises the reader's result-construction bad_alloc recovery path.
  bool fail_result_allocation_for_testing{};
#endif
};

struct JpegReadError {
  JpegReadErrorCode code{};
  std::string message;
  // Captured libjpeg warnings. A warning also makes the read fail because
  // libjpeg may otherwise recover truncated or damaged input.
  std::vector<std::string> warnings;
  // Conservative reader-stage peak estimate, including the caller's
  // compressed buffer and the largest concurrent marker/coefficient copies.
  std::uint64_t estimated_memory_bytes{};
  std::optional<std::uint64_t> memory_limit_bytes;
};

[[nodiscard]] std::expected<JpegImage, JpegReadError> read_jpeg(
    std::span<const std::uint8_t> bytes, JpegReadOptions options = {});

}  // namespace jpegtool
