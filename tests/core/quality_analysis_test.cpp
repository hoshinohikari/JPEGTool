#include <cstdio>
#include <jpeglib.h>
#include <lcms2.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>

#include <gtest/gtest.h>

#include "jpegtool/quality_analysis.hpp"

namespace jpegtool {
namespace {

[[nodiscard]] std::vector<std::uint8_t> encode_rgb(
    std::uint32_t width, std::uint32_t height,
    const std::vector<std::uint8_t>& pixels, int quality,
    bool subsample_420,
    const std::vector<std::uint8_t>& icc_profile = {}) {
  jpeg_compress_struct compressor{};
  jpeg_error_mgr error{};
  compressor.err = jpeg_std_error(&error);
  jpeg_create_compress(&compressor);
  unsigned char* encoded = nullptr;
  unsigned long encoded_size = 0;
  jpeg_mem_dest(&compressor, &encoded, &encoded_size);
  compressor.image_width = width;
  compressor.image_height = height;
  compressor.input_components = 3;
  compressor.in_color_space = JCS_RGB;
  jpeg_set_defaults(&compressor);
  if (!subsample_420) {
    for (int component = 0; component < compressor.num_components; ++component) {
      compressor.comp_info[component].h_samp_factor = 1;
      compressor.comp_info[component].v_samp_factor = 1;
    }
  }
  jpeg_set_quality(&compressor, quality, TRUE);
  jpeg_start_compress(&compressor, TRUE);
  if (!icc_profile.empty()) {
    constexpr std::array<unsigned char, 12> signature{
        'I', 'C', 'C', '_', 'P', 'R', 'O', 'F', 'I', 'L', 'E', 0};
    constexpr unsigned char fragment_count = 2;
    for (unsigned char sequence = 1; sequence <= fragment_count; ++sequence) {
      const std::size_t first =
          icc_profile.size() * static_cast<std::size_t>(sequence - 1) /
          fragment_count;
      const std::size_t last =
          icc_profile.size() * static_cast<std::size_t>(sequence) /
          fragment_count;
      std::vector<unsigned char> marker(14 + last - first);
      std::copy(signature.begin(), signature.end(), marker.begin());
      marker[12] = sequence;
      marker[13] = fragment_count;
      std::copy(icc_profile.begin() + static_cast<std::ptrdiff_t>(first),
                icc_profile.begin() + static_cast<std::ptrdiff_t>(last),
                marker.begin() + 14);
      jpeg_write_marker(&compressor, JPEG_APP0 + 2, marker.data(),
                        static_cast<unsigned int>(marker.size()));
    }
  }
  while (compressor.next_scanline < compressor.image_height) {
    JSAMPROW row = const_cast<JSAMPROW>(
        pixels.data() + static_cast<std::size_t>(compressor.next_scanline) * width * 3);
    jpeg_write_scanlines(&compressor, &row, 1);
  }
  jpeg_finish_compress(&compressor);
  std::vector<std::uint8_t> result(encoded, encoded + encoded_size);
  std::free(encoded);
  jpeg_destroy_compress(&compressor);
  return result;
}

[[nodiscard]] std::vector<std::uint8_t> saturated_edges(std::uint32_t width,
                                                        std::uint32_t height) {
  std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 3);
  for (std::uint32_t y = 0; y < height; ++y) {
    for (std::uint32_t x = 0; x < width; ++x) {
      const std::size_t offset = (static_cast<std::size_t>(y) * width + x) * 3;
      const bool left = x < width / 2;
      const bool upper = y < height / 2;
      pixels[offset] = left ? 255 : 8;
      pixels[offset + 1] = upper ? 14 : 236;
      pixels[offset + 2] = left ? 16 : 244;
    }
  }
  return pixels;
}

TEST(QualityAnalysis, IdenticalSyntheticJpegsHaveZeroDeltaEAndInfinitePsnr) {
  constexpr std::uint32_t width = 32;
  constexpr std::uint32_t height = 24;
  const auto pixels = saturated_edges(width, height);
  const auto jpeg = encode_rgb(width, height, pixels, 95, false);

  const auto analysis = analyze_jpeg_quality(jpeg, jpeg);

  ASSERT_TRUE(analysis.has_value());
  EXPECT_EQ(analysis->width, width);
  EXPECT_EQ(analysis->height, height);
  EXPECT_EQ(analysis->pixels, static_cast<std::uint64_t>(width) * height);
  EXPECT_DOUBLE_EQ(analysis->delta_e00.mean, 0.0);
  EXPECT_DOUBLE_EQ(analysis->delta_e00.maximum, 0.0);
  EXPECT_FALSE(analysis->channels.red.decibels.has_value());
  EXPECT_FALSE(analysis->channels.cb.decibels.has_value());
  EXPECT_EQ(analysis->channels.cb.sample_count, analysis->pixels);
  EXPECT_FALSE(analysis->input_icc_embedded);
  EXPECT_FALSE(analysis->output_icc_embedded);
  ASSERT_FALSE(analysis->worst_regions.empty());
  EXPECT_EQ(analysis->worst_regions.front().width, 16u);
  EXPECT_EQ(analysis->worst_regions.front().height, 16u);
}

TEST(QualityAnalysis, ReportsChromaAndColorLossForSynthetic420Conversion) {
  constexpr std::uint32_t width = 33;
  constexpr std::uint32_t height = 25;
  const auto pixels = saturated_edges(width, height);
  const auto input = encode_rgb(width, height, pixels, 95, false);
  const auto output = encode_rgb(width, height, pixels, 95, true);

  const auto analysis = analyze_jpeg_quality(input, output);

  ASSERT_TRUE(analysis.has_value());
  EXPECT_GT(analysis->delta_e00.mean, 0.0);
  EXPECT_GT(analysis->delta_e00.maximum, 0.0);
  ASSERT_TRUE(analysis->channels.cb.decibels.has_value());
  ASSERT_TRUE(analysis->channels.cr.decibels.has_value());
  EXPECT_LT(*analysis->channels.cb.decibels, 100.0);
  EXPECT_LT(*analysis->channels.cr.decibels, 100.0);
  EXPECT_EQ(analysis->channels.y.sample_count, analysis->pixels);
  EXPECT_EQ(analysis->channels.cb.sample_count, analysis->pixels);
  ASSERT_FALSE(analysis->worst_regions.empty());
  EXPECT_GE(analysis->worst_regions.front().maximum_delta_e00,
            analysis->worst_regions.front().mean_delta_e00);
}

TEST(QualityAnalysis, ReassemblesFragmentedIccAndUsesItsColorSpace) {
  constexpr std::uint32_t width = 24;
  constexpr std::uint32_t height = 16;
  const auto pixels = saturated_edges(width, height);
  const auto unprofiled = encode_rgb(width, height, pixels, 95, false);

  cmsHPROFILE profile = cmsCreate_sRGBProfile();
  ASSERT_NE(profile, nullptr);
  cmsUInt32Number profile_size = 0;
  ASSERT_TRUE(cmsSaveProfileToMem(profile, nullptr, &profile_size));
  ASSERT_GT(profile_size, 2u);
  std::vector<std::uint8_t> profile_bytes(profile_size);
  ASSERT_TRUE(cmsSaveProfileToMem(profile, profile_bytes.data(), &profile_size));
  cmsCloseProfile(profile);
  const auto profiled =
      encode_rgb(width, height, pixels, 95, false, profile_bytes);

  const auto analysis = analyze_jpeg_quality(unprofiled, profiled);

  ASSERT_TRUE(analysis.has_value());
  EXPECT_FALSE(analysis->input_icc_embedded);
  EXPECT_TRUE(analysis->output_icc_embedded);
  EXPECT_LT(analysis->delta_e00.mean, 0.01);
  EXPECT_LT(analysis->delta_e00.maximum, 0.1);
}

TEST(QualityAnalysis, AppliesTheComposedTransformToTheInputPixels) {
  constexpr std::uint32_t width = 24;
  constexpr std::uint32_t height = 16;
  const auto source_pixels = saturated_edges(width, height);
  std::vector<std::uint8_t> rotated_pixels(source_pixels.size());
  for (std::uint32_t y = 0; y < height; ++y) {
    for (std::uint32_t x = 0; x < width; ++x) {
      const std::uint32_t output_x = height - 1 - y;
      const std::uint32_t output_y = x;
      const std::size_t source_offset =
          (static_cast<std::size_t>(y) * width + x) * 3;
      const std::size_t output_offset =
          (static_cast<std::size_t>(output_y) * height + output_x) * 3;
      std::copy_n(source_pixels.data() + source_offset, 3,
                  rotated_pixels.data() + output_offset);
    }
  }
  const auto source = encode_rgb(width, height, source_pixels, 100, false);
  const auto rotated = encode_rgb(height, width, rotated_pixels, 100, false);

  const auto analysis = analyze_jpeg_quality(
      source, rotated,
      {.input_transform = DirectionTransform::rotate_90_cw});

  ASSERT_TRUE(analysis.has_value());
  EXPECT_EQ(analysis->width, height);
  EXPECT_EQ(analysis->height, width);
  EXPECT_EQ(analysis->orientation, "source transformed by rotate_90_cw; output stored orientation");
}

TEST(QualityAnalysis, RejectsAWorkspaceThatExceedsTheRequestedLimit) {
  constexpr std::uint32_t width = 8;
  constexpr std::uint32_t height = 8;
  const auto pixels = saturated_edges(width, height);
  const auto jpeg = encode_rgb(width, height, pixels, 90, false);

  const auto analysis = analyze_jpeg_quality(
      jpeg, jpeg, {.memory_limit_bytes = 1});

  ASSERT_FALSE(analysis.has_value());
  EXPECT_EQ(analysis.error().code, QualityAnalysisErrorCode::resource_limit);
  EXPECT_EQ(analysis.error().memory_limit_bytes, 1u);
  EXPECT_GT(analysis.error().estimated_memory_bytes, 1u);
}

}  // namespace
}  // namespace jpegtool
