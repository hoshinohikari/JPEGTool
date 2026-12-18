#include "jpegtool/metadata.hpp"
#include "jpegtool/jpeg_writer.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cstddef>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <set>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>

#include <pugixml.hpp>

namespace jpegtool {
namespace {

constexpr std::uint8_t kApp0 = 0xe0;
constexpr std::uint8_t kApp1 = 0xe1;
constexpr std::uint8_t kApp2 = 0xe2;
constexpr std::uint8_t kApp13 = 0xed;
constexpr std::uint8_t kApp14 = 0xee;
constexpr std::uint8_t kCom = 0xfe;
constexpr std::size_t kExifSignatureSize = 6;
constexpr std::array<std::uint8_t, kExifSignatureSize> kExifSignature{
    'E', 'x', 'i', 'f', 0, 0};
constexpr std::string_view kIccSignature{"ICC_PROFILE\0", 12};
constexpr std::string_view kMpfSignature{"MPF\0", 4};
constexpr std::string_view kPhotoshopSignature{"Photoshop 3.0\0", 14};
constexpr char kXmpSignatureBytes[] = "http://ns.adobe.com/xap/1.0/\0";
constexpr std::string_view kXmpSignature{
    kXmpSignatureBytes, sizeof(kXmpSignatureBytes) - 1};
constexpr char kXmpExtensionSignatureBytes[] =
    "http://ns.adobe.com/xmp/extension/\0";
constexpr std::string_view kXmpExtensionSignature{
    kXmpExtensionSignatureBytes, sizeof(kXmpExtensionSignatureBytes) - 1};
constexpr std::string_view kTiffNamespace{"http://ns.adobe.com/tiff/1.0/"};
constexpr std::string_view kExifNamespace{"http://ns.adobe.com/exif/1.0/"};
constexpr std::string_view kXmpNoteNamespace{
    "http://ns.adobe.com/xmp/note/"};
constexpr std::size_t kMaxXmpPacketBytes = 16u * 1024u * 1024u;

constexpr std::uint16_t kImageWidthTag = 0x0100;
constexpr std::uint16_t kImageLengthTag = 0x0101;
constexpr std::uint16_t kOrientationTag = 0x0112;
constexpr std::uint16_t kXResolutionTag = 0x011a;
constexpr std::uint16_t kYResolutionTag = 0x011b;
constexpr std::uint16_t kExifIfdPointerTag = 0x8769;
constexpr std::uint16_t kGpsIfdPointerTag = 0x8825;
constexpr std::uint16_t kInteropIfdPointerTag = 0xa005;
constexpr std::uint16_t kSubIfdsTag = 0x014a;
constexpr std::uint16_t kPixelXDimensionTag = 0xa002;
constexpr std::uint16_t kPixelYDimensionTag = 0xa003;
constexpr std::uint16_t kYcbcrPositioningTag = 0x0213;

std::expected<MetadataPreparation, MetadataError> prepare_metadata_internal(
    const JpegImage& source, const JpegImage& transformed,
    MetadataTransformRequest request, std::size_t nesting_depth);

MetadataError make_error(MetadataErrorCode code, std::string message,
                         std::optional<std::uint8_t> marker_code = {},
                         std::optional<std::uint32_t> marker_sequence = {},
                         std::optional<std::uint16_t> field_tag = {}) {
  return MetadataError{.code = code,
                       .message = std::move(message),
                       .marker_code = marker_code,
                       .marker_sequence = marker_sequence,
                       .field_tag = field_tag};
}

bool fits(std::size_t size, std::size_t offset, std::size_t count) {
  return offset <= size && count <= size - offset;
}

bool begins_with(std::span<const std::uint8_t> bytes,
                 std::string_view prefix) {
  return bytes.size() >= prefix.size() &&
         std::equal(prefix.begin(), prefix.end(), bytes.begin());
}

bool begins_with(std::span<const std::uint8_t> bytes,
                 const std::array<std::uint8_t, kExifSignatureSize>& prefix) {
  return bytes.size() >= prefix.size() &&
         std::equal(prefix.begin(), prefix.end(), bytes.begin());
}

std::optional<std::uint16_t> read_u16(std::span<const std::uint8_t> data,
                                      std::size_t offset, bool little_endian) {
  if (!fits(data.size(), offset, 2)) {
    return std::nullopt;
  }
  if (little_endian) {
    return static_cast<std::uint16_t>(data[offset]) |
           static_cast<std::uint16_t>(
               static_cast<std::uint16_t>(data[offset + 1]) << 8);
  }
  return static_cast<std::uint16_t>(
             static_cast<std::uint16_t>(data[offset]) << 8) |
         static_cast<std::uint16_t>(data[offset + 1]);
}

std::optional<std::uint32_t> read_u32(std::span<const std::uint8_t> data,
                                      std::size_t offset, bool little_endian) {
  if (!fits(data.size(), offset, 4)) {
    return std::nullopt;
  }
  if (little_endian) {
    return static_cast<std::uint32_t>(data[offset]) |
           (static_cast<std::uint32_t>(data[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(data[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(data[offset + 3]) << 24);
  }
  return (static_cast<std::uint32_t>(data[offset]) << 24) |
         (static_cast<std::uint32_t>(data[offset + 1]) << 16) |
         (static_cast<std::uint32_t>(data[offset + 2]) << 8) |
         static_cast<std::uint32_t>(data[offset + 3]);
}

void write_u16(std::span<std::uint8_t> data, std::size_t offset,
               std::uint16_t value, bool little_endian) {
  if (little_endian) {
    data[offset] = static_cast<std::uint8_t>(value & 0xff);
    data[offset + 1] = static_cast<std::uint8_t>(value >> 8);
  } else {
    data[offset] = static_cast<std::uint8_t>(value >> 8);
    data[offset + 1] = static_cast<std::uint8_t>(value & 0xff);
  }
}

void write_u32(std::span<std::uint8_t> data, std::size_t offset,
               std::uint32_t value, bool little_endian) {
  if (little_endian) {
    data[offset] = static_cast<std::uint8_t>(value & 0xff);
    data[offset + 1] = static_cast<std::uint8_t>((value >> 8) & 0xff);
    data[offset + 2] = static_cast<std::uint8_t>((value >> 16) & 0xff);
    data[offset + 3] = static_cast<std::uint8_t>(value >> 24);
  } else {
    data[offset] = static_cast<std::uint8_t>(value >> 24);
    data[offset + 1] = static_cast<std::uint8_t>((value >> 16) & 0xff);
    data[offset + 2] = static_cast<std::uint8_t>((value >> 8) & 0xff);
    data[offset + 3] = static_cast<std::uint8_t>(value & 0xff);
  }
}

std::size_t tiff_type_size(std::uint16_t type) {
  switch (type) {
    case 1:  // BYTE
    case 2:  // ASCII
    case 6:  // SBYTE
    case 7:  // UNDEFINED
      return 1;
    case 3:  // SHORT
    case 8:  // SSHORT
      return 2;
    case 4:  // LONG
    case 9:  // SLONG
    case 11: // FLOAT
      return 4;
    case 5:  // RATIONAL
    case 10: // SRATIONAL
    case 12: // DOUBLE
      return 8;
    default:
      return 0;
  }
}

struct TiffEntry {
  std::uint16_t tag{};
  std::uint16_t type{};
  std::uint32_t count{};
  std::size_t entry_offset{};
};

struct TiffIfd {
  std::uint32_t offset{};
  std::size_t next_ifd_pointer_offset{};
  std::uint32_t next_ifd_offset{};
  bool has_unknown_value_type{};
  std::vector<TiffEntry> entries;
};

struct ExifDocument {
  bool little_endian{};
  std::size_t tiff_start{kExifSignatureSize};
  TiffIfd ifd0;
  std::optional<TiffIfd> exif_ifd;
  std::optional<TiffIfd> thumbnail_ifd;
  std::vector<TiffIfd> other_ifds;
};

std::expected<std::vector<std::uint32_t>, MetadataError> read_unsigned_array(
    std::span<const std::uint8_t> tiff, const TiffEntry& entry,
    bool little_endian);
std::expected<std::optional<std::uint32_t>, MetadataError>
read_exif_main_integer(const std::vector<JpegMarker>& markers,
                       std::uint16_t tag, std::uint32_t minimum,
                       std::uint32_t maximum);

std::expected<TiffIfd, MetadataError> parse_ifd(
    std::span<const std::uint8_t> tiff, std::uint32_t offset,
    bool little_endian) {
  if (offset < 8 || !fits(tiff.size(), offset, 2)) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_exif,
        "An EXIF IFD offset is outside the TIFF payload."));
  }
  const auto count = read_u16(tiff, offset, little_endian);
  if (!count) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_exif, "An EXIF IFD entry count is truncated."));
  }
  const std::size_t entries_start = static_cast<std::size_t>(offset) + 2;
  const std::size_t entries_size = static_cast<std::size_t>(*count) * 12;
  if (!fits(tiff.size(), entries_start, entries_size) ||
      !fits(tiff.size(), entries_start + entries_size, 4)) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_exif, "An EXIF IFD is truncated."));
  }

  TiffIfd result;
  result.offset = offset;
  result.next_ifd_pointer_offset = entries_start + entries_size;
  result.next_ifd_offset =
      *read_u32(tiff, result.next_ifd_pointer_offset, little_endian);
  result.entries.reserve(*count);
  for (std::size_t index = 0; index < *count; ++index) {
    const std::size_t entry_offset = entries_start + index * 12;
    const auto tag = read_u16(tiff, entry_offset, little_endian);
    const auto type = read_u16(tiff, entry_offset + 2, little_endian);
    const auto value_count = read_u32(tiff, entry_offset + 4, little_endian);
    if (!tag || !type || !value_count) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_exif,
          "An EXIF IFD entry header is truncated."));
    }

    const std::size_t component_size = tiff_type_size(*type);
    if (component_size == 0) {
      result.has_unknown_value_type = true;
    }
    if (component_size != 0) {
      if (*value_count == 0 ||
          *value_count > std::numeric_limits<std::size_t>::max() /
                             component_size) {
        return std::unexpected(make_error(
            MetadataErrorCode::invalid_exif,
            "An EXIF field has an invalid element count."));
      }
      const std::size_t value_size =
          static_cast<std::size_t>(*value_count) * component_size;
      if (value_size > 4) {
        const auto value_offset =
            read_u32(tiff, entry_offset + 8, little_endian);
        if (!value_offset ||
            !fits(tiff.size(), *value_offset, value_size)) {
          return std::unexpected(make_error(
              MetadataErrorCode::invalid_exif,
              "An EXIF field value offset or length is outside the TIFF payload.",
              {}, {}, *tag));
        }
      }
    }
    result.entries.push_back(TiffEntry{.tag = *tag,
                                       .type = *type,
                                       .count = *value_count,
                                       .entry_offset = entry_offset});
  }
  return result;
}

