#include <cstdio>
#include <cstdlib>
#include <jpeglib.h>

#include <algorithm>
#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

#include "jpegtool/jpeg_reader.hpp"

namespace {

std::vector<std::uint8_t> make_baseline_444_jpeg() {
  jpeg_compress_struct compressor{};
  jpeg_error_mgr error{};
  compressor.err = jpeg_std_error(&error);
  jpeg_create_compress(&compressor);

  unsigned char* encoded = nullptr;
  unsigned long encoded_size = 0;
  jpeg_mem_dest(&compressor, &encoded, &encoded_size);

  compressor.image_width = 17;
  compressor.image_height = 9;
  compressor.input_components = 3;
  compressor.in_color_space = JCS_YCbCr;
  jpeg_set_defaults(&compressor);
  compressor.comp_info[0].h_samp_factor = 1;
  compressor.comp_info[0].v_samp_factor = 1;
  compressor.comp_info[1].h_samp_factor = 1;
  compressor.comp_info[1].v_samp_factor = 1;
  compressor.comp_info[2].h_samp_factor = 1;
  compressor.comp_info[2].v_samp_factor = 1;
  jpeg_set_quality(&compressor, 100, TRUE);
  for (std::size_t i = 0; i < DCTSIZE2; ++i) {
    compressor.quant_tbl_ptrs[0]->quantval[i] =
        static_cast<UINT16>(i + 1);
  }
  jpeg_start_compress(&compressor, TRUE);

  std::vector<JSAMPLE> row(compressor.image_width * 3);
  for (JDIMENSION x = 0; x < compressor.image_width; ++x) {
    row[x * 3] = 80;
    row[x * 3 + 1] = 128;
    row[x * 3 + 2] = 128;
  }

  while (compressor.next_scanline < compressor.image_height) {
    JSAMPROW scanline = row.data();
    EXPECT_EQ(jpeg_write_scanlines(&compressor, &scanline, 1), 1);
  }

  jpeg_finish_compress(&compressor);
  std::vector<std::uint8_t> result(encoded, encoded + encoded_size);
  std::free(encoded);
  jpeg_destroy_compress(&compressor);
  return result;
}

std::vector<std::uint8_t> make_progressive_420_jpeg() {
  jpeg_compress_struct compressor{};
  jpeg_error_mgr error{};
  compressor.err = jpeg_std_error(&error);
  jpeg_create_compress(&compressor);

  unsigned char* encoded = nullptr;
  unsigned long encoded_size = 0;
  jpeg_mem_dest(&compressor, &encoded, &encoded_size);

  compressor.image_width = 17;
  compressor.image_height = 9;
  compressor.input_components = 3;
  compressor.in_color_space = JCS_YCbCr;
  jpeg_set_defaults(&compressor);
  compressor.comp_info[0].h_samp_factor = 2;
  compressor.comp_info[0].v_samp_factor = 2;
  compressor.comp_info[1].h_samp_factor = 1;
  compressor.comp_info[1].v_samp_factor = 1;
  compressor.comp_info[2].h_samp_factor = 1;
  compressor.comp_info[2].v_samp_factor = 1;
  jpeg_set_quality(&compressor, 100, TRUE);
  jpeg_simple_progression(&compressor);
  jpeg_start_compress(&compressor, TRUE);

  const unsigned char app_payload[] = {'A', 0, 'P', 'P'};
  const unsigned char comment_payload[] = {'o', 'k'};
  jpeg_write_marker(&compressor, JPEG_APP0 + 3, app_payload,
                    sizeof(app_payload));
  jpeg_write_marker(&compressor, JPEG_COM, comment_payload,
                    sizeof(comment_payload));

  std::vector<JSAMPLE> row(compressor.image_width * 3);
  for (JDIMENSION x = 0; x < compressor.image_width; ++x) {
    row[x * 3] = static_cast<JSAMPLE>(70 + x);
    row[x * 3 + 1] = 128;
    row[x * 3 + 2] = 128;
  }
  while (compressor.next_scanline < compressor.image_height) {
    JSAMPROW scanline = row.data();
    EXPECT_EQ(jpeg_write_scanlines(&compressor, &scanline, 1), 1);
  }

  jpeg_finish_compress(&compressor);
  std::vector<std::uint8_t> result(encoded, encoded + encoded_size);
  std::free(encoded);
  jpeg_destroy_compress(&compressor);
  return result;
}

std::vector<std::uint8_t> make_rgb_jpeg() {
  jpeg_compress_struct compressor{};
  jpeg_error_mgr error{};
  compressor.err = jpeg_std_error(&error);
  jpeg_create_compress(&compressor);

  unsigned char* encoded = nullptr;
  unsigned long encoded_size = 0;
  jpeg_mem_dest(&compressor, &encoded, &encoded_size);
  compressor.image_width = 8;
  compressor.image_height = 8;
  compressor.input_components = 3;
  compressor.in_color_space = JCS_RGB;
  jpeg_set_defaults(&compressor);
  jpeg_set_colorspace(&compressor, JCS_RGB);
  jpeg_set_quality(&compressor, 90, TRUE);
  jpeg_start_compress(&compressor, TRUE);

  std::vector<JSAMPLE> row(compressor.image_width * 3, 100);
  while (compressor.next_scanline < compressor.image_height) {
    JSAMPROW scanline = row.data();
    EXPECT_EQ(jpeg_write_scanlines(&compressor, &scanline, 1), 1);
  }

  jpeg_finish_compress(&compressor);
  std::vector<std::uint8_t> result(encoded, encoded + encoded_size);
  std::free(encoded);
  jpeg_destroy_compress(&compressor);
  return result;
}

std::size_t find_frame_code(const std::vector<std::uint8_t>& bytes) {
  std::size_t offset = 2;
  while (offset + 1 < bytes.size()) {
    if (bytes[offset] != 0xFF) {
      return bytes.size();
    }
    while (offset < bytes.size() && bytes[offset] == 0xFF) {
      ++offset;
    }
    if (offset >= bytes.size()) {
      return bytes.size();
    }
    const std::uint8_t marker = bytes[offset++];
    if (marker == 0xDA || marker == 0xD9) {
      return bytes.size();
    }
    if (marker == 0xD8 || marker == 0x01 ||
        (marker >= 0xD0 && marker <= 0xD7)) {
      continue;
    }
    if (offset + 1 >= bytes.size()) {
      return bytes.size();
    }
    const std::size_t segment_length =
        (static_cast<std::size_t>(bytes[offset]) << 8) | bytes[offset + 1];
    if (segment_length < 2 || segment_length > bytes.size() - offset) {
      return bytes.size();
    }
    const bool is_sof = marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 &&
                        marker != 0xC8 && marker != 0xCC;
    if (is_sof) {
      return offset - 1;
    }
    offset += segment_length;
  }
  return bytes.size();
}

}  // namespace

