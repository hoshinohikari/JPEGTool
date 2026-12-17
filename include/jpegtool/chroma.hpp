#pragma once

#include <cstdint>
#include <expected>
#include <string>

#include "jpegtool/jpeg_reader.hpp"

namespace jpegtool {

enum class ChromaFilter { box, lanczos3 };

enum class ChromaConversionErrorCode {
  unsupported_sampling,
  invalid_image,
  missing_quantization_table,
  coefficient_overflow,
  allocation_failure,
  numeric_failure,
};

struct ChromaConversionError {
  ChromaConversionErrorCode code{};
  std::string message;
};

struct ChromaConversionOptions {
  ChromaFilter filter{ChromaFilter::lanczos3};
  std::uint8_t quality{100};
};

// Rounds a finite floating-point value to the nearest integer, resolving exact
// half values away from zero.
[[nodiscard]] std::expected<std::int64_t, ChromaConversionError>
round_half_away_from_zero(double value);

// Conservative workspace estimate for one streaming component conversion.
[[nodiscard]] std::expected<std::uint64_t, ChromaConversionError>
chroma_workspace_memory_bytes(std::uint32_t source_width, ChromaFilter filter);

[[nodiscard]] std::expected<JpegImage, ChromaConversionError>
downsample_chroma_to_420(const JpegImage& image,
                         ChromaConversionOptions options = {});

}  // namespace jpegtool
