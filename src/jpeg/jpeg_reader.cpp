#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <jerror.h>
#include <jpeglib.h>
#include <setjmp.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "jpegtool/jpeg_reader.hpp"
#include "jpegtool/memory_budget.hpp"

namespace jpegtool {
namespace {

#if defined(_MSC_VER)
// The setjmp target below contains only trivial C data.  No C++ object with a
// non-trivial destructor is created in its recovery region.
#pragma warning(push)
#pragma warning(disable : 4324 4611)
#endif

constexpr unsigned int kMaxWarnings = 16;
constexpr std::uint64_t kFixedMemoryAllowance = 1U << 20;

enum class RawStatus : int {
  success,
  invalid_input,
  unsupported_format,
  corrupt_input,
  resource_limit,
};

struct JpegErrorContext {
  jpeg_error_mgr manager;
  jmp_buf jump_buffer;
  int message_code;
  char message[JMSG_LENGTH_MAX];
  unsigned int warning_count;
  unsigned int dropped_warning_count;
  char warnings[kMaxWarnings][JMSG_LENGTH_MAX];
};

struct RawComponent {
  std::uint8_t component_id;
  std::uint8_t horizontal_sampling_factor;
  std::uint8_t vertical_sampling_factor;
  std::uint8_t quantization_table_id;
  std::uint32_t sample_width;
  std::uint32_t sample_height;
  std::uint32_t block_columns;
  std::uint32_t block_rows;
  std::int16_t* coefficients;
};

struct RawMarker {
  std::uint8_t code;
  std::uint32_t sequence;
  std::uint32_t original_data_length;
  std::uint32_t data_length;
  std::uint8_t* data;
  RawMarker* next;
};

struct RawJpegImage {
  RawStatus status;
  char message[JMSG_LENGTH_MAX];
  unsigned int warning_count;
  char warnings[kMaxWarnings][JMSG_LENGTH_MAX];
  unsigned int dropped_warning_count;
  std::uint64_t estimated_memory_bytes;
  std::uint32_t width;
  std::uint32_t height;
  std::uint8_t data_precision;
  std::uint8_t sampling;
  std::uint8_t encoding;
  int has_jfif_marker;
  std::uint8_t jfif_major_version;
  std::uint8_t jfif_minor_version;
  std::uint8_t density_unit;
  std::uint16_t x_density;
  std::uint16_t y_density;
  int has_adobe_marker;
  std::uint8_t adobe_transform;
  int table_present[NUM_QUANT_TBLS];
  std::uint16_t tables[NUM_QUANT_TBLS][DCTSIZE2];
  RawComponent components[MAX_COMPONENTS];
  RawMarker* first_marker;
};

struct JpegReadContext {
  jpeg_decompress_struct decompressor;
  JpegErrorContext error;
  RawJpegImage* result;
  int create_called;
};

static_assert(sizeof(JpegBlock) == sizeof(JBLOCK));
static_assert(sizeof(std::int16_t) == sizeof(JCOEF));

void copy_message(char* destination, const char* source) {
  if (source == nullptr) {
    destination[0] = '\0';
    return;
  }
  const std::size_t length =
      std::min(std::strlen(source), static_cast<std::size_t>(JMSG_LENGTH_MAX - 1));
  std::memcpy(destination, source, length);
  destination[length] = '\0';
}

JpegErrorContext* error_context(j_common_ptr common) {
  return reinterpret_cast<JpegErrorContext*>(common->err);
}

void jpeg_error_exit(j_common_ptr common) {
  JpegErrorContext* error = error_context(common);
  error->message_code = common->err->msg_code;
  (*common->err->format_message)(common, error->message);
  error->message[JMSG_LENGTH_MAX - 1] = '\0';
  longjmp(error->jump_buffer, 1);
}

void jpeg_emit_message(j_common_ptr common, int message_level) {
  if (message_level >= 0) {
    return;
  }

  JpegErrorContext* error = error_context(common);
  char message[JMSG_LENGTH_MAX]{};
  (*common->err->format_message)(common, message);
  message[JMSG_LENGTH_MAX - 1] = '\0';
  if (error->warning_count < kMaxWarnings) {
    copy_message(error->warnings[error->warning_count], message);
    ++error->warning_count;
  } else {
    ++error->dropped_warning_count;
  }

  // libjpeg-turbo may recover from a truncated stream by synthesizing an EOI
  // marker. JPEGTool treats every decode warning as malformed input instead.
  longjmp(error->jump_buffer, 1);
}

void jpeg_silence_message(j_common_ptr) {}

void set_raw_failure(RawJpegImage* result, RawStatus status,
                     const char* message) {
  result->status = status;
  copy_message(result->message, message);
}

void copy_warnings(RawJpegImage* result, const JpegErrorContext* error) {
  result->warning_count = error->warning_count;
  result->dropped_warning_count = error->dropped_warning_count;
  for (unsigned int i = 0; i < error->warning_count; ++i) {
    copy_message(result->warnings[i], error->warnings[i]);
  }
  if (error->dropped_warning_count > 0 && result->warning_count < kMaxWarnings) {
    copy_message(result->warnings[result->warning_count],
                 "Additional libjpeg warnings were omitted.");
    ++result->warning_count;
  }
}

void free_raw_image(RawJpegImage* result) {
  if (result == nullptr) {
    return;
  }
  for (std::size_t i = 0; i < MAX_COMPONENTS; ++i) {
    std::free(result->components[i].coefficients);
  }
  RawMarker* marker = result->first_marker;
  while (marker != nullptr) {
    RawMarker* next = marker->next;
    std::free(marker->data);
    std::free(marker);
    marker = next;
  }
  std::free(result);
}

RawJpegImage* finish_context(JpegReadContext* context) {
  RawJpegImage* result = context->result;
  if (context->create_called) {
    jpeg_destroy_decompress(&context->decompressor);
  }
  std::free(context);
  return result;
}

RawJpegImage* finish_with_error(JpegReadContext* context, RawStatus status,
                                const char* message) {
  set_raw_failure(context->result, status, message);
  return finish_context(context);
}

bool checked_add(std::uint64_t& value, std::uint64_t increment) {
  if (increment > std::numeric_limits<std::uint64_t>::max() - value) {
    return false;
  }
  value += increment;
  return true;
}

bool checked_multiply(std::uint64_t left, std::uint64_t right,
                      std::uint64_t& result) {
  if (left != 0 && right > std::numeric_limits<std::uint64_t>::max() / left) {
    return false;
  }
  result = left * right;
  return true;
}

enum class FrameProcess { malformed, unsupported, baseline, progressive };

struct MarkerScanResult {
  FrameProcess frame_process;
  std::uint64_t saved_marker_count;
  std::uint64_t saved_marker_data_bytes;
  int has_mpf_marker;
  int malformed;
  int complete;
};

bool is_start_of_frame(unsigned char marker) {
  if (marker < 0xC0 || marker > 0xCF) {
    return false;
  }
  return marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
}

MarkerScanResult scan_jpeg_markers(const unsigned char* input,
                                   std::size_t input_size) {
  MarkerScanResult result{};
  result.frame_process = FrameProcess::malformed;
  if (input_size < 2 || input[0] != 0xFF || input[1] != 0xD8) {
    result.malformed = 1;
    return result;
  }

  std::size_t offset = 2;
  bool inside_scan = false;
  while (offset < input_size) {
    unsigned char marker = 0;
    if (inside_scan) {
      bool found_marker = false;
      while (offset < input_size) {
        if (input[offset] != 0xFF) {
          ++offset;
          continue;
        }
        ++offset;
        while (offset < input_size && input[offset] == 0xFF) {
          ++offset;
        }
        if (offset >= input_size) {
          return result;
        }
        marker = input[offset++];
        if (marker == 0x00 || (marker >= 0xD0 && marker <= 0xD7)) {
          continue;
        }
        found_marker = true;
        inside_scan = false;
        break;
      }
      if (!found_marker) {
        return result;
      }
    } else {
      if (input[offset] != 0xFF) {
        result.malformed = 1;
        return result;
      }
      while (offset < input_size && input[offset] == 0xFF) {
        ++offset;
      }
      if (offset >= input_size) {
        return result;
      }
      marker = input[offset++];
      if (marker == 0x00) {
        result.malformed = 1;
        return result;
      }
    }

    if (marker == 0xD9) {
      result.complete = 1;
      return result;
    }
    if (marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7)) {
      result.malformed = 1;
      return result;
    }
    if (marker == 0x01) {
      continue;
    }
    if (offset + 2 > input_size) {
      return result;
    }
    const std::size_t segment_length =
        (static_cast<std::size_t>(input[offset]) << 8) | input[offset + 1];
    if (segment_length < 2) {
      result.malformed = 1;
      return result;
    }
    if (segment_length > input_size - offset) {
      return result;
    }
    if (is_start_of_frame(marker)) {
      if (segment_length < 8) {
        result.malformed = 1;
        return result;
      }
      if (result.frame_process != FrameProcess::malformed) {
        result.malformed = 1;
        return result;
      }
      if (marker == 0xC0) {
        result.frame_process = FrameProcess::baseline;
      } else if (marker == 0xC2) {
        result.frame_process = FrameProcess::progressive;
      } else {
        result.frame_process = FrameProcess::unsupported;
      }
    }

    const std::size_t payload_length = segment_length - 2;
    if ((marker >= JPEG_APP0 && marker <= JPEG_APP0 + 15) ||
        marker == JPEG_COM) {
      ++result.saved_marker_count;
      if (!checked_add(result.saved_marker_data_bytes, payload_length)) {
        result.malformed = 1;
        return result;
      }
      if (marker == JPEG_APP0 + 2 && payload_length >= 4 &&
          input[offset + 2] == 'M' && input[offset + 3] == 'P' &&
          input[offset + 4] == 'F' && input[offset + 5] == '\0') {
        result.has_mpf_marker = 1;
      }
    }

    if (marker == 0xDA) {
      if (result.frame_process == FrameProcess::malformed) {
        result.malformed = 1;
        return result;
      }
      offset += segment_length;
      inside_scan = true;
      continue;
    }
    offset += segment_length;
  }
  return result;
}

bool is_supported_input(j_decompress_ptr decompressor, RawJpegImage* result,
                        FrameProcess frame_process,
                        const char** error_message) {
  if (decompressor->data_precision != 8) {
    *error_message = "Only 8-bit JPEG input is supported.";
    return false;
  }
  if (decompressor->num_components != 3 ||
      decompressor->jpeg_color_space != JCS_YCbCr) {
    *error_message = "Only three-component YCbCr JPEG input is supported.";
    return false;
  }
  if (decompressor->arith_code) {
    *error_message = "Arithmetic-coded JPEG input is not supported.";
    return false;
  }
  if ((frame_process == FrameProcess::baseline &&
       decompressor->progressive_mode) ||
      (frame_process == FrameProcess::progressive &&
       !decompressor->progressive_mode)) {
    *error_message = "The JPEG frame marker and scan mode are inconsistent.";
    return false;
  }
  if (decompressor->saw_Adobe_marker && decompressor->Adobe_transform != 1) {
    *error_message =
        "The Adobe marker does not declare the supported YCbCr transform.";
    return false;
  }

  const jpeg_component_info* components = decompressor->comp_info;
  if (components[0].component_id != 1 || components[1].component_id != 2 ||
      components[2].component_id != 3) {
    *error_message = "YCbCr components must use the standard 1, 2, 3 order.";
    return false;
  }

  const bool is_444 = components[0].h_samp_factor == 1 &&
                      components[0].v_samp_factor == 1 &&
                      components[1].h_samp_factor == 1 &&
                      components[1].v_samp_factor == 1 &&
                      components[2].h_samp_factor == 1 &&
                      components[2].v_samp_factor == 1;
  const bool is_420 = components[0].h_samp_factor == 2 &&
                      components[0].v_samp_factor == 2 &&
                      components[1].h_samp_factor == 1 &&
                      components[1].v_samp_factor == 1 &&
                      components[2].h_samp_factor == 1 &&
                      components[2].v_samp_factor == 1;
  if (!is_444 && !is_420) {
    *error_message = "Only YCbCr 4:4:4 and 4:2:0 sampling are supported.";
    return false;
  }

  result->sampling = is_444 ? 0 : 1;
  result->encoding = frame_process == FrameProcess::progressive ? 1 : 0;
  result->width = decompressor->image_width;
  result->height = decompressor->image_height;
  result->data_precision = static_cast<std::uint8_t>(decompressor->data_precision);
  result->has_jfif_marker = decompressor->saw_JFIF_marker ? 1 : 0;
  result->jfif_major_version = decompressor->JFIF_major_version;
  result->jfif_minor_version = decompressor->JFIF_minor_version;
  result->density_unit = decompressor->density_unit;
  result->x_density = decompressor->X_density;
  result->y_density = decompressor->Y_density;
  result->has_adobe_marker = decompressor->saw_Adobe_marker ? 1 : 0;
  result->adobe_transform = decompressor->Adobe_transform;

  for (int i = 0; i < decompressor->num_components; ++i) {
    const jpeg_component_info& component = components[i];
    if (component.quant_tbl_no < 0 ||
        component.quant_tbl_no >= NUM_QUANT_TBLS ||
        decompressor->quant_tbl_ptrs[component.quant_tbl_no] == nullptr) {
      *error_message =
          "A component references a missing quantization table.";
      return false;
    }
    if (component.width_in_blocks == 0 || component.height_in_blocks == 0 ||
        component.downsampled_width == 0 || component.downsampled_height == 0) {
      *error_message = "The JPEG component dimensions are invalid.";
      return false;
    }
    const std::uint64_t expected_columns =
        (static_cast<std::uint64_t>(component.downsampled_width) + 7) / 8;
    const std::uint64_t expected_rows =
        (static_cast<std::uint64_t>(component.downsampled_height) + 7) / 8;
    if (component.width_in_blocks != expected_columns ||
        component.height_in_blocks != expected_rows) {
      *error_message = "The JPEG component has an invalid coefficient layout.";
      return false;
    }

    RawComponent& target = result->components[i];
    target.component_id = static_cast<std::uint8_t>(component.component_id);
    target.horizontal_sampling_factor =
        static_cast<std::uint8_t>(component.h_samp_factor);
    target.vertical_sampling_factor =
        static_cast<std::uint8_t>(component.v_samp_factor);
    target.quantization_table_id =
        static_cast<std::uint8_t>(component.quant_tbl_no);
    target.sample_width = component.downsampled_width;
    target.sample_height = component.downsampled_height;
    target.block_columns = component.width_in_blocks;
    target.block_rows = component.height_in_blocks;
  }

  for (int table_id = 0; table_id < NUM_QUANT_TBLS; ++table_id) {
    JQUANT_TBL* table = decompressor->quant_tbl_ptrs[table_id];
    if (table == nullptr) {
      continue;
    }
    result->table_present[table_id] = 1;
    std::memcpy(result->tables[table_id], table->quantval,
                sizeof(result->tables[table_id]));
  }
  return true;
}

bool copy_markers(j_decompress_ptr decompressor, RawJpegImage* result) {
  RawMarker** next = &result->first_marker;
  std::uint32_t sequence = 0;
  for (jpeg_saved_marker_ptr marker = decompressor->marker_list;
       marker != nullptr; marker = marker->next) {
    RawMarker* copied = static_cast<RawMarker*>(std::calloc(1, sizeof(RawMarker)));
    if (copied == nullptr) {
      set_raw_failure(result, RawStatus::resource_limit,
                      "Not enough memory to retain JPEG marker segments.");
      return false;
    }
    copied->code = static_cast<std::uint8_t>(marker->marker);
    copied->sequence = sequence++;
    copied->original_data_length = marker->original_length;
    copied->data_length = marker->data_length;
    if (marker->data_length > 0) {
      copied->data = static_cast<std::uint8_t*>(
          std::malloc(static_cast<std::size_t>(marker->data_length)));
      if (copied->data == nullptr) {
        std::free(copied);
        set_raw_failure(result, RawStatus::resource_limit,
                        "Not enough memory to retain JPEG marker segments.");
        return false;
      }
      std::memcpy(copied->data, marker->data, marker->data_length);
    }
    *next = copied;
    next = &copied->next;
  }
  return true;
}

RawJpegImage* read_jpeg_with_libjpeg(const unsigned char* input,
                                     unsigned long input_size,
                                     std::uint64_t memory_limit_bytes,
                                     int has_memory_limit) {
  RawJpegImage* raw = static_cast<RawJpegImage*>(
      std::calloc(1, sizeof(RawJpegImage)));
  JpegReadContext* context = static_cast<JpegReadContext*>(
      std::calloc(1, sizeof(JpegReadContext)));
  if (raw == nullptr || context == nullptr) {
    std::free(raw);
    std::free(context);
    return nullptr;
  }
  context->result = raw;

  context->decompressor.err = jpeg_std_error(&context->error.manager);
  context->error.manager.error_exit = jpeg_error_exit;
  context->error.manager.emit_message = jpeg_emit_message;
  context->error.manager.output_message = jpeg_silence_message;

  if (setjmp(context->error.jump_buffer) != 0) {
    copy_warnings(raw, &context->error);
    if (context->error.warning_count > 0) {
      set_raw_failure(raw, RawStatus::corrupt_input,
                      context->error.warnings[0]);
    } else if (context->error.message_code == JERR_OUT_OF_MEMORY) {
      set_raw_failure(raw, RawStatus::resource_limit,
                      context->error.message);
    } else {
      set_raw_failure(raw, RawStatus::corrupt_input,
                      context->error.message);
    }
    return finish_context(context);
  }

  const MarkerScanResult marker_scan =
      scan_jpeg_markers(input, static_cast<std::size_t>(input_size));
  if (marker_scan.malformed ||
      marker_scan.frame_process == FrameProcess::malformed) {
    return finish_with_error(context, RawStatus::corrupt_input,
                             "The JPEG header or frame marker is malformed.");
  }
  if (marker_scan.frame_process == FrameProcess::unsupported) {
    return finish_with_error(
        context, RawStatus::unsupported_format,
        "Only baseline SOF0 and progressive SOF2 JPEG frames are supported.");
  }
  if (marker_scan.has_mpf_marker) {
    return finish_with_error(context, RawStatus::unsupported_format,
                             "Multi-picture JPEG containers are not supported.");
  }

  const std::uint64_t marker_count =
      marker_scan.complete ? marker_scan.saved_marker_count : input_size / 4;
  const std::uint64_t marker_data_bytes =
      marker_scan.complete ? marker_scan.saved_marker_data_bytes : input_size;
  const std::uint64_t marker_node_size =
      sizeof(RawMarker) + sizeof(jpeg_marker_struct);
  std::uint64_t marker_nodes_bytes = 0;
  if (!checked_multiply(marker_count, marker_node_size,
                        marker_nodes_bytes)) {
    return finish_with_error(context, RawStatus::resource_limit,
                             "The JPEG marker count estimate overflows.");
  }
  const std::array<MemoryAllocationEstimate, 5> marker_allocations{{
      {.name = "compressed input", .bytes = input_size},
      {.name = "libjpeg marker payloads", .bytes = marker_data_bytes},
      {.name = "retained marker payloads", .bytes = marker_data_bytes},
      {.name = "marker nodes", .bytes = marker_nodes_bytes},
      {.name = "fixed reader allowance", .bytes = kFixedMemoryAllowance},
  }};
  const auto marker_estimate =
      estimate_memory_stage(MemoryStage::reader, marker_allocations);
  if (!marker_estimate) {
    return finish_with_error(context, RawStatus::resource_limit,
                             "The JPEG marker memory estimate overflows.");
  }
  std::uint64_t estimated_memory = marker_estimate->estimated_memory_bytes;
  raw->estimated_memory_bytes = estimated_memory;
  if (estimated_memory > static_cast<std::uint64_t>(LONG_MAX)) {
    return finish_with_error(
        context, RawStatus::resource_limit,
        "The JPEG marker estimate exceeds the libjpeg memory limit.");
  }
  if (has_memory_limit && estimated_memory > memory_limit_bytes) {
    return finish_with_error(context, RawStatus::resource_limit,
                             "JPEG markers exceed the configured memory limit.");
  }

  context->create_called = 1;
  jpeg_create_decompress(&context->decompressor);
  std::uint64_t initial_libjpeg_limit = LONG_MAX;
  if (has_memory_limit) {
    initial_libjpeg_limit = memory_limit_bytes - input_size - marker_data_bytes -
                            marker_nodes_bytes - kFixedMemoryAllowance;
    if (initial_libjpeg_limit > static_cast<std::uint64_t>(LONG_MAX)) {
      initial_libjpeg_limit = LONG_MAX;
    }
  }
  context->decompressor.mem->max_memory_to_use =
      static_cast<long>(initial_libjpeg_limit);
  for (int marker = 0; marker < 16; ++marker) {
    jpeg_save_markers(&context->decompressor, JPEG_APP0 + marker, 0xFFFF);
  }
  jpeg_save_markers(&context->decompressor, JPEG_COM, 0xFFFF);
  jpeg_mem_src(&context->decompressor, input, input_size);

  if (jpeg_read_header(&context->decompressor, TRUE) != JPEG_HEADER_OK) {
    return finish_with_error(context, RawStatus::corrupt_input,
                             "The JPEG stream does not contain an image.");
  }

  const char* unsupported_reason = nullptr;
  if (!is_supported_input(&context->decompressor, raw,
                          marker_scan.frame_process,
                          &unsupported_reason)) {
    return finish_with_error(context, RawStatus::unsupported_format,
                             unsupported_reason);
  }

  std::uint64_t coefficient_bytes = 0;
  for (int i = 0; i < context->decompressor.num_components; ++i) {
    const jpeg_component_info& component = context->decompressor.comp_info[i];
    std::uint64_t block_count = 0;
    std::uint64_t component_bytes = 0;
    if (!checked_multiply(component.width_in_blocks, component.height_in_blocks,
                          block_count) ||
        !checked_multiply(block_count, sizeof(JBLOCK), component_bytes) ||
        !checked_add(coefficient_bytes, component_bytes)) {
      return finish_with_error(context, RawStatus::resource_limit,
                               "The JPEG coefficient dimensions overflow.");
    }
    if (block_count > std::numeric_limits<std::size_t>::max() / sizeof(JBLOCK)) {
      return finish_with_error(context, RawStatus::resource_limit,
                               "The JPEG coefficient arrays exceed addressable memory.");
    }
  }

  const std::array<MemoryAllocationEstimate, 7> reader_allocations{{
      {.name = "compressed input", .bytes = input_size},
      {.name = "libjpeg marker payloads", .bytes = marker_data_bytes},
      {.name = "retained marker payloads", .bytes = marker_data_bytes},
      {.name = "marker nodes", .bytes = marker_nodes_bytes},
      {.name = "libjpeg coefficient arrays", .bytes = coefficient_bytes},
      {.name = "returned coefficient copy", .bytes = coefficient_bytes},
      {.name = "fixed reader allowance", .bytes = kFixedMemoryAllowance},
  }};
  const auto reader_estimate =
      estimate_memory_stage(MemoryStage::reader, reader_allocations);
  if (!reader_estimate) {
    return finish_with_error(context, RawStatus::resource_limit,
                             "The JPEG memory estimate overflows.");
  }
  estimated_memory = reader_estimate->estimated_memory_bytes;
  raw->estimated_memory_bytes = estimated_memory;
  if (estimated_memory > static_cast<std::uint64_t>(LONG_MAX)) {
    return finish_with_error(
        context, RawStatus::resource_limit,
        "The JPEG reader estimate exceeds the libjpeg memory limit.");
  }
  if (has_memory_limit && estimated_memory > memory_limit_bytes) {
    return finish_with_error(context, RawStatus::resource_limit,
                             "The JPEG estimate exceeds the configured memory limit.");
  }

  std::uint64_t libjpeg_limit = LONG_MAX;
  if (has_memory_limit) {
    libjpeg_limit = memory_limit_bytes - input_size - marker_data_bytes -
                    marker_nodes_bytes - coefficient_bytes -
                    kFixedMemoryAllowance;
    if (libjpeg_limit > static_cast<std::uint64_t>(LONG_MAX)) {
      libjpeg_limit = LONG_MAX;
    }
  }
  context->decompressor.mem->max_memory_to_use =
      static_cast<long>(libjpeg_limit);

  jvirt_barray_ptr* coefficient_arrays =
      jpeg_read_coefficients(&context->decompressor);
  if (coefficient_arrays == nullptr) {
    return finish_with_error(context, RawStatus::corrupt_input,
                             "libjpeg did not return coefficient arrays.");
  }

  for (int component_index = 0;
       component_index < context->decompressor.num_components;
       ++component_index) {
    jpeg_component_info& source =
        context->decompressor.comp_info[component_index];
    RawComponent& destination = raw->components[component_index];
    const std::size_t row_bytes =
        static_cast<std::size_t>(destination.block_columns) * sizeof(JBLOCK);
    const std::size_t total_bytes =
        row_bytes * static_cast<std::size_t>(destination.block_rows);
    destination.coefficients =
        static_cast<std::int16_t*>(std::malloc(total_bytes));
    if (destination.coefficients == nullptr) {
      return finish_with_error(context, RawStatus::resource_limit,
                               "Not enough memory to retain JPEG coefficients.");
    }
    for (JDIMENSION row_index = 0; row_index < source.height_in_blocks;
         ++row_index) {
      JBLOCKARRAY row = (*context->decompressor.mem->access_virt_barray)(
          reinterpret_cast<j_common_ptr>(&context->decompressor),
          coefficient_arrays[component_index], row_index, 1, FALSE);
      std::memcpy(destination.coefficients +
                      static_cast<std::size_t>(row_index) *
                          destination.block_columns * DCTSIZE2,
                  row[0], row_bytes);
    }
  }

  if (!copy_markers(&context->decompressor, raw)) {
    return finish_context(context);
  }

  if (jpeg_finish_decompress(&context->decompressor) == FALSE) {
    return finish_with_error(context, RawStatus::corrupt_input,
                             "The JPEG stream ended before decoding completed.");
  }
  raw->status = RawStatus::success;
  return finish_context(context);
}

JpegReadErrorCode to_public_error(RawStatus status) {
  switch (status) {
    case RawStatus::invalid_input:
      return JpegReadErrorCode::invalid_input;
    case RawStatus::unsupported_format:
      return JpegReadErrorCode::unsupported_format;
    case RawStatus::corrupt_input:
      return JpegReadErrorCode::corrupt_input;
    case RawStatus::resource_limit:
      return JpegReadErrorCode::resource_limit;
    case RawStatus::success:
      break;
  }
  return JpegReadErrorCode::corrupt_input;
}

JpegReadError make_error(JpegReadErrorCode code, std::string message,
                         std::uint64_t estimate = 0,
                         std::optional<std::uint64_t> limit = std::nullopt) {
  return JpegReadError{.code = code,
                       .message = std::move(message),
                       .warnings = {},
                       .estimated_memory_bytes = estimate,
                       .memory_limit_bytes = limit};
}

}  // namespace

