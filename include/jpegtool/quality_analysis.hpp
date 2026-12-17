#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "jpegtool/orientation_transform.hpp"

namespace jpegtool {

enum class QualityAnalysisErrorCode {
  invalid_jpeg,
  unsupported_format,
  invalid_icc_profile,
  dimension_mismatch,
  invalid_transform,
  resource_limit,
  allocation_failure,
  numeric_failure,
};

struct QualityAnalysisError {
  QualityAnalysisErrorCode code{};
  std::string message;
  std::uint64_t estimated_memory_bytes{};
  std::optional<std::uint64_t> memory_limit_bytes;
};

struct QualityPsnrMetric {
  // A missing value means the channels were exactly equal (infinite PSNR).
  std::optional<double> decibels;
  std::uint64_t sample_count{};
};

struct QualityChannelMetrics {
  QualityPsnrMetric red;
  QualityPsnrMetric green;
  QualityPsnrMetric blue;
  QualityPsnrMetric y;
  QualityPsnrMetric cb;
  QualityPsnrMetric cr;
};

struct QualityDeltaEMetrics {
  double mean{};
  double maximum{};
};

struct QualityChromaOvershootMetrics {
  double cb_above_local_max{};
  double cb_below_local_min{};
  double cr_above_local_max{};
  double cr_below_local_min{};
};

struct QualityRegionMetrics {
  std::uint32_t x{};
  std::uint32_t y{};
  std::uint32_t width{};
  std::uint32_t height{};
  double mean_delta_e00{};
  double maximum_delta_e00{};
};

struct QualityChromaQuantizationMetrics {
  double selected_rmse_to_unquantized{};
  double q100_rmse_to_unquantized{};
  double maximum_block_error_increment_vs_q100{};
  double maximum_sample_error_increment_vs_q100{};
};

struct QualityChromaQuantizationLoss {
  QualityChromaQuantizationMetrics cb;
  QualityChromaQuantizationMetrics cr;
  std::string reference;
};

struct QualityAnalysisReport {
  std::uint32_t width{};
  std::uint32_t height{};
  std::uint64_t pixels{};
  QualityDeltaEMetrics delta_e00;
  // Populated by the processing CLI for 4:2:0 operations. It compares the
  // source with the same-filter Q100 output, including Q100's unavoidable
  // integer coefficient rounding. Direct pair analysis leaves it unset.
  std::optional<QualityDeltaEMetrics> q100_reference_delta_e00;
  QualityChannelMetrics channels;
  QualityChromaOvershootMetrics chroma_overshoot;
  // The processing CLI fills these when it has the unquantized 4:2:0 target
  // basis and selected tables. They isolate coefficient quantization from the
  // full-resolution input-to-output color change above.
  std::optional<QualityChromaQuantizationLoss> chroma_quantization_loss;
  std::uint32_t local_region_size{};
  std::vector<QualityRegionMetrics> worst_regions;
  std::uint64_t estimated_memory_bytes{};
  bool input_icc_embedded{};
  bool output_icc_embedded{};
  std::string decoder;
  std::string upsampling;
  std::string color_management;
  std::string color_difference;
  std::string orientation;
};

struct QualityAnalysisOptions {
  // Map the source's stored pixels into the output's stored pixel coordinates.
  // This is the final composed transform returned by plan_direction_transform.
  DirectionTransform input_transform{DirectionTransform::identity};
  std::uint32_t local_region_size{16};
  std::uint32_t worst_region_count{5};
  std::optional<std::uint64_t> memory_limit_bytes;
};

// Estimates the concurrent decoded-frame, row, region, and ICC workspace used
// by analyze_jpeg_quality for the requested dimensions.
[[nodiscard]] std::expected<std::uint64_t, QualityAnalysisError>
quality_analysis_workspace_memory_bytes(std::uint32_t width,
                                         std::uint32_t height,
                                         std::uint32_t local_region_size = 16);

// Decodes both JPEGs with the same libjpeg-turbo YCbCr upsampler, transforms
// each image through its own ICC profile (or assumed sRGB) and compares them
// in sRGB and CIE Lab D50. This analysis never changes either JPEG.
[[nodiscard]] std::expected<QualityAnalysisReport, QualityAnalysisError>
analyze_jpeg_quality(std::span<const std::uint8_t> input_jpeg,
                     std::span<const std::uint8_t> output_jpeg,
                     QualityAnalysisOptions options = {});

}  // namespace jpegtool
