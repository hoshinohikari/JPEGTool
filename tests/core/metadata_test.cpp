#include <array>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <jpeglib.h>

#include <gtest/gtest.h>

#include "jpegtool/metadata.hpp"

namespace {

void put_u16(std::vector<std::uint8_t>& bytes, std::size_t offset,
             std::uint16_t value, bool little_endian) {
  if (little_endian) {
    bytes[offset] = static_cast<std::uint8_t>(value & 0xff);
    bytes[offset + 1] = static_cast<std::uint8_t>(value >> 8);
  } else {
    bytes[offset] = static_cast<std::uint8_t>(value >> 8);
    bytes[offset + 1] = static_cast<std::uint8_t>(value & 0xff);
  }
}

void put_u32(std::vector<std::uint8_t>& bytes, std::size_t offset,
             std::uint32_t value, bool little_endian) {
  if (little_endian) {
    bytes[offset] = static_cast<std::uint8_t>(value & 0xff);
    bytes[offset + 1] = static_cast<std::uint8_t>((value >> 8) & 0xff);
    bytes[offset + 2] = static_cast<std::uint8_t>((value >> 16) & 0xff);
    bytes[offset + 3] = static_cast<std::uint8_t>(value >> 24);
  } else {
    bytes[offset] = static_cast<std::uint8_t>(value >> 24);
    bytes[offset + 1] = static_cast<std::uint8_t>((value >> 16) & 0xff);
    bytes[offset + 2] = static_cast<std::uint8_t>((value >> 8) & 0xff);
    bytes[offset + 3] = static_cast<std::uint8_t>(value & 0xff);
  }
}

std::uint16_t get_u16(std::span<const std::uint8_t> bytes, std::size_t offset,
                      bool little_endian) {
  return little_endian
             ? static_cast<std::uint16_t>(bytes[offset]) |
                   static_cast<std::uint16_t>(bytes[offset + 1] << 8)
             : static_cast<std::uint16_t>(bytes[offset] << 8) |
                   static_cast<std::uint16_t>(bytes[offset + 1]);
}

std::uint32_t get_u32(std::span<const std::uint8_t> bytes, std::size_t offset,
                      bool little_endian) {
  if (little_endian) {
    return static_cast<std::uint32_t>(bytes[offset]) |
           (static_cast<std::uint32_t>(bytes[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(bytes[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(bytes[offset + 3]) << 24);
  }
  return (static_cast<std::uint32_t>(bytes[offset]) << 24) |
         (static_cast<std::uint32_t>(bytes[offset + 1]) << 16) |
         (static_cast<std::uint32_t>(bytes[offset + 2]) << 8) |
         static_cast<std::uint32_t>(bytes[offset + 3]);
}

void write_ifd_short(std::vector<std::uint8_t>& bytes, std::size_t entry,
                     std::uint16_t tag, std::uint16_t value,
                     bool little_endian) {
  put_u16(bytes, entry, tag, little_endian);
  put_u16(bytes, entry + 2, 3, little_endian);
  put_u32(bytes, entry + 4, 1, little_endian);
  put_u16(bytes, entry + 8, value, little_endian);
  bytes[entry + 10] = 0;
  bytes[entry + 11] = 0;
}

void write_ifd_long(std::vector<std::uint8_t>& bytes, std::size_t entry,
                    std::uint16_t tag, std::uint32_t value,
                    bool little_endian) {
  put_u16(bytes, entry, tag, little_endian);
  put_u16(bytes, entry + 2, 4, little_endian);
  put_u32(bytes, entry + 4, 1, little_endian);
  put_u32(bytes, entry + 8, value, little_endian);
}

std::vector<std::uint8_t> make_raw_thumbnail_exif(bool little_endian,
                                                  std::uint16_t bits = 8,
                                                  std::uint32_t next_ifd = 0) {
  constexpr std::uint32_t ifd1_offset = 14;
  constexpr std::uint32_t ifd1_next_offset = 136;
  constexpr std::uint32_t pixel_offset = 140;
  std::vector<std::uint8_t> payload(6 + pixel_offset + 4);
  constexpr std::array<std::uint8_t, 6> signature{'E', 'x', 'i', 'f', 0, 0};
  std::copy(signature.begin(), signature.end(), payload.begin());
  const std::size_t tiff = 6;
  payload[tiff] = little_endian ? 'I' : 'M';
  payload[tiff + 1] = little_endian ? 'I' : 'M';
  put_u16(payload, tiff + 2, 42, little_endian);
  put_u32(payload, tiff + 4, 8, little_endian);
  put_u16(payload, tiff + 8, 0, little_endian);
  put_u32(payload, tiff + 10, ifd1_offset, little_endian);
  put_u16(payload, tiff + ifd1_offset, 10, little_endian);
  std::size_t entry = tiff + ifd1_offset + 2;
  write_ifd_short(payload, entry, 0x0100, 2, little_endian);
  entry += 12;
  write_ifd_short(payload, entry, 0x0101, 2, little_endian);
  entry += 12;
  write_ifd_short(payload, entry, 0x0102, bits, little_endian);
  entry += 12;
  write_ifd_short(payload, entry, 0x0103, 1, little_endian);
  entry += 12;
  write_ifd_short(payload, entry, 0x0106, 1, little_endian);
  entry += 12;
  write_ifd_long(payload, entry, 0x0111, pixel_offset, little_endian);
  entry += 12;
  write_ifd_short(payload, entry, 0x0115, 1, little_endian);
  entry += 12;
  write_ifd_short(payload, entry, 0x0116, 2, little_endian);
  entry += 12;
  write_ifd_long(payload, entry, 0x0117, 4, little_endian);
  entry += 12;
  write_ifd_short(payload, entry, 0x011c, 1, little_endian);
  put_u32(payload, tiff + ifd1_next_offset, next_ifd, little_endian);
  payload[tiff + pixel_offset] = 1;
  payload[tiff + pixel_offset + 1] = 2;
  payload[tiff + pixel_offset + 2] = 3;
  payload[tiff + pixel_offset + 3] = 4;
  return payload;
}

std::vector<std::uint8_t> make_rgb_thumbnail_exif() {
  constexpr std::uint32_t ifd1_offset = 14;
  constexpr std::uint32_t ifd1_next_offset = 136;
  constexpr std::uint32_t bits_offset = 140;
  constexpr std::uint32_t pixel_offset = 146;
  constexpr std::array<std::uint8_t, 12> pixels{
      1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
  std::vector<std::uint8_t> payload(6 + pixel_offset + pixels.size());
  constexpr std::array<std::uint8_t, 6> signature{'E', 'x', 'i', 'f', 0, 0};
  std::copy(signature.begin(), signature.end(), payload.begin());
  constexpr std::size_t tiff = 6;
  payload[tiff] = 'I';
  payload[tiff + 1] = 'I';
  put_u16(payload, tiff + 2, 42, true);
  put_u32(payload, tiff + 4, 8, true);
  put_u16(payload, tiff + 8, 0, true);
  put_u32(payload, tiff + 10, ifd1_offset, true);
  put_u16(payload, tiff + ifd1_offset, 10, true);
  std::size_t entry = tiff + ifd1_offset + 2;
  write_ifd_short(payload, entry, 0x0100, 2, true);
  entry += 12;
  write_ifd_short(payload, entry, 0x0101, 2, true);
  entry += 12;
  put_u16(payload, entry, 0x0102, true);
  put_u16(payload, entry + 2, 3, true);
  put_u32(payload, entry + 4, 3, true);
  put_u32(payload, entry + 8, bits_offset, true);
  entry += 12;
  write_ifd_short(payload, entry, 0x0103, 1, true);
  entry += 12;
  write_ifd_short(payload, entry, 0x0106, 2, true);
  entry += 12;
  write_ifd_long(payload, entry, 0x0111, pixel_offset, true);
  entry += 12;
  write_ifd_short(payload, entry, 0x0115, 3, true);
  entry += 12;
  write_ifd_short(payload, entry, 0x0116, 2, true);
  entry += 12;
  write_ifd_long(payload, entry, 0x0117,
                 static_cast<std::uint32_t>(pixels.size()), true);
  entry += 12;
  write_ifd_short(payload, entry, 0x011c, 1, true);
  put_u32(payload, tiff + ifd1_next_offset, 0, true);
  put_u16(payload, tiff + bits_offset, 8, true);
  put_u16(payload, tiff + bits_offset + 2, 8, true);
  put_u16(payload, tiff + bits_offset + 4, 8, true);
  std::copy(pixels.begin(), pixels.end(),
            payload.begin() + static_cast<std::ptrdiff_t>(tiff + pixel_offset));
  return payload;
}

std::vector<std::uint8_t> make_jpeg_bytes(std::uint32_t width,
                                          std::uint32_t height) {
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
  compressor.in_color_space = JCS_YCbCr;
  jpeg_set_defaults(&compressor);
  for (int component = 0; component < compressor.num_components; ++component) {
    compressor.comp_info[component].h_samp_factor = 1;
    compressor.comp_info[component].v_samp_factor = 1;
  }
  jpeg_set_quality(&compressor, 80, TRUE);
  jpeg_start_compress(&compressor, TRUE);
  std::vector<JSAMPLE> row(static_cast<std::size_t>(width) * 3);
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

std::vector<std::uint8_t> add_exif_orientation(
    const std::vector<std::uint8_t>& jpeg, std::uint16_t orientation) {
  const std::vector<std::uint8_t> exif{
      'E', 'x', 'i', 'f', 0, 0, 'I', 'I', 42, 0, 8, 0, 0, 0,
      1, 0, 0x12, 0x01, 3, 0, 1, 0, 0, 0,
      static_cast<std::uint8_t>(orientation & 0xff),
      static_cast<std::uint8_t>(orientation >> 8), 0, 0, 0, 0, 0, 0};
  const std::uint16_t segment_length =
      static_cast<std::uint16_t>(exif.size() + 2);
  std::vector<std::uint8_t> result{jpeg[0], jpeg[1], 0xff, 0xe1,
                                   static_cast<std::uint8_t>(segment_length >> 8),
                                   static_cast<std::uint8_t>(segment_length & 0xff)};
  result.insert(result.end(), exif.begin(), exif.end());
  result.insert(result.end(), jpeg.begin() + 2, jpeg.end());
  return result;
}

std::vector<std::uint8_t> make_jpeg_thumbnail_exif(
    std::span<const std::uint8_t> thumbnail, std::uint16_t width,
    std::uint16_t height, bool little_endian = true) {
  constexpr std::uint32_t ifd1_offset = 14;
  constexpr std::uint32_t ifd1_next_offset = 76;
  constexpr std::uint32_t jpeg_offset = 80;
  std::vector<std::uint8_t> payload(6 + jpeg_offset + thumbnail.size());
  constexpr std::array<std::uint8_t, 6> signature{'E', 'x', 'i', 'f', 0, 0};
  std::copy(signature.begin(), signature.end(), payload.begin());
  const std::size_t tiff = 6;
  payload[tiff] = little_endian ? 'I' : 'M';
  payload[tiff + 1] = little_endian ? 'I' : 'M';
  put_u16(payload, tiff + 2, 42, little_endian);
  put_u32(payload, tiff + 4, 8, little_endian);
  put_u16(payload, tiff + 8, 0, little_endian);
  put_u32(payload, tiff + 10, ifd1_offset, little_endian);
  put_u16(payload, tiff + ifd1_offset, 5, little_endian);
  std::size_t entry = tiff + ifd1_offset + 2;
  write_ifd_short(payload, entry, 0x0100, width, little_endian);
  entry += 12;
  write_ifd_short(payload, entry, 0x0101, height, little_endian);
  entry += 12;
  write_ifd_short(payload, entry, 0x0103, 6, little_endian);
  entry += 12;
  write_ifd_long(payload, entry, 0x0201, jpeg_offset, little_endian);
  entry += 12;
  write_ifd_long(payload, entry, 0x0202,
                 static_cast<std::uint32_t>(thumbnail.size()), little_endian);
  put_u32(payload, tiff + ifd1_next_offset, 0, little_endian);
  std::copy(thumbnail.begin(), thumbnail.end(),
            payload.begin() + static_cast<std::ptrdiff_t>(tiff + jpeg_offset));
  return payload;
}

std::vector<std::uint8_t> make_photoshop_resource(
    std::uint16_t resource_id, std::span<const std::uint8_t> resource_data) {
  std::vector<std::uint8_t> block{'8', 'B', 'I', 'M'};
  block.push_back(static_cast<std::uint8_t>(resource_id >> 8));
  block.push_back(static_cast<std::uint8_t>(resource_id & 0xff));
  block.push_back(0);  // Pascal name length.
  block.push_back(0);  // Even length padding.
  const std::size_t size_offset = block.size();
  block.resize(block.size() + 4);
  put_u32(block, size_offset,
          static_cast<std::uint32_t>(resource_data.size()), false);
  block.insert(block.end(), resource_data.begin(), resource_data.end());
  if ((resource_data.size() & 1u) != 0) {
    block.push_back(0);
  }
  return block;
}

std::vector<std::uint8_t> make_photoshop_app13(
    std::span<const std::uint8_t> resources) {
  std::vector<std::uint8_t> payload{
      'P', 'h', 'o', 't', 'o', 's', 'h', 'o', 'p', ' ', '3', '.', '0', 0};
  payload.insert(payload.end(), resources.begin(), resources.end());
  return payload;
}

jpegtool::JpegImage make_image(bool little_endian) {
  jpegtool::JpegImage image;
  image.info.width = 400;
  image.info.height = 300;

  std::vector<std::uint8_t> exif{
      'E', 'x', 'i', 'f', 0, 0,
      // TIFF header, IFD0 offset 8.
      static_cast<std::uint8_t>(little_endian ? 'I' : 'M'),
      static_cast<std::uint8_t>(little_endian ? 'I' : 'M'),
      static_cast<std::uint8_t>(little_endian ? 42 : 0),
      static_cast<std::uint8_t>(little_endian ? 0 : 42),
      static_cast<std::uint8_t>(little_endian ? 8 : 0),
      0, 0, static_cast<std::uint8_t>(little_endian ? 0 : 8),
      // Four IFD0 entries.
      static_cast<std::uint8_t>(little_endian ? 4 : 0),
      static_cast<std::uint8_t>(little_endian ? 0 : 4),
      // ImageWidth: LONG, 400.
      static_cast<std::uint8_t>(little_endian ? 0x00 : 0x01),
      static_cast<std::uint8_t>(little_endian ? 0x01 : 0x00),
      static_cast<std::uint8_t>(little_endian ? 4 : 0),
      static_cast<std::uint8_t>(little_endian ? 0 : 4),
      1, 0, 0, 0,
      static_cast<std::uint8_t>(little_endian ? 0x90 : 0),
      static_cast<std::uint8_t>(little_endian ? 0x01 : 0),
      static_cast<std::uint8_t>(little_endian ? 0 : 0x01),
      static_cast<std::uint8_t>(little_endian ? 0 : 0x90),
      // ImageLength: LONG, 300.
      static_cast<std::uint8_t>(little_endian ? 0x01 : 0x01),
      static_cast<std::uint8_t>(little_endian ? 0x01 : 0x01),
      static_cast<std::uint8_t>(little_endian ? 4 : 0),
      static_cast<std::uint8_t>(little_endian ? 0 : 4),
      1, 0, 0, 0,
      static_cast<std::uint8_t>(little_endian ? 0x2c : 0),
      static_cast<std::uint8_t>(little_endian ? 0x01 : 0),
      static_cast<std::uint8_t>(little_endian ? 0 : 0x01),
      static_cast<std::uint8_t>(little_endian ? 0 : 0x2c),
      // Orientation: SHORT, 6.
      static_cast<std::uint8_t>(little_endian ? 0x12 : 0x01),
      static_cast<std::uint8_t>(little_endian ? 0x01 : 0x12),
      static_cast<std::uint8_t>(little_endian ? 3 : 0),
      static_cast<std::uint8_t>(little_endian ? 0 : 3),
      1, 0, 0, 0,
      static_cast<std::uint8_t>(little_endian ? 6 : 0),
      static_cast<std::uint8_t>(little_endian ? 0 : 6),
      0,
      0,
      // MakerNote: UNDEFINED, four inline bytes.
      static_cast<std::uint8_t>(little_endian ? 0x7c : 0x92),
      static_cast<std::uint8_t>(little_endian ? 0x92 : 0x7c),
      static_cast<std::uint8_t>(little_endian ? 7 : 0),
      static_cast<std::uint8_t>(little_endian ? 0 : 7),
      4, 0, 0, 0,
      1, 2, 3, 4,
      // No next IFD.
      0, 0, 0, 0,
  };
  const auto set_u32 = [&](std::size_t offset, std::uint32_t value) {
    if (little_endian) {
      exif[offset] = static_cast<std::uint8_t>(value & 0xff);
      exif[offset + 1] = static_cast<std::uint8_t>((value >> 8) & 0xff);
      exif[offset + 2] = static_cast<std::uint8_t>((value >> 16) & 0xff);
      exif[offset + 3] = static_cast<std::uint8_t>(value >> 24);
    } else {
      exif[offset] = static_cast<std::uint8_t>(value >> 24);
      exif[offset + 1] = static_cast<std::uint8_t>((value >> 16) & 0xff);
      exif[offset + 2] = static_cast<std::uint8_t>((value >> 8) & 0xff);
      exif[offset + 3] = static_cast<std::uint8_t>(value & 0xff);
    }
  };
  // TIFF LONG counts use endian-aware 32-bit values in each entry.
  for (const std::size_t offset : {20u, 32u, 44u, 56u}) {
    set_u32(offset, offset == 56 ? 8 : 1);
  }
  // The MakerNote is stored out-of-line; its TIFF offset and data must remain
  // byte-for-byte stable while the dimensions are updated.
  set_u32(60, 62);
  exif.insert(exif.end(), {0xde, 0xad, 0xbe, 0xef, 0x13, 0x37, 0x42, 0x24});
  image.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe1,
      .sequence = 0,
      .original_data_length = static_cast<std::uint32_t>(exif.size()),
      .data = std::move(exif),
  });
  return image;
}

jpegtool::JpegMarker make_jfif_thumbnail_marker() {
  std::vector<std::uint8_t> data{
      'J', 'F', 'I', 'F', 0, 1, 2, 1, 0, 72, 0, 36, 2, 1,
      255, 0, 0, 0, 255, 0};
  return jpegtool::JpegMarker{
      .code = 0xe0,
      .sequence = 1,
      .original_data_length = static_cast<std::uint32_t>(data.size()),
      .data = std::move(data),
  };
}

}  // namespace

TEST(MetadataPreparation, UpdatesExistingExifDimensionsInBothByteOrders) {
  for (const bool little_endian : {true, false}) {
    SCOPED_TRACE(little_endian ? "little endian TIFF" : "big endian TIFF");
    const jpegtool::JpegImage source = make_image(little_endian);
    jpegtool::JpegImage transformed = source;
    transformed.info.width = 300;
    transformed.info.height = 400;

    const auto result = jpegtool::prepare_metadata_for_write(
        source, transformed,
        {.direction = jpegtool::DirectionTransform::rotate_90_cw});
    ASSERT_TRUE(result.has_value())
        << (result.has_value() ? "" : result.error().message);

    std::vector<std::uint8_t> expected = source.markers[0].data;
    if (little_endian) {
      // IFD0 entries start at payload byte 16; width, length and orientation
      // are at their fixed TIFF inline-value locations.
      expected[24] = 0x2c;
      expected[25] = 0x01;
      expected[26] = 0;
      expected[27] = 0;
      expected[36] = 0x90;
      expected[37] = 0x01;
      expected[38] = 0;
      expected[39] = 0;
      expected[48] = 1;
      expected[49] = 0;
    } else {
      expected[24] = 0;
      expected[25] = 0;
      expected[26] = 0x01;
      expected[27] = 0x2c;
      expected[36] = 0;
      expected[37] = 0;
      expected[38] = 0x01;
      expected[39] = 0x90;
      expected[48] = 0;
      expected[49] = 1;
    }
    EXPECT_EQ(result->image.markers[0].data, expected);
    EXPECT_EQ(result->image.markers[0].original_data_length, expected.size());
    EXPECT_EQ(result->image.info.width, 300);
    EXPECT_EQ(result->image.info.height, 400);
  }
}

TEST(MetadataPreparation, NormalizesExifOrientationForIdentityIntent) {
  const jpegtool::JpegImage source = make_image(true);

  const auto result = jpegtool::prepare_metadata_for_write(
      source, source,
      {.direction = jpegtool::DirectionTransform::identity,
       .normalize_orientation = true});

  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  const auto orientation =
      jpegtool::read_exif_orientation_metadata(result->image);
  ASSERT_TRUE(orientation.has_value())
      << (orientation.has_value() ? "" : orientation.error().message);
  EXPECT_TRUE(orientation->orientation_present);
  EXPECT_EQ(orientation->orientation, 1U);
  EXPECT_EQ(result->image.info.width, source.info.width);
  EXPECT_EQ(result->image.info.height, source.info.height);
}

TEST(MetadataPreparation, RemovesJfifRgbThumbnailDuringPixelTransform) {
  jpegtool::JpegImage source = make_image(true);
  source.markers.push_back(make_jfif_thumbnail_marker());
  jpegtool::JpegImage transformed = source;
  transformed.info.width = 300;
  transformed.info.height = 400;

  const auto result = jpegtool::prepare_metadata_for_write(
      source, transformed,
      {.direction = jpegtool::DirectionTransform::rotate_90_cw});

  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  const auto& jfif = result->image.markers[1];
  ASSERT_EQ(jfif.data.size(), 14U);
  EXPECT_EQ(jfif.data[8], 0U);
  EXPECT_EQ(jfif.data[9], 36U);
  EXPECT_EQ(jfif.data[10], 0U);
  EXPECT_EQ(jfif.data[11], 72U);
  EXPECT_EQ(jfif.data[12], 0U);
  EXPECT_EQ(jfif.data[13], 0U);
  EXPECT_EQ(jfif.original_data_length, 14U);
  ASSERT_EQ(result->warnings.size(), 1U);
  EXPECT_EQ(result->warnings[0].code,
            jpegtool::MetadataWarningCode::stale_thumbnail_removed);
  EXPECT_EQ(result->warnings[0].marker_code, 0xe0);
}

TEST(MetadataPreparation, PreservesJfifRgbThumbnailForIdentityIntent) {
  jpegtool::JpegImage source = make_image(true);
  source.markers.push_back(make_jfif_thumbnail_marker());

  const auto result = jpegtool::prepare_metadata_for_write(
      source, source,
      {.direction = jpegtool::DirectionTransform::identity,
       .normalize_orientation = true});

  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  ASSERT_EQ(result->image.markers.size(), 2U);
  EXPECT_EQ(result->image.markers[1].data, source.markers[1].data);
  EXPECT_EQ(result->image.markers[1].original_data_length,
            source.markers[1].original_data_length);
  EXPECT_TRUE(result->warnings.empty());
}

TEST(MetadataPreparation, RejectsMalformedJfifRgbThumbnailDuringTransform) {
  jpegtool::JpegImage source = make_image(true);
  jpegtool::JpegMarker jfif = make_jfif_thumbnail_marker();
  jfif.data.pop_back();
  jfif.original_data_length = static_cast<std::uint32_t>(jfif.data.size());
  source.markers.push_back(std::move(jfif));
  jpegtool::JpegImage transformed = source;
  transformed.info.width = 300;
  transformed.info.height = 400;

  const auto result = jpegtool::prepare_metadata_for_write(
      source, transformed,
      {.direction = jpegtool::DirectionTransform::rotate_90_cw});

  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, jpegtool::MetadataErrorCode::invalid_marker);
  EXPECT_EQ(result.error().marker_code, 0xe0);
}

TEST(MetadataPreparation, RejectsAnInvalidReferencedExifDirectoryOffset) {
  for (const bool little_endian : {true, false}) {
    SCOPED_TRACE(little_endian ? "little endian TIFF" : "big endian TIFF");
    jpegtool::JpegImage source = make_image(little_endian);
    auto& exif = source.markers.front().data;
    // Replace the MakerNote entry with a GPS IFD pointer whose target is out
    // of bounds. The APP1 segment itself remains length-correct.
    exif[52] = static_cast<std::uint8_t>(little_endian ? 0x25 : 0x88);
    exif[53] = static_cast<std::uint8_t>(little_endian ? 0x88 : 0x25);
    put_u16(exif, 54, 4, little_endian);
    put_u32(exif, 56, 1, little_endian);
    put_u32(exif, 60, 0xffffffff, little_endian);
    source.markers.front().original_data_length =
        static_cast<std::uint32_t>(exif.size());
    jpegtool::JpegImage transformed = source;
    transformed.info.width = 300;
    transformed.info.height = 400;
    const auto result = jpegtool::prepare_metadata_for_write(
        source, transformed,
        {.direction = jpegtool::DirectionTransform::rotate_90_cw});
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, jpegtool::MetadataErrorCode::invalid_exif);
  }
}

TEST(MetadataPreparation, SynchronizesOnlyExistingXmpFields) {
  jpegtool::JpegImage source = make_image(true);
  constexpr std::string_view xmp_signature{"http://ns.adobe.com/xap/1.0/\0",
                                            29};
  const std::string xml =
      "<x:xmpmeta xmlns:x='adobe:ns:meta/' "
      "xmlns:rdf='http://www.w3.org/1999/02/22-rdf-syntax-ns#' "
      "xmlns:ti='http://ns.adobe.com/tiff/1.0/' "
      "xmlns:ex='http://ns.adobe.com/exif/1.0/'>"
      "<rdf:RDF><!-- preserve XMP comment --><rdf:Description ti:Orientation='6' ti:ImageWidth='400' "
      "ti:ImageLength='300' ex:PixelXDimension='400' "
      "ex:PixelYDimension='300'/></rdf:RDF></x:xmpmeta>";
  std::vector<std::uint8_t> payload(xmp_signature.begin(),
                                    xmp_signature.end());
  payload.insert(payload.end(), xml.begin(), xml.end());
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe1,
      .sequence = 1,
      .original_data_length = static_cast<std::uint32_t>(payload.size()),
      .data = payload,
  });
  jpegtool::JpegImage transformed = source;
  transformed.info.width = 300;
  transformed.info.height = 400;

