#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "jpegtool/coefficient_compare.hpp"
#include "jpegtool/orientation_transform.hpp"

namespace {

jpegtool::JpegImage make_image(
    std::uint32_t width, std::uint32_t height,
    jpegtool::JpegSampling sampling = jpegtool::JpegSampling::yuv444,
    bool allocate_blocks = true) {
  jpegtool::JpegImage image;
  image.info.width = width;
  image.info.height = height;
  image.info.sampling = sampling;
  jpegtool::JpegQuantizationTable table;
  table.id = 0;
  table.values.fill(1);
  image.quantization_tables[0] = table;
  for (std::size_t i = 0; i < image.components.size(); ++i) {
    auto& component = image.components[i];
    component.component_id = static_cast<std::uint8_t>(i + 1);
    component.horizontal_sampling_factor =
        sampling == jpegtool::JpegSampling::yuv420 && i == 0 ? 2 : 1;
    component.vertical_sampling_factor =
        sampling == jpegtool::JpegSampling::yuv420 && i == 0 ? 2 : 1;
    component.quantization_table_id = 0;
    component.sample_width = sampling == jpegtool::JpegSampling::yuv420 && i != 0
                                 ? width / 2 + width % 2
                                 : width;
    component.sample_height = sampling == jpegtool::JpegSampling::yuv420 && i != 0
                                  ? height / 2 + height % 2
                                  : height;
    component.block_columns = width / 8 + static_cast<std::uint32_t>(width % 8 != 0);
    if (sampling == jpegtool::JpegSampling::yuv420 && i != 0) {
      component.block_columns = component.sample_width / 8 +
                                static_cast<std::uint32_t>(component.sample_width % 8 != 0);
    }
    component.block_rows = component.sample_height / 8 +
                           static_cast<std::uint32_t>(component.sample_height % 8 != 0);
    if (allocate_blocks) {
      component.blocks.resize(static_cast<std::size_t>(component.block_columns) *
                              component.block_rows);
    }
  }
  return image;
}

void add_exif_fields(jpegtool::JpegImage& image,
                     std::optional<std::uint16_t> orientation,
                     std::optional<std::uint16_t> ycbcr_positioning,
                     bool little_endian = true) {
  jpegtool::JpegMarker marker;
  marker.code = 0xE1;
  marker.data = {'E', 'x', 'i', 'f', 0, 0,
                 static_cast<std::uint8_t>(little_endian ? 'I' : 'M'),
                 static_cast<std::uint8_t>(little_endian ? 'I' : 'M')};
  auto append16 = [&](std::uint16_t value) {
    if (little_endian) {
      marker.data.push_back(static_cast<std::uint8_t>(value));
      marker.data.push_back(static_cast<std::uint8_t>(value >> 8));
    } else {
      marker.data.push_back(static_cast<std::uint8_t>(value >> 8));
      marker.data.push_back(static_cast<std::uint8_t>(value));
    }
  };
  auto append32 = [&](std::uint32_t value) {
    if (little_endian) {
      for (int shift = 0; shift < 32; shift += 8) {
        marker.data.push_back(static_cast<std::uint8_t>(value >> shift));
      }
    } else {
      for (int shift = 24; shift >= 0; shift -= 8) {
        marker.data.push_back(static_cast<std::uint8_t>(value >> shift));
      }
    }
  };
  append16(42);
  append32(8);
  const auto field_count = static_cast<std::uint16_t>(orientation.has_value()) +
                           static_cast<std::uint16_t>(ycbcr_positioning.has_value());
  append16(field_count);
  auto append_short_field = [&](std::uint16_t tag, std::uint16_t value) {
    append16(tag);
    append16(3);
    append32(1);
    append16(value);
    append16(0);
  };
  if (orientation.has_value()) {
    append_short_field(0x0112, *orientation);
  }
  if (ycbcr_positioning.has_value()) {
    append_short_field(0x0213, *ycbcr_positioning);
  }
  append32(0);
  marker.original_data_length = static_cast<std::uint32_t>(marker.data.size());
  image.markers.push_back(std::move(marker));
}

void add_orientation(jpegtool::JpegImage& image, std::uint16_t orientation) {
  add_exif_fields(image, orientation, std::nullopt);
}

struct BlockPoint {
  std::uint32_t x;
  std::uint32_t y;
  std::uint32_t columns;
  std::uint32_t rows;
};

BlockPoint map_block_point(jpegtool::DirectionTransform transform,
                           BlockPoint point) {
  switch (transform) {
    case jpegtool::DirectionTransform::identity:
      return point;
    case jpegtool::DirectionTransform::flip_horizontal:
      return {point.columns - 1 - point.x, point.y, point.columns, point.rows};
    case jpegtool::DirectionTransform::rotate_180:
      return {point.columns - 1 - point.x, point.rows - 1 - point.y,
              point.columns, point.rows};
    case jpegtool::DirectionTransform::flip_vertical:
      return {point.x, point.rows - 1 - point.y, point.columns, point.rows};
    case jpegtool::DirectionTransform::transpose:
      return {point.y, point.x, point.rows, point.columns};
    case jpegtool::DirectionTransform::rotate_90_cw:
      return {point.rows - 1 - point.y, point.x, point.rows, point.columns};
    case jpegtool::DirectionTransform::transverse:
      return {point.rows - 1 - point.y, point.columns - 1 - point.x,
              point.rows, point.columns};
    case jpegtool::DirectionTransform::rotate_270_cw:
      return {point.y, point.columns - 1 - point.x, point.rows, point.columns};
  }
  return point;
}

constexpr std::array<jpegtool::DirectionTransform, 8> kTransforms{
    jpegtool::DirectionTransform::identity,
    jpegtool::DirectionTransform::flip_horizontal,
    jpegtool::DirectionTransform::rotate_180,
    jpegtool::DirectionTransform::flip_vertical,
    jpegtool::DirectionTransform::transpose,
    jpegtool::DirectionTransform::rotate_90_cw,
    jpegtool::DirectionTransform::transverse,
    jpegtool::DirectionTransform::rotate_270_cw};

jpegtool::JpegImage make_labelled_image() {
  auto image = make_image(24, 16);
  image.quantization_tables[0] = jpegtool::JpegQuantizationTable{.id = 0};
  for (std::size_t frequency = 0; frequency < 64; ++frequency) {
    image.quantization_tables[0]->values[frequency] =
        static_cast<std::uint16_t>(frequency * 3 + 1);
  }
  for (std::size_t component = 0; component < image.components.size(); ++component) {
    for (std::size_t block = 0;
         block < image.components[component].blocks.size(); ++block) {
      auto& coefficients = image.components[component].blocks[block];
      coefficients[0] = static_cast<std::int16_t>(1000 + component * 100 + block);
    }
  }
  return image;
}

}  // namespace