std::expected<JpegImage, JpegReadError> read_jpeg(
    std::span<const std::uint8_t> bytes, JpegReadOptions options) {
  if (bytes.empty() || bytes.data() == nullptr) {
    return std::unexpected(make_error(JpegReadErrorCode::invalid_input,
                                      "The JPEG input is empty."));
  }
  if (bytes.size() > std::numeric_limits<unsigned long>::max() ||
      bytes.size() > static_cast<std::size_t>(LONG_MAX)) {
    return std::unexpected(make_error(
        JpegReadErrorCode::resource_limit,
        "The JPEG input exceeds the supported in-memory source size.",
        bytes.size(), options.memory_limit_bytes));
  }
  if (options.memory_limit_bytes &&
      bytes.size() > *options.memory_limit_bytes) {
    return std::unexpected(make_error(
        JpegReadErrorCode::resource_limit,
        "The JPEG input bytes exceed the configured memory limit.",
        bytes.size(), options.memory_limit_bytes));
  }

  RawJpegImage* raw = read_jpeg_with_libjpeg(
      bytes.data(), static_cast<unsigned long>(bytes.size()),
      options.memory_limit_bytes.value_or(0),
      options.memory_limit_bytes.has_value() ? 1 : 0);
  if (raw == nullptr) {
    return std::unexpected(make_error(
        JpegReadErrorCode::resource_limit,
        "Not enough memory to initialize the JPEG reader.", bytes.size(),
        options.memory_limit_bytes));
  }
  const std::unique_ptr<RawJpegImage, decltype(&free_raw_image)> guard(
      raw, free_raw_image);
  if (raw->status != RawStatus::success) {
    JpegReadError error = make_error(to_public_error(raw->status), raw->message,
                                     raw->estimated_memory_bytes,
                                     options.memory_limit_bytes);
    error.warnings.reserve(raw->warning_count);
    for (unsigned int i = 0; i < raw->warning_count; ++i) {
      error.warnings.emplace_back(raw->warnings[i]);
    }
    return std::unexpected(std::move(error));
  }

  try {
#ifdef JPEGTOOL_ENABLE_TEST_SEAMS
    if (options.fail_result_allocation_for_testing) {
      throw std::bad_alloc{};
    }
#endif
    JpegImage image;
    image.info = JpegImageInfo{
        .width = raw->width,
        .height = raw->height,
        .data_precision = raw->data_precision,
        .sampling = raw->sampling == 0 ? JpegSampling::yuv444
                                        : JpegSampling::yuv420,
        .encoding = raw->encoding == 0 ? JpegEncoding::baseline
                                      : JpegEncoding::progressive,
        .has_jfif_marker = raw->has_jfif_marker != 0,
        .jfif_major_version = raw->jfif_major_version,
        .jfif_minor_version = raw->jfif_minor_version,
        .density_unit = raw->density_unit,
        .x_density = raw->x_density,
        .y_density = raw->y_density,
        .has_adobe_marker = raw->has_adobe_marker != 0,
        .adobe_transform = raw->adobe_transform,
    };
    for (int table_id = 0; table_id < NUM_QUANT_TBLS; ++table_id) {
      if (raw->table_present[table_id] == 0) {
        continue;
      }
      JpegQuantizationTable table;
      table.id = static_cast<std::uint8_t>(table_id);
      std::memcpy(table.values.data(), raw->tables[table_id],
                  sizeof(raw->tables[table_id]));
      image.quantization_tables[table_id] = table;
    }
    for (std::size_t i = 0; i < image.components.size(); ++i) {
      const RawComponent& source = raw->components[i];
      JpegComponent& destination = image.components[i];
      destination.component_id = source.component_id;
      destination.horizontal_sampling_factor =
          source.horizontal_sampling_factor;
      destination.vertical_sampling_factor = source.vertical_sampling_factor;
      destination.quantization_table_id = source.quantization_table_id;
      destination.sample_width = source.sample_width;
      destination.sample_height = source.sample_height;
      destination.block_columns = source.block_columns;
      destination.block_rows = source.block_rows;
      const std::size_t block_count =
          static_cast<std::size_t>(source.block_columns) * source.block_rows;
      destination.blocks.resize(block_count);
      std::memcpy(destination.blocks.data(), source.coefficients,
                  block_count * sizeof(JpegBlock));
    }
    for (RawMarker* marker = raw->first_marker; marker != nullptr;
         marker = marker->next) {
      JpegMarker destination;
      destination.code = marker->code;
      destination.sequence = marker->sequence;
      destination.original_data_length = marker->original_data_length;
      if (marker->data_length > 0) {
        destination.data.assign(marker->data,
                                marker->data + marker->data_length);
      }
      image.markers.push_back(std::move(destination));
    }
    return image;
  } catch (const std::bad_alloc&) {
    return std::unexpected(make_error(
        JpegReadErrorCode::resource_limit,
        "Not enough memory to construct the JPEG reader result.",
        raw->estimated_memory_bytes, options.memory_limit_bytes));
  } catch (const std::length_error&) {
    return std::unexpected(make_error(
        JpegReadErrorCode::resource_limit,
        "The JPEG reader result exceeds addressable memory.",
        raw->estimated_memory_bytes, options.memory_limit_bytes));
  }
}

}  // namespace jpegtool

#if defined(_MSC_VER)
#pragma warning(pop)
#endif