  const auto result = jpegtool::prepare_metadata_for_write(
      source, transformed,
      {.direction = jpegtool::DirectionTransform::rotate_90_cw});
  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  const auto& output = result->image.markers[1].data;
  const std::string serialized(output.begin() + xmp_signature.size(),
                               output.end());
  EXPECT_NE(serialized.find("ti:Orientation=\"1\""), std::string::npos);
  EXPECT_NE(serialized.find("ti:ImageWidth=\"300\""), std::string::npos);
  EXPECT_NE(serialized.find("ti:ImageLength=\"400\""), std::string::npos);
  EXPECT_NE(serialized.find("ex:PixelXDimension=\"300\""), std::string::npos);
  EXPECT_NE(serialized.find("ex:PixelYDimension=\"400\""), std::string::npos);
  EXPECT_NE(serialized.find("<!-- preserve XMP comment -->"), std::string::npos);
  EXPECT_EQ(result->image.markers[1].original_data_length, output.size());
}

TEST(MetadataPreparation, LeavesUnchangedXmpPacketBytesAlone) {
  jpegtool::JpegImage source = make_image(true);
  constexpr std::string_view xmp_signature{"http://ns.adobe.com/xap/1.0/\0",
                                            29};
  const std::string xml =
      "<x:xmpmeta xmlns:x='adobe:ns:meta/'><x:tag>keep whitespace  </x:tag>"
      "</x:xmpmeta>";
  std::vector<std::uint8_t> payload(xmp_signature.begin(),
                                    xmp_signature.end());
  payload.insert(payload.end(), xml.begin(), xml.end());
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe1,
      .sequence = 1,
      .original_data_length = static_cast<std::uint32_t>(payload.size()),
      .data = payload,
  });
  const auto result =
      jpegtool::prepare_metadata_for_write(source, source);
  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  EXPECT_EQ(result->image.markers[1].data, payload);
}