TEST(OrientationTransform, ReportsValidityAxisSwapAndNameForAllMappings) {
  const std::array expected{
      std::pair{jpegtool::DirectionTransform::identity, false},
      std::pair{jpegtool::DirectionTransform::flip_horizontal, false},
      std::pair{jpegtool::DirectionTransform::rotate_180, false},
      std::pair{jpegtool::DirectionTransform::flip_vertical, false},
      std::pair{jpegtool::DirectionTransform::transpose, true},
      std::pair{jpegtool::DirectionTransform::rotate_90_cw, true},
      std::pair{jpegtool::DirectionTransform::transverse, true},
      std::pair{jpegtool::DirectionTransform::rotate_270_cw, true},
  };
  const std::array expected_names{
      "identity", "flip_horizontal", "rotate_180", "flip_vertical",
      "transpose", "rotate_90_cw", "transverse", "rotate_270_cw"};

  for (std::size_t index = 0; index < expected.size(); ++index) {
    const auto [transform, swaps_axes] = expected[index];
    EXPECT_TRUE(jpegtool::direction_transform_is_valid(transform));
    EXPECT_EQ(jpegtool::direction_transform_swaps_axes(transform), swaps_axes)
        << static_cast<unsigned>(transform);
    EXPECT_EQ(jpegtool::direction_transform_name(transform),
              expected_names[index]);
  }
  constexpr auto invalid = static_cast<jpegtool::DirectionTransform>(0);
  EXPECT_FALSE(jpegtool::direction_transform_is_valid(invalid));
  EXPECT_FALSE(jpegtool::direction_transform_swaps_axes(invalid));
  EXPECT_EQ(jpegtool::direction_transform_name(invalid), "unknown");
}