std::expected<ExifDocument, MetadataError> parse_exif(
    const JpegMarker& marker) {
  const std::span<const std::uint8_t> payload(marker.data);
  if (marker.original_data_length != payload.size() ||
      !begins_with(payload, kExifSignature) ||
      !fits(payload.size(), kExifSignatureSize, 8)) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_exif,
        "The EXIF APP1 payload length or TIFF header is invalid."));
  }
  const auto tiff = payload.subspan(kExifSignatureSize);
  const bool little_endian = tiff[0] == 'I' && tiff[1] == 'I';
  const bool big_endian = tiff[0] == 'M' && tiff[1] == 'M';
  if (!little_endian && !big_endian) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_exif,
        "The EXIF TIFF byte order is invalid."));
  }
  if (read_u16(tiff, 2, little_endian) != 42) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_exif, "The EXIF TIFF magic value is invalid."));
  }
  const auto ifd0_offset = read_u32(tiff, 4, little_endian);
  if (!ifd0_offset) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_exif, "The EXIF IFD0 offset is truncated."));
  }
  auto ifd0 = parse_ifd(tiff, *ifd0_offset, little_endian);
  if (!ifd0) {
    return std::unexpected(ifd0.error());
  }

  ExifDocument result{.little_endian = little_endian,
                      .ifd0 = std::move(*ifd0)};
  std::optional<std::uint32_t> exif_ifd_offset;
  for (const TiffEntry& entry : result.ifd0.entries) {
    if (entry.tag != kExifIfdPointerTag) {
      continue;
    }
    if (entry.type != 4 || entry.count != 1) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_exif,
          "The EXIF IFD pointer has an unsupported type or count.", {}, {},
          kExifIfdPointerTag));
    }
    const auto value = read_u32(tiff, entry.entry_offset + 8, little_endian);
    if (!value) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_exif,
          "The EXIF IFD pointer is truncated.", {}, {}, kExifIfdPointerTag));
    }
    if (exif_ifd_offset && *exif_ifd_offset != *value) {
      return std::unexpected(make_error(
          MetadataErrorCode::conflicting_exif,
          "EXIF contains conflicting Exif IFD pointers.", {}, {},
          kExifIfdPointerTag));
    }
    exif_ifd_offset = *value;
  }
  if (exif_ifd_offset && *exif_ifd_offset != 0) {
    auto exif_ifd = parse_ifd(tiff, *exif_ifd_offset, little_endian);
    if (!exif_ifd) {
      return std::unexpected(exif_ifd.error());
    }
    result.exif_ifd = std::move(*exif_ifd);
  }
  if (result.ifd0.next_ifd_offset != 0) {
    auto thumbnail_ifd =
        parse_ifd(tiff, result.ifd0.next_ifd_offset, little_endian);
    if (!thumbnail_ifd) {
      return std::unexpected(thumbnail_ifd.error());
    }
    result.thumbnail_ifd = std::move(*thumbnail_ifd);
  }

  std::vector<std::uint32_t> pending_ifd_offsets;
  std::set<std::uint32_t> visited_ifds{*ifd0_offset};
  if (exif_ifd_offset && *exif_ifd_offset != 0) {
    visited_ifds.insert(*exif_ifd_offset);
  }
  if (result.thumbnail_ifd) {
    visited_ifds.insert(result.thumbnail_ifd->offset);
  }
  const auto collect_ifd_pointers =
      [&](const TiffIfd& ifd) -> std::expected<void, MetadataError> {
    for (const TiffEntry& entry : ifd.entries) {
      if (entry.tag != kExifIfdPointerTag && entry.tag != kGpsIfdPointerTag &&
          entry.tag != kInteropIfdPointerTag && entry.tag != kSubIfdsTag) {
        continue;
      }
      if (entry.type != 4 || entry.count == 0 || entry.count > 64 ||
          (entry.tag != kSubIfdsTag && entry.count != 1)) {
        return std::unexpected(make_error(
            MetadataErrorCode::invalid_exif,
            "An EXIF directory pointer has an unsupported type or count.",
            {}, {}, entry.tag));
      }
      auto offsets = read_unsigned_array(tiff, entry, little_endian);
      if (!offsets) {
        return std::unexpected(offsets.error());
      }
      pending_ifd_offsets.insert(pending_ifd_offsets.end(), offsets->begin(),
                                 offsets->end());
    }
    return {};
  };
  if (auto pointers = collect_ifd_pointers(result.ifd0); !pointers) {
    return std::unexpected(pointers.error());
  }
  if (result.exif_ifd) {
    if (auto pointers = collect_ifd_pointers(*result.exif_ifd); !pointers) {
      return std::unexpected(pointers.error());
    }
  }
  if (result.thumbnail_ifd) {
    if (auto pointers = collect_ifd_pointers(*result.thumbnail_ifd); !pointers) {
      return std::unexpected(pointers.error());
    }
  }
  for (std::size_t index = 0; index < pending_ifd_offsets.size(); ++index) {
    const std::uint32_t offset = pending_ifd_offsets[index];
    if (offset == 0 || !visited_ifds.insert(offset).second) {
      continue;
    }
    if (result.other_ifds.size() >= 64) {
      return std::unexpected(make_error(
          MetadataErrorCode::resource_limit,
          "The EXIF metadata contains more than 64 referenced directories."));
    }
    auto directory = parse_ifd(tiff, offset, little_endian);
    if (!directory) {
      return std::unexpected(directory.error());
    }
    if (auto pointers = collect_ifd_pointers(*directory); !pointers) {
      return std::unexpected(pointers.error());
    }
    result.other_ifds.push_back(std::move(*directory));
  }
  return result;
}

std::vector<const TiffEntry*> entries_for_tag(const TiffIfd& ifd,
                                               std::uint16_t tag) {
  std::vector<const TiffEntry*> result;
  for (const TiffEntry& entry : ifd.entries) {
    if (entry.tag == tag) {
      result.push_back(&entry);
    }
  }
  return result;
}

std::expected<std::uint32_t, MetadataError> read_single_unsigned(
    std::span<const std::uint8_t> tiff, const TiffEntry& entry,
    bool little_endian) {
  if (entry.count != 1 ||
      (entry.type != 3 && entry.type != 4 &&
       !(entry.tag == kOrientationTag && entry.type == 9))) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_exif,
        "An affected EXIF integer field has an unsupported type or count.",
        {}, {}, entry.tag));
  }
  const std::size_t value_offset = entry.entry_offset + 8;
  if (entry.type == 3) {
    const auto value = read_u16(tiff, value_offset, little_endian);
    if (!value) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_exif,
          "An affected EXIF SHORT value is truncated.", {}, {}, entry.tag));
    }
    return *value;
  }
  const auto value = read_u32(tiff, value_offset, little_endian);
  if (!value) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_exif,
        "An affected EXIF LONG value is truncated.", {}, {}, entry.tag));
  }
  if (entry.type == 9 && *value > 0x7fffffffU) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_exif,
        "EXIF Orientation SLONG must not be negative.", {}, {}, entry.tag));
  }
  return *value;
}

std::expected<void, MetadataError> set_single_unsigned(
    std::span<std::uint8_t> tiff, const TiffEntry& entry, bool little_endian,
    std::uint32_t value) {
  if (entry.type == 3) {
    if (value > std::numeric_limits<std::uint16_t>::max()) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_exif,
          "A transformed image dimension does not fit the existing EXIF SHORT field.",
          {}, {}, entry.tag));
    }
    write_u16(tiff, entry.entry_offset + 8,
              static_cast<std::uint16_t>(value), little_endian);
  } else if (entry.type == 4 ||
             (entry.tag == kOrientationTag && entry.type == 9 &&
              value <= 0x7fffffffU)) {
    write_u32(tiff, entry.entry_offset + 8, value, little_endian);
  } else {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_exif,
        "An affected EXIF integer field has an unsupported type.", {}, {},
        entry.tag));
  }
  return {};
}

std::expected<void, MetadataError> update_integer_tag(
    std::span<std::uint8_t> tiff, const TiffIfd& ifd, bool little_endian,
    std::uint16_t tag, std::uint32_t expected_value,
    std::uint32_t replacement_value, bool check_expected,
    MetadataErrorCode conflict_code) {
  const auto entries = entries_for_tag(ifd, tag);
  std::optional<std::uint32_t> existing;
  for (const TiffEntry* entry : entries) {
    const auto value = read_single_unsigned(tiff, *entry, little_endian);
    if (!value) {
      return std::unexpected(value.error());
    }
    if (existing && *existing != *value) {
      return std::unexpected(make_error(
          conflict_code, "EXIF contains conflicting values for an affected field.",
          {}, {}, tag));
    }
    existing = *value;
  }
  if (!existing) {
    return {};
  }
  if (check_expected && *existing != expected_value) {
    return std::unexpected(make_error(
        conflict_code,
        "An existing EXIF dimension does not match the input image dimensions.",
        {}, {}, tag));
  }
  for (const TiffEntry* entry : entries) {
    if (auto written =
            set_single_unsigned(tiff, *entry, little_endian, replacement_value);
        !written) {
      return std::unexpected(written.error());
    }
  }
  return {};
}

struct RationalValue {
  std::uint32_t numerator{};
  std::uint32_t denominator{};
  friend bool operator==(const RationalValue&, const RationalValue&) = default;
};

struct XmpDocument {
  std::unique_ptr<pugi::xml_document> document;
  std::size_t marker_index{};
  std::vector<std::size_t> marker_indices;
  std::vector<std::uint8_t> extension_bytes;
  std::string extension_guid;
  std::string referenced_extension_guid;
  bool extended{};
  bool changed{};
};

struct XmpPropertyRef {
  std::size_t document_index{};
  pugi::xml_attribute attribute;
  pugi::xml_node element;
  pugi::xml_node text_node;
  std::string value;
};

struct XmpWriter : pugi::xml_writer {
  std::string bytes;

  void write(const void* data, std::size_t size) override {
    bytes.append(static_cast<const char*>(data), size);
  }
};

struct XmpExtensionChunk {
  std::size_t marker_index{};
  std::uint32_t offset{};
  std::vector<std::uint8_t> bytes;
};

struct XmpExtensionGroup {
  std::string guid;
  std::uint32_t total_length{};
  std::vector<std::size_t> marker_indices;
  std::vector<XmpExtensionChunk> chunks;
  std::vector<std::uint8_t> packet;
};

std::string normalize_guid(std::span<const std::uint8_t> bytes) {
  std::string result;
  result.reserve(bytes.size());
  for (const std::uint8_t value : bytes) {
    if ((value >= '0' && value <= '9') ||
        (value >= 'A' && value <= 'F')) {
      result.push_back(static_cast<char>(value));
    } else if (value >= 'a' && value <= 'f') {
      result.push_back(static_cast<char>(value - 'a' + 'A'));
    } else {
      return {};
    }
  }
  return result;
}

