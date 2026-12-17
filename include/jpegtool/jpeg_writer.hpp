#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <vector>

#include "jpegtool/jpeg_reader.hpp"

namespace jpegtool {

// preserve keeps the sequential/progressive type recorded by the reader. The
// original scan script is not part of JpegImage and is regenerated for output.
enum class JpegScanMode { sequential, progressive, preserve };

enum class JpegWriteErrorCode {
  invalid_image,
  unsupported_format,
  encoding_failure,
};

struct JpegWriteError {
  JpegWriteErrorCode code{};
  std::string message;
  std::vector<std::string> warnings;
};

struct JpegWriteOptions {
  JpegScanMode scan_mode{JpegScanMode::preserve};
};

// Fixed buffer used by the streaming count-only destination. Include this
// amount in memory plans while an auto trial is running.
inline constexpr std::size_t kJpegCountDestinationBufferSize = 16 * 1024;

// Encodes the retained quantized coefficients into an in-memory JPEG stream.
// Saved APPn and COM payloads are emitted verbatim in their retained order;
// callers must preflight markers whose payloads depend on file layout.
[[nodiscard]] std::expected<std::vector<std::uint8_t>, JpegWriteError>
write_jpeg_coefficients(const JpegImage& image,
                        JpegWriteOptions options = {});

// Encodes through the same libjpeg setup as write_jpeg_coefficients while
// discarding bytes after counting them in a bounded destination buffer.
[[nodiscard]] std::expected<std::uint64_t, JpegWriteError>
count_jpeg_coefficients(const JpegImage& image,
                        JpegWriteOptions options = {});

}  // namespace jpegtool
