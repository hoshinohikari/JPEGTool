#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "jpegtool/coefficient_compare.hpp"

namespace {

std::uint32_t blocks_for(std::uint32_t samples) {
  return samples / 8 + static_cast<std::uint32_t>(samples % 8 != 0);
}

jpegtool::JpegQuantizationTable make_table(std::uint8_t id) {
  jpegtool::JpegQuantizationTable table;
  table.id = id;
  for (std::size_t i = 0; i < table.values.size(); ++i) {
    table.values[i] = static_cast<std::uint16_t>(i + 1);
  }
  return table;
}

jpegtool::JpegImage make_image(std::uint32_t width = 17,
                               std::uint32_t height = 9,
                               jpegtool::JpegSampling sampling =
                                   jpegtool::JpegSampling::yuv444) {
  jpegtool::JpegImage image;
  image.info.width = width;
  image.info.height = height;
  image.info.sampling = sampling;
  image.quantization_tables[0] = make_table(0);
  image.quantization_tables[1] = make_table(1);
  image.quantization_tables[2] = make_table(2);

  for (std::size_t i = 0; i < image.components.size(); ++i) {
    auto& component = image.components[i];
    component.component_id = static_cast<std::uint8_t>(i + 1);
    component.quantization_table_id = i == 0 ? 0 : 1;
    if (i == 0) {
      component.horizontal_sampling_factor =
          sampling == jpegtool::JpegSampling::yuv420 ? 2 : 1;
      component.vertical_sampling_factor =
          sampling == jpegtool::JpegSampling::yuv420 ? 2 : 1;
      component.sample_width = width;
      component.sample_height = height;
    } else {
      component.horizontal_sampling_factor = 1;
      component.vertical_sampling_factor = 1;
      component.sample_width =
          sampling == jpegtool::JpegSampling::yuv420 ? width / 2 + width % 2
                                                     : width;
      component.sample_height =
          sampling == jpegtool::JpegSampling::yuv420 ? height / 2 + height % 2
                                                     : height;
    }
    component.block_columns = blocks_for(component.sample_width);
    component.block_rows = blocks_for(component.sample_height);
    component.blocks.resize(static_cast<std::size_t>(component.block_columns) *
                            component.block_rows);
  }
  return image;
}

void add_icc_fragment(jpegtool::JpegImage& image, std::uint8_t sequence,
                      std::uint8_t total,
                      std::initializer_list<std::uint8_t> payload) {
  jpegtool::JpegMarker marker;
  marker.code = 0xE2;
  marker.data = {'I', 'C', 'C', '_', 'P', 'R', 'O', 'F', 'I', 'L', 'E', 0,
                 sequence, total};
  marker.data.insert(marker.data.end(), payload.begin(), payload.end());
  marker.original_data_length =
      static_cast<std::uint32_t>(marker.data.size());
  image.markers.push_back(std::move(marker));
}

}  // namespace

TEST(CoefficientComparison, IdenticalImagesHaveZeroPerComponentDifferences) {
  const auto image = make_image();

  const auto result = jpegtool::compare_coefficients(image, image);

  ASSERT_TRUE(result.has_value()) << result.error().message;
  EXPECT_TRUE(result->image_dimensions_match);
  for (const auto& component : result->components) {
    EXPECT_TRUE(component.coefficients_comparable);
    EXPECT_EQ(component.differing_coefficient_count, 0U);
    EXPECT_FALSE(component.first_difference.has_value());
    ASSERT_TRUE(component.quantization_table.has_value());
    EXPECT_EQ(component.quantization_table->differing_entry_count, 0U);
    EXPECT_FALSE(component.quantization_table->first_difference.has_value());
  }
  EXPECT_EQ(result->icc_profile.status,
            jpegtool::IccProfileComparisonStatus::identical);
}

