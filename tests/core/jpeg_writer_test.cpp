#include <cstdlib>
#include <cstdio>
#include <jpeglib.h>

#include <array>
#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

#include "jpegtool/coefficient_compare.hpp"
#include "jpegtool/jpeg_reader.hpp"
#include "jpegtool/jpeg_writer.hpp"

namespace {

std::vector<std::uint8_t> make_source_jpeg(bool use_420, bool progressive) {
  jpeg_compress_struct compressor{};
  jpeg_error_mgr error{};
  compressor.err = jpeg_std_error(&error);
  jpeg_create_compress(&compressor);

  unsigned char* encoded = nullptr;
  unsigned long encoded_size = 0;
  jpeg_mem_dest(&compressor, &encoded, &encoded_size);

  compressor.image_width = 19;
  compressor.image_height = 17;
  compressor.input_components = 3;
  compressor.in_color_space = JCS_YCbCr;
  jpeg_set_defaults(&compressor);
  compressor.comp_info[0].h_samp_factor = use_420 ? 2 : 1;
  compressor.comp_info[0].v_samp_factor = use_420 ? 2 : 1;
  compressor.comp_info[1].h_samp_factor = 1;
  compressor.comp_info[1].v_samp_factor = 1;
  compressor.comp_info[2].h_samp_factor = 1;
  compressor.comp_info[2].v_samp_factor = 1;
  jpeg_set_quality(&compressor, 91, TRUE);
  for (std::size_t table_id = 0; table_id < 2; ++table_id) {
    for (std::size_t i = 0; i < DCTSIZE2; ++i) {
      compressor.quant_tbl_ptrs[table_id]->quantval[i] =
          static_cast<UINT16>(1 + ((i * (table_id + 3) + table_id * 11) % 61));
    }
  }
  if (progressive) {
    jpeg_simple_progression(&compressor);
  }
  jpeg_start_compress(&compressor, TRUE);

  const unsigned char app_payload[] = {'t', 0, 'e', 's', 't'};
  const unsigned char comment_payload[] = {'r', 'o', 'u', 'n', 'd', 't', 'r', 'i', 'p'};
  jpeg_write_marker(&compressor, JPEG_APP0 + 3, app_payload,
                    sizeof(app_payload));
  jpeg_write_marker(&compressor, JPEG_COM, comment_payload,
                    sizeof(comment_payload));

  std::vector<JSAMPLE> row(compressor.image_width * 3);
  for (JDIMENSION y = 0; y < compressor.image_height; ++y) {
    for (JDIMENSION x = 0; x < compressor.image_width; ++x) {
      row[x * 3] = static_cast<JSAMPLE>((x * 13 + y * 7) & 0xff);
      row[x * 3 + 1] = static_cast<JSAMPLE>((x * 5 + y * 17 + 83) & 0xff);
      row[x * 3 + 2] = static_cast<JSAMPLE>((x * 19 + y * 3 + 151) & 0xff);
    }
    JSAMPROW scanline = row.data();
    EXPECT_EQ(jpeg_write_scanlines(&compressor, &scanline, 1), 1);
  }

  jpeg_finish_compress(&compressor);
  std::vector<std::uint8_t> result(encoded, encoded + encoded_size);
  std::free(encoded);
  jpeg_destroy_compress(&compressor);
  return result;
}

}  // namespace