TEST(MetadataPreparation, RejectsConflictingXmpDimensionDeclarations) {
  jpegtool::JpegImage source = make_image(true);
  constexpr std::string_view xmp_signature{"http://ns.adobe.com/xap/1.0/\0",
                                            29};
  const std::string xml =
      "<x:xmpmeta xmlns:x='adobe:ns:meta/' "
      "xmlns:rdf='http://www.w3.org/1999/02/22-rdf-syntax-ns#' "
      "xmlns:ti='http://ns.adobe.com/tiff/1.0/'>"
      "<rdf:RDF><rdf:Description ti:ImageWidth='401' "
      "ti:ImageLength='300'/></rdf:RDF></x:xmpmeta>";
  std::vector<std::uint8_t> payload(xmp_signature.begin(),
                                    xmp_signature.end());
  payload.insert(payload.end(), xml.begin(), xml.end());
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe1,
      .sequence = 1,
      .original_data_length = static_cast<std::uint32_t>(payload.size()),
      .data = std::move(payload),
  });
  jpegtool::JpegImage transformed = source;
  transformed.info.width = 300;
  transformed.info.height = 400;
  const auto result = jpegtool::prepare_metadata_for_write(
      source, transformed,
      {.direction = jpegtool::DirectionTransform::rotate_90_cw});
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, jpegtool::MetadataErrorCode::conflicting_xmp);
}

