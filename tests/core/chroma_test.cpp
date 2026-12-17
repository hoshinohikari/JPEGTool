#include "jpegtool/chroma.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <string>

namespace {

jpegtool::JpegImage shared_table_444_image() {
  jpegtool::JpegImage image;
  image.info.width = 9;
  image.info.height = 7;
  image.info.data_precision = 8;
  image.info.sampling = jpegtool::JpegSampling::yuv444;

  jpegtool::JpegQuantizationTable shared_table;
  shared_table.id = 0;
  shared_table.values.fill(1);
  image.quantization_tables[0] = shared_table;

  for (jpegtool::JpegComponent& component : image.components) {
    component.horizontal_sampling_factor = 1;
    component.vertical_sampling_factor = 1;
    component.quantization_table_id = 0;
    component.sample_width = 9;
    component.sample_height = 7;
    component.block_columns = 2;
    component.block_rows = 1;
    component.blocks.resize(2);
  }

  for (std::size_t coefficient = 0; coefficient < 64; ++coefficient) {
    image.components[0].blocks[0][coefficient] =
        static_cast<std::int16_t>(static_cast<int>(coefficient) - 32);
    image.components[0].blocks[1][coefficient] =
        static_cast<std::int16_t>(32 - static_cast<int>(coefficient));
  }
  // These DC-only blocks reconstruct to zero in the first eight columns and
  // one in the visible ninth column, exercising the filter across a block edge.
  image.components[1].blocks[1][0] = 8;

  return image;
}

jpegtool::JpegImage chroma_filter_experiment_image() {
  jpegtool::JpegImage image;
  image.info.width = 25;
  image.info.height = 17;
  image.info.data_precision = 8;
  image.info.sampling = jpegtool::JpegSampling::yuv444;

  jpegtool::JpegQuantizationTable table;
  table.id = 0;
  table.values.fill(1);
  image.quantization_tables[0] = table;
  for (jpegtool::JpegComponent& component : image.components) {
    component.horizontal_sampling_factor = 1;
    component.vertical_sampling_factor = 1;
    component.quantization_table_id = 0;
    component.sample_width = image.info.width;
    component.sample_height = image.info.height;
    component.block_columns = 4;
    component.block_rows = 3;
    component.blocks.resize(12);
  }
  // A compact saturated patch creates ringing at both horizontal and vertical
  // edges while retaining a small, reproducible reference fixture.
  image.components[1].blocks[1 * 4 + 1][0] = 160;
  return image;
}

TEST(ChromaConversion, UsesCanonicalFilterNames) {
  const std::array filters{
      jpegtool::ChromaFilter::box,
      jpegtool::ChromaFilter::bilinear,
      jpegtool::ChromaFilter::bicubic,
      jpegtool::ChromaFilter::lanczos2,
      jpegtool::ChromaFilter::lanczos3,
      jpegtool::ChromaFilter::mitchell_netravali,
  };
  const std::array names{
      "box", "bilinear", "bicubic", "lanczos2", "lanczos3",
      "mitchell-netravali",
  };
  for (std::size_t index = 0; index < filters.size(); ++index) {
    EXPECT_EQ(jpegtool::chroma_filter_name(filters[index]), names[index]);
  }
  EXPECT_EQ(jpegtool::chroma_filter_name(
                static_cast<jpegtool::ChromaFilter>(255)),
            "unknown");
}

TEST(ChromaConversion, ReportsExclusiveBasisPhaseTimings) {
  const auto basis = jpegtool::make_chroma_quantization_basis(
      shared_table_444_image(), jpegtool::ChromaFilter::box);

  ASSERT_TRUE(basis.has_value())
      << (basis.has_value() ? "" : basis.error().message);
  const auto& timings = basis->phase_timings;
  const double phase_sum = timings.source_idct_ms +
                           timings.horizontal_filter_ms +
                           timings.vertical_filter_ms +
                           timings.target_dct_and_basis_overhead_ms;
  EXPECT_GT(timings.basis_total_ms, 0.0);
  EXPECT_GE(timings.source_idct_ms, 0.0);
  EXPECT_GE(timings.horizontal_filter_ms, 0.0);
  EXPECT_GE(timings.vertical_filter_ms, 0.0);
  EXPECT_GE(timings.target_dct_and_basis_overhead_ms, 0.0);
  EXPECT_NEAR(phase_sum, timings.basis_total_ms, 1e-9);
}

TEST(ChromaConversion, BoxFilterMatchesReferenceAcrossBlockEdgeAndOddSize) {
  const jpegtool::JpegImage source = shared_table_444_image();
  const auto converted = jpegtool::downsample_chroma_to_420(
      source, {.filter = jpegtool::ChromaFilter::box, .quality = 100});

  ASSERT_TRUE(converted.has_value())
      << (converted.has_value() ? "" : converted.error().message);
  EXPECT_EQ(converted->info.sampling, jpegtool::JpegSampling::yuv420);
  EXPECT_EQ(converted->info.width, 9);
  EXPECT_EQ(converted->info.height, 7);
  EXPECT_EQ(converted->components[1].sample_width, 5);
  EXPECT_EQ(converted->components[1].sample_height, 4);
  EXPECT_EQ(converted->components[1].block_columns, 1);
  EXPECT_EQ(converted->components[1].block_rows, 1);

  // Literal coefficient vector produced by reference/jpegtool_reference using
  // IDCT -> box downsample -> edge-padded DCT -> Q100 quantization.
  jpegtool::JpegBlock expected_chroma{};
  expected_chroma[0] = 4;
  expected_chroma[1] = -4;
  expected_chroma[3] = 1;
  expected_chroma[5] = -1;
  expected_chroma[7] = 1;
  EXPECT_EQ(converted->components[1].blocks[0], expected_chroma);

  EXPECT_EQ(converted->components[0].blocks, source.components[0].blocks);
  ASSERT_TRUE(converted->quantization_tables[0].has_value());
  EXPECT_EQ(converted->quantization_tables[0]->values,
            source.quantization_tables[0]->values);
  EXPECT_NE(converted->components[1].quantization_table_id,
            converted->components[0].quantization_table_id);
  EXPECT_EQ(converted->components[1].quantization_table_id,
            converted->components[2].quantization_table_id);
}

TEST(ChromaConversion, Lanczos3MatchesReferenceAcrossBlockEdgeAndOddSize) {
  const jpegtool::JpegImage source = shared_table_444_image();
  const auto converted = jpegtool::downsample_chroma_to_420(
      source, {.filter = jpegtool::ChromaFilter::lanczos3, .quality = 100});

  ASSERT_TRUE(converted.has_value())
      << (converted.has_value() ? "" : converted.error().message);
  jpegtool::JpegBlock expected_chroma{};
  expected_chroma[0] = 4;
  expected_chroma[1] = -3;
  expected_chroma[3] = 1;
  expected_chroma[5] = -1;
  expected_chroma[7] = 1;
  // Literal output from the independent Python float64 IDCT/filter/DCT oracle.
  EXPECT_EQ(converted->components[1].blocks[0], expected_chroma);
}

TEST(ChromaConversion, ExperimentalFiltersAndOptionsMatchIndependentVectors) {
  const jpegtool::JpegImage source = chroma_filter_experiment_image();
  struct FilterCase {
    jpegtool::ChromaFilter filter;
    jpegtool::ChromaEdgeRule edge;
    bool anti_ringing;
    std::array<std::int16_t, 5> expected;
  };
  const std::array<FilterCase, 8> cases{{
      {jpegtool::ChromaFilter::box, jpegtool::ChromaEdgeRule::replicate, false,
       {40, -36, 13, -9, 7}},
      {jpegtool::ChromaFilter::bilinear, jpegtool::ChromaEdgeRule::replicate,
       false, {38, -33, 12, -4, 4}},
      {jpegtool::ChromaFilter::bicubic, jpegtool::ChromaEdgeRule::replicate,
       false, {39, -35, 13, -6, 5}},
      {jpegtool::ChromaFilter::lanczos2, jpegtool::ChromaEdgeRule::replicate,
       false, {39, -35, 13, -6, 5}},
      {jpegtool::ChromaFilter::lanczos3, jpegtool::ChromaEdgeRule::replicate,
       false, {39, -35, 13, -7, 6}},
      {jpegtool::ChromaFilter::mitchell_netravali,
       jpegtool::ChromaEdgeRule::replicate, false, {38, -33, 12, -5, 4}},
      {jpegtool::ChromaFilter::lanczos3, jpegtool::ChromaEdgeRule::mirror,
       false, {39, -35, 13, -7, 5}},
      {jpegtool::ChromaFilter::lanczos3, jpegtool::ChromaEdgeRule::replicate,
       true, {39, -35, 12, -7, 6}},
  }};
  constexpr std::array<std::size_t, 5> coefficient_indices{0, 1, 3, 5, 7};

  for (const FilterCase& test_case : cases) {
    const auto converted = jpegtool::downsample_chroma_to_420(
        source, {.filter = test_case.filter,
                 .quality = 100,
                 .edge = test_case.edge,
                 .anti_ringing = test_case.anti_ringing});

    ASSERT_TRUE(converted.has_value())
        << (converted.has_value() ? "" : converted.error().message);
    ASSERT_FALSE(converted->components[1].blocks.empty());
    for (std::size_t i = 0; i < coefficient_indices.size(); ++i) {
      EXPECT_EQ(converted->components[1].blocks[0][coefficient_indices[i]],
                test_case.expected[i]);
    }
  }
}

TEST(ChromaConversion, FixedQualityUsesStandardChromaTableAndQ100UsesOnes) {
  const jpegtool::JpegImage source = shared_table_444_image();
  const auto quality_77 = jpegtool::downsample_chroma_to_420(
      source, {.filter = jpegtool::ChromaFilter::box, .quality = 77});
  ASSERT_TRUE(quality_77.has_value())
      << (quality_77.has_value() ? "" : quality_77.error().message);
  const auto table_id = quality_77->components[1].quantization_table_id;
  ASSERT_TRUE(quality_77->quantization_tables[table_id].has_value());
  const std::array<std::uint16_t, 8> expected_first_row{8, 8, 11, 22,
                                                        46, 46, 46, 46};
  EXPECT_TRUE(std::equal(expected_first_row.begin(), expected_first_row.end(),
                         quality_77->quantization_tables[table_id]->values.begin()));

  const auto quality_100 = jpegtool::downsample_chroma_to_420(
      source, {.filter = jpegtool::ChromaFilter::box, .quality = 100});
  ASSERT_TRUE(quality_100.has_value())
      << (quality_100.has_value() ? "" : quality_100.error().message);
  const auto q100_id = quality_100->components[1].quantization_table_id;
  ASSERT_TRUE(quality_100->quantization_tables[q100_id].has_value());
  EXPECT_TRUE(std::all_of(
      quality_100->quantization_tables[q100_id]->values.begin(),
      quality_100->quantization_tables[q100_id]->values.end(),
      [](std::uint16_t value) { return value == 1; }));
}

TEST(ChromaConversion, RejectsSecondDownsamplingOf420Input) {
  const auto first = jpegtool::downsample_chroma_to_420(
      shared_table_444_image(),
      {.filter = jpegtool::ChromaFilter::box, .quality = 100});
  ASSERT_TRUE(first.has_value());

  const auto second = jpegtool::downsample_chroma_to_420(*first);
  ASSERT_FALSE(second.has_value());
  EXPECT_EQ(second.error().code,
            jpegtool::ChromaConversionErrorCode::unsupported_sampling);
  EXPECT_NE(second.error().message.find("already 4:2:0"), std::string::npos);
}

TEST(ChromaConversion, HalfTiesRoundAwayFromZeroLikeReference) {
  EXPECT_EQ(*jpegtool::round_half_away_from_zero(0.5), 1);
  EXPECT_EQ(*jpegtool::round_half_away_from_zero(-0.5), -1);
  EXPECT_EQ(*jpegtool::round_half_away_from_zero(1.5), 2);
  EXPECT_EQ(*jpegtool::round_half_away_from_zero(-1.5), -2);
}

TEST(ChromaConversion, KeepsFloatSamplesOutsideEightBitRangeUntilDct) {
  jpegtool::JpegImage source = shared_table_444_image();
  for (jpegtool::JpegBlock& block : source.components[1].blocks) {
    block[0] = 2400;
  }
  for (jpegtool::JpegBlock& block : source.components[2].blocks) {
    block[0] = -2400;
  }
  const auto converted = jpegtool::downsample_chroma_to_420(
      source, {.filter = jpegtool::ChromaFilter::lanczos3, .quality = 100});
  ASSERT_TRUE(converted.has_value())
      << (converted.has_value() ? "" : converted.error().message);

  EXPECT_EQ(converted->components[1].blocks[0][0], 2400);
  EXPECT_EQ(converted->components[2].blocks[0][0], -2400);
}

TEST(ChromaConversion, WorkspaceEstimateDoesNotScaleWithImageHeight) {
  const auto workspace =
      jpegtool::chroma_workspace_memory_bytes(7952, jpegtool::ChromaFilter::lanczos3);
  ASSERT_TRUE(workspace.has_value());
  EXPECT_GT(*workspace, 0);
  EXPECT_LT(*workspace, std::uint64_t{7952} * 5304 * sizeof(double));
}

TEST(ChromaConversion, ReusesUnquantizedTargetBasisForIndependentQuantization) {
  const jpegtool::JpegImage source = shared_table_444_image();
  const auto basis = jpegtool::make_chroma_quantization_basis(
      source, jpegtool::ChromaFilter::box);
  ASSERT_TRUE(basis.has_value())
      << (basis.has_value() ? "" : basis.error().message);
  ASSERT_EQ(basis->components[0].sample_width, 5U);
  ASSERT_EQ(basis->components[0].sample_height, 4U);
  ASSERT_EQ(basis->components[0].unquantized_blocks.size(), 1U);
  EXPECT_EQ(basis->components[0].component_id,
            source.components[1].component_id);

  jpegtool::JpegQuantizationTable q100;
  q100.id = 1;
  q100.values.fill(1);
  const auto quantized =
      jpegtool::quantize_chroma_basis(basis->components[0], q100);
  const auto fixed = jpegtool::downsample_chroma_to_420(
      source, {.filter = jpegtool::ChromaFilter::box, .quality = 100});
  ASSERT_TRUE(quantized.has_value())
      << (quantized.has_value() ? "" : quantized.error().message);
  ASSERT_TRUE(fixed.has_value())
      << (fixed.has_value() ? "" : fixed.error().message);
  EXPECT_EQ(quantized->blocks, fixed->components[1].blocks);
  EXPECT_EQ(quantized->sample_width, fixed->components[1].sample_width);
  EXPECT_EQ(quantized->sample_height, fixed->components[1].sample_height);
}

TEST(ChromaConversion, EstimatesRetainedBasisAndDetectsOverflow) {
  const auto small = jpegtool::chroma_quantization_basis_memory_bytes(9, 7);
  ASSERT_TRUE(small.has_value())
      << (small.has_value() ? "" : small.error().message);
  EXPECT_EQ(*small, 2U * 64U * sizeof(double));

  const auto too_large = jpegtool::chroma_quantization_basis_memory_bytes(
      std::numeric_limits<std::uint32_t>::max(),
      std::numeric_limits<std::uint32_t>::max());
  ASSERT_FALSE(too_large.has_value());
  EXPECT_EQ(too_large.error().code,
            jpegtool::ChromaConversionErrorCode::numeric_failure);
}

}  // namespace