std::string md5_guid(std::span<const std::uint8_t> input) {
  constexpr std::array<std::uint32_t, 64> shifts{
      7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
      5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
      4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
      6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
  constexpr std::array<std::uint32_t, 64> constants{
      0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee,
      0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
      0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
      0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
      0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa,
      0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
      0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed,
      0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
      0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
      0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
      0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
      0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
      0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039,
      0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
      0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
      0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
  std::vector<std::uint8_t> padded(input.begin(), input.end());
  const std::uint64_t bit_length =
      static_cast<std::uint64_t>(input.size()) * std::uint64_t{8};
  padded.push_back(0x80);
  while (padded.size() % 64 != 56) {
    padded.push_back(0);
  }
  for (unsigned int index = 0; index < 8; ++index) {
    padded.push_back(static_cast<std::uint8_t>(bit_length >> (index * 8)));
  }

  std::uint32_t a0 = 0x67452301;
  std::uint32_t b0 = 0xefcdab89;
  std::uint32_t c0 = 0x98badcfe;
  std::uint32_t d0 = 0x10325476;
  for (std::size_t offset = 0; offset < padded.size(); offset += 64) {
    std::array<std::uint32_t, 16> words{};
    for (std::size_t index = 0; index < words.size(); ++index) {
      const std::size_t byte = offset + index * 4;
      words[index] = static_cast<std::uint32_t>(padded[byte]) |
                     (static_cast<std::uint32_t>(padded[byte + 1]) << 8) |
                     (static_cast<std::uint32_t>(padded[byte + 2]) << 16) |
                     (static_cast<std::uint32_t>(padded[byte + 3]) << 24);
    }
    std::uint32_t a = a0;
    std::uint32_t b = b0;
    std::uint32_t c = c0;
    std::uint32_t d = d0;
    for (std::size_t index = 0; index < 64; ++index) {
      std::uint32_t function{};
      std::size_t word_index{};
      if (index < 16) {
        function = (b & c) | (~b & d);
        word_index = index;
      } else if (index < 32) {
        function = (d & b) | (~d & c);
        word_index = (5 * index + 1) % 16;
      } else if (index < 48) {
        function = b ^ c ^ d;
        word_index = (3 * index + 5) % 16;
      } else {
        function = c ^ (b | ~d);
        word_index = (7 * index) % 16;
      }
      function += a + constants[index] + words[word_index];
      const std::uint32_t rotated =
          (function << shifts[index]) | (function >> (32 - shifts[index]));
      a = d;
      d = c;
      c = b;
      b += rotated;
    }
    a0 += a;
    b0 += b;
    c0 += c;
    d0 += d;
  }

  constexpr char hex[] = "0123456789ABCDEF";
  std::string result;
  result.reserve(32);
  for (const std::uint32_t word : {a0, b0, c0, d0}) {
    for (unsigned int byte_index = 0; byte_index < 4; ++byte_index) {
      const std::uint8_t byte =
          static_cast<std::uint8_t>(word >> (byte_index * 8));
      result.push_back(hex[byte >> 4]);
      result.push_back(hex[byte & 0x0f]);
    }
  }
  return result;
}

std::string trim_ascii(std::string_view value) {
  std::size_t begin = 0;
  while (begin < value.size() &&
         std::isspace(static_cast<unsigned char>(value[begin])) != 0) {
    ++begin;
  }
  std::size_t end = value.size();
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
    --end;
  }
  return std::string(value.substr(begin, end - begin));
}

std::pair<std::string_view, std::string_view> split_qname(
    std::string_view qname) {
  const std::size_t separator = qname.find(':');
  if (separator == std::string_view::npos) {
    return {{}, qname};
  }
  return {qname.substr(0, separator), qname.substr(separator + 1)};
}

std::string_view namespace_uri(pugi::xml_node context,
                               std::string_view prefix,
                               bool attribute_name) {
  if (prefix.empty() && attribute_name) {
    return {};
  }
  for (pugi::xml_node current = context; current;
       current = current.parent()) {
    for (pugi::xml_attribute attribute : current.attributes()) {
      const std::string_view name(attribute.name());
      if (prefix.empty() && name == "xmlns") {
        return attribute.value();
      }
      if (!prefix.empty() && name.size() == prefix.size() + 6 &&
          name.substr(0, 6) == "xmlns:" &&
          name.substr(6) == prefix) {
        return attribute.value();
      }
    }
  }
  return {};
}

std::expected<std::vector<XmpPropertyRef>, MetadataError> collect_xmp_property(
    XmpDocument& document, std::size_t document_index,
    std::string_view target_namespace, std::string_view target_name,
    const JpegMarker& marker) {
  std::vector<XmpPropertyRef> result;
  const auto matches = [&](std::string_view qname, pugi::xml_node context,
                           bool is_attribute) {
    const auto [prefix, local_name] = split_qname(qname);
    return local_name == target_name &&
           namespace_uri(context, prefix, is_attribute) == target_namespace;
  };

  const auto visit = [&](const auto& self, pugi::xml_node node)
      -> std::expected<void, MetadataError> {
    if (node.type() == pugi::node_element &&
        matches(node.name(), node, false)) {
      pugi::xml_node text_node;
      std::string value;
      bool found_non_whitespace = false;
      for (pugi::xml_node child : node.children()) {
        if (child.type() == pugi::node_element) {
          return std::unexpected(make_error(
              MetadataErrorCode::invalid_xmp,
              "An affected XMP property uses a structured value that cannot be synchronized safely.",
              marker.code, marker.sequence));
        }
        if (child.type() != pugi::node_pcdata &&
            child.type() != pugi::node_cdata) {
          continue;
        }
        const std::string child_value(child.value());
        if (trim_ascii(child_value).empty()) {
          continue;
        }
        if (found_non_whitespace) {
          return std::unexpected(make_error(
              MetadataErrorCode::invalid_xmp,
              "An affected XMP property has multiple text values.",
              marker.code, marker.sequence));
        }
        found_non_whitespace = true;
        text_node = child;
        value = child_value;
      }
      result.push_back(XmpPropertyRef{.document_index = document_index,
                                      .element = node,
                                      .text_node = text_node,
                                      .value = std::move(value)});
    }
    if (node.type() == pugi::node_element) {
      for (pugi::xml_attribute attribute : node.attributes()) {
        if (matches(attribute.name(), node, true)) {
          result.push_back(XmpPropertyRef{
              .document_index = document_index,
              .attribute = attribute,
              .value = attribute.value()});
        }
      }
    }
    for (pugi::xml_node child : node.children()) {
      if (auto visited = self(self, child); !visited) {
        return std::unexpected(visited.error());
      }
    }
    return {};
  };

  for (pugi::xml_node child : document.document->children()) {
    if (auto visited = visit(visit, child); !visited) {
      return std::unexpected(visited.error());
    }
  }
  return result;
}

std::expected<std::vector<XmpDocument>, MetadataError> parse_xmp_documents(
    const std::vector<JpegMarker>& markers) {
  std::vector<XmpDocument> documents;
  std::map<std::string, XmpExtensionGroup> extension_groups;
  for (std::size_t index = 0; index < markers.size(); ++index) {
    const JpegMarker& marker = markers[index];
    if (marker.code != kApp1 ||
        !begins_with(marker.data, kXmpExtensionSignature)) {
      continue;
    }
    const std::size_t extension_header_size =
        kXmpExtensionSignature.size() + 40;
    if (marker.original_data_length != marker.data.size() ||
        marker.data.size() <= extension_header_size) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_xmp,
          "An extended XMP APP1 chunk has an invalid length.", marker.code,
          marker.sequence));
    }
    const std::size_t guid_offset = kXmpExtensionSignature.size();
    const std::string guid = normalize_guid(std::span<const std::uint8_t>(
        marker.data.data() + guid_offset, 32));
    const auto total_length = read_u32(marker.data, guid_offset + 32, false);
    const auto chunk_offset = read_u32(marker.data, guid_offset + 36, false);
    const std::size_t chunk_size = marker.data.size() - extension_header_size;
    const bool packet_too_large =
        total_length && *total_length > kMaxXmpPacketBytes;
    if (guid.size() != 32 || !total_length || *total_length == 0 ||
        packet_too_large || !chunk_offset ||
        static_cast<std::uint64_t>(*chunk_offset) + chunk_size > *total_length) {
      return std::unexpected(make_error(
          packet_too_large ? MetadataErrorCode::resource_limit
                           : MetadataErrorCode::invalid_xmp,
          "An extended XMP chunk has an invalid GUID, length or offset.",
          marker.code, marker.sequence));
    }
    auto& group = extension_groups[guid];
    if (!group.guid.empty() && group.total_length != *total_length) {
      return std::unexpected(make_error(
          MetadataErrorCode::conflicting_xmp,
          "Extended XMP chunks with one GUID declare different packet lengths.",
          marker.code, marker.sequence));
    }
    group.guid = guid;
    group.total_length = *total_length;
    group.marker_indices.push_back(index);
    group.chunks.push_back(XmpExtensionChunk{
        .marker_index = index,
        .offset = *chunk_offset,
        .bytes = std::vector<std::uint8_t>(
            marker.data.begin() + static_cast<std::ptrdiff_t>(extension_header_size),
            marker.data.end()),
    });
  }

  for (auto& [guid, group] : extension_groups) {
    std::sort(group.chunks.begin(), group.chunks.end(),
              [](const XmpExtensionChunk& left,
                 const XmpExtensionChunk& right) {
                return left.offset < right.offset;
              });
    std::uint64_t cursor = 0;
    for (const XmpExtensionChunk& chunk : group.chunks) {
      if (chunk.offset != cursor || chunk.bytes.empty()) {
        const JpegMarker& marker = markers[chunk.marker_index];
        return std::unexpected(make_error(
            MetadataErrorCode::invalid_xmp,
            "Extended XMP chunks overlap or leave a gap in the packet.",
            marker.code, marker.sequence));
      }
      cursor += chunk.bytes.size();
    }
    if (cursor != group.total_length) {
      const JpegMarker& marker = markers[group.marker_indices.front()];
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_xmp,
          "Extended XMP chunks do not cover the declared packet length.",
          marker.code, marker.sequence));
    }
    group.packet.resize(group.total_length);
    for (const XmpExtensionChunk& chunk : group.chunks) {
      std::copy(chunk.bytes.begin(), chunk.bytes.end(),
                group.packet.begin() + chunk.offset);
    }
    if (md5_guid(group.packet) != guid) {
      const JpegMarker& marker = markers[group.marker_indices.front()];
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_xmp,
          "The extended XMP GUID does not match its MD5 packet digest.",
          marker.code, marker.sequence));
    }
  }

  constexpr unsigned int parse_options =
      pugi::parse_default | pugi::parse_pi | pugi::parse_declaration |
        pugi::parse_ws_pcdata | pugi::parse_comments;
  for (std::size_t index = 0; index < markers.size(); ++index) {
    const JpegMarker& marker = markers[index];
    if (marker.code != kApp1 || !begins_with(marker.data, kXmpSignature)) {
      continue;
    }
    if (marker.original_data_length != marker.data.size() ||
        marker.data.size() <= kXmpSignature.size()) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_xmp,
          "A standard XMP APP1 packet has an invalid length.", marker.code,
          marker.sequence));
    }
    const std::size_t packet_size = marker.data.size() - kXmpSignature.size();
    if (packet_size > kMaxXmpPacketBytes) {
      return std::unexpected(make_error(
          MetadataErrorCode::resource_limit,
          "A standard XMP packet exceeds the 16 MiB metadata safety limit.",
          marker.code, marker.sequence));
    }
    auto document = std::make_unique<pugi::xml_document>();
    const pugi::xml_parse_result parsed = document->load_buffer(
        marker.data.data() + kXmpSignature.size(), packet_size, parse_options,
        pugi::encoding_utf8);
    if (!parsed) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_xmp,
          std::string("An XMP packet is not well-formed XML: ") +
              parsed.description(),
          marker.code, marker.sequence));
    }
    documents.push_back(XmpDocument{.document = std::move(document),
                                    .marker_index = index,
                                    .marker_indices = {index}});
  }

  std::map<std::string, std::vector<std::size_t>> referenced_groups;
  for (std::size_t document_index = 0; document_index < documents.size();
       ++document_index) {
    XmpDocument& document = documents[document_index];
    const JpegMarker& marker = markers[document.marker_index];
    auto references = collect_xmp_property(
        document, document_index, kXmpNoteNamespace, "HasExtendedXMP", marker);
    if (!references) {
      return std::unexpected(references.error());
    }
    std::optional<std::string> referenced_guid;
    for (const XmpPropertyRef& reference : *references) {
      const std::string trimmed_reference = trim_ascii(reference.value);
      const std::string guid = normalize_guid(std::span<const std::uint8_t>(
          reinterpret_cast<const std::uint8_t*>(trimmed_reference.data()),
          trimmed_reference.size()));
      if (guid.size() != 32 || (referenced_guid && *referenced_guid != guid)) {
        return std::unexpected(make_error(
            MetadataErrorCode::conflicting_xmp,
            "The standard XMP packet has an invalid or conflicting extended XMP reference.",
            marker.code, marker.sequence));
      }
      referenced_guid = guid;
    }
    if (referenced_guid) {
      document.referenced_extension_guid = *referenced_guid;
      referenced_groups[*referenced_guid].push_back(document_index);
    }
  }

  for (const auto& [guid, base_documents] : referenced_groups) {
    static_cast<void>(base_documents);
    auto group = extension_groups.find(guid);
    if (group == extension_groups.end()) {
      const XmpDocument& document = documents[base_documents.front()];
      const JpegMarker& marker = markers[document.marker_index];
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_xmp,
          "The standard XMP packet references an absent extended XMP packet.",
          marker.code, marker.sequence));
    }
    auto extended = std::make_unique<pugi::xml_document>();
    const pugi::xml_parse_result parsed = extended->load_buffer(
        group->second.packet.data(), group->second.packet.size(), parse_options,
        pugi::encoding_utf8);
    if (!parsed) {
      const JpegMarker& marker = markers[group->second.marker_indices.front()];
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_xmp,
          std::string("Extended XMP is not well-formed XML: ") +
              parsed.description(),
          marker.code, marker.sequence));
    }
    documents.push_back(XmpDocument{
        .document = std::move(extended),
        .marker_index = group->second.marker_indices.front(),
        .marker_indices = group->second.marker_indices,
        .extension_bytes = group->second.packet,
        .extension_guid = guid,
        .extended = true});
  }

  for (const auto& [guid, group] : extension_groups) {
    if (!referenced_groups.contains(guid)) {
      const JpegMarker& marker = markers[group.marker_indices.front()];
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_xmp,
          "An extended XMP packet is not referenced by standard XMP.",
          marker.code, marker.sequence));
    }
  }
  return documents;
}

std::expected<void, MetadataError> set_xmp_property(
    XmpPropertyRef& property, std::string_view value,
    std::vector<XmpDocument>& documents, std::vector<MetadataChange>& changes,
    const std::vector<JpegMarker>& markers, std::string_view description) {
  const std::string replacement(value);
  bool updated = false;
  if (property.attribute) {
    updated = property.attribute.set_value(replacement.c_str());
  } else if (property.text_node) {
    updated = property.text_node.set_value(replacement.c_str());
  } else if (property.element) {
    pugi::xml_node new_text =
        property.element.append_child(pugi::node_pcdata);
    updated = new_text && new_text.set_value(replacement.c_str());
  }
  if (!updated) {
    const JpegMarker& marker = markers[documents[property.document_index].marker_index];
    return std::unexpected(make_error(
        MetadataErrorCode::resource_limit,
        "pugixml could not update an existing XMP property.", marker.code,
        marker.sequence));
  }
  XmpDocument& document = documents[property.document_index];
  document.changed = true;
  const JpegMarker& marker = markers[document.marker_index];
  changes.push_back(MetadataChange{.marker_code = marker.code,
                                   .marker_sequence = marker.sequence,
                                   .field = std::string("XMP ") +
                                            std::string(description)});
  property.value = replacement;
  return {};
}

std::expected<std::optional<std::uint32_t>, MetadataError>
synchronize_xmp_integer(
    std::vector<XmpDocument>& documents, const std::vector<JpegMarker>& markers,
    std::string_view name_space, std::string_view name,
    std::optional<std::uint32_t> expected_value, std::uint32_t replacement,
    std::uint32_t minimum, std::uint32_t maximum,
    std::vector<MetadataChange>& changes) {
  std::vector<XmpPropertyRef> properties;
  for (std::size_t index = 0; index < documents.size(); ++index) {
    const JpegMarker& marker = markers[documents[index].marker_index];
    auto found = collect_xmp_property(documents[index], index, name_space, name,
                                      marker);
    if (!found) {
      return std::unexpected(found.error());
    }
    properties.insert(properties.end(), found->begin(), found->end());
  }
  if (properties.empty()) {
    return std::optional<std::uint32_t>{};
  }
  std::optional<std::uint32_t> current;
  for (const XmpPropertyRef& property : properties) {
    const std::string trimmed = trim_ascii(property.value);
    std::uint32_t value{};
    const auto parsed = std::from_chars(trimmed.data(),
                                        trimmed.data() + trimmed.size(), value);
    if (trimmed.empty() || parsed.ec != std::errc{} ||
        parsed.ptr != trimmed.data() + trimmed.size() || value < minimum ||
        value > maximum) {
      const JpegMarker& marker =
          markers[documents[property.document_index].marker_index];
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_xmp,
          "An affected XMP integer property has an invalid value.",
          marker.code, marker.sequence));
    }
    if (current && *current != value) {
      const JpegMarker& marker =
          markers[documents[property.document_index].marker_index];
      return std::unexpected(make_error(
          MetadataErrorCode::conflicting_xmp,
          "XMP contains conflicting values for an affected property.",
          marker.code, marker.sequence));
    }
    current = value;
  }
  if (expected_value && *current != *expected_value) {
    const JpegMarker& marker = markers[documents[properties.front().document_index].marker_index];
    return std::unexpected(make_error(
        MetadataErrorCode::conflicting_xmp,
        "An existing XMP dimension does not match the input image dimensions.",
        marker.code, marker.sequence));
  }
  if (*current == replacement) {
    return current;
  }
  const std::string replacement_text = std::to_string(replacement);
  for (XmpPropertyRef& property : properties) {
    if (auto updated = set_xmp_property(
            property, replacement_text, documents, changes, markers, name);
        !updated) {
      return std::unexpected(updated.error());
    }
  }
  return current;
}