TEST(MetadataPreparation, RejectsConflictingExifAndXmpOrientationValues) {
  jpegtool::JpegImage source = make_image(true);
  constexpr std::string_view signature{"http://ns.adobe.com/xap/1.0/\0", 29};
  const std::string xml =
      "<x:xmpmeta xmlns:x='adobe:ns:meta/' "
      "xmlns:rdf='http://www.w3.org/1999/02/22-rdf-syntax-ns#' "
      "xmlns:ti='http://ns.adobe.com/tiff/1.0/'>"
      "<rdf:RDF><rdf:Description ti:Orientation='3'/></rdf:RDF>"
      "</x:xmpmeta>";
  std::vector<std::uint8_t> payload(signature.begin(), signature.end());
  payload.insert(payload.end(), xml.begin(), xml.end());
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe1,
      .sequence = 1,
      .original_data_length = static_cast<std::uint32_t>(payload.size()),
      .data = std::move(payload),
  });
  jpegtool::JpegImage transformed = source;
  transformed.info.width = 300;
  transformed.info.height = 400;
  const auto result = jpegtool::prepare_metadata_for_write(
      source, transformed,
      {.direction = jpegtool::DirectionTransform::rotate_90_cw});
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, jpegtool::MetadataErrorCode::conflicting_xmp);
}