TEST(OrientationTransform, DisplayOrientationComposesBeforeExplicitOperation) {
  auto image = make_image(17, 9);
  add_orientation(image, 6);
  const jpegtool::DirectionRequest request{
      .reference = jpegtool::DirectionReference::display,
      .operations = {jpegtool::DirectionTransform::rotate_270_cw},
  };

  const auto plan = jpegtool::plan_direction_transform(image, request);

  ASSERT_TRUE(plan.has_value()) << plan.error().message;
  EXPECT_EQ(plan->transform, jpegtool::DirectionTransform::identity);
  EXPECT_EQ(plan->output_width, 17U);
  EXPECT_EQ(plan->output_height, 9U);
}

TEST(OrientationTransform, MapsAllSixtyFourExifAndExplicitCombinations) {
  const auto source = make_labelled_image();
  for (std::uint16_t orientation = 1; orientation <= 8; ++orientation) {
    for (const auto operation : kTransforms) {
      auto image = source;
      add_orientation(image, orientation);
      const jpegtool::DirectionRequest request{
          .reference = jpegtool::DirectionReference::display,
          .operations = {operation},
      };
      SCOPED_TRACE("EXIF orientation=" + std::to_string(orientation) +
                   " operation=" +
                   std::to_string(static_cast<unsigned>(operation)));

      const auto transformed = jpegtool::transform_jpeg_image(image, request);

      ASSERT_TRUE(transformed.has_value()) << transformed.error().message;
      const bool expected_to_swap_axes =
          (orientation >= 5) != (static_cast<std::uint8_t>(operation) >= 5);
      EXPECT_EQ(transformed->info.width, expected_to_swap_axes ? 16U : 24U);
      EXPECT_EQ(transformed->info.height, expected_to_swap_axes ? 24U : 16U);
      for (std::size_t component_index = 0;
           component_index < source.components.size(); ++component_index) {
        const auto& before = source.components[component_index];
        const auto& after = transformed->components[component_index];
        EXPECT_EQ(after.sample_width, transformed->info.width);
        EXPECT_EQ(after.sample_height, transformed->info.height);
        for (std::uint32_t y = 0; y < before.block_rows; ++y) {
          for (std::uint32_t x = 0; x < before.block_columns; ++x) {
            auto point = map_block_point(
                static_cast<jpegtool::DirectionTransform>(orientation),
                {x, y, before.block_columns, before.block_rows});
            point = map_block_point(operation, point);
            const auto source_index =
                static_cast<std::size_t>(y) * before.block_columns + x;
            const auto target_index =
                static_cast<std::size_t>(point.y) * after.block_columns + point.x;
            EXPECT_EQ(after.blocks[target_index][0], before.blocks[source_index][0]);
          }
        }
      }

      const auto comparison = jpegtool::compare_coefficients_after_inverse_transform(
          image, *transformed, request);
      ASSERT_TRUE(comparison.has_value());
      for (const auto& component : comparison->components) {
        ASSERT_TRUE(component.coefficients_comparable);
        EXPECT_EQ(component.differing_coefficient_count, 0U);
        ASSERT_TRUE(component.quantization_table.has_value());
        EXPECT_EQ(component.quantization_table->differing_entry_count, 0U);
      }
    }
  }
}