std::expected<void, MetadataError> synchronize_xmp_resolutions(
    std::vector<XmpDocument>& documents, const std::vector<JpegMarker>& markers,
    std::vector<MetadataChange>& changes) {
  std::vector<XmpPropertyRef> x_values;
  std::vector<XmpPropertyRef> y_values;
  for (std::size_t index = 0; index < documents.size(); ++index) {
    const JpegMarker& marker = markers[documents[index].marker_index];
    auto x = collect_xmp_property(documents[index], index, kTiffNamespace,
                                  "XResolution", marker);
    auto y = collect_xmp_property(documents[index], index, kTiffNamespace,
                                  "YResolution", marker);
    if (!x) {
      return std::unexpected(x.error());
    }
    if (!y) {
      return std::unexpected(y.error());
    }
    x_values.insert(x_values.end(), x->begin(), x->end());
    y_values.insert(y_values.end(), y->begin(), y->end());
  }
  if (x_values.empty() && y_values.empty()) {
    return {};
  }
  if (x_values.empty() || y_values.empty()) {
    const auto& property = x_values.empty() ? y_values.front() : x_values.front();
    const JpegMarker& marker =
        markers[documents[property.document_index].marker_index];
    return std::unexpected(make_error(
        MetadataErrorCode::conflicting_xmp,
        "XMP has only one directional resolution property, so it cannot be swapped safely.",
        marker.code, marker.sequence));
  }
  const auto common_value = [&](const std::vector<XmpPropertyRef>& properties)
      -> std::expected<std::string, MetadataError> {
    const std::string value = trim_ascii(properties.front().value);
    if (value.empty()) {
      const JpegMarker& marker = markers[documents[properties.front().document_index].marker_index];
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_xmp,
          "An XMP resolution property is empty.", marker.code,
          marker.sequence));
    }
    for (const XmpPropertyRef& property : properties) {
      if (trim_ascii(property.value) != value) {
        const JpegMarker& marker = markers[documents[property.document_index].marker_index];
        return std::unexpected(make_error(
            MetadataErrorCode::conflicting_xmp,
            "XMP contains conflicting values for a directional resolution property.",
            marker.code, marker.sequence));
      }
    }
    return value;
  };
  auto x_value = common_value(x_values);
  auto y_value = common_value(y_values);
  if (!x_value) {
    return std::unexpected(x_value.error());
  }
  if (!y_value) {
    return std::unexpected(y_value.error());
  }
  if (*x_value == *y_value) {
    return {};
  }
  for (XmpPropertyRef& property : x_values) {
    if (auto updated = set_xmp_property(property, *y_value, documents,
                                        changes, markers,
                                        "tiff:XResolution/YResolution");
        !updated) {
      return std::unexpected(updated.error());
    }
  }
  for (XmpPropertyRef& property : y_values) {
    if (auto updated = set_xmp_property(property, *x_value, documents,
                                        changes, markers,
                                        "tiff:XResolution/YResolution");
        !updated) {
      return std::unexpected(updated.error());
    }
  }
  return {};
}

std::expected<void, MetadataError> synchronize_xmp_packets(
    std::vector<JpegMarker>& markers, const JpegImage& source,
    const JpegImage& transformed, MetadataTransformRequest request,
    std::vector<MetadataChange>& changes) {
  auto documents = parse_xmp_documents(markers);
  if (!documents) {
    return std::unexpected(documents.error());
  }
  if (documents->empty()) {
    return {};
  }
  const std::size_t standard_document_count = static_cast<std::size_t>(
      std::count_if(documents->begin(), documents->end(),
                    [](const XmpDocument& document) {
                      return !document.extended;
                    }));
  auto exif_orientation = read_exif_main_integer(
      source.markers, kOrientationTag, 1, 8);
  auto exif_ycbcr_positioning = read_exif_main_integer(
      source.markers, kYcbcrPositioningTag, 1, 2);
  if (!exif_orientation) {
    return std::unexpected(exif_orientation.error());
  }
  if (!exif_ycbcr_positioning) {
    return std::unexpected(exif_ycbcr_positioning.error());
  }
  const bool direction_changed =
      request.direction != DirectionTransform::identity;
  if (direction_changed || request.normalize_orientation) {
    for (const auto& [property_namespace, name, expected, replacement,
                      maximum] :
         {std::tuple<std::string_view, std::string_view,
                     std::optional<std::uint32_t>, std::uint32_t,
                     std::uint32_t>{kTiffNamespace, "Orientation", {}, 1, 8},
          std::tuple<std::string_view, std::string_view,
                     std::optional<std::uint32_t>, std::uint32_t,
                     std::uint32_t>{kTiffNamespace, "ImageWidth",
                                    source.info.width,
                                    transformed.info.width, 65535},
          std::tuple<std::string_view, std::string_view,
                     std::optional<std::uint32_t>, std::uint32_t,
                     std::uint32_t>{kTiffNamespace, "ImageLength",
                                    source.info.height,
                                    transformed.info.height, 65535},
          std::tuple<std::string_view, std::string_view,
                     std::optional<std::uint32_t>, std::uint32_t,
                     std::uint32_t>{kExifNamespace, "PixelXDimension",
                                    source.info.width,
                                    transformed.info.width, 65535},
          std::tuple<std::string_view, std::string_view,
                     std::optional<std::uint32_t>, std::uint32_t,
                     std::uint32_t>{kExifNamespace, "PixelYDimension",
                                    source.info.height,
                                    transformed.info.height, 65535}}) {
      auto updated = synchronize_xmp_integer(
              *documents, markers, property_namespace, name, expected,
              replacement, 1, maximum, changes);
      if (!updated) {
        return std::unexpected(updated.error());
      }
      if (name == "Orientation" && *exif_orientation && *updated &&
          **exif_orientation != **updated) {
        const JpegMarker& marker = markers[documents->front().marker_index];
        return std::unexpected(make_error(
            MetadataErrorCode::conflicting_xmp,
            "EXIF Orientation conflicts with the existing XMP Orientation.",
            marker.code, marker.sequence, kOrientationTag));
      }
    }
    if (direction_transform_swaps_axes(request.direction)) {
      if (auto swapped =
              synchronize_xmp_resolutions(*documents, markers, changes);
          !swapped) {
        return std::unexpected(swapped.error());
      }
    }
  }
  if (request.chroma_resampled) {
    auto updated = synchronize_xmp_integer(
            *documents, markers, kTiffNamespace, "YCbCrPositioning", {}, 1,
            1, 2, changes);
    if (!updated) {
      return std::unexpected(updated.error());
    }
    if (*exif_ycbcr_positioning && *updated &&
        **exif_ycbcr_positioning != **updated) {
      const JpegMarker& marker = markers[documents->front().marker_index];
      return std::unexpected(make_error(
          MetadataErrorCode::conflicting_xmp,
          "EXIF YCbCrPositioning conflicts with the existing XMP declaration.",
          marker.code, marker.sequence, kYcbcrPositioningTag));
    }
  }

  std::map<std::string, std::string> changed_extension_guids;
  for (XmpDocument& document : *documents) {
    if (!document.extended || !document.changed) {
      continue;
    }
    XmpWriter writer;
    document.document->save(writer, "",
                            pugi::format_raw | pugi::format_no_declaration,
                            pugi::encoding_utf8);
    if (writer.bytes.empty() || writer.bytes.size() > kMaxXmpPacketBytes) {
      const JpegMarker& marker = markers[document.marker_index];
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_xmp,
          "Synchronized extended XMP exceeds the 16 MiB metadata safety limit.",
          marker.code, marker.sequence));
    }
    document.extension_bytes.assign(writer.bytes.begin(), writer.bytes.end());
    const std::string new_guid = md5_guid(document.extension_bytes);
    if (new_guid != document.extension_guid) {
      changed_extension_guids[document.extension_guid] = new_guid;
      document.extension_guid = new_guid;
    }
  }

  for (std::size_t document_index = 0;
       document_index < standard_document_count; ++document_index) {
    XmpDocument& document = (*documents)[document_index];
    const auto guid_change =
        changed_extension_guids.find(document.referenced_extension_guid);
    if (guid_change == changed_extension_guids.end()) {
      continue;
    }
    const JpegMarker& marker = markers[document.marker_index];
    auto references = collect_xmp_property(
        document, document_index, kXmpNoteNamespace, "HasExtendedXMP", marker);
    if (!references) {
      return std::unexpected(references.error());
    }
    for (XmpPropertyRef& reference : *references) {
      const std::string trimmed = trim_ascii(reference.value);
      const std::string current = normalize_guid(std::span<const std::uint8_t>(
          reinterpret_cast<const std::uint8_t*>(trimmed.data()),
          trimmed.size()));
      if (current != document.referenced_extension_guid) {
        return std::unexpected(make_error(
            MetadataErrorCode::conflicting_xmp,
            "The standard XMP extended reference changed during metadata preparation.",
            marker.code, marker.sequence));
      }
      if (auto updated = set_xmp_property(
              reference, guid_change->second, *documents, changes, markers,
              "xmpNote:HasExtendedXMP");
          !updated) {
        return std::unexpected(updated.error());
      }
    }
  }

  std::vector<bool> remove_marker(markers.size(), false);
  for (XmpDocument& document : *documents) {
    if (!document.changed) {
      continue;
    }
    XmpWriter writer;
    document.document->save(writer, "",
                            pugi::format_raw | pugi::format_no_declaration,
                            pugi::encoding_utf8);
    if (writer.bytes.empty() || writer.bytes.size() > kMaxXmpPacketBytes) {
      const JpegMarker& marker = markers[document.marker_index];
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_xmp,
          "Synchronized XMP exceeds the 16 MiB metadata safety limit.",
          marker.code, marker.sequence));
    }
    if (!document.extended) {
      const std::size_t total_size = kXmpSignature.size() + writer.bytes.size();
      if (total_size > 65533) {
        const JpegMarker& marker = markers[document.marker_index];
        return std::unexpected(make_error(
            MetadataErrorCode::invalid_xmp,
            "Synchronized standard XMP does not fit in one JPEG APP1 marker.",
            marker.code, marker.sequence));
      }
      std::vector<std::uint8_t> payload;
      payload.reserve(total_size);
      payload.insert(payload.end(), kXmpSignature.begin(), kXmpSignature.end());
      payload.insert(payload.end(), writer.bytes.begin(), writer.bytes.end());
      JpegMarker& marker = markers[document.marker_index];
      marker.data = std::move(payload);
      marker.original_data_length =
          static_cast<std::uint32_t>(marker.data.size());
      continue;
    }

    document.extension_bytes.assign(writer.bytes.begin(), writer.bytes.end());
    document.extension_guid = md5_guid(document.extension_bytes);
    constexpr std::size_t max_chunk_size =
        65533 - (sizeof(kXmpExtensionSignatureBytes) - 1) - 40;
    const std::size_t required_count =
        (document.extension_bytes.size() + max_chunk_size - 1) /
        max_chunk_size;
    if (required_count == 0 ||
        required_count > document.marker_indices.size()) {
      const JpegMarker& marker = markers[document.marker_index];
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_xmp,
          "Synchronized extended XMP requires more APP1 chunks than the input contains.",
          marker.code, marker.sequence));
    }
    std::size_t packet_offset = 0;
    for (std::size_t chunk_index = 0; chunk_index < required_count;
         ++chunk_index) {
      const std::size_t marker_index = document.marker_indices[chunk_index];
      const std::size_t chunk_size = std::min(
          max_chunk_size, document.extension_bytes.size() - packet_offset);
      std::vector<std::uint8_t> payload;
      payload.reserve(kXmpExtensionSignature.size() + 40 + chunk_size);
      payload.insert(payload.end(), kXmpExtensionSignature.begin(),
                     kXmpExtensionSignature.end());
      payload.insert(payload.end(), document.extension_guid.begin(),
                     document.extension_guid.end());
      const auto append_u32_be = [&](std::uint32_t value) {
        payload.push_back(static_cast<std::uint8_t>(value >> 24));
        payload.push_back(static_cast<std::uint8_t>((value >> 16) & 0xff));
        payload.push_back(static_cast<std::uint8_t>((value >> 8) & 0xff));
        payload.push_back(static_cast<std::uint8_t>(value & 0xff));
      };
      append_u32_be(static_cast<std::uint32_t>(document.extension_bytes.size()));
      append_u32_be(static_cast<std::uint32_t>(packet_offset));
      payload.insert(payload.end(),
                     document.extension_bytes.begin() +
                         static_cast<std::ptrdiff_t>(packet_offset),
                     document.extension_bytes.begin() +
                         static_cast<std::ptrdiff_t>(packet_offset + chunk_size));
      markers[marker_index].data = std::move(payload);
      markers[marker_index].original_data_length =
          static_cast<std::uint32_t>(markers[marker_index].data.size());
      packet_offset += chunk_size;
    }
    for (std::size_t chunk_index = required_count;
         chunk_index < document.marker_indices.size(); ++chunk_index) {
      remove_marker[document.marker_indices[chunk_index]] = true;
    }
  }
  if (std::any_of(remove_marker.begin(), remove_marker.end(),
                  [](bool remove) { return remove; })) {
    std::vector<JpegMarker> retained;
    retained.reserve(markers.size());
    for (std::size_t index = 0; index < markers.size(); ++index) {
      if (!remove_marker[index]) {
        retained.push_back(std::move(markers[index]));
      }
    }
    markers = std::move(retained);
  }
  return {};
}