TEST(MetadataPreparation, ValidatesIccFragmentsAndPreservesTheirBytes) {
  jpegtool::JpegImage source;
  source.info.width = 32;
  source.info.height = 16;
  std::array<std::uint8_t, 128> profile{};
  profile[3] = 128;
  profile[36] = 'a';
  profile[37] = 'c';
  profile[38] = 's';
  profile[39] = 'p';
  for (std::uint8_t sequence : {2, 1}) {
    std::vector<std::uint8_t> fragment{
        'I', 'C', 'C', '_', 'P', 'R', 'O', 'F', 'I', 'L', 'E', 0, sequence, 2};
    const std::size_t start = sequence == 1 ? 0 : 64;
    fragment.insert(fragment.end(), profile.begin() + start,
                    profile.begin() + start + 64);
    source.markers.push_back(jpegtool::JpegMarker{
        .code = 0xe2,
        .sequence = static_cast<std::uint32_t>(2 - sequence),
        .original_data_length = static_cast<std::uint32_t>(fragment.size()),
        .data = std::move(fragment),
    });
  }

  const auto result = jpegtool::prepare_metadata_for_write(source, source);
  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  ASSERT_EQ(result->image.markers.size(), source.markers.size());
  EXPECT_EQ(result->image.markers[0].data, source.markers[0].data);
  EXPECT_EQ(result->image.markers[1].data, source.markers[1].data);
}

TEST(MetadataPreparation, RejectsMissingIccFragmentAndMpfLayoutReferences) {
  jpegtool::JpegImage source;
  source.info.width = 32;
  source.info.height = 16;
  std::vector<std::uint8_t> incomplete{
      'I', 'C', 'C', '_', 'P', 'R', 'O', 'F', 'I', 'L', 'E', 0, 1, 2, 0x7f};
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe2,
      .sequence = 0,
      .original_data_length = static_cast<std::uint32_t>(incomplete.size()),
      .data = std::move(incomplete),
  });
  auto result = jpegtool::prepare_metadata_for_write(source, source);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, jpegtool::MetadataErrorCode::invalid_icc);

  source.markers.clear();
  std::vector<std::uint8_t> mpf{'M', 'P', 'F', 0, 0, 42};
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe2,
      .sequence = 3,
      .original_data_length = static_cast<std::uint32_t>(mpf.size()),
      .data = std::move(mpf),
  });
  result = jpegtool::prepare_metadata_for_write(source, source);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code,
            jpegtool::MetadataErrorCode::unsupported_layout_dependent_segment);
}

TEST(MetadataPreparation, RetainsUnknownAppAndIptcBytesWithWarning) {
  jpegtool::JpegImage source;
  source.info.width = 32;
  source.info.height = 16;
  const std::array<std::uint8_t, 3> iptc_data{0x1c, 0x02, 0x03};
  const auto iptc_resource = make_photoshop_resource(0x0404, iptc_data);
  const auto iptc = make_photoshop_app13(iptc_resource);
  const std::vector<std::uint8_t> unknown{0x01, 0x02, 0x03};
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xed,
      .sequence = 1,
      .original_data_length = static_cast<std::uint32_t>(iptc.size()),
      .data = iptc,
  });
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe7,
      .sequence = 2,
      .original_data_length = static_cast<std::uint32_t>(unknown.size()),
      .data = unknown,
  });
  const auto result = jpegtool::prepare_metadata_for_write(source, source);
  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  ASSERT_EQ(result->image.markers.size(), 2);
  EXPECT_EQ(result->image.markers[0].data, iptc);
  EXPECT_EQ(result->image.markers[1].data, unknown);
  ASSERT_EQ(result->warnings.size(), 1);
  EXPECT_EQ(result->warnings.front().code,
            jpegtool::MetadataWarningCode::unknown_app_segment);
  EXPECT_EQ(result->warnings.front().marker_code, 0xe7);
  EXPECT_EQ(result->warnings.front().marker_sequence, 2);
}

