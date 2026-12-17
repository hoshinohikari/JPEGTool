#include "jpegtool/quality_analysis.hpp"

#include <jpeglib.h>
#include <lcms2.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <numbers>
#include <numeric>
#include <string>
#include <string_view>
#include <stdexcept>
#include <vector>

namespace jpegtool {
namespace {

constexpr std::array<unsigned char, 12> kIccProfileSignature{
    'I', 'C', 'C', '_', 'P', 'R', 'O', 'F', 'I', 'L', 'E', 0};
constexpr std::size_t kMaxIccProfileBytes = 16u * 1024u * 1024u;
constexpr std::uint32_t kDefaultLocalRegionSize = 16;
constexpr std::uint32_t kDefaultWorstRegionCount = 5;

enum class RawDecodeStatus : int {
  ok,
  invalid_jpeg,
  unsupported_format,
  invalid_icc_profile,
  invalid_transform,
  resource_limit,
  allocation_failure,
};

#ifdef _MSC_VER
// jmp_buf can require padding for its platform-defined alignment.
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
struct QualityJpegErrorManager {
  jpeg_error_mgr manager;
  std::jmp_buf jump_buffer;
  char message[JMSG_LENGTH_MAX];
  int warning_count;
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

struct RawDecodedJpeg {
  jpeg_decompress_struct decompressor;
  QualityJpegErrorManager error;
  int create_called;
  RawDecodeStatus status;
  char message[512];
  unsigned char* pixels;
  unsigned char* profile;
  std::size_t profile_size;
  std::uint32_t stored_width;
  std::uint32_t stored_height;
  std::uint32_t width;
  std::uint32_t height;
  std::uint64_t estimated_memory_bytes;
};

struct RegionAccumulator {
  double delta_e_sum{};
  double delta_e_max{};
  std::uint32_t count{};
};

struct CmsProfile {
  cmsHPROFILE handle{};
  ~CmsProfile() {
    if (handle != nullptr) {
      cmsCloseProfile(handle);
    }
  }
  CmsProfile(const CmsProfile&) = delete;
  CmsProfile& operator=(const CmsProfile&) = delete;
  CmsProfile() = default;
};

struct CmsTransform {
  cmsHTRANSFORM handle{};
  ~CmsTransform() {
    if (handle != nullptr) {
      cmsDeleteTransform(handle);
    }
  }
  CmsTransform(const CmsTransform&) = delete;
  CmsTransform& operator=(const CmsTransform&) = delete;
  CmsTransform() = default;
};

[[nodiscard]] bool is_valid_transform(DirectionTransform transform) noexcept {
  switch (transform) {
    case DirectionTransform::identity:
    case DirectionTransform::flip_horizontal:
    case DirectionTransform::rotate_180:
    case DirectionTransform::flip_vertical:
    case DirectionTransform::transpose:
    case DirectionTransform::rotate_90_cw:
    case DirectionTransform::transverse:
    case DirectionTransform::rotate_270_cw:
      return true;
  }
  return false;
}

[[nodiscard]] const char* transform_name(DirectionTransform transform) noexcept {
  switch (transform) {
    case DirectionTransform::identity:
      return "identity";
    case DirectionTransform::flip_horizontal:
      return "flip_horizontal";
    case DirectionTransform::rotate_180:
      return "rotate_180";
    case DirectionTransform::flip_vertical:
      return "flip_vertical";
    case DirectionTransform::transpose:
      return "transpose";
    case DirectionTransform::rotate_90_cw:
      return "rotate_90_cw";
    case DirectionTransform::transverse:
      return "transverse";
    case DirectionTransform::rotate_270_cw:
      return "rotate_270_cw";
  }
  return "invalid";
}

void quality_jpeg_error_exit(j_common_ptr common) {
  auto* error = reinterpret_cast<QualityJpegErrorManager*>(common->err);
  (*common->err->format_message)(common, error->message);
  std::longjmp(error->jump_buffer, 1);
}

void quality_jpeg_emit_message(j_common_ptr common, int message_level) {
  if (message_level < 0) {
    auto* error = reinterpret_cast<QualityJpegErrorManager*>(common->err);
    ++error->warning_count;
    if (error->warning_count == 1) {
      (*common->err->format_message)(common, error->message);
    }
  }
}

void quality_jpeg_output_message(j_common_ptr) {}

void set_raw_failure(RawDecodedJpeg* raw, RawDecodeStatus status,
                     const char* message) noexcept {
  raw->status = status;
  if (message == nullptr || message[0] == '\0') {
    message = "JPEG pixel decoding failed.";
  }
  std::snprintf(raw->message, sizeof(raw->message), "%s", message);
}

[[nodiscard]] bool transformed_dimensions(std::uint32_t source_width,
                                         std::uint32_t source_height,
                                         DirectionTransform transform,
                                         std::uint32_t* output_width,
                                         std::uint32_t* output_height) noexcept {
  if (!is_valid_transform(transform) || output_width == nullptr ||
      output_height == nullptr) {
    return false;
  }
  switch (transform) {
    case DirectionTransform::transpose:
    case DirectionTransform::rotate_90_cw:
    case DirectionTransform::transverse:
    case DirectionTransform::rotate_270_cw:
      *output_width = source_height;
      *output_height = source_width;
      return true;
    default:
      *output_width = source_width;
      *output_height = source_height;
      return true;
  }
}

void map_pixel(std::uint32_t source_x, std::uint32_t source_y,
               std::uint32_t source_width, std::uint32_t source_height,
               DirectionTransform transform, std::uint32_t* output_x,
               std::uint32_t* output_y) noexcept {
  switch (transform) {
    case DirectionTransform::identity:
      *output_x = source_x;
      *output_y = source_y;
      return;
    case DirectionTransform::flip_horizontal:
      *output_x = source_width - 1 - source_x;
      *output_y = source_y;
      return;
    case DirectionTransform::rotate_180:
      *output_x = source_width - 1 - source_x;
      *output_y = source_height - 1 - source_y;
      return;
    case DirectionTransform::flip_vertical:
      *output_x = source_x;
      *output_y = source_height - 1 - source_y;
      return;
    case DirectionTransform::transpose:
      *output_x = source_y;
      *output_y = source_x;
      return;
    case DirectionTransform::rotate_90_cw:
      *output_x = source_height - 1 - source_y;
      *output_y = source_x;
      return;
    case DirectionTransform::transverse:
      *output_x = source_height - 1 - source_y;
      *output_y = source_width - 1 - source_x;
      return;
    case DirectionTransform::rotate_270_cw:
      *output_x = source_y;
      *output_y = source_width - 1 - source_x;
      return;
  }
  *output_x = source_x;
  *output_y = source_y;
}

[[nodiscard]] bool checked_add(std::uint64_t& value,
                               std::uint64_t amount) noexcept {
  if (amount > std::numeric_limits<std::uint64_t>::max() - value) {
    return false;
  }
  value += amount;
  return true;
}

[[nodiscard]] bool checked_multiply(std::uint64_t left, std::uint64_t right,
                                    std::uint64_t* result) noexcept {
  if (result == nullptr ||
      (left != 0 && right > std::numeric_limits<std::uint64_t>::max() / left)) {
    return false;
  }
  *result = left * right;
  return true;
}

[[nodiscard]] bool estimate_analysis_memory(
    std::uint32_t width, std::uint32_t height,
    std::uint32_t local_region_size, std::uint64_t* estimate) noexcept {
  if (estimate == nullptr) {
    return false;
  }
  *estimate = 0;
  if (width == 0 || height == 0 || local_region_size == 0) {
    return false;
  }
  std::uint64_t pixels = 0;
  if (!checked_multiply(width, height, &pixels)) {
    return false;
  }
  std::uint64_t frame_bytes = 0;
  if (!checked_multiply(pixels, 6, &frame_bytes)) {
    return false;
  }
  const std::uint64_t tile_columns =
      width / local_region_size + static_cast<std::uint64_t>(
                                     width % local_region_size != 0);
  const std::uint64_t tile_rows =
      height / local_region_size + static_cast<std::uint64_t>(
                                      height % local_region_size != 0);
  std::uint64_t tile_count = 0;
  std::uint64_t tile_bytes = 0;
  std::uint64_t row_bytes = 0;
  std::uint64_t total = frame_bytes;
  if (!checked_multiply(tile_columns, tile_rows, &tile_count) ||
      !checked_multiply(tile_count, sizeof(RegionAccumulator), &tile_bytes) ||
      !checked_multiply(width, 64, &row_bytes) ||
      !checked_add(total, tile_bytes) || !checked_add(total, row_bytes) ||
      !checked_add(total, 2ull * kMaxIccProfileBytes)) {
    return false;
  }
  *estimate = total;
  return true;
}

[[nodiscard]] bool extract_icc_profile(RawDecodedJpeg* raw) noexcept {
  std::array<jpeg_marker_struct*, 256> fragments{};
  std::size_t total_size = 0;
  int fragment_count = 0;
  bool found = false;
  for (jpeg_saved_marker_ptr marker = raw->decompressor.marker_list;
       marker != nullptr; marker = marker->next) {
    if (marker->marker != JPEG_APP0 + 2 || marker->data_length < 14 ||
        std::memcmp(marker->data, kIccProfileSignature.data(),
                    kIccProfileSignature.size()) != 0) {
      continue;
    }
    found = true;
    const unsigned char sequence = marker->data[12];
    const unsigned char count = marker->data[13];
    if (sequence == 0 || count == 0 || sequence > count ||
        (fragment_count != 0 && fragment_count != count) ||
        fragments[sequence] != nullptr) {
      set_raw_failure(raw, RawDecodeStatus::invalid_icc_profile,
                      "The JPEG contains malformed ICC profile fragments.");
      return false;
    }
    fragment_count = count;
    fragments[sequence] = marker;
    const std::size_t fragment_size = marker->data_length - 14;
    if (fragment_size > kMaxIccProfileBytes - total_size) {
      set_raw_failure(raw, RawDecodeStatus::invalid_icc_profile,
                      "The embedded ICC profile exceeds the 16 MiB analysis limit.");
      return false;
    }
    total_size += fragment_size;
  }
  if (!found) {
    return true;
  }
  if (fragment_count == 0 || total_size == 0) {
    set_raw_failure(raw, RawDecodeStatus::invalid_icc_profile,
                    "The JPEG contains an empty ICC profile.");
    return false;
  }
  for (int sequence = 1; sequence <= fragment_count; ++sequence) {
    if (fragments[static_cast<std::size_t>(sequence)] == nullptr) {
      set_raw_failure(raw, RawDecodeStatus::invalid_icc_profile,
                      "The JPEG contains an incomplete ICC profile.");
      return false;
    }
  }
  raw->profile = static_cast<unsigned char*>(std::malloc(total_size));
  if (raw->profile == nullptr) {
    set_raw_failure(raw, RawDecodeStatus::allocation_failure,
                    "Not enough memory to retain the embedded ICC profile.");
    return false;
  }
  std::size_t offset = 0;
  for (int sequence = 1; sequence <= fragment_count; ++sequence) {
    const jpeg_saved_marker_ptr marker =
        fragments[static_cast<std::size_t>(sequence)];
    const std::size_t fragment_size = marker->data_length - 14;
    std::memcpy(raw->profile + offset, marker->data + 14, fragment_size);
    offset += fragment_size;
  }
  raw->profile_size = total_size;
  return true;
}

[[nodiscard]] RawDecodedJpeg* decode_ycbcr_jpeg(
    const std::uint8_t* input, std::size_t input_size,
    DirectionTransform transform, std::uint32_t expected_width,
    std::uint32_t expected_height, int has_memory_limit,
    std::uint64_t memory_limit_bytes,
    std::uint32_t local_region_size) noexcept {
  auto* raw = static_cast<RawDecodedJpeg*>(
      std::calloc(1, sizeof(RawDecodedJpeg)));
  if (raw == nullptr) {
    return nullptr;
  }
  raw->status = RawDecodeStatus::invalid_jpeg;
  if (!is_valid_transform(transform)) {
    set_raw_failure(raw, RawDecodeStatus::invalid_transform,
                    "The requested image transform is unsupported.");
    return raw;
  }
  if (input == nullptr || input_size == 0 ||
      input_size > std::numeric_limits<unsigned long>::max()) {
    set_raw_failure(raw, RawDecodeStatus::invalid_jpeg,
                    "The JPEG byte stream is empty or too large to decode.");
    return raw;
  }

  raw->decompressor.err = jpeg_std_error(&raw->error.manager);
  raw->error.manager.error_exit = quality_jpeg_error_exit;
  raw->error.manager.emit_message = quality_jpeg_emit_message;
  raw->error.manager.output_message = quality_jpeg_output_message;
  raw->decompressor.client_data = raw;
#ifdef _MSC_VER
  // The decoder frame contains only trivial scalars and a heap-owned C context;
  // explicit cleanup below handles every libjpeg longjmp path.
#pragma warning(push)
#pragma warning(disable : 4611)
#endif
  if (setjmp(raw->error.jump_buffer) != 0) {
    set_raw_failure(raw, RawDecodeStatus::invalid_jpeg,
                    raw->error.message[0] == '\0'
                        ? "libjpeg-turbo rejected the JPEG image."
                        : raw->error.message);
    if (raw->create_called != 0 && raw->decompressor.mem != nullptr) {
      jpeg_destroy_decompress(&raw->decompressor);
      raw->create_called = 0;
    }
    return raw;
  }
#ifdef _MSC_VER
#pragma warning(pop)
#endif

  raw->create_called = 1;
  jpeg_create_decompress(&raw->decompressor);
  for (int marker = 0; marker < 16; ++marker) {
    jpeg_save_markers(&raw->decompressor, JPEG_APP0 + marker, 0xFFFF);
  }
  jpeg_mem_src(&raw->decompressor, input,
               static_cast<unsigned long>(input_size));
  if (jpeg_read_header(&raw->decompressor, TRUE) != JPEG_HEADER_OK) {
    set_raw_failure(raw, RawDecodeStatus::invalid_jpeg,
                    "The JPEG stream does not contain an image.");
    jpeg_destroy_decompress(&raw->decompressor);
    raw->create_called = 0;
    return raw;
  }
  if (raw->decompressor.data_precision != 8 ||
      raw->decompressor.num_components != 3 ||
      raw->decompressor.jpeg_color_space != JCS_YCbCr) {
    set_raw_failure(raw, RawDecodeStatus::unsupported_format,
                    "Quality analysis supports only 8-bit three-component YCbCr JPEGs.");
    jpeg_destroy_decompress(&raw->decompressor);
    raw->create_called = 0;
    return raw;
  }
  if (raw->decompressor.arith_code != FALSE) {
    set_raw_failure(raw, RawDecodeStatus::unsupported_format,
                    "Quality analysis does not support arithmetic-coded JPEGs.");
    jpeg_destroy_decompress(&raw->decompressor);
    raw->create_called = 0;
    return raw;
  }
  if (raw->decompressor.image_width == 0 ||
      raw->decompressor.image_height == 0 ||
      raw->decompressor.image_width > std::numeric_limits<std::uint32_t>::max() ||
      raw->decompressor.image_height > std::numeric_limits<std::uint32_t>::max()) {
    set_raw_failure(raw, RawDecodeStatus::unsupported_format,
                    "The JPEG dimensions exceed the analysis limits.");
    jpeg_destroy_decompress(&raw->decompressor);
    raw->create_called = 0;
    return raw;
  }

  const std::uint32_t source_width =
      static_cast<std::uint32_t>(raw->decompressor.image_width);
  const std::uint32_t source_height =
      static_cast<std::uint32_t>(raw->decompressor.image_height);
  if (!transformed_dimensions(source_width, source_height, transform,
                              &raw->width, &raw->height)) {
    set_raw_failure(raw, RawDecodeStatus::invalid_transform,
                    "The requested image transform is unsupported.");
    jpeg_destroy_decompress(&raw->decompressor);
    raw->create_called = 0;
    return raw;
  }
  if ((expected_width != 0 && expected_width != raw->width) ||
      (expected_height != 0 && expected_height != raw->height)) {
    set_raw_failure(raw, RawDecodeStatus::invalid_jpeg,
                    "The output JPEG dimensions do not match the transformed input.");
    jpeg_destroy_decompress(&raw->decompressor);
    raw->create_called = 0;
    return raw;
  }
  std::uint64_t estimated_memory = 0;
  if (!estimate_analysis_memory(raw->width, raw->height, local_region_size,
                                &estimated_memory)) {
    set_raw_failure(raw, RawDecodeStatus::resource_limit,
                    "The quality analysis memory estimate overflows.");
    jpeg_destroy_decompress(&raw->decompressor);
    raw->create_called = 0;
    return raw;
  }
  raw->estimated_memory_bytes = estimated_memory;
  if (has_memory_limit != 0 && estimated_memory > memory_limit_bytes) {
    set_raw_failure(raw, RawDecodeStatus::resource_limit,
                    "The estimated quality analysis workspace exceeds the configured memory limit.");
    jpeg_destroy_decompress(&raw->decompressor);
    raw->create_called = 0;
    return raw;
  }
  if (!extract_icc_profile(raw)) {
    jpeg_destroy_decompress(&raw->decompressor);
    raw->create_called = 0;
    return raw;
  }

  raw->decompressor.scale_num = 1;
  raw->decompressor.scale_denom = 1;
  raw->decompressor.out_color_space = JCS_YCbCr;
  raw->decompressor.do_fancy_upsampling = TRUE;
  raw->decompressor.do_block_smoothing = TRUE;
  raw->decompressor.dct_method = JDCT_ISLOW;
  jpeg_calc_output_dimensions(&raw->decompressor);
  if (raw->decompressor.output_width != source_width ||
      raw->decompressor.output_height != source_height ||
      raw->decompressor.out_color_components != 3) {
    set_raw_failure(raw, RawDecodeStatus::unsupported_format,
                    "libjpeg-turbo did not produce full-resolution three-channel YCbCr.");
    jpeg_destroy_decompress(&raw->decompressor);
    raw->create_called = 0;
    return raw;
  }
  if (jpeg_start_decompress(&raw->decompressor) == FALSE) {
    set_raw_failure(raw, RawDecodeStatus::invalid_jpeg,
                    "libjpeg-turbo could not start JPEG decompression.");
    jpeg_destroy_decompress(&raw->decompressor);
    raw->create_called = 0;
    return raw;
  }

  std::uint64_t pixel_count = 0;
  std::uint64_t byte_count = 0;
  if (!checked_multiply(source_width, source_height, &pixel_count) ||
      !checked_multiply(pixel_count, 3, &byte_count) ||
      byte_count > std::numeric_limits<std::size_t>::max()) {
    set_raw_failure(raw, RawDecodeStatus::resource_limit,
                    "The decoded JPEG pixels exceed addressable memory.");
    jpeg_destroy_decompress(&raw->decompressor);
    raw->create_called = 0;
    return raw;
  }
  raw->pixels = static_cast<unsigned char*>(
      std::malloc(static_cast<std::size_t>(byte_count)));
  auto* scanline = static_cast<unsigned char*>(
      std::malloc(static_cast<std::size_t>(source_width) * 3));
  if (raw->pixels == nullptr || scanline == nullptr) {
    std::free(scanline);
    set_raw_failure(raw, RawDecodeStatus::allocation_failure,
                    "Not enough memory to retain decoded JPEG pixels.");
    jpeg_destroy_decompress(&raw->decompressor);
    raw->create_called = 0;
    return raw;
  }
  raw->stored_width = source_width;
  raw->stored_height = source_height;
  while (raw->decompressor.output_scanline < raw->decompressor.output_height) {
    JSAMPROW row_pointer = scanline;
    if (jpeg_read_scanlines(&raw->decompressor, &row_pointer, 1) != 1) {
      std::free(scanline);
      set_raw_failure(raw, RawDecodeStatus::invalid_jpeg,
                      "libjpeg-turbo stopped before decoding all scanlines.");
      jpeg_destroy_decompress(&raw->decompressor);
      raw->create_called = 0;
      return raw;
    }
    const std::uint32_t source_y =
        static_cast<std::uint32_t>(raw->decompressor.output_scanline - 1);
    for (std::uint32_t source_x = 0; source_x < source_width; ++source_x) {
      std::uint32_t output_x = 0;
      std::uint32_t output_y = 0;
      map_pixel(source_x, source_y, source_width, source_height, transform,
                &output_x, &output_y);
      const std::size_t source_offset = static_cast<std::size_t>(source_x) * 3;
      const std::size_t output_offset =
          (static_cast<std::size_t>(output_y) * raw->width + output_x) * 3;
      std::memcpy(raw->pixels + output_offset, scanline + source_offset, 3);
    }
  }
  std::free(scanline);
  if (jpeg_finish_decompress(&raw->decompressor) == FALSE) {
    set_raw_failure(raw, RawDecodeStatus::invalid_jpeg,
                    "The JPEG stream ended before decompression completed.");
    jpeg_destroy_decompress(&raw->decompressor);
    raw->create_called = 0;
    return raw;
  }
  jpeg_destroy_decompress(&raw->decompressor);
  raw->create_called = 0;
  if (raw->error.warning_count > 0) {
    set_raw_failure(raw, RawDecodeStatus::invalid_jpeg,
                    raw->error.message[0] == '\0'
                        ? "libjpeg-turbo reported a JPEG decoding warning."
                        : raw->error.message);
    return raw;
  }
  raw->status = RawDecodeStatus::ok;
  raw->message[0] = '\0';
  return raw;
}

void destroy_raw_decoded_jpeg(RawDecodedJpeg* raw) noexcept {
  if (raw == nullptr) {
    return;
  }
  if (raw->create_called != 0 && raw->decompressor.mem != nullptr) {
    jpeg_destroy_decompress(&raw->decompressor);
  }
  std::free(raw->pixels);
  std::free(raw->profile);
  std::free(raw);
}

[[nodiscard]] QualityAnalysisError translate_raw_error(
    const RawDecodedJpeg& raw, std::optional<std::uint64_t> memory_limit) {
  QualityAnalysisErrorCode code = QualityAnalysisErrorCode::invalid_jpeg;
  switch (raw.status) {
    case RawDecodeStatus::ok:
      code = QualityAnalysisErrorCode::invalid_jpeg;
      break;
    case RawDecodeStatus::invalid_jpeg:
      code = QualityAnalysisErrorCode::invalid_jpeg;
      break;
    case RawDecodeStatus::unsupported_format:
      code = QualityAnalysisErrorCode::unsupported_format;
      break;
    case RawDecodeStatus::invalid_icc_profile:
      code = QualityAnalysisErrorCode::invalid_icc_profile;
      break;
    case RawDecodeStatus::invalid_transform:
      code = QualityAnalysisErrorCode::invalid_transform;
      break;
    case RawDecodeStatus::resource_limit:
      code = QualityAnalysisErrorCode::resource_limit;
      break;
    case RawDecodeStatus::allocation_failure:
      code = QualityAnalysisErrorCode::allocation_failure;
      break;
  }
  return QualityAnalysisError{.code = code,
                              .message = raw.message,
                              .estimated_memory_bytes =
                                  raw.estimated_memory_bytes,
                              .memory_limit_bytes = memory_limit};
}

[[nodiscard]] bool get_local_profile(const RawDecodedJpeg& raw,
                                      CmsProfile& profile,
                                      CmsProfile& srgb_profile) noexcept {
  if (raw.profile_size != 0) {
    if (raw.profile_size > std::numeric_limits<cmsUInt32Number>::max()) {
      return false;
    }
    profile.handle = cmsOpenProfileFromMem(
        raw.profile, static_cast<cmsUInt32Number>(raw.profile_size));
    if (profile.handle == nullptr ||
        cmsGetColorSpace(profile.handle) != cmsSigRgbData) {
      return false;
    }
  } else {
    profile.handle = cmsCreate_sRGBProfile();
    if (profile.handle == nullptr) {
      return false;
    }
  }
  srgb_profile.handle = cmsCreate_sRGBProfile();
  return srgb_profile.handle != nullptr;
}

[[nodiscard]] bool create_rgb_transform(cmsHPROFILE source,
                                        cmsHPROFILE destination,
                                        cmsHTRANSFORM* transform) noexcept {
  if (source == nullptr || destination == nullptr || transform == nullptr) {
    return false;
  }
  *transform = cmsCreateTransform(
      source, TYPE_RGB_8, destination, TYPE_RGB_8, INTENT_RELATIVE_COLORIMETRIC,
      cmsFLAGS_NOCACHE | cmsFLAGS_NOOPTIMIZE);
  return *transform != nullptr;
}

[[nodiscard]] bool create_lab_transform(cmsHPROFILE source,
                                        cmsHPROFILE lab_profile,
                                        cmsHTRANSFORM* transform) noexcept {
  if (source == nullptr || lab_profile == nullptr || transform == nullptr) {
    return false;
  }
  *transform = cmsCreateTransform(
      source, TYPE_RGB_8, lab_profile, TYPE_Lab_DBL,
      INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOCACHE | cmsFLAGS_NOOPTIMIZE);
  return *transform != nullptr;
}

[[nodiscard]] std::uint8_t clamp_round_channel(double value) noexcept {
  if (value <= 0.0) {
    return 0;
  }
  if (value >= 255.0) {
    return 255;
  }
  return static_cast<std::uint8_t>(std::floor(value + 0.5));
}

void ycbcr_to_rgb(const unsigned char* ycbcr, unsigned char* rgb) noexcept {
  const double y = ycbcr[0];
  const double cb = static_cast<double>(ycbcr[1]) - 128.0;
  const double cr = static_cast<double>(ycbcr[2]) - 128.0;
  rgb[0] = clamp_round_channel(y + 1.402 * cr);
  rgb[1] = clamp_round_channel(y - 0.344136 * cb - 0.714136 * cr);
  rgb[2] = clamp_round_channel(y + 1.772 * cb);
}

[[nodiscard]] double hue_degrees(double a, double b) noexcept {
  if (a == 0.0 && b == 0.0) {
    return 0.0;
  }
  double hue = std::atan2(b, a) * (180.0 / std::numbers::pi);
  if (hue < 0.0) {
    hue += 360.0;
  }
  return hue;
}

[[nodiscard]] double delta_e_2000(const cmsCIELab& first,
                                  const cmsCIELab& second) noexcept {
  const double l1 = first.L;
  const double a1 = first.a;
  const double b1 = first.b;
  const double l2 = second.L;
  const double a2 = second.a;
  const double b2 = second.b;
  const double c1 = std::hypot(a1, b1);
  const double c2 = std::hypot(a2, b2);
  const double mean_c = (c1 + c2) * 0.5;
  const double mean_c_pow7 = std::pow(mean_c, 7.0);
  const double twenty_five_pow7 = 6103515625.0;
  const double g = 0.5 *
                   (1.0 - std::sqrt(mean_c_pow7 /
                                    (mean_c_pow7 + twenty_five_pow7)));
  const double a1_prime = (1.0 + g) * a1;
  const double a2_prime = (1.0 + g) * a2;
  const double c1_prime = std::hypot(a1_prime, b1);
  const double c2_prime = std::hypot(a2_prime, b2);
  const double h1_prime = hue_degrees(a1_prime, b1);
  const double h2_prime = hue_degrees(a2_prime, b2);

  const double delta_l_prime = l2 - l1;
  const double delta_c_prime = c2_prime - c1_prime;
  double delta_h_degrees = 0.0;
  if (c1_prime * c2_prime != 0.0) {
    delta_h_degrees = h2_prime - h1_prime;
    if (delta_h_degrees > 180.0) {
      delta_h_degrees -= 360.0;
    } else if (delta_h_degrees < -180.0) {
      delta_h_degrees += 360.0;
    }
  }
  const double delta_h_prime =
      2.0 * std::sqrt(c1_prime * c2_prime) *
      std::sin((delta_h_degrees * 0.5) * (std::numbers::pi / 180.0));

  const double mean_l_prime = (l1 + l2) * 0.5;
  const double mean_c_prime = (c1_prime + c2_prime) * 0.5;
  double mean_h_prime = h1_prime + h2_prime;
  if (c1_prime * c2_prime == 0.0) {
    mean_h_prime = h1_prime + h2_prime;
  } else if (std::abs(h1_prime - h2_prime) <= 180.0) {
    mean_h_prime = (h1_prime + h2_prime) * 0.5;
  } else if (h1_prime + h2_prime < 360.0) {
    mean_h_prime = (h1_prime + h2_prime + 360.0) * 0.5;
  } else {
    mean_h_prime = (h1_prime + h2_prime - 360.0) * 0.5;
  }

  const double mean_h_radians = mean_h_prime * (std::numbers::pi / 180.0);
  const double t = 1.0 - 0.17 * std::cos(mean_h_radians - 30.0 *
                                         (std::numbers::pi / 180.0)) +
                   0.24 * std::cos(2.0 * mean_h_radians) +
                   0.32 * std::cos(3.0 * mean_h_radians +
                                   6.0 * (std::numbers::pi / 180.0)) -
                   0.20 * std::cos(4.0 * mean_h_radians -
                                   63.0 * (std::numbers::pi / 180.0));
  const double lightness_offset = mean_l_prime - 50.0;
  const double s_l = 1.0 +
                     0.015 * lightness_offset * lightness_offset /
                         std::sqrt(20.0 + lightness_offset * lightness_offset);
  const double s_c = 1.0 + 0.045 * mean_c_prime;
  const double s_h = 1.0 + 0.015 * mean_c_prime * t;
  const double hue_delta = 30.0 * std::exp(-std::pow(
      (mean_h_prime - 275.0) / 25.0, 2.0));
  const double mean_c_prime_pow7 = std::pow(mean_c_prime, 7.0);
  const double r_c = 2.0 * std::sqrt(
      mean_c_prime_pow7 / (mean_c_prime_pow7 + twenty_five_pow7));
  const double r_t = -r_c *
                     std::sin(2.0 * hue_delta *
                              (std::numbers::pi / 180.0));

  const double scaled_l = delta_l_prime / s_l;
  const double scaled_c = delta_c_prime / s_c;
  const double scaled_h = delta_h_prime / s_h;
  const double squared = scaled_l * scaled_l + scaled_c * scaled_c +
                         scaled_h * scaled_h + r_t * scaled_c * scaled_h;
  return std::sqrt(std::max(0.0, squared));
}

void add_square_error(QualityPsnrMetric& metric, double& sum,
                      std::uint8_t first, std::uint8_t second) noexcept {
  const double difference = static_cast<double>(first) - second;
  sum += difference * difference;
  ++metric.sample_count;
}

void finish_psnr(QualityPsnrMetric& metric, double squared_error_sum) {
  if (metric.sample_count == 0 || squared_error_sum == 0.0) {
    metric.decibels.reset();
    return;
  }
  const double mean_squared_error =
      squared_error_sum / static_cast<double>(metric.sample_count);
  metric.decibels = 10.0 * std::log10(255.0 * 255.0 / mean_squared_error);
}

[[nodiscard]] QualityAnalysisError make_error(
    QualityAnalysisErrorCode code, std::string message,
    std::uint64_t estimated_memory = 0,
    std::optional<std::uint64_t> memory_limit = std::nullopt) {
  return QualityAnalysisError{.code = code,
                              .message = std::move(message),
                              .estimated_memory_bytes = estimated_memory,
                              .memory_limit_bytes = memory_limit};
}

}  // namespace

std::expected<QualityAnalysisReport, QualityAnalysisError> analyze_jpeg_quality(
    std::span<const std::uint8_t> input_jpeg,
    std::span<const std::uint8_t> output_jpeg,
    QualityAnalysisOptions options) {
  if (options.local_region_size == 0 || options.local_region_size > 4096 ||
      options.worst_region_count > 1000) {
    return std::unexpected(make_error(
        QualityAnalysisErrorCode::numeric_failure,
        "Quality analysis region settings are outside the supported range."));
  }
  if (!is_valid_transform(options.input_transform)) {
    return std::unexpected(make_error(
        QualityAnalysisErrorCode::invalid_transform,
        "Quality analysis received an unsupported source transform."));
  }

  RawDecodedJpeg* raw_input = decode_ycbcr_jpeg(
      input_jpeg.data(), input_jpeg.size(), options.input_transform, 0, 0,
      options.memory_limit_bytes.has_value() ? 1 : 0,
      options.memory_limit_bytes.value_or(0), options.local_region_size);
  if (raw_input == nullptr) {
    return std::unexpected(make_error(
        QualityAnalysisErrorCode::allocation_failure,
        "Unable to allocate the source JPEG decoder."));
  }
  const auto input_cleanup = std::unique_ptr<RawDecodedJpeg,
                                             decltype(&destroy_raw_decoded_jpeg)>(
      raw_input, destroy_raw_decoded_jpeg);
  if (raw_input->status != RawDecodeStatus::ok) {
    return std::unexpected(
        translate_raw_error(*raw_input, options.memory_limit_bytes));
  }

  RawDecodedJpeg* raw_output = decode_ycbcr_jpeg(
      output_jpeg.data(), output_jpeg.size(), DirectionTransform::identity,
      raw_input->width, raw_input->height,
      options.memory_limit_bytes.has_value() ? 1 : 0,
      options.memory_limit_bytes.value_or(0), options.local_region_size);
  if (raw_output == nullptr) {
    return std::unexpected(make_error(
        QualityAnalysisErrorCode::allocation_failure,
        "Unable to allocate the output JPEG decoder."));
  }
  const auto output_cleanup =
      std::unique_ptr<RawDecodedJpeg, decltype(&destroy_raw_decoded_jpeg)>(
          raw_output, destroy_raw_decoded_jpeg);
  if (raw_output->status != RawDecodeStatus::ok) {
    QualityAnalysisError error =
        translate_raw_error(*raw_output, options.memory_limit_bytes);
    if (error.message.find("dimensions") != std::string::npos) {
      error.code = QualityAnalysisErrorCode::dimension_mismatch;
    }
    return std::unexpected(std::move(error));
  }

  if (raw_input->width != raw_output->width ||
      raw_input->height != raw_output->height) {
    return std::unexpected(make_error(
        QualityAnalysisErrorCode::dimension_mismatch,
        "The decoded JPEG dimensions do not match."));
  }

  std::uint64_t estimated_memory = 0;
  if (!estimate_analysis_memory(raw_input->width, raw_input->height,
                                options.local_region_size,
                                &estimated_memory)) {
    return std::unexpected(make_error(
        QualityAnalysisErrorCode::resource_limit,
        "The quality analysis memory estimate overflows."));
  }
  raw_input->estimated_memory_bytes = estimated_memory;
  raw_output->estimated_memory_bytes = estimated_memory;
  if (options.memory_limit_bytes.has_value() &&
      estimated_memory > *options.memory_limit_bytes) {
    return std::unexpected(make_error(
        QualityAnalysisErrorCode::resource_limit,
        "The estimated quality analysis workspace exceeds the configured memory limit.",
        estimated_memory, options.memory_limit_bytes));
  }

  CmsProfile input_profile;
  CmsProfile input_srgb_profile;
  CmsProfile output_profile;
  CmsProfile output_srgb_profile;
  if (!get_local_profile(*raw_input, input_profile, input_srgb_profile) ||
      !get_local_profile(*raw_output, output_profile, output_srgb_profile)) {
    return std::unexpected(make_error(
        QualityAnalysisErrorCode::invalid_icc_profile,
        "LittleCMS could not open an embedded RGB ICC profile."));
  }
  CmsProfile lab_profile;
  lab_profile.handle = cmsCreateLab4Profile(nullptr);
  if (lab_profile.handle == nullptr) {
    return std::unexpected(make_error(
        QualityAnalysisErrorCode::invalid_icc_profile,
        "LittleCMS could not create the CIE Lab D50 profile."));
  }
  CmsTransform input_to_srgb;
  CmsTransform output_to_srgb;
  CmsTransform input_to_lab;
  CmsTransform output_to_lab;
  if (!create_rgb_transform(input_profile.handle, input_srgb_profile.handle,
                            &input_to_srgb.handle) ||
      !create_rgb_transform(output_profile.handle, output_srgb_profile.handle,
                            &output_to_srgb.handle) ||
      !create_lab_transform(input_profile.handle, lab_profile.handle,
                            &input_to_lab.handle) ||
      !create_lab_transform(output_profile.handle, lab_profile.handle,
                            &output_to_lab.handle)) {
    return std::unexpected(make_error(
        QualityAnalysisErrorCode::invalid_icc_profile,
        "LittleCMS could not create the requested ICC color transforms."));
  }

  const std::uint32_t width = raw_input->width;
  const std::uint32_t height = raw_input->height;
  const std::uint32_t region_size = options.local_region_size;
  const std::uint32_t region_columns =
      width / region_size + static_cast<std::uint32_t>(width % region_size != 0);
  const std::uint32_t region_rows =
      height / region_size + static_cast<std::uint32_t>(height % region_size != 0);
  std::uint64_t region_count64 = 0;
  if (!checked_multiply(region_columns, region_rows, &region_count64) ||
      region_count64 > std::numeric_limits<std::size_t>::max()) {
    return std::unexpected(make_error(
        QualityAnalysisErrorCode::resource_limit,
        "The quality analysis region count exceeds addressable memory.",
        estimated_memory, options.memory_limit_bytes));
  }

  try {
    const std::size_t width_size = static_cast<std::size_t>(width);
    std::vector<unsigned char> input_rgb(width_size * 3);
    std::vector<unsigned char> output_rgb(width_size * 3);
    std::vector<unsigned char> input_srgb(width_size * 3);
    std::vector<unsigned char> output_srgb(width_size * 3);
    std::vector<cmsCIELab> input_lab(width_size);
    std::vector<cmsCIELab> output_lab(width_size);
    std::vector<RegionAccumulator> regions(
        static_cast<std::size_t>(region_count64));

    QualityAnalysisReport report;
    report.width = width;
    report.height = height;
    report.pixels = static_cast<std::uint64_t>(width) * height;
    report.local_region_size = region_size;
    report.estimated_memory_bytes = estimated_memory;
    report.input_icc_embedded = raw_input->profile_size != 0;
    report.output_icc_embedded = raw_output->profile_size != 0;
    report.decoder = std::string{"libjpeg-turbo; JPEG_LIB_VERSION="} +
                     std::to_string(JPEG_LIB_VERSION) +
                     "; DCT=JDCT_ISLOW";
    report.upsampling =
        "libjpeg-turbo full-resolution JCS_YCbCr output with fancy upsampling; 8-bit samples";
    report.color_management =
        std::string{"LittleCMS version "} + std::to_string(LCMS_VERSION) +
        "; relative colorimetric to sRGB; missing ICC profiles are assumed sRGB";
    report.color_difference = "CIE Lab D50, CIEDE2000 (Delta E 00)";
    report.orientation = std::string{"source transformed by "} +
                         transform_name(options.input_transform) +
                         "; output stored orientation";

    std::array<double, 6> squared_error_sums{};
    double delta_e_sum = 0.0;
    double delta_e_max = 0.0;
    std::array<double, 4> maximum_overshoot{};
    for (std::uint32_t y = 0; y < height; ++y) {
      const std::size_t row_offset = static_cast<std::size_t>(y) * width * 3;
      for (std::uint32_t x = 0; x < width; ++x) {
        const std::size_t pixel_offset = static_cast<std::size_t>(x) * 3;
        ycbcr_to_rgb(raw_input->pixels + row_offset + pixel_offset,
                     input_rgb.data() + pixel_offset);
        ycbcr_to_rgb(raw_output->pixels + row_offset + pixel_offset,
                     output_rgb.data() + pixel_offset);
      }
      cmsDoTransform(input_to_srgb.handle, input_rgb.data(), input_srgb.data(),
                     width);
      cmsDoTransform(output_to_srgb.handle, output_rgb.data(),
                     output_srgb.data(), width);
      cmsDoTransform(input_to_lab.handle, input_rgb.data(), input_lab.data(),
                     width);
      cmsDoTransform(output_to_lab.handle, output_rgb.data(), output_lab.data(),
                     width);

      for (std::uint32_t x = 0; x < width; ++x) {
        const std::size_t pixel_offset = static_cast<std::size_t>(x) * 3;
        const unsigned char* input_ycbcr =
            raw_input->pixels + row_offset + pixel_offset;
        const unsigned char* output_ycbcr =
            raw_output->pixels + row_offset + pixel_offset;
        add_square_error(report.channels.red, squared_error_sums[0],
                         input_srgb[pixel_offset], output_srgb[pixel_offset]);
        add_square_error(report.channels.green, squared_error_sums[1],
                         input_srgb[pixel_offset + 1],
                         output_srgb[pixel_offset + 1]);
        add_square_error(report.channels.blue, squared_error_sums[2],
                         input_srgb[pixel_offset + 2],
                         output_srgb[pixel_offset + 2]);
        add_square_error(report.channels.y, squared_error_sums[3],
                         input_ycbcr[0], output_ycbcr[0]);
        add_square_error(report.channels.cb, squared_error_sums[4],
                         input_ycbcr[1], output_ycbcr[1]);
        add_square_error(report.channels.cr, squared_error_sums[5],
                         input_ycbcr[2], output_ycbcr[2]);

        const double delta_e = delta_e_2000(input_lab[x], output_lab[x]);
        if (!std::isfinite(delta_e)) {
          return std::unexpected(make_error(
              QualityAnalysisErrorCode::numeric_failure,
              "CIEDE2000 produced a non-finite value.", estimated_memory,
              options.memory_limit_bytes));
        }
        delta_e_sum += delta_e;
        delta_e_max = std::max(delta_e_max, delta_e);
        const std::size_t region_index =
            static_cast<std::size_t>(y / region_size) * region_columns +
            x / region_size;
        RegionAccumulator& region = regions[region_index];
        region.delta_e_sum += delta_e;
        region.delta_e_max = std::max(region.delta_e_max, delta_e);
        ++region.count;

        const std::uint32_t min_x = x == 0 ? 0 : x - 1;
        const std::uint32_t max_x = std::min(x + 1, width - 1);
        const std::uint32_t min_y = y == 0 ? 0 : y - 1;
        const std::uint32_t max_y = std::min(y + 1, height - 1);
        unsigned int cb_min = 255;
        unsigned int cb_max = 0;
        unsigned int cr_min = 255;
        unsigned int cr_max = 0;
        for (std::uint32_t neighbor_y = min_y; neighbor_y <= max_y;
             ++neighbor_y) {
          const std::size_t neighbor_row =
              static_cast<std::size_t>(neighbor_y) * width * 3;
          for (std::uint32_t neighbor_x = min_x; neighbor_x <= max_x;
               ++neighbor_x) {
            const std::size_t neighbor_offset =
                neighbor_row + static_cast<std::size_t>(neighbor_x) * 3;
            const unsigned char* neighbor = raw_input->pixels + neighbor_offset;
            cb_min = std::min(cb_min, static_cast<unsigned int>(neighbor[1]));
            cb_max = std::max(cb_max, static_cast<unsigned int>(neighbor[1]));
            cr_min = std::min(cr_min, static_cast<unsigned int>(neighbor[2]));
            cr_max = std::max(cr_max, static_cast<unsigned int>(neighbor[2]));
          }
        }
        maximum_overshoot[0] = std::max(
            maximum_overshoot[0],
            static_cast<double>(output_ycbcr[1] > cb_max
                                    ? output_ycbcr[1] - cb_max
                                    : 0));
        maximum_overshoot[1] = std::max(
            maximum_overshoot[1],
            static_cast<double>(output_ycbcr[1] < cb_min
                                    ? cb_min - output_ycbcr[1]
                                    : 0));
        maximum_overshoot[2] = std::max(
            maximum_overshoot[2],
            static_cast<double>(output_ycbcr[2] > cr_max
                                    ? output_ycbcr[2] - cr_max
                                    : 0));
        maximum_overshoot[3] = std::max(
            maximum_overshoot[3],
            static_cast<double>(output_ycbcr[2] < cr_min
                                    ? cr_min - output_ycbcr[2]
                                    : 0));
      }
    }

    report.delta_e00.mean = delta_e_sum / static_cast<double>(report.pixels);
    report.delta_e00.maximum = delta_e_max;
    report.chroma_overshoot = QualityChromaOvershootMetrics{
        .cb_above_local_max = maximum_overshoot[0],
        .cb_below_local_min = maximum_overshoot[1],
        .cr_above_local_max = maximum_overshoot[2],
        .cr_below_local_min = maximum_overshoot[3],
    };
    finish_psnr(report.channels.red, squared_error_sums[0]);
    finish_psnr(report.channels.green, squared_error_sums[1]);
    finish_psnr(report.channels.blue, squared_error_sums[2]);
    finish_psnr(report.channels.y, squared_error_sums[3]);
    finish_psnr(report.channels.cb, squared_error_sums[4]);
    finish_psnr(report.channels.cr, squared_error_sums[5]);

    std::vector<QualityRegionMetrics> ranked_regions;
    ranked_regions.reserve(regions.size());
    for (std::uint32_t region_y = 0; region_y < region_rows; ++region_y) {
      for (std::uint32_t region_x = 0; region_x < region_columns; ++region_x) {
        const RegionAccumulator& region =
            regions[static_cast<std::size_t>(region_y) * region_columns +
                    region_x];
        if (region.count == 0) {
          continue;
        }
        const std::uint32_t x = region_x * region_size;
        const std::uint32_t y = region_y * region_size;
        ranked_regions.push_back(QualityRegionMetrics{
            .x = x,
            .y = y,
            .width = std::min(region_size, width - x),
            .height = std::min(region_size, height - y),
            .mean_delta_e00 = region.delta_e_sum / region.count,
            .maximum_delta_e00 = region.delta_e_max,
        });
      }
    }
    std::stable_sort(ranked_regions.begin(), ranked_regions.end(),
                     [](const QualityRegionMetrics& left,
                        const QualityRegionMetrics& right) {
                       if (left.mean_delta_e00 != right.mean_delta_e00) {
                         return left.mean_delta_e00 > right.mean_delta_e00;
                       }
                       if (left.maximum_delta_e00 != right.maximum_delta_e00) {
                         return left.maximum_delta_e00 > right.maximum_delta_e00;
                       }
                       if (left.y != right.y) {
                         return left.y < right.y;
                       }
                       return left.x < right.x;
                     });
    const std::size_t keep_count =
        std::min<std::size_t>(options.worst_region_count, ranked_regions.size());
    ranked_regions.resize(keep_count);
    report.worst_regions = std::move(ranked_regions);
    return report;
  } catch (const std::bad_alloc&) {
    return std::unexpected(make_error(
        QualityAnalysisErrorCode::allocation_failure,
        "Not enough memory to calculate JPEG quality metrics.",
        estimated_memory, options.memory_limit_bytes));
  } catch (const std::length_error&) {
    return std::unexpected(make_error(
        QualityAnalysisErrorCode::allocation_failure,
        "The quality analysis exceeds a supported allocation size.",
        estimated_memory, options.memory_limit_bytes));
  }
}

}  // namespace jpegtool