TEST(JpegReader, ReadsBaseline444MetadataAndEffectiveCoefficients) {
  const auto bytes = make_baseline_444_jpeg();

  const auto result = jpegtool::read_jpeg(bytes);

  ASSERT_TRUE(result.has_value()) << result.error().message;
  EXPECT_EQ(result->info.width, 17U);
  EXPECT_EQ(result->info.height, 9U);
  EXPECT_EQ(result->info.data_precision, 8);
  EXPECT_EQ(result->info.encoding, jpegtool::JpegEncoding::baseline);
  EXPECT_EQ(result->info.sampling, jpegtool::JpegSampling::yuv444)
      << static_cast<int>(result->components[0].horizontal_sampling_factor)
      << 'x'
      << static_cast<int>(result->components[0].vertical_sampling_factor);
  EXPECT_TRUE(result->info.has_jfif_marker);
  EXPECT_EQ(result->info.jfif_major_version, 1U);
  EXPECT_EQ(result->info.jfif_minor_version, 1U);
  ASSERT_EQ(result->components.size(), 3U);
  EXPECT_EQ(result->components[0].sample_width, 17U);
  EXPECT_EQ(result->components[0].sample_height, 9U);
  EXPECT_EQ(result->components[0].block_columns, 3U);
  EXPECT_EQ(result->components[0].block_rows, 2U);
  ASSERT_EQ(result->components[0].blocks.size(), 6U);
  EXPECT_EQ(result->components[0].blocks.front()[0], -384);
  ASSERT_TRUE(result->quantization_tables[0].has_value());
  EXPECT_EQ(result->quantization_tables[0]->values[0], 1U);
  EXPECT_EQ(result->quantization_tables[0]->values[1], 2U);
  EXPECT_EQ(result->quantization_tables[0]->values[8], 9U);
  EXPECT_EQ(result->quantization_tables[0]->values[63], 64U);
}