TEST(MetadataPreparation, RemovesPhotoshopThumbnailResourcesAndKeepsIptc) {
  jpegtool::JpegImage source;
  source.info.width = 16;
  source.info.height = 16;
  const std::array<std::uint8_t, 3> iptc_data{0x1c, 0x02, 0x03};
  const std::array<std::uint8_t, 4> thumbnail_data{1, 2, 3, 4};
  const auto iptc_resource = make_photoshop_resource(0x0404, iptc_data);
  const auto thumbnail_v1_resource =
      make_photoshop_resource(0x0409, thumbnail_data);
  const auto thumbnail_v2_resource =
      make_photoshop_resource(0x040c, thumbnail_data);
  std::vector<std::uint8_t> resources = iptc_resource;
  resources.insert(resources.end(), thumbnail_v1_resource.begin(),
                   thumbnail_v1_resource.end());
  resources.insert(resources.end(), thumbnail_v2_resource.begin(),
                   thumbnail_v2_resource.end());
  const auto payload = make_photoshop_app13(resources);
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xed,
      .sequence = 4,
      .original_data_length = static_cast<std::uint32_t>(payload.size()),
      .data = payload,
  });

  const auto result = jpegtool::prepare_metadata_for_write(
      source, source,
      {.direction = jpegtool::DirectionTransform::transpose});
  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  ASSERT_EQ(result->warnings.size(), 1);
  EXPECT_EQ(result->warnings.front().code,
            jpegtool::MetadataWarningCode::stale_thumbnail_removed);
  std::vector<std::uint8_t> expected = make_photoshop_app13(iptc_resource);
  EXPECT_EQ(result->image.markers.front().data, expected);
}

TEST(MetadataPreparation, UpdatesExtendedXmpAndItsStandardPacketGuid) {
  jpegtool::JpegImage source = make_image(true);
  constexpr std::string_view xmp_signature{"http://ns.adobe.com/xap/1.0/\0",
                                            29};
  constexpr std::string_view extension_signature{
      "http://ns.adobe.com/xmp/extension/\0", 35};
  constexpr std::string_view old_guid{"957611B8A2A77481E684F92EDF997C94"};
  const std::string standard_xml =
      "<x:xmpmeta xmlns:x='adobe:ns:meta/' "
      "xmlns:rdf='http://www.w3.org/1999/02/22-rdf-syntax-ns#' "
      "xmlns:note='http://ns.adobe.com/xmp/note/'>"
      "<rdf:RDF><rdf:Description note:HasExtendedXMP='" +
      std::string(old_guid) + "'/></rdf:RDF></x:xmpmeta>";
  const std::string extension_xml =
      "<rdf:Description xmlns:rdf='http://www.w3.org/1999/02/22-rdf-syntax-ns#' "
      "xmlns:ti='http://ns.adobe.com/tiff/1.0/' ti:Orientation='6' "
      "ti:ImageWidth='400' ti:ImageLength='300'/>";
  std::vector<std::uint8_t> standard_payload(xmp_signature.begin(),
                                             xmp_signature.end());
  standard_payload.insert(standard_payload.end(), standard_xml.begin(),
                          standard_xml.end());
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe1,
      .sequence = 1,
      .original_data_length =
          static_cast<std::uint32_t>(standard_payload.size()),
      .data = std::move(standard_payload),
  });

  std::vector<std::uint8_t> extension_payload(extension_signature.begin(),
                                              extension_signature.end());
  extension_payload.insert(extension_payload.end(), old_guid.begin(),
                            old_guid.end());
  const auto append_u32_be = [&](std::uint32_t value) {
    extension_payload.push_back(static_cast<std::uint8_t>(value >> 24));
    extension_payload.push_back(static_cast<std::uint8_t>((value >> 16) & 0xff));
    extension_payload.push_back(static_cast<std::uint8_t>((value >> 8) & 0xff));
    extension_payload.push_back(static_cast<std::uint8_t>(value & 0xff));
  };
  append_u32_be(static_cast<std::uint32_t>(extension_xml.size()));
  append_u32_be(0);
  extension_payload.insert(extension_payload.end(), extension_xml.begin(),
                           extension_xml.end());
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe1,
      .sequence = 2,
      .original_data_length =
          static_cast<std::uint32_t>(extension_payload.size()),
      .data = std::move(extension_payload),
  });

  jpegtool::JpegImage transformed = source;
  transformed.info.width = 300;
  transformed.info.height = 400;
  const auto result = jpegtool::prepare_metadata_for_write(
      source, transformed,
      {.direction = jpegtool::DirectionTransform::rotate_90_cw});
  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  ASSERT_EQ(result->image.markers.size(), 3);

  const auto& standard = result->image.markers[1].data;
  const std::string standard_serialized(standard.begin() + xmp_signature.size(),
                                        standard.end());
  const std::string new_guid(result->image.markers[2].data.begin() + 35,
                             result->image.markers[2].data.begin() + 67);
  EXPECT_NE(new_guid, old_guid);
  EXPECT_NE(standard_serialized.find(new_guid), std::string::npos);

  const auto& extension = result->image.markers[2].data;
  const std::string extension_serialized(extension.begin() + 75,
                                         extension.end());
  EXPECT_NE(extension_serialized.find("ti:Orientation=\"1\""),
            std::string::npos);
  EXPECT_NE(extension_serialized.find("ti:ImageWidth=\"300\""),
            std::string::npos);
  EXPECT_NE(extension_serialized.find("ti:ImageLength=\"400\""),
            std::string::npos);
}

