#include "jpegtool/chroma.hpp"

#include <Eigen/Core>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace jpegtool {
namespace {

constexpr std::size_t kBlockSize = 8;
constexpr std::size_t kBlockCoefficientCount = kBlockSize * kBlockSize;
constexpr double kPi = 3.141592653589793238462643383279502884;
constexpr double kLanczosSupport = 3.0;
constexpr double kBoxSupport = 0.5;
constexpr std::size_t kMaximumLanczosTaps = 12;

using Matrix8d = Eigen::Matrix<double, 8, 8>;
using RowMajorMatrix8d = Eigen::Matrix<double, 8, 8, Eigen::RowMajor>;
using Vector8d = Eigen::Matrix<double, 8, 1>;

constexpr std::array<std::uint8_t, 64> kStandardChromaQuantization{
    17, 18, 24, 47, 99, 99, 99, 99,
    18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99,
    47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
};

struct FilterTap {
  std::uint32_t source_index{};
  double weight{};
};

struct FilterTaps {
  std::array<FilterTap, kMaximumLanczosTaps> taps{};
  std::size_t count{};
};

[[nodiscard]] ChromaConversionError error(ChromaConversionErrorCode code,
                                           std::string message) {
  return ChromaConversionError{.code = code, .message = std::move(message)};
}

[[nodiscard]] std::uint32_t ceil_half(std::uint32_t value) noexcept {
  return value / 2 + value % 2;
}

[[nodiscard]] std::uint32_t ceil_blocks(std::uint32_t samples) noexcept {
  return samples / static_cast<std::uint32_t>(kBlockSize) +
         (samples % static_cast<std::uint32_t>(kBlockSize) != 0 ? 1u : 0u);
}

[[nodiscard]] std::uint64_t block_count(std::uint32_t columns,
                                        std::uint32_t rows) noexcept {
  return static_cast<std::uint64_t>(columns) * rows;
}

[[nodiscard]] bool add_overflow(std::uint64_t left, std::uint64_t right,
                                std::uint64_t& result) noexcept {
  if (right > std::numeric_limits<std::uint64_t>::max() - left) {
    return true;
  }
  result = left + right;
  return false;
}

[[nodiscard]] bool multiply_overflow(std::uint64_t left, std::uint64_t right,
                                     std::uint64_t& result) noexcept {
  if (left != 0 && right > std::numeric_limits<std::uint64_t>::max() / left) {
    return true;
  }
  result = left * right;
  return false;
}

[[nodiscard]] const Matrix8d& dct_matrix() {
  static const Matrix8d matrix = [] {
    Matrix8d result;
    const double base_scale = std::sqrt(2.0 / 8.0);
    const double dc_scale = 1.0 / std::sqrt(8.0);
    for (std::size_t frequency = 0; frequency < kBlockSize; ++frequency) {
      for (std::size_t sample = 0; sample < kBlockSize; ++sample) {
        result(static_cast<Eigen::Index>(frequency),
               static_cast<Eigen::Index>(sample)) =
            frequency == 0
                ? dc_scale
                : base_scale * std::cos(
                                    kPi * (static_cast<double>(sample) + 0.5) *
                                    static_cast<double>(frequency) / 8.0);
      }
    }
    return result;
  }();
  return matrix;
}

[[nodiscard]] double sinc(double value) noexcept {
  if (value == 0.0) {
    return 1.0;
  }
  const double argument = kPi * value;
  return std::sin(argument) / argument;
}

[[nodiscard]] double filter_value(ChromaFilter filter,
                                  double scaled_distance) noexcept {
  const double distance = std::abs(scaled_distance);
  if (filter == ChromaFilter::box) {
    return distance < kBoxSupport ? 1.0 : 0.0;
  }
  if (distance >= kLanczosSupport) {
    return 0.0;
  }
  return sinc(scaled_distance) * sinc(scaled_distance / kLanczosSupport);
}

[[nodiscard]] bool is_supported_filter(ChromaFilter filter) noexcept {
  return filter == ChromaFilter::box || filter == ChromaFilter::lanczos3;
}

[[nodiscard]] std::expected<FilterTaps, ChromaConversionError> make_filter_taps(
    std::uint32_t target_index, std::uint32_t source_length,
    ChromaFilter filter) {
  const double support = filter == ChromaFilter::box ? kBoxSupport
                                                     : kLanczosSupport;
  const double center = 2.0 * static_cast<double>(target_index) + 0.5;
  const auto first = static_cast<std::int64_t>(
      std::ceil(center - 2.0 * support));
  const auto last = static_cast<std::int64_t>(
      std::floor(center + 2.0 * support));

  FilterTaps result;
  double weight_sum = 0.0;
  for (std::int64_t source_index = first; source_index <= last;
       ++source_index) {
    const double weight = filter_value(
        filter, (static_cast<double>(source_index) - center) / 2.0);
    if (weight == 0.0) {
      continue;
    }
    if (result.count == result.taps.size()) {
      return std::unexpected(error(
          ChromaConversionErrorCode::numeric_failure,
          "Chroma filter produced more taps than the row buffer supports."));
    }
    const std::uint32_t mapped =
        source_index < 0
            ? 0
            : source_index >= static_cast<std::int64_t>(source_length)
                  ? source_length - 1
                  : static_cast<std::uint32_t>(source_index);
    result.taps[result.count++] = FilterTap{mapped, weight};
    weight_sum += weight;
  }
  if (!std::isfinite(weight_sum) ||
      std::abs(weight_sum) <= std::numeric_limits<double>::min()) {
    return std::unexpected(error(
        ChromaConversionErrorCode::numeric_failure,
        "Chroma filter has an invalid weight sum."));
  }
  for (std::size_t index = 0; index < result.count; ++index) {
    result.taps[index].weight /= weight_sum;
  }
  return result;
}

[[nodiscard]] std::expected<JpegQuantizationTable, ChromaConversionError>
standard_chroma_table(std::uint8_t quality, std::uint8_t table_id) {
  if (quality < 1 || quality > 100) {
    return std::unexpected(error(ChromaConversionErrorCode::invalid_image,
                                 "Chroma quality must be between 1 and 100."));
  }
  const unsigned int scale = quality < 50
                                 ? 5000u / static_cast<unsigned int>(quality)
                                 : 200u - 2u * static_cast<unsigned int>(quality);
  JpegQuantizationTable table;
  table.id = table_id;
  for (std::size_t index = 0; index < table.values.size(); ++index) {
    const unsigned int scaled =
        (static_cast<unsigned int>(kStandardChromaQuantization[index]) * scale +
         50u) /
        100u;
    table.values[index] = static_cast<std::uint16_t>(
        std::clamp(scaled, 1u, 255u));
  }
  return table;
}

[[nodiscard]] std::expected<void, ChromaConversionError> validate_source(
    const JpegImage& image) {
  if (image.info.width == 0 || image.info.height == 0 ||
      image.info.data_precision != 8) {
    return std::unexpected(error(
        ChromaConversionErrorCode::invalid_image,
        "Chroma conversion requires a non-empty 8-bit JPEG image."));
  }
  if (image.info.sampling != JpegSampling::yuv444) {
    return std::unexpected(error(
        ChromaConversionErrorCode::unsupported_sampling,
        image.info.sampling == JpegSampling::yuv420
            ? "The input is already 4:2:0; a second chroma downsampling is not allowed."
            : "Chroma conversion requires 4:4:4 input."));
  }

  const std::uint32_t expected_columns = ceil_blocks(image.info.width);
  const std::uint32_t expected_rows = ceil_blocks(image.info.height);
  const std::uint64_t expected_blocks =
      block_count(expected_columns, expected_rows);
  for (std::size_t component_index = 0;
       component_index < image.components.size(); ++component_index) {
    const JpegComponent& component = image.components[component_index];
    if (component.horizontal_sampling_factor != 1 ||
        component.vertical_sampling_factor != 1 ||
        component.sample_width != image.info.width ||
        component.sample_height != image.info.height ||
        component.block_columns != expected_columns ||
        component.block_rows != expected_rows ||
        component.blocks.size() != expected_blocks) {
      return std::unexpected(error(
          ChromaConversionErrorCode::invalid_image,
          "The 4:4:4 component geometry is inconsistent with the image size."));
    }
    if (component.quantization_table_id >=
            image.quantization_tables.size() ||
        !image.quantization_tables[component.quantization_table_id].has_value()) {
      return std::unexpected(error(
          ChromaConversionErrorCode::missing_quantization_table,
          "A JPEG component references a missing quantization table."));
    }
    for (const std::uint16_t step :
         image.quantization_tables[component.quantization_table_id]->values) {
      if (step == 0) {
        return std::unexpected(error(
            ChromaConversionErrorCode::invalid_image,
            "A JPEG quantization table contains a zero entry."));
      }
    }
  }
  return {};
}

[[nodiscard]] std::uint8_t chroma_table_id_for(const JpegImage& image) {
  const std::uint8_t y_table_id = image.components[0].quantization_table_id;
  if (image.components[1].quantization_table_id != y_table_id) {
    return image.components[1].quantization_table_id;
  }
  if (image.components[2].quantization_table_id != y_table_id) {
    return image.components[2].quantization_table_id;
  }
  for (std::uint8_t id = 0; id < image.quantization_tables.size(); ++id) {
    if (id != y_table_id) {
      return id;
    }
  }
  return 0;
}

[[nodiscard]] std::expected<std::vector<double>, ChromaConversionError>
make_horizontal_row(const JpegComponent& component,
                    const JpegQuantizationTable& quantization_table,
                    std::uint32_t source_y, std::uint32_t source_width,
                    std::uint32_t target_width, ChromaFilter filter) {
  std::vector<double> source_row(source_width);
  const std::size_t block_y = source_y / kBlockSize;
  const std::size_t local_y = source_y % kBlockSize;
  const std::size_t block_columns = component.block_columns;
  const Matrix8d& matrix = dct_matrix();

  for (std::size_t block_x = 0; block_x < block_columns; ++block_x) {
    const std::size_t block_index = block_y * block_columns + block_x;
    if (block_index >= component.blocks.size()) {
      return std::unexpected(error(
          ChromaConversionErrorCode::invalid_image,
          "A chroma sample row references a missing source DCT block."));
    }
    const JpegBlock& block = component.blocks[block_index];
    Matrix8d dequantized;
    for (std::size_t frequency_v = 0; frequency_v < kBlockSize;
         ++frequency_v) {
      for (std::size_t frequency_u = 0; frequency_u < kBlockSize;
           ++frequency_u) {
        const std::size_t coefficient_index = frequency_v * kBlockSize +
                                              frequency_u;
        dequantized(static_cast<Eigen::Index>(frequency_v),
                    static_cast<Eigen::Index>(frequency_u)) =
            static_cast<double>(block[coefficient_index]) *
            static_cast<double>(quantization_table.values[coefficient_index]);
      }
    }
    const Eigen::Index row_index = static_cast<Eigen::Index>(local_y);
    const Vector8d horizontal_frequency =
        dequantized.transpose() * matrix.col(row_index);
    const Eigen::Matrix<double, 1, 8> samples =
        horizontal_frequency.transpose() * matrix;
    for (std::size_t local_x = 0; local_x < kBlockSize; ++local_x) {
      const std::size_t source_x = block_x * kBlockSize + local_x;
      if (source_x >= source_width) {
        break;
      }
      const double value = samples(static_cast<Eigen::Index>(local_x));
      if (!std::isfinite(value)) {
        return std::unexpected(error(
            ChromaConversionErrorCode::numeric_failure,
            "IDCT produced a non-finite chroma sample."));
      }
      source_row[source_x] = value;
    }
  }

  std::vector<double> target_row(target_width);
  for (std::uint32_t target_x = 0; target_x < target_width; ++target_x) {
    auto taps = make_filter_taps(target_x, source_width, filter);
    if (!taps) {
      return std::unexpected(taps.error());
    }
    double value = 0.0;
    for (std::size_t tap = 0; tap < taps->count; ++tap) {
      const FilterTap& item = taps->taps[tap];
      value += source_row[item.source_index] * item.weight;
    }
    if (!std::isfinite(value)) {
      return std::unexpected(error(
          ChromaConversionErrorCode::numeric_failure,
          "Horizontal chroma filtering produced a non-finite sample."));
    }
    target_row[target_x] = value;
  }
  return target_row;
}

[[nodiscard]] std::expected<void, ChromaConversionError> convert_component(
    const JpegComponent& source, const JpegQuantizationTable& source_table,
    JpegComponent& destination, const JpegQuantizationTable& output_table,
    ChromaFilter filter) {
  const std::uint32_t target_width = destination.sample_width;
  const std::uint32_t target_height = destination.sample_height;
  const std::uint32_t source_width = source.sample_width;
  const std::uint32_t source_height = source.sample_height;
  const std::uint32_t output_block_columns = destination.block_columns;
  const std::uint32_t output_block_rows = destination.block_rows;
  const Matrix8d& matrix = dct_matrix();

  for (std::uint32_t block_y = 0; block_y < output_block_rows; ++block_y) {
    std::array<std::vector<double>, kBlockSize> sample_rows;
    std::map<std::uint32_t, std::vector<double>> horizontal_rows;

    for (std::size_t local_y = 0; local_y < kBlockSize; ++local_y) {
      const std::uint32_t target_y = block_y * 8u +
                                     static_cast<std::uint32_t>(local_y);
      if (target_y >= target_height) {
        sample_rows[local_y] = sample_rows[local_y - 1];
        continue;
      }

      auto vertical_taps = make_filter_taps(target_y, source_height, filter);
      if (!vertical_taps) {
        return std::unexpected(vertical_taps.error());
      }
      for (std::size_t tap = 0; tap < vertical_taps->count; ++tap) {
        const std::uint32_t source_y =
            vertical_taps->taps[tap].source_index;
        if (horizontal_rows.contains(source_y)) {
          continue;
        }
        auto row = make_horizontal_row(source, source_table, source_y,
                                       source_width, target_width, filter);
        if (!row) {
          return std::unexpected(row.error());
        }
        horizontal_rows.emplace(source_y, std::move(*row));
      }

      std::vector<double>& target_row = sample_rows[local_y];
      target_row.resize(target_width);
      for (std::uint32_t target_x = 0; target_x < target_width; ++target_x) {
        double value = 0.0;
        for (std::size_t tap = 0; tap < vertical_taps->count; ++tap) {
          const FilterTap& item = vertical_taps->taps[tap];
          value += horizontal_rows.at(item.source_index)[target_x] *
                   item.weight;
        }
        if (!std::isfinite(value)) {
          return std::unexpected(error(
              ChromaConversionErrorCode::numeric_failure,
              "Vertical chroma filtering produced a non-finite sample."));
        }
        target_row[target_x] = value;
      }

      if (target_y + 1 < target_height) {
        auto next_taps = make_filter_taps(target_y + 1, source_height, filter);
        if (!next_taps) {
          return std::unexpected(next_taps.error());
        }
        for (auto row = horizontal_rows.begin(); row != horizontal_rows.end();) {
          bool required = false;
          for (std::size_t tap = 0; tap < next_taps->count; ++tap) {
            if (next_taps->taps[tap].source_index == row->first) {
              required = true;
              break;
            }
          }
          if (required) {
            ++row;
          } else {
            row = horizontal_rows.erase(row);
          }
        }
      } else {
        horizontal_rows.clear();
      }
    }

    for (std::uint32_t block_x = 0; block_x < output_block_columns;
         ++block_x) {
      RowMajorMatrix8d sample_block;
      for (std::size_t sample_y = 0; sample_y < kBlockSize; ++sample_y) {
        for (std::size_t sample_x = 0; sample_x < kBlockSize; ++sample_x) {
          const std::uint32_t target_x = std::min(
              block_x * 8u + static_cast<std::uint32_t>(sample_x),
              target_width - 1);
          sample_block(static_cast<Eigen::Index>(sample_y),
                       static_cast<Eigen::Index>(sample_x)) =
              sample_rows[sample_y][target_x];
        }
      }
      Matrix8d horizontal;
      horizontal.noalias() = sample_block * matrix.transpose();
      Matrix8d dct_coefficients;
      dct_coefficients.noalias() = matrix * horizontal;

      const std::size_t output_block_index =
          static_cast<std::size_t>(block_y) * output_block_columns + block_x;
      JpegBlock& output_block = destination.blocks[output_block_index];
      for (std::size_t frequency_v = 0; frequency_v < kBlockSize;
           ++frequency_v) {
        for (std::size_t frequency_u = 0; frequency_u < kBlockSize;
             ++frequency_u) {
          double coefficient = dct_coefficients(
              static_cast<Eigen::Index>(frequency_v),
              static_cast<Eigen::Index>(frequency_u));
          const std::size_t coefficient_index =
              frequency_v * kBlockSize + frequency_u;
          coefficient /= static_cast<double>(output_table.values[coefficient_index]);
          const auto quantized = round_half_away_from_zero(coefficient);
          if (!quantized) {
            return std::unexpected(error(
                ChromaConversionErrorCode::coefficient_overflow,
                "A transformed chroma coefficient is outside the supported integer range."));
          }
          if (*quantized < std::numeric_limits<std::int16_t>::min() ||
              *quantized > std::numeric_limits<std::int16_t>::max()) {
            return std::unexpected(error(
                ChromaConversionErrorCode::coefficient_overflow,
                "A transformed chroma coefficient exceeds the JPEG coefficient range."));
          }
          output_block[coefficient_index] =
              static_cast<std::int16_t>(*quantized);
        }
      }
    }
  }
  return {};
}

}  // namespace