TEST(CoefficientComparison, ReportsTheFirstCoefficientDifferenceAndCount) {
  const auto left = make_image();
  auto right = left;
  right.components[0].blocks[5][17] = -12;
  right.components[0].blocks[0][0] = 8;

  const auto result = jpegtool::compare_coefficients(left, right);

  ASSERT_TRUE(result.has_value()) << result.error().message;
  const auto& luma = result->components[0];
  ASSERT_TRUE(luma.coefficients_comparable);
  EXPECT_EQ(luma.differing_coefficient_count, 2U);
  ASSERT_TRUE(luma.first_difference.has_value());
  EXPECT_EQ(luma.first_difference->block_x, 0U);
  EXPECT_EQ(luma.first_difference->block_y, 0U);
  EXPECT_EQ(luma.first_difference->frequency_u, 0U);
  EXPECT_EQ(luma.first_difference->frequency_v, 0U);
  EXPECT_EQ(luma.first_difference->left_value, 0);
  EXPECT_EQ(luma.first_difference->right_value, 8);
}

TEST(CoefficientComparison, ComparesTableContentsInsteadOfTableIds) {
  auto left = make_image();
  auto right = left;
  right.components[0].quantization_table_id = 2;
  right.quantization_tables[2]->id = 2;

  const auto result = jpegtool::compare_coefficients(left, right);

  ASSERT_TRUE(result.has_value()) << result.error().message;
  ASSERT_TRUE(result->components[0].quantization_table.has_value());
  EXPECT_EQ(result->components[0].quantization_table->differing_entry_count,
            0U);
  EXPECT_FALSE(
      result->components[0].quantization_table->first_difference.has_value());
}

TEST(CoefficientComparison, ReportsQuantizationEntryDifferencesSeparately) {
  auto left = make_image();
  auto right = left;
  right.quantization_tables[0]->values[10] = 200;

  const auto result = jpegtool::compare_coefficients(left, right);

  ASSERT_TRUE(result.has_value()) << result.error().message;
  const auto& table = result->components[0].quantization_table;
  ASSERT_TRUE(table.has_value());
  EXPECT_EQ(table->differing_entry_count, 1U);
  ASSERT_TRUE(table->first_difference.has_value());
  EXPECT_EQ(table->first_difference->frequency_u, 2U);
  EXPECT_EQ(table->first_difference->frequency_v, 1U);
  EXPECT_EQ(table->first_difference->left_value, 11U);
  EXPECT_EQ(table->first_difference->right_value, 200U);
  EXPECT_EQ(result->components[0].differing_coefficient_count, 0U);
}

TEST(CoefficientComparison, ComparesLumaAcrossSamplingAndRejectsUnalignedChroma) {
  const auto left = make_image(17, 9, jpegtool::JpegSampling::yuv444);
  const auto right = make_image(17, 9, jpegtool::JpegSampling::yuv420);

  const auto result = jpegtool::compare_coefficients(left, right);

  ASSERT_TRUE(result.has_value()) << result.error().message;
  const auto& luma = result->components[0];
  EXPECT_TRUE(luma.coefficients_comparable);
  EXPECT_EQ(luma.differing_coefficient_count, 0U);
  for (std::size_t i = 1; i < result->components.size(); ++i) {
    const auto& chroma = result->components[i];
    EXPECT_FALSE(chroma.coefficients_comparable);
    EXPECT_FALSE(chroma.differing_coefficient_count.has_value());
    EXPECT_FALSE(chroma.first_difference.has_value());
    EXPECT_NE(std::find(chroma.incomparable_reasons.begin(),
                        chroma.incomparable_reasons.end(),
                        jpegtool::CoefficientIncomparableReason::
                            sampling_grid_mismatch),
              chroma.incomparable_reasons.end());
  }
}

TEST(CoefficientComparison, ReportsDifferentVisibleImageDimensionsAsIncomparable) {
  const auto left = make_image();
  const auto right = make_image(18, 9);

  const auto result = jpegtool::compare_coefficients(left, right);

  ASSERT_TRUE(result.has_value()) << result.error().message;
  EXPECT_FALSE(result->image_dimensions_match);
  for (const auto& component : result->components) {
    EXPECT_FALSE(component.coefficients_comparable);
    EXPECT_FALSE(component.differing_coefficient_count.has_value());
    EXPECT_NE(std::find(component.incomparable_reasons.begin(),
                        component.incomparable_reasons.end(),
                        jpegtool::CoefficientIncomparableReason::
                            image_dimensions_mismatch),
              component.incomparable_reasons.end());
  }
}