std::expected<RationalValue, MetadataError> read_rational(
    std::span<const std::uint8_t> tiff, const TiffEntry& entry,
    bool little_endian) {
  if (entry.type != 5 || entry.count != 1) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_exif,
        "An EXIF resolution field has an unsupported type or count.", {}, {},
        entry.tag));
  }
  const auto offset = read_u32(tiff, entry.entry_offset + 8, little_endian);
  if (!offset) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_exif,
        "An EXIF resolution offset is truncated.", {}, {}, entry.tag));
  }
  const auto numerator = read_u32(tiff, *offset, little_endian);
  const auto denominator = read_u32(tiff, *offset + 4, little_endian);
  if (!numerator || !denominator || *denominator == 0) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_exif,
        "An EXIF resolution rational is invalid.", {}, {}, entry.tag));
  }
  return RationalValue{.numerator = *numerator, .denominator = *denominator};
}

std::expected<void, MetadataError> swap_resolution_tags(
    std::span<std::uint8_t> tiff, const TiffIfd& ifd, bool little_endian) {
  const auto x_entries = entries_for_tag(ifd, kXResolutionTag);
  const auto y_entries = entries_for_tag(ifd, kYResolutionTag);
  if (x_entries.empty() && y_entries.empty()) {
    return {};
  }
  if (x_entries.empty() || y_entries.empty()) {
    return std::unexpected(make_error(
        MetadataErrorCode::conflicting_exif,
        "EXIF has only one directional resolution field, so it cannot be swapped safely."));
  }
  std::vector<RationalValue> x_values;
  std::vector<RationalValue> y_values;
  for (const TiffEntry* entry : x_entries) {
    auto value = read_rational(tiff, *entry, little_endian);
    if (!value) {
      return std::unexpected(value.error());
    }
    if (!x_values.empty() && x_values.front() != *value) {
      return std::unexpected(make_error(
          MetadataErrorCode::conflicting_exif,
          "EXIF contains conflicting horizontal resolution values.", {}, {},
          kXResolutionTag));
    }
    x_values.push_back(*value);
  }
  for (const TiffEntry* entry : y_entries) {
    auto value = read_rational(tiff, *entry, little_endian);
    if (!value) {
      return std::unexpected(value.error());
    }
    if (!y_values.empty() && y_values.front() != *value) {
      return std::unexpected(make_error(
          MetadataErrorCode::conflicting_exif,
          "EXIF contains conflicting vertical resolution values.", {}, {},
          kYResolutionTag));
    }
    y_values.push_back(*value);
  }
  for (const TiffEntry* entry : x_entries) {
    const auto offset = read_u32(tiff, entry->entry_offset + 8, little_endian);
    if (!offset) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_exif,
          "An EXIF horizontal resolution offset is truncated."));
    }
    write_u32(tiff, *offset, y_values.front().numerator, little_endian);
    write_u32(tiff, *offset + 4, y_values.front().denominator, little_endian);
  }
  for (const TiffEntry* entry : y_entries) {
    const auto offset = read_u32(tiff, entry->entry_offset + 8, little_endian);
    if (!offset) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_exif,
          "An EXIF vertical resolution offset is truncated."));
    }
    write_u32(tiff, *offset, x_values.front().numerator, little_endian);
    write_u32(tiff, *offset + 4, x_values.front().denominator, little_endian);
  }
  return {};
}

std::expected<std::optional<std::uint32_t>, MetadataError>
read_optional_integer_tag(std::span<const std::uint8_t> tiff,
                          const TiffIfd& ifd, std::uint16_t tag,
                          bool little_endian) {
  const auto entries = entries_for_tag(ifd, tag);
  std::optional<std::uint32_t> value;
  for (const TiffEntry* entry : entries) {
    auto candidate = read_single_unsigned(tiff, *entry, little_endian);
    if (!candidate) {
      return std::unexpected(candidate.error());
    }
    if (value && *value != *candidate) {
      return std::unexpected(make_error(
          MetadataErrorCode::conflicting_exif,
          "EXIF contains conflicting values for a thumbnail field.", {}, {},
          tag));
    }
    value = *candidate;
  }
  return value;
}

std::expected<std::optional<std::uint32_t>, MetadataError>
read_exif_main_integer(const std::vector<JpegMarker>& markers,
                       std::uint16_t tag, std::uint32_t minimum,
                       std::uint32_t maximum) {
  std::optional<std::uint32_t> result;
  bool saw_exif = false;
  for (const JpegMarker& marker : markers) {
    if (marker.code != kApp1 || !begins_with(marker.data, kExifSignature)) {
      continue;
    }
    if (saw_exif) {
      return std::unexpected(make_error(
          MetadataErrorCode::conflicting_exif,
          "Multiple EXIF APP1 segments contain competing declarations.",
          marker.code, marker.sequence, tag));
    }
    saw_exif = true;
    auto document = parse_exif(marker);
    if (!document) {
      MetadataError failure = document.error();
      failure.marker_code = marker.code;
      failure.marker_sequence = marker.sequence;
      return std::unexpected(std::move(failure));
    }
    const auto tiff =
        std::span<const std::uint8_t>(marker.data).subspan(document->tiff_start);
    auto value = read_optional_integer_tag(
        tiff, document->ifd0, tag, document->little_endian);
    if (!value) {
      MetadataError failure = value.error();
      failure.marker_code = marker.code;
      failure.marker_sequence = marker.sequence;
      return std::unexpected(std::move(failure));
    }
    if (*value && (**value < minimum || **value > maximum)) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_exif,
          "An affected EXIF declaration is outside its supported value range.",
          marker.code, marker.sequence, tag));
    }
    result = *value;
  }
  return result;
}

std::expected<std::vector<std::uint32_t>, MetadataError>
read_unsigned_array(std::span<const std::uint8_t> tiff,
                    const TiffEntry& entry, bool little_endian) {
  if ((entry.type != 3 && entry.type != 4) || entry.count == 0 ||
      entry.count > 16) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_exif,
        "An EXIF thumbnail array has an unsupported type or count.", {}, {},
        entry.tag));
  }
  const std::size_t width = entry.type == 3 ? 2 : 4;
  const std::size_t byte_count = static_cast<std::size_t>(entry.count) * width;
  std::size_t values_offset = entry.entry_offset + 8;
  if (byte_count > 4) {
    const auto offset = read_u32(tiff, values_offset, little_endian);
    if (!offset || !fits(tiff.size(), *offset, byte_count)) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_exif,
          "An EXIF thumbnail array offset or length is outside the TIFF payload.",
          {}, {}, entry.tag));
    }
    values_offset = *offset;
  }
  std::vector<std::uint32_t> result;
  result.reserve(entry.count);
  for (std::size_t index = 0; index < entry.count; ++index) {
    const std::size_t offset = values_offset + index * width;
    const auto value = entry.type == 3
                           ? std::optional<std::uint32_t>(
                                 read_u16(tiff, offset, little_endian)
                                     .value_or(0))
                           : read_u32(tiff, offset, little_endian);
    if (!value) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_exif,
          "An EXIF thumbnail array element is truncated.", {}, {}, entry.tag));
    }
    result.push_back(*value);
  }
  return result;
}

struct TiffRange {
  std::size_t begin{};
  std::size_t end{};
};

std::vector<TiffRange> tiff_metadata_ranges(std::span<const std::uint8_t> tiff,
                                            const ExifDocument& document) {
  std::vector<TiffRange> result{{0, 8}};
  const auto add_ifd = [&](const TiffIfd& ifd) {
    result.push_back(TiffRange{ifd.offset, ifd.next_ifd_pointer_offset + 4});
    for (const TiffEntry& entry : ifd.entries) {
      const std::size_t width = tiff_type_size(entry.type);
      if (width == 0 || entry.count >
                            std::numeric_limits<std::size_t>::max() / width) {
        continue;
      }
      const std::size_t size = static_cast<std::size_t>(entry.count) * width;
      if (size <= 4) {
        continue;
      }
      const auto offset = read_u32(tiff, entry.entry_offset + 8,
                                   document.little_endian);
      if (offset && fits(tiff.size(), *offset, size)) {
        result.push_back(TiffRange{*offset, *offset + size});
      }
    }
  };
  add_ifd(document.ifd0);
  if (document.exif_ifd) {
    add_ifd(*document.exif_ifd);
  }
  if (document.thumbnail_ifd) {
    add_ifd(*document.thumbnail_ifd);
  }
  for (const TiffIfd& ifd : document.other_ifds) {
    add_ifd(ifd);
  }
  return result;
}

std::optional<TiffEntry> one_entry(const TiffIfd& ifd, std::uint16_t tag) {
  const auto entries = entries_for_tag(ifd, tag);
  if (entries.size() != 1) {
    return std::nullopt;
  }
  return *entries.front();
}

bool ranges_overlap(std::size_t first_begin, std::size_t first_end,
                    std::size_t second_begin, std::size_t second_end) {
  return first_begin < second_end && second_begin < first_end;
}

struct PixelTransformMatrix {
  std::int8_t xx;
  std::int8_t xy;
  std::int8_t yx;
  std::int8_t yy;
};

constexpr std::array<PixelTransformMatrix, 8> kPixelTransformMatrices{{
    {1, 0, 0, 1},    // identity
    {-1, 0, 0, 1},   // horizontal flip
    {-1, 0, 0, -1},  // 180 degrees
    {1, 0, 0, -1},   // vertical flip
    {0, 1, 1, 0},    // transpose
    {0, -1, 1, 0},   // 90 degrees clockwise
    {0, -1, -1, 0},  // transverse
    {0, 1, -1, 0},   // 270 degrees clockwise
}};

const PixelTransformMatrix* pixel_transform_matrix(
    DirectionTransform transform) {
  const auto value = static_cast<std::uint8_t>(transform);
  if (value < 1 || value > kPixelTransformMatrices.size()) {
    return nullptr;
  }
  return &kPixelTransformMatrices[value - 1];
}

std::pair<std::uint32_t, std::uint32_t> transform_pixel(
    DirectionTransform transform, std::uint32_t x, std::uint32_t y,
    std::uint32_t width, std::uint32_t height) {
  const PixelTransformMatrix* matrix = pixel_transform_matrix(transform);
  if (matrix == nullptr) {
    return {x, y};
  }
  const std::int64_t target_x =
      static_cast<std::int64_t>(matrix->xx) * x +
      static_cast<std::int64_t>(matrix->xy) * y +
      (matrix->xx < 0 ? static_cast<std::int64_t>(width - 1) : 0) +
      (matrix->xy < 0 ? static_cast<std::int64_t>(height - 1) : 0);
  const std::int64_t target_y =
      static_cast<std::int64_t>(matrix->yx) * x +
      static_cast<std::int64_t>(matrix->yy) * y +
      (matrix->yx < 0 ? static_cast<std::int64_t>(width - 1) : 0) +
      (matrix->yy < 0 ? static_cast<std::int64_t>(height - 1) : 0);
  return {static_cast<std::uint32_t>(target_x),
          static_cast<std::uint32_t>(target_y)};
}

std::expected<void, MetadataError> remove_exif_thumbnail(
    std::vector<std::uint8_t>& payload, const JpegMarker& marker,
    const ExifDocument& document) {
  if (!document.thumbnail_ifd) {
    return {};
  }
  if (document.thumbnail_ifd->next_ifd_offset != 0) {
    return std::unexpected(make_error(
        MetadataErrorCode::thumbnail_cannot_be_removed_safely,
        "The EXIF IFD chain contains additional images, so removing the stale thumbnail would detach unknown data.",
        marker.code, marker.sequence));
  }
  auto tiff = std::span<std::uint8_t>(payload).subspan(document.tiff_start);
  write_u32(tiff, document.ifd0.next_ifd_pointer_offset, 0,
            document.little_endian);
  return {};
}