std::expected<std::int64_t, ChromaConversionError> round_half_away_from_zero(
    double value) {
  if (!std::isfinite(value)) {
    return std::unexpected(error(ChromaConversionErrorCode::numeric_failure,
                                 "Cannot round a non-finite chroma value."));
  }
  const double magnitude = std::floor(std::abs(value) + 0.5);
  // 2^63 is exactly representable as double; values at that magnitude cannot
  // be converted to int64_t without overflow.
  constexpr double kInt64Limit = 9223372036854775808.0;
  if (magnitude >= kInt64Limit) {
    return std::unexpected(error(ChromaConversionErrorCode::numeric_failure,
                                 "Rounded chroma value does not fit in int64."));
  }
  const auto rounded = static_cast<std::int64_t>(magnitude);
  return std::signbit(value) ? -rounded : rounded;
}

std::expected<std::uint64_t, ChromaConversionError>
chroma_workspace_memory_bytes(std::uint32_t source_width,
                              ChromaFilter filter) {
  if (source_width == 0 || !is_supported_filter(filter)) {
    return std::unexpected(error(ChromaConversionErrorCode::invalid_image,
                                 "A positive width and supported filter are required."));
  }
  const std::uint64_t target_width = ceil_half(source_width);
  std::uint64_t target_rows = 0;
  if (multiply_overflow(target_width, 24, target_rows)) {
    return std::unexpected(error(ChromaConversionErrorCode::numeric_failure,
                                 "Chroma row-buffer estimate overflowed."));
  }
  std::uint64_t sample_count = 0;
  if (add_overflow(source_width, target_rows, sample_count) ||
      add_overflow(sample_count, 1024, sample_count)) {
    return std::unexpected(error(ChromaConversionErrorCode::numeric_failure,
                                 "Chroma row-buffer estimate overflowed."));
  }
  std::uint64_t bytes = 0;
  if (multiply_overflow(sample_count, sizeof(double), bytes)) {
    return std::unexpected(error(ChromaConversionErrorCode::numeric_failure,
                                 "Chroma row-buffer estimate overflowed."));
  }
  return bytes;
}