TEST(MetadataPreparation, RejectsIncompleteExtendedXmpChunkCoverage) {
  jpegtool::JpegImage source;
  source.info.width = 400;
  source.info.height = 300;
  constexpr std::string_view xmp_signature{"http://ns.adobe.com/xap/1.0/\0",
                                            29};
  constexpr std::string_view extension_signature{
      "http://ns.adobe.com/xmp/extension/\0", 35};
  constexpr std::string_view guid{"F019EE9A03978AFF9F9B78D0DDF3EDB7"};
  const std::string standard_xml =
      "<x:xmpmeta xmlns:x='adobe:ns:meta/' "
      "xmlns:rdf='http://www.w3.org/1999/02/22-rdf-syntax-ns#' "
      "xmlns:note='http://ns.adobe.com/xmp/note/'>"
      "<rdf:RDF><rdf:Description note:HasExtendedXMP='" +
      std::string(guid) + "'/></rdf:RDF></x:xmpmeta>";
  std::vector<std::uint8_t> standard_payload(xmp_signature.begin(),
                                             xmp_signature.end());
  standard_payload.insert(standard_payload.end(), standard_xml.begin(),
                          standard_xml.end());
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe1,
      .sequence = 0,
      .original_data_length =
          static_cast<std::uint32_t>(standard_payload.size()),
      .data = std::move(standard_payload),
  });
  constexpr std::string_view packet{"<a/>", 4};
  std::vector<std::uint8_t> chunk(extension_signature.begin(),
                                  extension_signature.end());
  chunk.insert(chunk.end(), guid.begin(), guid.end());
  const auto append_u32_be = [&](std::uint32_t value) {
    chunk.push_back(static_cast<std::uint8_t>(value >> 24));
    chunk.push_back(static_cast<std::uint8_t>((value >> 16) & 0xff));
    chunk.push_back(static_cast<std::uint8_t>((value >> 8) & 0xff));
    chunk.push_back(static_cast<std::uint8_t>(value & 0xff));
  };
  append_u32_be(8);
  append_u32_be(0);
  chunk.insert(chunk.end(), packet.begin(), packet.end());
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe1,
      .sequence = 1,
      .original_data_length = static_cast<std::uint32_t>(chunk.size()),
      .data = std::move(chunk),
  });
  const auto result = jpegtool::prepare_metadata_for_write(source, source);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, jpegtool::MetadataErrorCode::invalid_xmp);
}

TEST(MetadataPreparation, ReassemblesOutOfOrderExtendedXmpFragments) {
  jpegtool::JpegImage source;
  source.info.width = 400;
  source.info.height = 300;
  constexpr std::string_view standard_signature{
      "http://ns.adobe.com/xap/1.0/\0", 29};
  constexpr std::string_view extension_signature{
      "http://ns.adobe.com/xmp/extension/\0", 35};
  constexpr std::string_view guid{"F019EE9A03978AFF9F9B78D0DDF3EDB7"};
  const std::string standard_xml =
      "<x:xmpmeta xmlns:x='adobe:ns:meta/' "
      "xmlns:rdf='http://www.w3.org/1999/02/22-rdf-syntax-ns#' "
      "xmlns:note='http://ns.adobe.com/xmp/note/'>"
      "<rdf:RDF><rdf:Description note:HasExtendedXMP='" +
      std::string(guid) + "'/></rdf:RDF></x:xmpmeta>";
  std::vector<std::uint8_t> standard_payload(standard_signature.begin(),
                                             standard_signature.end());
  standard_payload.insert(standard_payload.end(), standard_xml.begin(),
                          standard_xml.end());
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe1,
      .sequence = 0,
      .original_data_length =
          static_cast<std::uint32_t>(standard_payload.size()),
      .data = std::move(standard_payload),
  });
  const auto make_chunk = [&](std::uint32_t offset,
                              std::string_view content) {
    std::vector<std::uint8_t> chunk(extension_signature.begin(),
                                    extension_signature.end());
    chunk.insert(chunk.end(), guid.begin(), guid.end());
    const std::size_t packet_header = chunk.size();
    chunk.resize(chunk.size() + 8);
    put_u32(chunk, packet_header, 4, false);
    put_u32(chunk, packet_header + 4, offset, false);
    chunk.insert(chunk.end(), content.begin(), content.end());
    return chunk;
  };
  auto second = make_chunk(2, "/>" );
  auto first = make_chunk(0, "<a");
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe1,
      .sequence = 1,
      .original_data_length = static_cast<std::uint32_t>(second.size()),
      .data = std::move(second),
  });
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe1,
      .sequence = 2,
      .original_data_length = static_cast<std::uint32_t>(first.size()),
      .data = std::move(first),
  });

  const auto result = jpegtool::prepare_metadata_for_write(source, source);
  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  ASSERT_EQ(result->image.markers.size(), 3);
  EXPECT_EQ(result->image.markers[1].data, source.markers[1].data);
  EXPECT_EQ(result->image.markers[2].data, source.markers[2].data);
}

TEST(MetadataPreparation, ReordersRecognizedUncompressedExifThumbnails) {
  for (const bool little_endian : {true, false}) {
    SCOPED_TRACE(little_endian ? "little endian TIFF" : "big endian TIFF");
    jpegtool::JpegImage source;
    source.info.width = 16;
    source.info.height = 16;
    auto payload = make_raw_thumbnail_exif(little_endian);
    source.markers.push_back(jpegtool::JpegMarker{
        .code = 0xe1,
        .sequence = 0,
        .original_data_length = static_cast<std::uint32_t>(payload.size()),
        .data = payload,
    });

    const auto result = jpegtool::prepare_metadata_for_write(
        source, source,
        {.direction = jpegtool::DirectionTransform::transpose});
    ASSERT_TRUE(result.has_value())
        << (result.has_value() ? "" : result.error().message);
    ASSERT_TRUE(result->warnings.empty());
    const auto& output = result->image.markers.front().data;
    EXPECT_EQ(output[146], 1);
    EXPECT_EQ(output[147], 3);
    EXPECT_EQ(output[148], 2);
    EXPECT_EQ(output[149], 4);
  }
}

TEST(MetadataPreparation, ReordersRecognizedInterleavedRgbThumbnailPixels) {
  jpegtool::JpegImage source;
  source.info.width = 16;
  source.info.height = 16;
  auto payload = make_rgb_thumbnail_exif();
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe1,
      .sequence = 0,
      .original_data_length = static_cast<std::uint32_t>(payload.size()),
      .data = std::move(payload),
  });
  const auto result = jpegtool::prepare_metadata_for_write(
      source, source,
      {.direction = jpegtool::DirectionTransform::transpose});
  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  EXPECT_TRUE(result->warnings.empty());
  const auto& output = result->image.markers.front().data;
  constexpr std::array<std::uint8_t, 12> expected{
      1, 2, 3, 7, 8, 9, 4, 5, 6, 10, 11, 12};
  EXPECT_TRUE(std::equal(expected.begin(), expected.end(), output.begin() + 152));
}

TEST(MetadataPreparation, RemovesUncompressedThumbnailWithMismatchedIfd1Orientation) {
  jpegtool::JpegImage source;
  source.info.width = 16;
  source.info.height = 16;
  auto payload = make_raw_thumbnail_exif(true);
  // The last IFD1 entry is PlanarConfiguration. Reusing its inline slot for
  // Orientation keeps the preview layout valid while making its display
  // direction conflict with the main image's default Orientation 1.
  put_u16(payload, 6 + 124, 0x0112, true);
  put_u16(payload, 6 + 124 + 8, 6, true);
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe1,
      .sequence = 0,
      .original_data_length = static_cast<std::uint32_t>(payload.size()),
      .data = std::move(payload),
  });
  const auto result = jpegtool::prepare_metadata_for_write(
      source, source,
      {.direction = jpegtool::DirectionTransform::transpose});
  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  ASSERT_EQ(result->warnings.size(), 1);
  EXPECT_EQ(result->warnings.front().code,
            jpegtool::MetadataWarningCode::stale_thumbnail_removed);
  EXPECT_EQ(get_u32(result->image.markers.front().data, 16, true), 0);
}