TEST(CoefficientComparison, UsesOnlyEffectiveBlocksForOddImageDimensions) {
  // 17x9 4:2:0 has a 3x2 Y grid and 2x1 chroma grids in the reader's view.
  const auto left = make_image(17, 9, jpegtool::JpegSampling::yuv420);
  const auto right = left;

  const auto result = jpegtool::compare_coefficients(left, right);

  ASSERT_TRUE(result.has_value()) << result.error().message;
  EXPECT_EQ(result->components[0].differing_coefficient_count, 0U);
  EXPECT_EQ(result->components[1].differing_coefficient_count, 0U);
  EXPECT_EQ(left.components[0].blocks.size(), 6U);
  EXPECT_EQ(left.components[1].blocks.size(), 2U);
}

TEST(CoefficientComparison, RejectsMissingOrExtraEffectiveBlocks) {
  auto malformed = make_image();
  malformed.components[0].blocks.pop_back();

  const auto result = jpegtool::compare_coefficients(malformed, make_image());

  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code,
            jpegtool::CoefficientComparisonErrorCode::
                effective_block_count_mismatch);
  EXPECT_FALSE(result.error().is_right_image);
  EXPECT_EQ(result.error().component_index, 0U);

  auto padded = make_image();
  padded.components[0].blocks.emplace_back();
  const auto with_padding =
      jpegtool::compare_coefficients(padded, make_image());

  ASSERT_FALSE(with_padding.has_value());
  EXPECT_EQ(with_padding.error().code,
            jpegtool::CoefficientComparisonErrorCode::
                effective_block_count_mismatch);
}

TEST(CoefficientComparison, ReportsMissingReferencedQuantizationTableAsError) {
  auto malformed = make_image();
  malformed.quantization_tables[0].reset();

  const auto result = jpegtool::compare_coefficients(malformed, make_image());

  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code,
            jpegtool::CoefficientComparisonErrorCode::
                missing_quantization_table);
  EXPECT_EQ(result.error().component_index, 0U);
}

TEST(CoefficientComparison, AssemblesIccFragmentsBySequenceForIdentity) {
  auto left = make_image();
  auto right = make_image();
  add_icc_fragment(left, 2, 2, {'C', 'D'});
  add_icc_fragment(left, 1, 2, {'A', 'B'});
  add_icc_fragment(right, 1, 2, {'A', 'B'});
  add_icc_fragment(right, 2, 2, {'C', 'D'});

  const auto result = jpegtool::compare_coefficients(left, right);

  ASSERT_TRUE(result.has_value()) << result.error().message;
  EXPECT_EQ(result->icc_profile.status,
            jpegtool::IccProfileComparisonStatus::identical);
}

TEST(CoefficientComparison, DistinguishesIccChangesAndReportsMalformedProfiles) {
  auto left = make_image();
  auto right = make_image();
  add_icc_fragment(left, 1, 1, {'A', 'B'});
  add_icc_fragment(right, 1, 1, {'A', 'C'});

  auto different = jpegtool::compare_coefficients(left, right);
  ASSERT_TRUE(different.has_value()) << different.error().message;
  EXPECT_EQ(different->icc_profile.status,
            jpegtool::IccProfileComparisonStatus::different);

  right.markers.clear();
  const auto missing = jpegtool::compare_coefficients(left, right);
  ASSERT_TRUE(missing.has_value()) << missing.error().message;
  EXPECT_EQ(missing->icc_profile.status,
            jpegtool::IccProfileComparisonStatus::different);

  add_icc_fragment(right, 1, 2, {'A', 'C'});
  auto malformed = jpegtool::compare_coefficients(left, right);
  ASSERT_TRUE(malformed.has_value()) << malformed.error().message;
  EXPECT_EQ(malformed->icc_profile.status,
            jpegtool::IccProfileComparisonStatus::unavailable);
  EXPECT_TRUE(malformed->icc_profile.right_unavailable_reason.has_value());
}