std::expected<JpegImage, ChromaConversionError> downsample_chroma_to_420(
    const JpegImage& image, ChromaConversionOptions options) {
  if (!is_supported_filter(options.filter)) {
    return std::unexpected(error(ChromaConversionErrorCode::invalid_image,
                                 "The requested chroma filter is unsupported."));
  }
  if (options.quality < 1 || options.quality > 100) {
    return std::unexpected(error(ChromaConversionErrorCode::invalid_image,
                                 "Chroma quality must be between 1 and 100."));
  }
  if (auto valid = validate_source(image); !valid) {
    return std::unexpected(valid.error());
  }

  try {
    JpegImage output = image;
    output.info.sampling = JpegSampling::yuv420;
    output.components[0].horizontal_sampling_factor = 2;
    output.components[0].vertical_sampling_factor = 2;

    const std::uint32_t target_width = ceil_half(image.info.width);
    const std::uint32_t target_height = ceil_half(image.info.height);
    const std::uint8_t table_id = chroma_table_id_for(image);
    auto output_table = standard_chroma_table(options.quality, table_id);
    if (!output_table) {
      return std::unexpected(output_table.error());
    }
    output.quantization_tables[table_id] = *output_table;

    for (std::size_t component_index = 1; component_index < 3;
         ++component_index) {
      const JpegComponent& source_component = image.components[component_index];
      const JpegQuantizationTable& source_table =
          *image.quantization_tables[source_component.quantization_table_id];
      JpegComponent& target_component = output.components[component_index];
      target_component.horizontal_sampling_factor = 1;
      target_component.vertical_sampling_factor = 1;
      target_component.quantization_table_id = table_id;
      target_component.sample_width = target_width;
      target_component.sample_height = target_height;
      target_component.block_columns = ceil_blocks(target_width);
      target_component.block_rows = ceil_blocks(target_height);
      const std::uint64_t target_block_count =
          block_count(target_component.block_columns, target_component.block_rows);
      if (target_block_count >
          static_cast<std::uint64_t>(target_component.blocks.max_size())) {
        return std::unexpected(error(
            ChromaConversionErrorCode::allocation_failure,
            "The target chroma coefficient grid is too large."));
      }
      target_component.blocks.resize(static_cast<std::size_t>(target_block_count));

      auto converted = convert_component(
          source_component, source_table, target_component, *output_table,
          options.filter);
      if (!converted) {
        return std::unexpected(converted.error());
      }
    }
    return output;
  } catch (const std::bad_alloc&) {
    return std::unexpected(error(
        ChromaConversionErrorCode::allocation_failure,
        "Unable to allocate the 4:2:0 chroma conversion buffers."));
  } catch (const std::length_error&) {
    return std::unexpected(error(
        ChromaConversionErrorCode::allocation_failure,
        "The 4:2:0 chroma conversion exceeds a supported allocation size."));
  }
}

}  // namespace jpegtool