TEST(OrientationTransform, MapsFrequencySignsAndSharedAsymmetricTables) {
  auto source = make_image(8, 8);
  jpegtool::JpegQuantizationTable table;
  table.id = 0;
  for (std::size_t i = 0; i < table.values.size(); ++i) {
    table.values[i] = static_cast<std::uint16_t>(11 + 3 * i);
  }
  source.quantization_tables[0] = table;
  for (std::size_t component = 0; component < source.components.size(); ++component) {
    source.components[component].quantization_table_id = 0;
    for (std::size_t frequency = 0; frequency < 64; ++frequency) {
      source.components[component].blocks[0][frequency] =
          static_cast<std::int16_t>(100 + component * 100 + frequency);
    }
  }

  for (const auto transform : kTransforms) {
    const jpegtool::DirectionRequest request{
        .reference = jpegtool::DirectionReference::stored,
        .operations = {transform},
    };
    const auto output = jpegtool::transform_jpeg_image(source, request);
    ASSERT_TRUE(output.has_value()) << output.error().message;
    for (std::size_t component = 0; component < source.components.size(); ++component) {
      for (std::uint32_t v = 0; v < 8; ++v) {
        for (std::uint32_t u = 0; u < 8; ++u) {
          const bool swaps_axes = static_cast<std::uint8_t>(transform) >= 5;
          const std::uint32_t source_u = swaps_axes ? v : u;
          const std::uint32_t source_v = swaps_axes ? u : v;
          auto expected = static_cast<std::int32_t>(
              source.components[component].blocks[0][source_v * 8 + source_u]);
          bool negate = false;
          switch (transform) {
            case jpegtool::DirectionTransform::flip_horizontal:
            case jpegtool::DirectionTransform::rotate_90_cw:
              negate = (u % 2) != 0;
              break;
            case jpegtool::DirectionTransform::flip_vertical:
            case jpegtool::DirectionTransform::rotate_270_cw:
              negate = (v % 2) != 0;
              break;
            case jpegtool::DirectionTransform::rotate_180:
            case jpegtool::DirectionTransform::transverse:
              negate = ((u + v) % 2) != 0;
              break;
            case jpegtool::DirectionTransform::identity:
            case jpegtool::DirectionTransform::transpose:
              break;
          }
          if (negate) {
            expected = -expected;
          }
          EXPECT_EQ(output->components[component].blocks[0][v * 8 + u], expected);
        }
      }
    }

    ASSERT_TRUE(output->quantization_tables[0].has_value());
    for (std::uint32_t v = 0; v < 8; ++v) {
      for (std::uint32_t u = 0; u < 8; ++u) {
        const auto source_index =
            static_cast<std::uint8_t>(transform) >= 5 ? u * 8 + v : v * 8 + u;
        EXPECT_EQ(output->quantization_tables[0]->values[v * 8 + u],
                  source.quantization_tables[0]->values[source_index]);
      }
    }
    EXPECT_EQ(output->components[0].quantization_table_id, 0);
    EXPECT_EQ(output->components[1].quantization_table_id, 0);
    EXPECT_EQ(output->components[2].quantization_table_id, 0);
  }
}

TEST(OrientationTransform, ReadsExifFieldsInBothTiffByteOrders) {
  for (const bool little_endian : {true, false}) {
    auto image = make_image(16, 16);
    add_exif_fields(image, 7, 2, little_endian);

    const auto metadata = jpegtool::read_exif_orientation_metadata(image);

    ASSERT_TRUE(metadata.has_value()) << metadata.error().message;
    EXPECT_EQ(metadata->orientation, 7U);
    EXPECT_TRUE(metadata->orientation_present);
    EXPECT_EQ(metadata->ycbcr_positioning, 2U);
  }
}

TEST(OrientationTransform, MissingExifOrientationDefaultsToIdentity) {
  const auto image = make_image(8, 8);

  const auto metadata = jpegtool::read_exif_orientation_metadata(image);

  ASSERT_TRUE(metadata.has_value()) << metadata.error().message;
  EXPECT_EQ(metadata->orientation, 1U);
  EXPECT_FALSE(metadata->orientation_present);
  EXPECT_FALSE(metadata->ycbcr_positioning.has_value());
}

