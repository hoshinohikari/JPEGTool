#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <string>
#include <vector>

#include "jpegtool/jpeg_reader.hpp"

namespace jpegtool {

enum class ChromaFilter {
  box,
  bilinear,
  bicubic,
  lanczos2,
  lanczos3,
  mitchell_netravali,
};

enum class ChromaEdgeRule { replicate, mirror };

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
  // Experimental controls. Production defaults remain edge replication and
  // linear, unclipped filtering.
  ChromaEdgeRule edge{ChromaEdgeRule::replicate};
  bool anti_ringing{};
};

using ChromaDctBlock = std::array<double, 64>;

struct ChromaComponentQuantizationBasis {
  std::uint8_t component_id{};
  std::uint32_t sample_width{};
  std::uint32_t sample_height{};
  std::uint32_t block_columns{};
  std::uint32_t block_rows{};
  // Unquantized target DCT coefficients in row-major block order and natural
  // frequency order. Only blocks intersecting visible target samples exist.
  std::vector<ChromaDctBlock> unquantized_blocks;
};

struct ChromaQuantizationBasis {
  // Cb, then Cr. Both use the same center-aligned filter and target geometry.
  std::array<ChromaComponentQuantizationBasis, 2> components;
};

// Rounds a finite floating-point value to the nearest integer, resolving exact
// half values away from zero.
[[nodiscard]] std::expected<std::int64_t, ChromaConversionError>
round_half_away_from_zero(double value);

// Standard IJG chroma table for quality 1..100, in natural frequency order.
[[nodiscard]] std::expected<JpegQuantizationTable, ChromaConversionError>
standard_chroma_quantization_table(std::uint8_t quality, std::uint8_t table_id);

// Conservative workspace estimate for one streaming component conversion.
[[nodiscard]] std::expected<std::uint64_t, ChromaConversionError>
chroma_workspace_memory_bytes(std::uint32_t source_width, ChromaFilter filter);

// Conservative retained-coefficient estimate for both target chroma planes.
[[nodiscard]] std::expected<std::uint64_t, ChromaConversionError>
chroma_quantization_basis_memory_bytes(std::uint32_t source_width,
                                       std::uint32_t source_height);

// Build both target float64 DCT planes once. Source IDCT and filtering remain
// row-buffered; only target blocks required by quantization/search are kept.
[[nodiscard]] std::expected<ChromaQuantizationBasis, ChromaConversionError>
make_chroma_quantization_basis(
    const JpegImage& image, ChromaFilter filter,
    ChromaEdgeRule edge = ChromaEdgeRule::replicate,
    bool anti_ringing = false);

// Quantize one component from the reusable target basis.
[[nodiscard]] std::expected<JpegComponent, ChromaConversionError>
quantize_chroma_basis(const ChromaComponentQuantizationBasis& basis,
                      const JpegQuantizationTable& table);

[[nodiscard]] std::expected<JpegImage, ChromaConversionError>
downsample_chroma_to_420(const JpegImage& image,
                         ChromaConversionOptions options = {});

}  // namespace jpegtool