std::expected<void, MetadataError> update_thumbnail_dimensions(
    std::span<std::uint8_t> tiff, const TiffIfd& ifd, bool little_endian,
    std::uint32_t old_width, std::uint32_t old_height,
    std::uint32_t new_width, std::uint32_t new_height,
    const JpegMarker& marker, std::vector<MetadataChange>& changes) {
  struct DimensionUpdate {
    std::uint16_t tag;
    std::uint32_t old_value;
    std::uint32_t new_value;
    std::string_view field;
  };
  for (const DimensionUpdate update :
       {DimensionUpdate{kImageWidthTag, old_width, new_width,
                        "EXIF thumbnail ImageWidth"},
        DimensionUpdate{kImageLengthTag, old_height, new_height,
                        "EXIF thumbnail ImageLength"}}) {
    const auto entries = entries_for_tag(ifd, update.tag);
    if (auto updated = update_integer_tag(
            tiff, ifd, little_endian, update.tag, update.old_value,
            update.new_value, true,
            MetadataErrorCode::conflicting_exif);
        !updated) {
      MetadataError failure = updated.error();
      failure.marker_code = marker.code;
      failure.marker_sequence = marker.sequence;
      return std::unexpected(std::move(failure));
    }
    if (!entries.empty() && update.old_value != update.new_value) {
      changes.push_back(MetadataChange{.marker_code = marker.code,
                                       .marker_sequence = marker.sequence,
                                       .field = std::string(update.field)});
    }
  }
  const auto orientation_entries = entries_for_tag(ifd, kOrientationTag);
  if (auto updated = update_integer_tag(
          tiff, ifd, little_endian, kOrientationTag, 0, 1, false,
          MetadataErrorCode::conflicting_exif);
      !updated) {
    MetadataError failure = updated.error();
    failure.marker_code = marker.code;
    failure.marker_sequence = marker.sequence;
    return std::unexpected(std::move(failure));
  }
  if (!orientation_entries.empty()) {
    changes.push_back(MetadataChange{.marker_code = marker.code,
                                     .marker_sequence = marker.sequence,
                                     .field = "EXIF thumbnail Orientation"});
  }
  return {};
}

std::expected<std::optional<MetadataWarning>, MetadataError>
process_exif_thumbnail(JpegMarker& marker, const JpegImage& source,
                       MetadataTransformRequest request,
                       std::size_t nesting_depth,
                       MetadataPreparation& preparation) {
  if (request.direction == DirectionTransform::identity) {
    return std::optional<MetadataWarning>{};
  }
  auto document = parse_exif(marker);
  if (!document) {
    MetadataError failure = document.error();
    failure.marker_code = marker.code;
    failure.marker_sequence = marker.sequence;
    return std::unexpected(std::move(failure));
  }
  if (!document->thumbnail_ifd) {
    return std::optional<MetadataWarning>{};
  }

  const auto remove_thumbnail = [&](std::string message)
      -> std::expected<std::optional<MetadataWarning>, MetadataError> {
    if (auto removed = remove_exif_thumbnail(marker.data, marker, *document);
        !removed) {
      return std::unexpected(removed.error());
    }
    marker.original_data_length =
        static_cast<std::uint32_t>(marker.data.size());
    return std::optional<MetadataWarning>(MetadataWarning{
        .code = MetadataWarningCode::stale_thumbnail_removed,
        .marker_code = marker.code,
        .marker_sequence = marker.sequence,
        .message = std::move(message)});
  };

  if (document->thumbnail_ifd->next_ifd_offset != 0) {
    return std::unexpected(make_error(
        MetadataErrorCode::thumbnail_cannot_be_removed_safely,
        "The EXIF IFD chain contains multiple images and cannot be safely transformed or detached.",
        marker.code, marker.sequence));
  }
  auto tiff_const = std::span<const std::uint8_t>(marker.data)
                        .subspan(document->tiff_start);
  const auto main_orientation = read_exif_orientation_metadata(source);
  if (!main_orientation) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_exif,
        "The main image orientation metadata is invalid while processing its thumbnail: " +
            main_orientation.error().message,
        marker.code, marker.sequence));
  }
  auto ifd1_orientation = read_optional_integer_tag(
      tiff_const, *document->thumbnail_ifd, kOrientationTag,
      document->little_endian);
  if (!ifd1_orientation ||
      (*ifd1_orientation &&
       (**ifd1_orientation < 1 || **ifd1_orientation > 8)) ||
      (*ifd1_orientation &&
       **ifd1_orientation != main_orientation->orientation)) {
    return remove_thumbnail(
        "An EXIF thumbnail with a mismatched or invalid Orientation was removed.");
  }
  const auto compression = read_optional_integer_tag(
      tiff_const, *document->thumbnail_ifd, 0x0103, document->little_endian);
  if (!compression || !*compression) {
    return remove_thumbnail("An unsupported EXIF thumbnail layout was removed.");
  }
  auto thumb_width = read_optional_integer_tag(
      tiff_const, *document->thumbnail_ifd, kImageWidthTag,
      document->little_endian);
  auto thumb_height = read_optional_integer_tag(
      tiff_const, *document->thumbnail_ifd, kImageLengthTag,
      document->little_endian);
  if (!thumb_width || !thumb_height || !*thumb_width || !*thumb_height ||
      **thumb_width == 0 || **thumb_height == 0) {
    return remove_thumbnail("An EXIF thumbnail without readable dimensions was removed.");
  }
  const bool exchange_axes =
      direction_transform_swaps_axes(request.direction);
  const std::uint32_t output_thumb_width =
      exchange_axes ? **thumb_height : **thumb_width;
  const std::uint32_t output_thumb_height =
      exchange_axes ? **thumb_width : **thumb_height;

  if (**compression == 6) {
    const auto jpeg_offset = read_optional_integer_tag(
        tiff_const, *document->thumbnail_ifd, 0x0201,
        document->little_endian);
    const auto jpeg_length = read_optional_integer_tag(
        tiff_const, *document->thumbnail_ifd, 0x0202,
        document->little_endian);
    if (!jpeg_offset || !jpeg_length || !*jpeg_offset || !*jpeg_length ||
        **jpeg_length == 0 || **jpeg_offset < 8 ||
        !fits(tiff_const.size(), **jpeg_offset, **jpeg_length)) {
      return remove_thumbnail("An invalid embedded JPEG thumbnail was removed.");
    }
    const std::span<const std::uint8_t> jpeg_bytes =
        tiff_const.subspan(**jpeg_offset, **jpeg_length);
    auto thumbnail = read_jpeg(jpeg_bytes);
    if (!thumbnail) {
      return remove_thumbnail("An unreadable embedded JPEG thumbnail was removed.");
    }
    if (thumbnail->info.width != **thumb_width ||
        thumbnail->info.height != **thumb_height) {
      return std::unexpected(make_error(
          MetadataErrorCode::conflicting_exif,
          "EXIF thumbnail dimensions do not match its embedded JPEG stream.",
          marker.code, marker.sequence));
    }
    const auto thumbnail_orientation =
        read_exif_orientation_metadata(*thumbnail);
    if (!thumbnail_orientation ||
        thumbnail_orientation->orientation != main_orientation->orientation) {
      return remove_thumbnail(
          "An embedded JPEG thumbnail with a mismatched or unsupported EXIF orientation was removed.");
    }
    if (nesting_depth >= 4) {
      return remove_thumbnail(
          "A nested embedded JPEG thumbnail exceeded the recursion limit and was removed.");
    }
    const DirectionRequest direction_request{
        .reference = DirectionReference::stored,
        .operations = {request.direction}};
    auto plan = plan_direction_transform(*thumbnail, direction_request);
    if (!plan) {
      return remove_thumbnail(
          "An embedded JPEG thumbnail could not be transformed perfectly and was removed.");
    }
    auto transformed_thumbnail = apply_direction_transform(*thumbnail, *plan);
    if (!transformed_thumbnail) {
      return remove_thumbnail(
          "An embedded JPEG thumbnail could not be transformed safely and was removed.");
    }
    auto prepared_thumbnail = prepare_metadata_internal(
        *thumbnail, *transformed_thumbnail, request, nesting_depth + 1);
    if (!prepared_thumbnail) {
      return remove_thumbnail(
          "An embedded JPEG thumbnail had metadata that could not be synchronized and was removed.");
    }
    auto encoded_thumbnail =
        write_jpeg_coefficients(prepared_thumbnail->image);
    if (!encoded_thumbnail) {
      return remove_thumbnail(
          "An embedded JPEG thumbnail could not be written safely and was removed.");
    }
    auto tiff = std::span<std::uint8_t>(marker.data).subspan(document->tiff_start);
    if (auto dimensions = update_thumbnail_dimensions(
            tiff, *document->thumbnail_ifd, document->little_endian,
            thumbnail->info.width, thumbnail->info.height,
            transformed_thumbnail->info.width,
            transformed_thumbnail->info.height, marker,
            preparation.changes);
        !dimensions) {
      return std::unexpected(dimensions.error());
    }
    const auto jpeg_offset_entries =
        entries_for_tag(*document->thumbnail_ifd, 0x0201);
    const auto jpeg_length_entries =
        entries_for_tag(*document->thumbnail_ifd, 0x0202);
    if (jpeg_offset_entries.size() != 1 || jpeg_length_entries.size() != 1 ||
        jpeg_offset_entries.front()->type != 4 ||
        jpeg_offset_entries.front()->count != 1 ||
        jpeg_length_entries.front()->type != 4 ||
        jpeg_length_entries.front()->count != 1) {
      return remove_thumbnail(
          "An embedded JPEG thumbnail with nonstandard offset fields was removed.");
    }
    const std::size_t added_payload_size = encoded_thumbnail->size();
    if (marker.data.size() + added_payload_size > 65533) {
      return remove_thumbnail(
          "An embedded JPEG thumbnail could not fit in its EXIF APP1 segment and was removed.");
    }
    const std::uint32_t new_offset = static_cast<std::uint32_t>(
        marker.data.size() - document->tiff_start);
    marker.data.insert(marker.data.end(), encoded_thumbnail->begin(),
                       encoded_thumbnail->end());
    marker.original_data_length =
        static_cast<std::uint32_t>(marker.data.size());
    tiff = std::span<std::uint8_t>(marker.data).subspan(document->tiff_start);
    write_u32(tiff, jpeg_offset_entries.front()->entry_offset + 8, new_offset,
              document->little_endian);
    write_u32(tiff, jpeg_length_entries.front()->entry_offset + 8,
              static_cast<std::uint32_t>(encoded_thumbnail->size()),
              document->little_endian);
    for (const MetadataWarning& warning : prepared_thumbnail->warnings) {
      MetadataWarning nested = warning;
      nested.message = "Embedded JPEG thumbnail: " + nested.message;
      preparation.warnings.push_back(std::move(nested));
    }
    for (const MetadataChange& change : prepared_thumbnail->changes) {
      MetadataChange nested = change;
      nested.field = "Embedded JPEG thumbnail: " + nested.field;
      preparation.changes.push_back(std::move(nested));
    }
    preparation.changes.push_back(MetadataChange{
        .marker_code = marker.code,
        .marker_sequence = marker.sequence,
        .field = "Embedded JPEG thumbnail"});
    return std::optional<MetadataWarning>{};
  }

  if (**compression != 1 || document->thumbnail_ifd->has_unknown_value_type) {
    return remove_thumbnail("An unsupported uncompressed EXIF thumbnail layout was removed.");
  }
  const auto samples_per_pixel = read_optional_integer_tag(
      tiff_const, *document->thumbnail_ifd, 0x0115,
      document->little_endian);
  const auto planar_configuration = read_optional_integer_tag(
      tiff_const, *document->thumbnail_ifd, 0x011c,
      document->little_endian);
  const auto photometric = read_optional_integer_tag(
      tiff_const, *document->thumbnail_ifd, 0x0106,
      document->little_endian);
  const auto rows_per_strip = read_optional_integer_tag(
      tiff_const, *document->thumbnail_ifd, 0x0116,
      document->little_endian);
  const auto strip_offset = read_optional_integer_tag(
      tiff_const, *document->thumbnail_ifd, 0x0111,
      document->little_endian);
  const auto strip_byte_count = read_optional_integer_tag(
      tiff_const, *document->thumbnail_ifd, 0x0117,
      document->little_endian);
  const auto bits_entry = one_entry(*document->thumbnail_ifd, 0x0102);
  const auto samples = samples_per_pixel && *samples_per_pixel
                           ? **samples_per_pixel
                           : 1u;
  const auto rows = rows_per_strip && *rows_per_strip
                        ? **rows_per_strip
                        : **thumb_height;
  const auto planar = planar_configuration && *planar_configuration
                          ? **planar_configuration
                          : 1u;
  const auto photo = photometric && *photometric ? **photometric : 0u;
  const bool channel_layout_supported =
      (samples == 1 && photo == 1) ||
      (samples == 3 && (photo == 2 || photo == 6));
  if (!samples_per_pixel || !planar_configuration || !photometric ||
      !rows_per_strip || !strip_offset || !strip_byte_count || !bits_entry ||
      !*rows_per_strip || !*strip_offset || !*strip_byte_count ||
      **strip_offset < 8 || planar != 1 || rows < **thumb_height ||
      !channel_layout_supported || bits_entry->type != 3 ||
      bits_entry->count != samples ||
      static_cast<std::uint64_t>(**thumb_width) * **thumb_height * samples !=
          **strip_byte_count ||
      !fits(tiff_const.size(), **strip_offset, **strip_byte_count)) {
    return remove_thumbnail(
        "An uncompressed EXIF thumbnail layout was not recognized and was removed.");
  }
  auto bits = read_unsigned_array(tiff_const, *bits_entry,
                                  document->little_endian);
  if (!bits || std::any_of(bits->begin(), bits->end(),
                           [](std::uint32_t depth) { return depth != 8; })) {
    return remove_thumbnail(
        "An uncompressed EXIF thumbnail with non-8-bit samples was removed.");
  }
  const std::vector<TiffIfd*> all_ifds{
      &document->ifd0,
      document->exif_ifd ? &*document->exif_ifd : nullptr,
      &*document->thumbnail_ifd};
  const bool has_unknown_pointer_layout =
      std::any_of(all_ifds.begin(), all_ifds.end(),
                  [](const TiffIfd* ifd) {
                    return ifd != nullptr && ifd->has_unknown_value_type;
                  }) ||
      std::any_of(document->other_ifds.begin(), document->other_ifds.end(),
                  [](const TiffIfd& ifd) { return ifd.has_unknown_value_type; });
  if (has_unknown_pointer_layout) {
    return remove_thumbnail(
        "An uncompressed EXIF thumbnail overlaps metadata with an unknown TIFF layout and was removed.");
  }
  const auto metadata_ranges = tiff_metadata_ranges(tiff_const, *document);
  const std::size_t strip_begin = **strip_offset;
  const std::size_t strip_end = strip_begin + **strip_byte_count;
  if (std::any_of(metadata_ranges.begin(), metadata_ranges.end(),
                  [&](const TiffRange& range) {
                    return ranges_overlap(strip_begin, strip_end,
                                          range.begin, range.end);
                  })) {
    return remove_thumbnail(
        "An uncompressed EXIF thumbnail overlaps TIFF metadata and was removed.");
  }
  const std::vector<std::uint8_t> pixels(
      tiff_const.begin() + static_cast<std::ptrdiff_t>(strip_begin),
      tiff_const.begin() + static_cast<std::ptrdiff_t>(strip_end));
  const std::uint32_t output_width = output_thumb_width;
  const std::uint32_t output_height = output_thumb_height;
  std::vector<std::uint8_t> output_pixels(pixels.size());
  for (std::uint32_t y = 0; y < **thumb_height; ++y) {
    for (std::uint32_t x = 0; x < **thumb_width; ++x) {
      const auto [target_x, target_y] = transform_pixel(
          request.direction, x, y, **thumb_width, **thumb_height);
      const std::size_t source_pixel =
          (static_cast<std::size_t>(y) * **thumb_width + x) * samples;
      const std::size_t target_pixel =
          (static_cast<std::size_t>(target_y) * output_width + target_x) *
          samples;
      std::copy_n(pixels.begin() + static_cast<std::ptrdiff_t>(source_pixel),
                  samples,
                  output_pixels.begin() +
                      static_cast<std::ptrdiff_t>(target_pixel));
    }
  }
  auto tiff = std::span<std::uint8_t>(marker.data).subspan(document->tiff_start);
  if (auto dimensions = update_thumbnail_dimensions(
          tiff, *document->thumbnail_ifd, document->little_endian,
          **thumb_width, **thumb_height, output_width, output_height, marker,
          preparation.changes);
      !dimensions) {
    return std::unexpected(dimensions.error());
  }
  std::copy(output_pixels.begin(), output_pixels.end(),
            tiff.begin() + static_cast<std::ptrdiff_t>(strip_begin));
  marker.original_data_length = static_cast<std::uint32_t>(marker.data.size());
  preparation.changes.push_back(MetadataChange{
      .marker_code = marker.code,
      .marker_sequence = marker.sequence,
      .field = "Uncompressed EXIF thumbnail pixels"});
  return std::optional<MetadataWarning>{};
}