TEST(JpegReader, ReadsProgressive420ComponentsTablesAndMarkerPayloads) {
  const auto bytes = make_progressive_420_jpeg();

  const auto result = jpegtool::read_jpeg(bytes);

  ASSERT_TRUE(result.has_value()) << result.error().message;
  EXPECT_EQ(result->info.width, 17U);
  EXPECT_EQ(result->info.height, 9U);
  EXPECT_EQ(result->info.encoding, jpegtool::JpegEncoding::progressive);
  EXPECT_EQ(result->info.sampling, jpegtool::JpegSampling::yuv420);
  ASSERT_EQ(result->components.size(), 3U);
  EXPECT_EQ(result->components[0].block_columns, 3U);
  EXPECT_EQ(result->components[0].block_rows, 2U);
  EXPECT_EQ(result->components[1].sample_width, 9U);
  EXPECT_EQ(result->components[1].sample_height, 5U);
  EXPECT_EQ(result->components[1].block_columns, 2U);
  EXPECT_EQ(result->components[1].block_rows, 1U);
  EXPECT_EQ(result->components[2].blocks.size(), 2U);
  ASSERT_TRUE(result->quantization_tables[0].has_value());
  ASSERT_TRUE(result->quantization_tables[1].has_value());
  EXPECT_EQ(result->components[0].quantization_table_id, 0U);
  EXPECT_EQ(result->components[1].quantization_table_id, 1U);
  ASSERT_GE(result->markers.size(), 3U);

  const auto app = std::find_if(result->markers.begin(), result->markers.end(),
                                [](const auto& marker) {
                                  return marker.code == JPEG_APP0 + 3;
                                });
  ASSERT_NE(app, result->markers.end());
  EXPECT_EQ(app->original_data_length, 4U);
  EXPECT_EQ(app->data, (std::vector<std::uint8_t>{'A', 0, 'P', 'P'}));

  const auto comment =
      std::find_if(result->markers.begin(), result->markers.end(),
                   [](const auto& marker) { return marker.code == JPEG_COM; });
  ASSERT_NE(comment, result->markers.end());
  EXPECT_EQ(comment->data, (std::vector<std::uint8_t>{'o', 'k'}));
  EXPECT_LT(app->sequence, comment->sequence);
}

TEST(JpegReader, RejectsTruncatedEntropyDataAndRecoversForTheNextRead) {
  auto truncated = make_progressive_420_jpeg();
  ASSERT_GE(truncated.size(), 2U);
  truncated.resize(truncated.size() - 2);

  const auto failed = jpegtool::read_jpeg(truncated);

  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(failed.error().code, jpegtool::JpegReadErrorCode::corrupt_input);
  ASSERT_FALSE(failed.error().warnings.empty());
  EXPECT_FALSE(failed.error().message.empty());

  const auto recovered = jpegtool::read_jpeg(make_baseline_444_jpeg());
  ASSERT_TRUE(recovered.has_value()) << recovered.error().message;
}