TEST(OrientationTransform, RejectsMalformedAndConflictingExifDirectionFields) {
  auto malformed = make_image(16, 16);
  add_orientation(malformed, 6);
  malformed.markers.back().data[18] = 4;
  const auto malformed_metadata =
      jpegtool::read_exif_orientation_metadata(malformed);
  ASSERT_FALSE(malformed_metadata.has_value());
  EXPECT_EQ(malformed_metadata.error().code,
            jpegtool::DirectionTransformErrorCode::invalid_exif_metadata);
  EXPECT_EQ(malformed_metadata.error().exif_field_tag, 0x0112U);

  auto conflicting = make_image(16, 16);
  add_orientation(conflicting, 6);
  add_orientation(conflicting, 8);
  const auto conflicting_metadata =
      jpegtool::read_exif_orientation_metadata(conflicting);
  ASSERT_FALSE(conflicting_metadata.has_value());
  EXPECT_EQ(conflicting_metadata.error().code,
            jpegtool::DirectionTransformErrorCode::invalid_exif_metadata);
}

TEST(OrientationTransform, StoredReferenceIgnoresExifOrientation) {
  auto image = make_image(16, 24);
  add_orientation(image, 6);

  const auto display_plan = jpegtool::plan_direction_transform(
      image, {.reference = jpegtool::DirectionReference::display});
  const auto stored_plan = jpegtool::plan_direction_transform(
      image, {.reference = jpegtool::DirectionReference::stored});

  ASSERT_TRUE(display_plan.has_value()) << display_plan.error().message;
  ASSERT_TRUE(stored_plan.has_value()) << stored_plan.error().message;
  EXPECT_EQ(display_plan->transform,
            jpegtool::DirectionTransform::rotate_90_cw);
  EXPECT_EQ(stored_plan->transform, jpegtool::DirectionTransform::identity);
  EXPECT_EQ(display_plan->output_width, 24U);
  EXPECT_EQ(display_plan->output_height, 16U);
  EXPECT_EQ(stored_plan->output_width, 16U);
  EXPECT_EQ(stored_plan->output_height, 24U);
}

TEST(OrientationTransform, ChecksOnlyTheFinalMappingFor4033By3025) {
  const auto image = make_image(4033, 3025, jpegtool::JpegSampling::yuv444,
                                false);
  const jpegtool::DirectionRequest succeeds{
      .reference = jpegtool::DirectionReference::display,
      .operations = {jpegtool::DirectionTransform::rotate_90_cw,
                     jpegtool::DirectionTransform::flip_horizontal},
  };
  const jpegtool::DirectionRequest fails{
      .reference = jpegtool::DirectionReference::display,
      .operations = {jpegtool::DirectionTransform::flip_horizontal,
                     jpegtool::DirectionTransform::rotate_90_cw},
  };

  const auto successful_plan =
      jpegtool::plan_direction_transform(image, succeeds);
  const auto failed_plan = jpegtool::plan_direction_transform(image, fails);

  ASSERT_TRUE(successful_plan.has_value()) << successful_plan.error().message;
  EXPECT_EQ(successful_plan->transform, jpegtool::DirectionTransform::transpose);
  EXPECT_EQ(successful_plan->output_width, 3025U);
  EXPECT_EQ(successful_plan->output_height, 4033U);
  ASSERT_FALSE(failed_plan.has_value());
  EXPECT_EQ(failed_plan.error().code,
            jpegtool::DirectionTransformErrorCode::misaligned_transform);
  EXPECT_EQ(failed_plan.error().actual_edge_size, 4033U);
  EXPECT_EQ(failed_plan.error().required_multiple, 8U);
}

TEST(OrientationTransform, RejectsUnrepresentableCoSited420Location) {
  auto co_sited = make_image(32, 32, jpegtool::JpegSampling::yuv420);
  add_exif_fields(co_sited, 1, 2);
  const jpegtool::DirectionRequest horizontal_flip{
      .reference = jpegtool::DirectionReference::stored,
      .operations = {jpegtool::DirectionTransform::flip_horizontal},
  };

  const auto conflict =
      jpegtool::plan_direction_transform(co_sited, horizontal_flip);

  ASSERT_FALSE(conflict.has_value());
  EXPECT_EQ(conflict.error().code,
            jpegtool::DirectionTransformErrorCode::chroma_position_conflict);
  EXPECT_EQ(conflict.error().exif_field_tag, 0x0213U);

  auto centered = make_image(32, 32, jpegtool::JpegSampling::yuv420);
  add_exif_fields(centered, 1, 1);
  const auto allowed =
      jpegtool::plan_direction_transform(centered, horizontal_flip);
  ASSERT_TRUE(allowed.has_value()) << allowed.error().message;
}