bool valid_transform(DirectionTransform transform) {
  return direction_transform_is_valid(transform);
}

std::expected<std::vector<MetadataChange>, MetadataError> update_exif_fields(
    std::vector<std::uint8_t>& payload, const JpegMarker& marker,
    const JpegImage& source, const JpegImage& transformed,
    MetadataTransformRequest request) {
  auto document = parse_exif(marker);
  if (!document) {
    MetadataError failure = document.error();
    failure.marker_code = marker.code;
    failure.marker_sequence = marker.sequence;
    return std::unexpected(std::move(failure));
  }

  auto tiff = std::span<std::uint8_t>(payload).subspan(document->tiff_start);
  const bool direction_changed =
      request.direction != DirectionTransform::identity;
  const bool exchange_axes =
      direction_transform_swaps_axes(request.direction);
  std::vector<MetadataChange> changes;
  auto record_change = [&](std::string field) {
    changes.push_back(MetadataChange{.marker_code = marker.code,
                                     .marker_sequence = marker.sequence,
                                     .field = std::move(field)});
  };

  if (direction_changed || request.normalize_orientation) {
    for (const std::uint16_t tag : {kOrientationTag}) {
      const auto entries = entries_for_tag(document->ifd0, tag);
      for (const TiffEntry* entry : entries) {
        const auto current = read_single_unsigned(tiff, *entry,
                                                  document->little_endian);
        if (!current || *current < 1 || *current > 8) {
          MetadataError failure = current
                                      ? make_error(
                                            MetadataErrorCode::invalid_exif,
                                            "EXIF Orientation is outside 1 through 8.",
                                            {}, {}, tag)
                                      : current.error();
          failure.marker_code = marker.code;
          failure.marker_sequence = marker.sequence;
          return std::unexpected(std::move(failure));
        }
      }
      if (auto updated = update_integer_tag(
              tiff, document->ifd0, document->little_endian, tag, 0, 1, false,
              MetadataErrorCode::conflicting_exif);
          !updated) {
        MetadataError failure = updated.error();
        failure.marker_code = marker.code;
        failure.marker_sequence = marker.sequence;
        return std::unexpected(std::move(failure));
      }
      if (!entries.empty()) {
        record_change("EXIF Orientation");
      }
    }

    struct DimensionUpdate {
      std::uint16_t tag;
      std::uint32_t old_value;
      std::uint32_t new_value;
      const char* field;
    };
    for (const DimensionUpdate update :
         {DimensionUpdate{kImageWidthTag, source.info.width,
                          transformed.info.width, "EXIF ImageWidth"},
          DimensionUpdate{kImageLengthTag, source.info.height,
                          transformed.info.height, "EXIF ImageLength"}}) {
      const auto entries = entries_for_tag(document->ifd0,
                                           update.tag);
      if (auto updated = update_integer_tag(
              tiff, document->ifd0, document->little_endian, update.tag,
              update.old_value, update.new_value, true,
              MetadataErrorCode::conflicting_exif);
          !updated) {
        MetadataError failure = updated.error();
        failure.marker_code = marker.code;
        failure.marker_sequence = marker.sequence;
        return std::unexpected(std::move(failure));
      }
      if (!entries.empty() && update.old_value != update.new_value) {
        record_change(update.field);
      }
    }
    if (document->exif_ifd) {
      for (const DimensionUpdate update :
           {DimensionUpdate{kPixelXDimensionTag, source.info.width,
                            transformed.info.width,
                            "EXIF PixelXDimension"},
            DimensionUpdate{kPixelYDimensionTag, source.info.height,
                            transformed.info.height,
                            "EXIF PixelYDimension"}}) {
        const auto entries = entries_for_tag(
            *document->exif_ifd, update.tag);
        if (auto updated = update_integer_tag(
                tiff, *document->exif_ifd, document->little_endian,
                update.tag, update.old_value, update.new_value, true,
                MetadataErrorCode::conflicting_exif);
            !updated) {
          MetadataError failure = updated.error();
          failure.marker_code = marker.code;
          failure.marker_sequence = marker.sequence;
          return std::unexpected(std::move(failure));
        }
        if (!entries.empty() && update.old_value != update.new_value) {
          record_change(update.field);
        }
      }
    }
    if (exchange_axes) {
      if (auto swapped =
              swap_resolution_tags(tiff, document->ifd0,
                                   document->little_endian);
          !swapped) {
        MetadataError failure = swapped.error();
        failure.marker_code = marker.code;
        failure.marker_sequence = marker.sequence;
        return std::unexpected(std::move(failure));
      }
      if (!entries_for_tag(document->ifd0, kXResolutionTag).empty()) {
        record_change("EXIF XResolution/YResolution");
      }
      if (document->exif_ifd) {
        if (auto swapped = swap_resolution_tags(
                tiff, *document->exif_ifd, document->little_endian);
            !swapped) {
          MetadataError failure = swapped.error();
          failure.marker_code = marker.code;
          failure.marker_sequence = marker.sequence;
          return std::unexpected(std::move(failure));
        }
        if (!entries_for_tag(*document->exif_ifd, kXResolutionTag).empty()) {
          record_change("EXIF XResolution/YResolution");
        }
      }
    }
  }

  if (request.chroma_resampled) {
    const auto entries = entries_for_tag(document->ifd0, kYcbcrPositioningTag);
    for (const TiffEntry* entry : entries) {
      const auto current = read_single_unsigned(tiff, *entry,
                                                document->little_endian);
      if (!current || *current < 1 || *current > 2) {
        MetadataError failure = current
                                    ? make_error(
                                          MetadataErrorCode::invalid_exif,
                                          "EXIF YCbCrPositioning must be 1 or 2.",
                                          {}, {}, kYcbcrPositioningTag)
                                    : current.error();
        failure.marker_code = marker.code;
        failure.marker_sequence = marker.sequence;
        return std::unexpected(std::move(failure));
      }
    }
    if (auto updated = update_integer_tag(
            tiff, document->ifd0, document->little_endian,
            kYcbcrPositioningTag, 0, 1, false,
            MetadataErrorCode::conflicting_exif);
        !updated) {
      MetadataError failure = updated.error();
      failure.marker_code = marker.code;
      failure.marker_sequence = marker.sequence;
      return std::unexpected(std::move(failure));
    }
    if (!entries.empty()) {
      record_change("EXIF YCbCrPositioning");
    }
  }
  return changes;
}

std::expected<void, MetadataError> validate_icc_fragments(
    const std::vector<JpegMarker>& markers) {
  std::array<const JpegMarker*, 256> by_sequence{};
  std::optional<std::uint8_t> fragment_count;
  std::size_t total_profile_size = 0;
  bool found = false;
  for (const JpegMarker& marker : markers) {
    if (marker.code != kApp2 ||
        !begins_with(marker.data, kIccSignature)) {
      continue;
    }
    found = true;
    if (marker.original_data_length != marker.data.size() ||
        marker.data.size() < 14) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_icc,
          "An ICC APP2 payload is truncated or its saved length is inconsistent.",
          marker.code, marker.sequence));
    }
    const std::uint8_t sequence = marker.data[12];
    const std::uint8_t count = marker.data[13];
    if (sequence == 0 || count == 0 || sequence > count) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_icc,
          "An ICC fragment has an invalid sequence number or fragment count.",
          marker.code, marker.sequence));
    }
    if (fragment_count && *fragment_count != count) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_icc,
          "ICC APP2 fragments declare conflicting fragment counts.",
          marker.code, marker.sequence));
    }
    fragment_count = count;
    if (by_sequence[sequence] != nullptr) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_icc,
          "ICC APP2 contains a duplicate fragment sequence number.",
          marker.code, marker.sequence));
    }
    by_sequence[sequence] = &marker;
    const std::size_t payload_size = marker.data.size() - 14;
    if (payload_size > std::numeric_limits<std::size_t>::max() -
                           total_profile_size) {
      return std::unexpected(make_error(
          MetadataErrorCode::resource_limit,
          "The combined ICC profile exceeds addressable memory.",
          marker.code, marker.sequence));
    }
    total_profile_size += payload_size;
  }
  if (!found) {
    return {};
  }
  for (std::uint16_t sequence = 1; sequence <= *fragment_count; ++sequence) {
    if (by_sequence[sequence] == nullptr) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_icc,
          "The ICC profile is missing a declared APP2 fragment.", kApp2));
    }
  }
  if (total_profile_size < 128) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_icc,
        "The reassembled ICC profile is shorter than its 128-byte header.",
        kApp2));
  }
  std::array<std::uint8_t, 128> header{};
  std::size_t copied = 0;
  for (std::uint16_t sequence = 1;
       sequence <= *fragment_count && copied < header.size(); ++sequence) {
    const JpegMarker& marker = *by_sequence[sequence];
    const std::size_t chunk_size = std::min(
        marker.data.size() - 14, header.size() - copied);
    std::copy_n(marker.data.begin() + 14, chunk_size,
                header.begin() + static_cast<std::ptrdiff_t>(copied));
    copied += chunk_size;
  }
  const std::uint32_t declared_size =
      (static_cast<std::uint32_t>(header[0]) << 24) |
      (static_cast<std::uint32_t>(header[1]) << 16) |
      (static_cast<std::uint32_t>(header[2]) << 8) |
      static_cast<std::uint32_t>(header[3]);
  constexpr std::array<std::uint8_t, 4> kIccMagic{'a', 'c', 's', 'p'};
  if (declared_size != total_profile_size ||
      !std::equal(kIccMagic.begin(), kIccMagic.end(), header.begin() + 36)) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_icc,
        "The ICC profile size field or acsp signature is invalid.", kApp2));
  }
  return {};
}