TEST(JpegWriter, RoundTripsAllSamplingAndScanModesWithoutRequantizing) {
  constexpr std::array<jpegtool::JpegScanMode, 3> scan_modes{
      jpegtool::JpegScanMode::sequential,
      jpegtool::JpegScanMode::progressive,
      jpegtool::JpegScanMode::preserve};

  for (const bool use_420 : {false, true}) {
    for (const bool progressive_input : {false, true}) {
      const auto source_bytes = make_source_jpeg(use_420, progressive_input);
      const auto source = jpegtool::read_jpeg(source_bytes);
      ASSERT_TRUE(source.has_value())
          << (source.has_value() ? "" : source.error().message);
      EXPECT_EQ(source->info.sampling,
                use_420 ? jpegtool::JpegSampling::yuv420
                        : jpegtool::JpegSampling::yuv444);
      EXPECT_EQ(source->info.encoding,
                progressive_input ? jpegtool::JpegEncoding::progressive
                                  : jpegtool::JpegEncoding::baseline);

      for (const jpegtool::JpegScanMode scan_mode : scan_modes) {
        SCOPED_TRACE(::testing::Message()
                     << "sampling=" << (use_420 ? "4:2:0" : "4:4:4")
                     << ", input="
                     << (progressive_input ? "progressive" : "sequential")
                     << ", requested scan mode="
                     << static_cast<int>(scan_mode));

        const auto encoded =
            jpegtool::write_jpeg_coefficients(*source, {.scan_mode = scan_mode});
        ASSERT_TRUE(encoded.has_value())
            << (encoded.has_value() ? "" : encoded.error().message);

        const auto output = jpegtool::read_jpeg(*encoded);
        ASSERT_TRUE(output.has_value())
            << (output.has_value() ? "" : output.error().message);
        EXPECT_EQ(output->info.width, source->info.width);
        EXPECT_EQ(output->info.height, source->info.height);
        EXPECT_EQ(output->info.sampling, source->info.sampling);
        const jpegtool::JpegEncoding expected_encoding =
            scan_mode == jpegtool::JpegScanMode::progressive ||
                    (scan_mode == jpegtool::JpegScanMode::preserve &&
                     progressive_input)
                ? jpegtool::JpegEncoding::progressive
                : jpegtool::JpegEncoding::baseline;
        EXPECT_EQ(output->info.encoding, expected_encoding);

        const auto comparison =
            jpegtool::compare_coefficients(*source, *output);
        ASSERT_TRUE(comparison.has_value())
            << (comparison.has_value() ? "" : comparison.error().message);
        for (std::size_t component_index = 0;
             component_index < source->components.size(); ++component_index) {
          const auto& expected_component = source->components[component_index];
          const auto& actual_component = output->components[component_index];
          const auto& component_result = comparison->components[component_index];
          EXPECT_EQ(actual_component.component_id, expected_component.component_id);
          EXPECT_EQ(actual_component.horizontal_sampling_factor,
                    expected_component.horizontal_sampling_factor);
          EXPECT_EQ(actual_component.vertical_sampling_factor,
                    expected_component.vertical_sampling_factor);
          EXPECT_EQ(actual_component.quantization_table_id,
                    expected_component.quantization_table_id);
          EXPECT_EQ(actual_component.blocks, expected_component.blocks);
          EXPECT_TRUE(component_result.coefficients_comparable);
          ASSERT_TRUE(component_result.differing_coefficient_count.has_value());
          EXPECT_EQ(*component_result.differing_coefficient_count, 0);
          ASSERT_TRUE(component_result.quantization_table.has_value());
          EXPECT_EQ(component_result.quantization_table->differing_entry_count,
                    0);
        }

        for (std::size_t table_id = 0;
             table_id < source->quantization_tables.size(); ++table_id) {
          ASSERT_EQ(output->quantization_tables[table_id].has_value(),
                    source->quantization_tables[table_id].has_value());
          if (!source->quantization_tables[table_id].has_value()) {
            continue;
          }
          EXPECT_EQ(output->quantization_tables[table_id]->id,
                    source->quantization_tables[table_id]->id);
          EXPECT_EQ(output->quantization_tables[table_id]->values,
                    source->quantization_tables[table_id]->values);
        }

        ASSERT_EQ(output->markers.size(), source->markers.size());
        for (std::size_t marker_index = 0;
             marker_index < source->markers.size(); ++marker_index) {
          EXPECT_EQ(output->markers[marker_index].code,
                    source->markers[marker_index].code);
          EXPECT_EQ(output->markers[marker_index].sequence,
                    source->markers[marker_index].sequence);
          EXPECT_EQ(output->markers[marker_index].original_data_length,
                    source->markers[marker_index].original_data_length);
          EXPECT_EQ(output->markers[marker_index].data,
                    source->markers[marker_index].data);
        }
      }
    }
  }
}

TEST(JpegWriter, CountOnlyDestinationMatchesTheVectorWriter) {
  constexpr std::array<jpegtool::JpegScanMode, 3> scan_modes{
      jpegtool::JpegScanMode::sequential,
      jpegtool::JpegScanMode::progressive,
      jpegtool::JpegScanMode::preserve};

  for (const bool use_420 : {false, true}) {
    for (const bool progressive_input : {false, true}) {
      const auto source_bytes = make_source_jpeg(use_420, progressive_input);
      const auto source = jpegtool::read_jpeg(source_bytes);
      ASSERT_TRUE(source.has_value())
          << (source.has_value() ? "" : source.error().message);
      auto large_output_image = *source;
      large_output_image.markers.push_back(jpegtool::JpegMarker{
          .code = JPEG_APP0 + 11,
          .sequence = 99,
          .original_data_length = 40000,
          .data = std::vector<std::uint8_t>(40000, 0xa5),
      });

      for (const jpegtool::JpegScanMode scan_mode : scan_modes) {
        SCOPED_TRACE(::testing::Message()
                     << "sampling=" << (use_420 ? "4:2:0" : "4:4:4")
                     << ", progressive input=" << progressive_input
                     << ", scan mode=" << static_cast<int>(scan_mode));
        const auto encoded = jpegtool::write_jpeg_coefficients(
            large_output_image, {.scan_mode = scan_mode});
        ASSERT_TRUE(encoded.has_value())
            << (encoded.has_value() ? "" : encoded.error().message);
        const auto count = jpegtool::count_jpeg_coefficients(
            large_output_image, {.scan_mode = scan_mode});
        ASSERT_TRUE(count.has_value())
            << (count.has_value() ? "" : count.error().message);
        EXPECT_EQ(*count, encoded->size());
      }
    }
  }
}