TEST(MetadataPreparation, RemovesUnsupportedThumbnailAndRejectsUnsafeIfdChain) {
  jpegtool::JpegImage source;
  source.info.width = 16;
  source.info.height = 16;
  auto payload = make_raw_thumbnail_exif(true, 16);
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe1,
      .sequence = 0,
      .original_data_length = static_cast<std::uint32_t>(payload.size()),
      .data = payload,
  });
  auto result = jpegtool::prepare_metadata_for_write(
      source, source,
      {.direction = jpegtool::DirectionTransform::transpose});
  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  ASSERT_EQ(result->warnings.size(), 1);
  EXPECT_EQ(result->warnings[0].code,
            jpegtool::MetadataWarningCode::stale_thumbnail_removed);
  EXPECT_EQ(get_u32(result->image.markers[0].data, 16, true), 0);

  source.markers[0].data = make_raw_thumbnail_exif(true, 8, 22);
  source.markers[0].original_data_length =
      static_cast<std::uint32_t>(source.markers[0].data.size());
  result = jpegtool::prepare_metadata_for_write(
      source, source,
      {.direction = jpegtool::DirectionTransform::transpose});
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code,
            jpegtool::MetadataErrorCode::thumbnail_cannot_be_removed_safely);
}

TEST(MetadataPreparation, TransformsEmbeddedJpegThumbnailPerfectly) {
  jpegtool::JpegImage source;
  source.info.width = 16;
  source.info.height = 16;
  const auto thumbnail = make_jpeg_bytes(8, 16);
  const auto decoded_thumbnail = jpegtool::read_jpeg(thumbnail);
  ASSERT_TRUE(decoded_thumbnail.has_value())
      << (decoded_thumbnail.has_value() ? "" : decoded_thumbnail.error().message);
  auto payload = make_jpeg_thumbnail_exif(thumbnail, 8, 16);
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe1,
      .sequence = 0,
      .original_data_length = static_cast<std::uint32_t>(payload.size()),
      .data = payload,
  });

  const auto result = jpegtool::prepare_metadata_for_write(
      source, source,
      {.direction = jpegtool::DirectionTransform::rotate_90_cw});
  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  EXPECT_TRUE(result->warnings.empty());
  EXPECT_GT(result->image.markers.front().data.size(), payload.size());

  const auto& output = result->image.markers.front().data;
  const std::span<const std::uint8_t> tiff(output.data() + 6,
                                           output.size() - 6);
  const std::uint32_t ifd1_offset = get_u32(tiff, 10, true);
  ASSERT_EQ(get_u16(tiff, ifd1_offset, true), 5);
  const std::size_t entries_start = ifd1_offset + 2;
  std::uint16_t output_width = 0;
  std::uint16_t output_height = 0;
  std::uint32_t jpeg_offset = 0;
  std::uint32_t jpeg_length = 0;
  for (std::size_t index = 0; index < 5; ++index) {
    const std::size_t entry = entries_start + index * 12;
    const std::uint16_t tag = get_u16(tiff, entry, true);
    if (tag == 0x0100) {
      output_width = get_u16(tiff, entry + 8, true);
    } else if (tag == 0x0101) {
      output_height = get_u16(tiff, entry + 8, true);
    } else if (tag == 0x0201) {
      jpeg_offset = get_u32(tiff, entry + 8, true);
    } else if (tag == 0x0202) {
      jpeg_length = get_u32(tiff, entry + 8, true);
    }
  }
  EXPECT_EQ(output_width, 16);
  EXPECT_EQ(output_height, 8);
  ASSERT_GT(jpeg_length, 0);
  ASSERT_LE(static_cast<std::size_t>(jpeg_offset) + jpeg_length, tiff.size());
  const auto transformed_thumbnail = jpegtool::read_jpeg(
      tiff.subspan(jpeg_offset, jpeg_length));
  ASSERT_TRUE(transformed_thumbnail.has_value())
      << (transformed_thumbnail.has_value()
              ? ""
              : transformed_thumbnail.error().message);
  EXPECT_EQ(transformed_thumbnail->info.width, output_width);
  EXPECT_EQ(transformed_thumbnail->info.height, output_height);
}

TEST(MetadataPreparation, RemovesMisalignedEmbeddedJpegThumbnailSafely) {
  jpegtool::JpegImage source;
  source.info.width = 16;
  source.info.height = 16;
  const auto thumbnail = make_jpeg_bytes(8, 15);
  const auto decoded_thumbnail = jpegtool::read_jpeg(thumbnail);
  ASSERT_TRUE(decoded_thumbnail.has_value())
      << (decoded_thumbnail.has_value() ? "" : decoded_thumbnail.error().message);
  auto payload = make_jpeg_thumbnail_exif(thumbnail, 8, 15);
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe1,
      .sequence = 0,
      .original_data_length = static_cast<std::uint32_t>(payload.size()),
      .data = payload,
  });

  const auto result = jpegtool::prepare_metadata_for_write(
      source, source,
      {.direction = jpegtool::DirectionTransform::rotate_90_cw});
  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  ASSERT_EQ(result->warnings.size(), 1);
  EXPECT_EQ(result->warnings[0].code,
            jpegtool::MetadataWarningCode::stale_thumbnail_removed);
  EXPECT_EQ(get_u32(result->image.markers.front().data, 16, true), 0);
}

TEST(MetadataPreparation, RemovesEmbeddedJpegThumbnailWithMismatchedOrientation) {
  jpegtool::JpegImage source;
  source.info.width = 16;
  source.info.height = 16;
  const auto untagged_thumbnail = make_jpeg_bytes(8, 16);
  const auto thumbnail = add_exif_orientation(untagged_thumbnail, 6);
  const auto decoded_thumbnail = jpegtool::read_jpeg(thumbnail);
  ASSERT_TRUE(decoded_thumbnail.has_value())
      << (decoded_thumbnail.has_value() ? "" : decoded_thumbnail.error().message);
  auto payload = make_jpeg_thumbnail_exif(thumbnail, 8, 16);
  source.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe1,
      .sequence = 0,
      .original_data_length = static_cast<std::uint32_t>(payload.size()),
      .data = std::move(payload),
  });

  const auto result = jpegtool::prepare_metadata_for_write(
      source, source,
      {.direction = jpegtool::DirectionTransform::rotate_90_cw});
  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  ASSERT_EQ(result->warnings.size(), 1);
  EXPECT_EQ(result->warnings.front().code,
            jpegtool::MetadataWarningCode::stale_thumbnail_removed);
  EXPECT_EQ(get_u32(result->image.markers.front().data, 16, true), 0);
}