bool is_known_app_marker(const JpegMarker& marker) {
  const std::span<const std::uint8_t> data(marker.data);
  if (marker.code == kApp0) {
    return begins_with(data, std::string_view("JFIF\0", 5)) ||
           begins_with(data, std::string_view("JFXX\0", 5));
  }
  if (marker.code == kApp1) {
    return begins_with(data, kExifSignature) || begins_with(data, kXmpSignature) ||
           begins_with(data, kXmpExtensionSignature);
  }
  if (marker.code == kApp2) {
    return begins_with(data, kIccSignature) || begins_with(data, kMpfSignature);
  }
  if (marker.code == kApp13) {
    return begins_with(data, kPhotoshopSignature);
  }
  if (marker.code == kApp14) {
    return begins_with(data, std::string_view("Adobe", 5));
  }
  return marker.code == kCom;
}

std::expected<void, MetadataError> swap_jfif_density(
    std::vector<std::uint8_t>& payload, const JpegMarker& marker) {
  if (!begins_with(payload, std::string_view("JFIF\0", 5))) {
    return {};
  }
  if (payload.size() < 14) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_marker,
        "A JFIF APP0 payload is too short to contain both density fields.",
        marker.code, marker.sequence));
  }
  std::swap(payload[8], payload[10]);
  std::swap(payload[9], payload[11]);
  return {};
}

std::expected<std::optional<MetadataWarning>, MetadataError>
remove_jfif_thumbnail(JpegMarker& marker) {
  if (marker.data.size() < 14) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_marker,
        "A JFIF APP0 payload is too short to contain thumbnail dimensions.",
        marker.code, marker.sequence));
  }

  const std::uint8_t width = marker.data[12];
  const std::uint8_t height = marker.data[13];
  const std::uint64_t expected_length =
      14ULL + 3ULL * static_cast<std::uint64_t>(width) * height;
  if ((width == 0) != (height == 0) ||
      expected_length != marker.data.size()) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_marker,
        "A JFIF APP0 thumbnail has inconsistent dimensions and RGB payload length.",
        marker.code, marker.sequence));
  }
  if (width == 0) {
    return std::optional<MetadataWarning>{};
  }

  marker.data[12] = 0;
  marker.data[13] = 0;
  marker.data.resize(14);
  marker.original_data_length = static_cast<std::uint32_t>(marker.data.size());
  return std::optional<MetadataWarning>(MetadataWarning{
      .code = MetadataWarningCode::stale_thumbnail_removed,
      .marker_code = marker.code,
      .marker_sequence = marker.sequence,
      .message = "A JFIF RGB thumbnail was removed because it could not be transformed safely."});
}

std::expected<std::optional<MetadataWarning>, MetadataError>
sanitize_photoshop_resources(JpegMarker& marker, bool direction_changed) {
  if (!begins_with(marker.data, kPhotoshopSignature)) {
    return std::optional<MetadataWarning>{};
  }
  const std::span<const std::uint8_t> payload(marker.data);
  std::vector<std::uint8_t> retained(kPhotoshopSignature.begin(),
                                     kPhotoshopSignature.end());
  std::size_t offset = kPhotoshopSignature.size();
  bool removed_thumbnail = false;
  while (offset < payload.size()) {
    if (!fits(payload.size(), offset, 7) ||
        !std::equal(payload.begin() + static_cast<std::ptrdiff_t>(offset),
                    payload.begin() + static_cast<std::ptrdiff_t>(offset + 4),
                    "8BIM")) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_marker,
          "A Photoshop APP13 resource block is truncated or has an unsupported signature.",
          marker.code, marker.sequence));
    }
    const std::uint16_t resource_id = static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(payload[offset + 4]) << 8) |
        payload[offset + 5]);
    const std::size_t name_length = payload[offset + 6];
    const std::size_t name_field_size = (1 + name_length + 1) & ~std::size_t{1};
    const std::size_t size_field = offset + 6 + name_field_size;
    if (!fits(payload.size(), offset + 6, name_field_size) ||
        !fits(payload.size(), size_field, 4)) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_marker,
          "A Photoshop APP13 resource name or size field is truncated.",
          marker.code, marker.sequence));
    }
    const auto resource_size = read_u32(payload, size_field, false);
    if (!resource_size) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_marker,
          "A Photoshop APP13 resource size is truncated.", marker.code,
          marker.sequence));
    }
    const std::size_t resource_data = size_field + 4;
    const std::size_t padded_resource_size =
        static_cast<std::size_t>(*resource_size) + (*resource_size & 1u);
    if (!fits(payload.size(), resource_data, padded_resource_size)) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_marker,
          "A Photoshop APP13 resource data block exceeds its marker payload.",
          marker.code, marker.sequence));
    }
    const std::size_t block_end = resource_data + padded_resource_size;
    const bool is_thumbnail = resource_id == 0x0409 || resource_id == 0x040c;
    if (direction_changed && is_thumbnail) {
      removed_thumbnail = true;
    } else {
      retained.insert(retained.end(),
                      payload.begin() + static_cast<std::ptrdiff_t>(offset),
                      payload.begin() + static_cast<std::ptrdiff_t>(block_end));
    }
    offset = block_end;
  }
  if (!removed_thumbnail) {
    return std::optional<MetadataWarning>{};
  }
  if (retained.size() > 65533) {
    return std::unexpected(make_error(
        MetadataErrorCode::invalid_marker,
        "The rewritten Photoshop APP13 resources exceed the JPEG segment limit.",
        marker.code, marker.sequence));
  }
  marker.data = std::move(retained);
  marker.original_data_length = static_cast<std::uint32_t>(marker.data.size());
  return std::optional<MetadataWarning>(MetadataWarning{
      .code = MetadataWarningCode::stale_thumbnail_removed,
      .marker_code = marker.code,
      .marker_sequence = marker.sequence,
      .message = "A Photoshop APP13 thumbnail resource was removed because it could not be transformed safely."});
}

std::expected<MetadataPreparation, MetadataError> prepare_metadata_internal(
    const JpegImage& source, const JpegImage& transformed,
    MetadataTransformRequest request, std::size_t nesting_depth) {
  try {
    if (!valid_transform(request.direction)) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_marker,
          "The metadata transform request contains an invalid direction."));
    }
    if (source.info.width == 0 || source.info.height == 0 ||
        transformed.info.width == 0 || transformed.info.height == 0) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_marker,
          "Metadata preparation requires non-zero source and output dimensions."));
    }
    const bool exchange_axes =
        direction_transform_swaps_axes(request.direction);
    const std::uint32_t expected_width =
        exchange_axes ? source.info.height : source.info.width;
    const std::uint32_t expected_height =
        exchange_axes ? source.info.width : source.info.height;
    if (transformed.info.width != expected_width ||
        transformed.info.height != expected_height) {
      return std::unexpected(make_error(
          MetadataErrorCode::invalid_marker,
          "The output dimensions do not match the requested metadata transform."));
    }
    if (auto icc = validate_icc_fragments(source.markers); !icc) {
      return std::unexpected(icc.error());
    }

    MetadataPreparation result;
    result.image = transformed;
    result.image.markers.clear();
    result.image.markers.reserve(source.markers.size());
    bool saw_exif = false;

    for (const JpegMarker& original : source.markers) {
      if (original.code < 0xe0 ||
          (original.code > 0xef && original.code != kCom)) {
        return std::unexpected(make_error(
            MetadataErrorCode::invalid_marker,
            "The marker list contains a code other than APPn or COM.",
            original.code, original.sequence));
      }
      if (original.original_data_length != original.data.size() ||
          original.data.size() > 65533) {
        return std::unexpected(make_error(
            MetadataErrorCode::invalid_marker,
            "A saved APP/COM payload has an invalid length.", original.code,
            original.sequence));
      }
      const std::span<const std::uint8_t> bytes(original.data);
      if (original.code == kApp2 && begins_with(bytes, kMpfSignature)) {
        return std::unexpected(make_error(
            MetadataErrorCode::unsupported_layout_dependent_segment,
            "MPF contains offsets into the original JPEG layout and is not supported.",
            original.code, original.sequence));
      }

      JpegMarker output_marker = original;
      if (original.code == kApp1 && begins_with(bytes, kExifSignature)) {
        if (saw_exif) {
          return std::unexpected(make_error(
              MetadataErrorCode::conflicting_exif,
              "Multiple EXIF APP1 segments are not supported safely.",
              original.code, original.sequence));
        }
        saw_exif = true;
        auto changes = update_exif_fields(output_marker.data, original, source,
                                          transformed, request);
        if (!changes) {
          return std::unexpected(changes.error());
        }
        result.changes.insert(result.changes.end(), changes->begin(),
                              changes->end());
        if (request.direction != DirectionTransform::identity) {
          auto thumbnail = process_exif_thumbnail(
              output_marker, source, request, nesting_depth, result);
          if (!thumbnail) {
            return std::unexpected(thumbnail.error());
          }
          if (*thumbnail) {
            result.warnings.push_back(std::move(**thumbnail));
            result.changes.push_back(MetadataChange{
                .marker_code = original.code,
                .marker_sequence = original.sequence,
                .field = "EXIF thumbnail removed"});
          }
        }
      } else if (original.code == kApp0 &&
                 begins_with(bytes, std::string_view("JFIF\0", 5))) {
        if (exchange_axes) {
          if (auto swapped = swap_jfif_density(output_marker.data, original);
              !swapped) {
            return std::unexpected(swapped.error());
          }
          result.changes.push_back(MetadataChange{
              .marker_code = original.code,
              .marker_sequence = original.sequence,
              .field = "JFIF XDensity/YDensity"});
        }
        if (request.direction != DirectionTransform::identity) {
          auto thumbnail = remove_jfif_thumbnail(output_marker);
          if (!thumbnail) {
            return std::unexpected(thumbnail.error());
          }
          if (*thumbnail) {
            result.warnings.push_back(std::move(**thumbnail));
            result.changes.push_back(MetadataChange{
                .marker_code = original.code,
                .marker_sequence = original.sequence,
                .field = "JFIF thumbnail removed"});
          }
        }
      }

      if (original.code == kApp13 &&
          begins_with(bytes, kPhotoshopSignature)) {
        auto photoshop = sanitize_photoshop_resources(
            output_marker,
            request.direction != DirectionTransform::identity);
        if (!photoshop) {
          return std::unexpected(photoshop.error());
        }
        if (*photoshop) {
          result.warnings.push_back(std::move(**photoshop));
          result.changes.push_back(MetadataChange{
              .marker_code = original.code,
              .marker_sequence = original.sequence,
              .field = "Photoshop thumbnail resource removed"});
        }
      }

      if (request.direction != DirectionTransform::identity &&
          original.code == kApp0 &&
          begins_with(bytes, std::string_view("JFXX\0", 5))) {
        result.warnings.push_back(MetadataWarning{
            .code = MetadataWarningCode::stale_thumbnail_removed,
            .marker_code = original.code,
            .marker_sequence = original.sequence,
            .message = "A JFXX thumbnail was removed because its layout could not be transformed safely."});
        result.changes.push_back(MetadataChange{
            .marker_code = original.code,
            .marker_sequence = original.sequence,
            .field = "JFXX thumbnail removed"});
        continue;
      }

      if (original.code >= 0xe0 && original.code <= 0xef &&
          !is_known_app_marker(original)) {
        result.warnings.push_back(MetadataWarning{
            .code = MetadataWarningCode::unknown_app_segment,
            .marker_code = original.code,
            .marker_sequence = original.sequence,
            .message = "Unknown APP marker payload was retained byte-for-byte; its internal references may no longer be valid."});
      }
      result.image.markers.push_back(std::move(output_marker));
    }
    if (auto synchronized = synchronize_xmp_packets(
            result.image.markers, source, transformed, request,
            result.changes);
        !synchronized) {
      return std::unexpected(synchronized.error());
    }
    return result;
  } catch (const std::bad_alloc&) {
    return std::unexpected(make_error(
        MetadataErrorCode::resource_limit,
        "Not enough memory to prepare metadata for output."));
  } catch (const std::length_error&) {
    return std::unexpected(make_error(
        MetadataErrorCode::resource_limit,
        "The metadata result exceeds addressable memory."));
  }
}

}  // namespace

std::expected<MetadataPreparation, MetadataError> prepare_metadata_for_write(
    const JpegImage& source, const JpegImage& transformed,
    MetadataTransformRequest request) {
  return prepare_metadata_internal(source, transformed, request, 0);
}

}  // namespace jpegtool