TEST(JpegReader, RejectsInputsWhoseEstimatedPeakExceedsTheMemoryBudget) {
  const auto bytes = make_baseline_444_jpeg();
  const std::uint64_t limit = bytes.size() + 1;

  const auto result = jpegtool::read_jpeg(
      bytes, jpegtool::JpegReadOptions{.memory_limit_bytes = limit});

  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, jpegtool::JpegReadErrorCode::resource_limit);
  EXPECT_EQ(result.error().memory_limit_bytes, limit);
  EXPECT_GT(result.error().estimated_memory_bytes, limit);
}

TEST(JpegReader, ReadsWhenTheMemoryBudgetCoversTheEstimatedPeak) {
  const auto bytes = make_progressive_420_jpeg();
  const std::uint64_t limit = 2 * 1024 * 1024;

  const auto result = jpegtool::read_jpeg(
      bytes, jpegtool::JpegReadOptions{.memory_limit_bytes = limit});

  ASSERT_TRUE(result.has_value()) << result.error().message;
}

TEST(JpegReader, MapsResultConstructionBadAllocToResourceLimit) {
  const auto bytes = make_baseline_444_jpeg();
  const auto result = jpegtool::read_jpeg(
      bytes, jpegtool::JpegReadOptions{
                 .fail_result_allocation_for_testing = true});

  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code,
            jpegtool::JpegReadErrorCode::resource_limit);
  EXPECT_EQ(result.error().message,
            "Not enough memory to construct the JPEG reader result.");
  EXPECT_GT(result.error().estimated_memory_bytes, 0U);
}

TEST(JpegReader, RejectsRgbExtendedSequentialAnd422InputsExplicitly) {
  const auto rgb = jpegtool::read_jpeg(make_rgb_jpeg());
  ASSERT_FALSE(rgb.has_value());
  EXPECT_EQ(rgb.error().code, jpegtool::JpegReadErrorCode::unsupported_format);

  auto extended = make_baseline_444_jpeg();
  const std::size_t extended_frame = find_frame_code(extended);
  ASSERT_LT(extended_frame, extended.size());
  extended[extended_frame] = 0xC1;
  const auto extended_result = jpegtool::read_jpeg(extended);
  ASSERT_FALSE(extended_result.has_value());
  EXPECT_EQ(extended_result.error().code,
            jpegtool::JpegReadErrorCode::unsupported_format);

  auto sampling_422 = make_baseline_444_jpeg();
  const std::size_t sampling_frame = find_frame_code(sampling_422);
  ASSERT_LT(sampling_frame + 10, sampling_422.size());
  sampling_422[sampling_frame + 10] = 0x21;
  const auto sampling_result = jpegtool::read_jpeg(sampling_422);
  ASSERT_FALSE(sampling_result.has_value());
  EXPECT_EQ(sampling_result.error().code,
            jpegtool::JpegReadErrorCode::unsupported_format);
}

TEST(JpegReader, RejectsMultiPictureContainersAndMalformedHeaders) {
  auto mpo = make_baseline_444_jpeg();
  const std::uint8_t mpf_segment[] = {0xFF, JPEG_APP0 + 2, 0, 6,
                                      'M',  'P',          'F', 0};
  mpo.insert(mpo.begin() + 2, mpf_segment,
             mpf_segment + sizeof(mpf_segment));
  const auto mpf_result = jpegtool::read_jpeg(mpo);
  ASSERT_FALSE(mpf_result.has_value());
  EXPECT_EQ(mpf_result.error().code,
            jpegtool::JpegReadErrorCode::unsupported_format);

  const std::vector<std::uint8_t> malformed{0xFF, 0xD8, 0xFF, 0xD9};
  const auto malformed_result = jpegtool::read_jpeg(malformed);
  ASSERT_FALSE(malformed_result.has_value());
  EXPECT_EQ(malformed_result.error().code,
            jpegtool::JpegReadErrorCode::corrupt_input);

  const auto empty_result = jpegtool::read_jpeg({});
  ASSERT_FALSE(empty_result.has_value());
  EXPECT_EQ(empty_result.error().code,
            jpegtool::JpegReadErrorCode::invalid_input);
}