TEST(OrientationTransform, TransposeSwapsVisibleGeometryAndJfifDensity) {
  auto image = make_image(17, 9);
  image.info.has_jfif_marker = true;
  image.info.x_density = 300;
  image.info.y_density = 200;
  const auto markers_before = image.markers;
  const jpegtool::DirectionRequest transpose{
      .reference = jpegtool::DirectionReference::stored,
      .operations = {jpegtool::DirectionTransform::transpose},
  };

  const auto output = jpegtool::transform_jpeg_image(image, transpose);

  ASSERT_TRUE(output.has_value()) << output.error().message;
  EXPECT_EQ(output->info.width, 9U);
  EXPECT_EQ(output->info.height, 17U);
  EXPECT_EQ(output->info.x_density, 200U);
  EXPECT_EQ(output->info.y_density, 300U);
  ASSERT_EQ(output->markers.size(), markers_before.size());
  for (std::size_t i = 0; i < markers_before.size(); ++i) {
    EXPECT_EQ(output->markers[i].data, markers_before[i].data);
    EXPECT_EQ(output->markers[i].sequence, markers_before[i].sequence);
  }
  for (const auto& component : output->components) {
    EXPECT_EQ(component.sample_width, 9U);
    EXPECT_EQ(component.sample_height, 17U);
    EXPECT_EQ(component.block_columns, 2U);
    EXPECT_EQ(component.block_rows, 3U);
  }
}

TEST(OrientationTransform, Transposes420ComponentGridsWithoutCroppingOddEdges) {
  const auto source = make_image(31, 17, jpegtool::JpegSampling::yuv420);
  const jpegtool::DirectionRequest transpose{
      .reference = jpegtool::DirectionReference::stored,
      .operations = {jpegtool::DirectionTransform::transpose},
  };

  const auto output = jpegtool::transform_jpeg_image(source, transpose);

  ASSERT_TRUE(output.has_value()) << output.error().message;
  EXPECT_EQ(output->info.width, 17U);
  EXPECT_EQ(output->info.height, 31U);
  EXPECT_EQ(output->components[0].sample_width, 17U);
  EXPECT_EQ(output->components[0].sample_height, 31U);
  EXPECT_EQ(output->components[1].sample_width, 9U);
  EXPECT_EQ(output->components[1].sample_height, 16U);
  EXPECT_EQ(output->components[1].block_columns, 2U);
  EXPECT_EQ(output->components[1].block_rows, 2U);
  EXPECT_EQ(output->components[0].horizontal_sampling_factor, 2U);
  EXPECT_EQ(output->components[0].vertical_sampling_factor, 2U);
  EXPECT_EQ(output->components[1].horizontal_sampling_factor, 1U);
  EXPECT_EQ(output->components[1].vertical_sampling_factor, 1U);

  const auto comparison = jpegtool::compare_coefficients_after_inverse_transform(
      source, *output, transpose);
  ASSERT_TRUE(comparison.has_value());
  for (const auto& component : comparison->components) {
    EXPECT_EQ(component.differing_coefficient_count, 0U);
    ASSERT_TRUE(component.quantization_table.has_value());
    EXPECT_EQ(component.quantization_table->differing_entry_count, 0U);
  }
}

TEST(OrientationTransform, ReportsCoefficientOverflowInsteadOfWrapping) {
  auto image = make_image(8, 8);
  image.components[0].blocks[0][1] = std::numeric_limits<std::int16_t>::min();
  const jpegtool::DirectionRequest horizontal_flip{
      .reference = jpegtool::DirectionReference::stored,
      .operations = {jpegtool::DirectionTransform::flip_horizontal},
  };

  const auto output = jpegtool::transform_jpeg_image(image, horizontal_flip);

  ASSERT_FALSE(output.has_value());
  EXPECT_EQ(output.error().code,
            jpegtool::DirectionTransformErrorCode::coefficient_overflow);
}
