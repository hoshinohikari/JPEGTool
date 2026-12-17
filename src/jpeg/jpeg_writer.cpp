#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <jerror.h>
#include <jpeglib.h>
#include <setjmp.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "jpegtool/jpeg_writer.hpp"

namespace jpegtool {
namespace {

#if defined(_MSC_VER)
// The libjpeg recovery region uses heap-owned, C-compatible state. No C++
// object with a non-trivial destructor is skipped by longjmp.
#pragma warning(push)
#pragma warning(disable : 4324 4611)
#endif

constexpr unsigned int kMaxWarnings = 16;

enum class RawWriteStatus : int { success, failure };

struct JpegWriterErrorManager {
  jpeg_error_mgr manager;
  jmp_buf jump_buffer;
  int message_code;
  char message[JMSG_LENGTH_MAX];
  unsigned int warning_count;
  char warnings[kMaxWarnings][JMSG_LENGTH_MAX];
};

struct RawJpegWriteResult {
  RawWriteStatus status;
  char message[JMSG_LENGTH_MAX];
  unsigned int warning_count;
  char warnings[kMaxWarnings][JMSG_LENGTH_MAX];
  unsigned char* encoded_bytes;
  std::uint64_t encoded_size;
};

struct JpegCountDestination {
  jpeg_destination_mgr manager;
  JOCTET buffer[kJpegCountDestinationBufferSize];
  std::uint64_t bytes_written;
};

struct JpegWriterContext {
  jpeg_compress_struct compressor;
  JpegWriterErrorManager error;
  RawJpegWriteResult* result;
  int create_called;
  jvirt_barray_ptr coefficient_arrays[3];
  unsigned char* encoded_bytes;
  unsigned long encoded_size;
  JpegCountDestination count_destination;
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

JpegWriterErrorManager* error_context(j_common_ptr common) {
  return reinterpret_cast<JpegWriterErrorManager*>(common->err);
}

void jpeg_writer_error_exit(j_common_ptr common) {
  JpegWriterErrorManager* error = error_context(common);
  error->message_code = common->err->msg_code;
  (*common->err->format_message)(common, error->message);
  error->message[JMSG_LENGTH_MAX - 1] = '\0';
  longjmp(error->jump_buffer, 1);
}

void jpeg_writer_emit_message(j_common_ptr common, int message_level) {
  if (message_level >= 0) {
    return;
  }

  JpegWriterErrorManager* error = error_context(common);
  if (error->warning_count < kMaxWarnings) {
    char warning[JMSG_LENGTH_MAX]{};
    (*common->err->format_message)(common, warning);
    warning[JMSG_LENGTH_MAX - 1] = '\0';
    copy_message(error->warnings[error->warning_count], warning);
    ++error->warning_count;
    copy_message(error->message, warning);
  }
  longjmp(error->jump_buffer, 1);
}

void copy_error_to_result(RawJpegWriteResult* result,
                          const JpegWriterErrorManager* error) {
  result->warning_count = error->warning_count;
  copy_message(result->message, error->message);
  for (unsigned int i = 0; i < error->warning_count; ++i) {
    copy_message(result->warnings[i], error->warnings[i]);
  }
}

RawJpegWriteResult* finish_context(JpegWriterContext* context) {
  RawJpegWriteResult* result = context->result;
  if (context->create_called != 0) {
    jpeg_destroy_compress(&context->compressor);
  }
  std::free(context);
  return result;
}

void initialize_count_destination(j_compress_ptr compressor) {
  auto* destination =
      reinterpret_cast<JpegCountDestination*>(compressor->dest);
  destination->manager.next_output_byte = destination->buffer;
  destination->manager.free_in_buffer = sizeof(destination->buffer);
}

boolean flush_count_destination(j_compress_ptr compressor) {
  auto* destination =
      reinterpret_cast<JpegCountDestination*>(compressor->dest);
  if (destination->bytes_written >
      std::numeric_limits<std::uint64_t>::max() - sizeof(destination->buffer)) {
    return FALSE;
  }
  destination->bytes_written += sizeof(destination->buffer);
  destination->manager.next_output_byte = destination->buffer;
  destination->manager.free_in_buffer = sizeof(destination->buffer);
  return TRUE;
}

void finish_count_destination(j_compress_ptr compressor) {
  auto* destination =
      reinterpret_cast<JpegCountDestination*>(compressor->dest);
  const std::uint64_t final_bytes =
      sizeof(destination->buffer) - destination->manager.free_in_buffer;
  if (destination->bytes_written >
      std::numeric_limits<std::uint64_t>::max() - final_bytes) {
    ERREXIT(compressor, JERR_BUFFER_SIZE);
  }
  destination->bytes_written += final_bytes;
}

void install_count_destination(JpegWriterContext* context) {
  context->count_destination.manager.init_destination =
      initialize_count_destination;
  context->count_destination.manager.empty_output_buffer =
      flush_count_destination;
  context->count_destination.manager.term_destination =
      finish_count_destination;
  context->compressor.dest = &context->count_destination.manager;
}

RawJpegWriteResult* write_with_libjpeg(const JpegImage* image,
                                       JpegScanMode scan_mode,
                                       bool count_only) {
  RawJpegWriteResult* result =
      static_cast<RawJpegWriteResult*>(std::calloc(1, sizeof(RawJpegWriteResult)));
  if (result == nullptr) {
    return nullptr;
  }
  result->status = RawWriteStatus::failure;

  JpegWriterContext* context =
      static_cast<JpegWriterContext*>(std::calloc(1, sizeof(JpegWriterContext)));
  if (context == nullptr) {
    copy_message(result->message, "Not enough memory to initialize the JPEG writer.");
    return result;
  }
  context->result = result;

  if (setjmp(context->error.jump_buffer) != 0) {
    copy_error_to_result(result, &context->error);
    if (context->create_called != 0) {
      jpeg_destroy_compress(&context->compressor);
    }
    std::free(context->encoded_bytes);
    context->encoded_bytes = nullptr;
    std::free(context);
    return result;
  }

  context->compressor.err = jpeg_std_error(&context->error.manager);
  context->error.manager.error_exit = jpeg_writer_error_exit;
  context->error.manager.emit_message = jpeg_writer_emit_message;
  context->create_called = 1;
  jpeg_create_compress(&context->compressor);
  if (count_only) {
    install_count_destination(context);
  } else {
    jpeg_mem_dest(&context->compressor, &context->encoded_bytes,
                  &context->encoded_size);
  }

  jpeg_compress_struct* compressor = &context->compressor;
  compressor->image_width = image->info.width;
  compressor->image_height = image->info.height;
  compressor->input_components = 3;
  compressor->in_color_space = JCS_YCbCr;
  jpeg_set_defaults(compressor);
  compressor->data_precision = image->info.data_precision;
  compressor->jpeg_color_space = JCS_YCbCr;
  compressor->optimize_coding = TRUE;
  compressor->arith_code = FALSE;
  compressor->write_JFIF_header = FALSE;
  compressor->write_Adobe_marker = FALSE;
  compressor->restart_interval = 0;
  compressor->restart_in_rows = 0;

  int maximum_horizontal_factor = 1;
  int maximum_vertical_factor = 1;
  for (int index = 0; index < 3; ++index) {
    const JpegComponent& component = image->components[index];
    jpeg_component_info& destination = compressor->comp_info[index];
    destination.component_id = component.component_id;
    destination.h_samp_factor = component.horizontal_sampling_factor;
    destination.v_samp_factor = component.vertical_sampling_factor;
    destination.quant_tbl_no = component.quantization_table_id;
    maximum_horizontal_factor =
        std::max(maximum_horizontal_factor,
                 static_cast<int>(component.horizontal_sampling_factor));
    maximum_vertical_factor =
        std::max(maximum_vertical_factor,
                 static_cast<int>(component.vertical_sampling_factor));
  }

  for (int table_id = 0; table_id < NUM_QUANT_TBLS; ++table_id) {
    compressor->quant_tbl_ptrs[table_id] = nullptr;
    if (!image->quantization_tables[table_id].has_value()) {
      continue;
    }
    JQUANT_TBL* destination = jpeg_alloc_quant_table(
        reinterpret_cast<j_common_ptr>(compressor));
    const JpegQuantizationTable& source = *image->quantization_tables[table_id];
    for (int coefficient = 0; coefficient < DCTSIZE2; ++coefficient) {
      destination->quantval[coefficient] = source.values[coefficient];
    }
    destination->sent_table = FALSE;
    compressor->quant_tbl_ptrs[table_id] = destination;
  }

  if (scan_mode == JpegScanMode::progressive) {
    jpeg_simple_progression(compressor);
  }

  const JDIMENSION mcu_columns = static_cast<JDIMENSION>(
      (image->info.width +
       static_cast<std::uint32_t>(maximum_horizontal_factor * DCTSIZE - 1)) /
      static_cast<std::uint32_t>(maximum_horizontal_factor * DCTSIZE));
  const JDIMENSION mcu_rows = static_cast<JDIMENSION>(
      (image->info.height +
       static_cast<std::uint32_t>(maximum_vertical_factor * DCTSIZE - 1)) /
      static_cast<std::uint32_t>(maximum_vertical_factor * DCTSIZE));

  for (int index = 0; index < 3; ++index) {
    const JpegComponent& component = image->components[index];
    const JDIMENSION blocks_per_row =
        mcu_columns * component.horizontal_sampling_factor;
    const JDIMENSION rows = mcu_rows * component.vertical_sampling_factor;
    context->coefficient_arrays[index] =
        (*compressor->mem->request_virt_barray)(
            reinterpret_cast<j_common_ptr>(compressor), JPOOL_IMAGE, TRUE,
            blocks_per_row, rows, component.vertical_sampling_factor);
  }

  jpeg_write_coefficients(compressor, context->coefficient_arrays);

  for (std::size_t marker_index = 0; marker_index < image->markers.size();
       ++marker_index) {
    const JpegMarker& marker = image->markers[marker_index];
    const JOCTET* payload =
        marker.data.empty() ? nullptr : marker.data.data();
    jpeg_write_marker(compressor, marker.code, payload,
                      static_cast<unsigned int>(marker.data.size()));
  }

  for (int index = 0; index < 3; ++index) {
    const JpegComponent& source = image->components[index];
    const JDIMENSION blocks_per_row =
        mcu_columns * source.horizontal_sampling_factor;
    const JDIMENSION rows = mcu_rows * source.vertical_sampling_factor;
    for (JDIMENSION row_index = 0; row_index < rows; ++row_index) {
      JBLOCKARRAY destination_row =
          (*compressor->mem->access_virt_barray)(
              reinterpret_cast<j_common_ptr>(compressor),
              context->coefficient_arrays[index], row_index, 1, TRUE);
      for (JDIMENSION column = 0; column < blocks_per_row; ++column) {
        const bool is_effective_block = row_index < source.block_rows &&
                                        column < source.block_columns;
        if (is_effective_block) {
          const std::size_t source_index =
              static_cast<std::size_t>(row_index) * source.block_columns +
              column;
          std::memcpy(destination_row[0][column],
                      source.blocks[source_index].data(), sizeof(JBLOCK));
        } else {
          std::memset(destination_row[0][column], 0, sizeof(JBLOCK));
        }
      }
    }
  }

  jpeg_finish_compress(compressor);
  result->status = RawWriteStatus::success;
  result->encoded_bytes = context->encoded_bytes;
  result->encoded_size = count_only
                             ? context->count_destination.bytes_written
                             : context->encoded_size;
  context->encoded_bytes = nullptr;
  return finish_context(context);
}

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

JpegWriteError make_error(JpegWriteErrorCode code, const char* message) {
  return JpegWriteError{.code = code, .message = message, .warnings = {}};
}

bool is_marker_code_supported(std::uint8_t code) {
  return (code >= JPEG_APP0 && code <= JPEG_APP0 + 15) || code == JPEG_COM;
}

bool validate_image(const JpegImage& image, const JpegWriteOptions& options,
                    JpegWriteError* error) {
  const auto fail = [error](JpegWriteErrorCode code, const char* message) {
    *error = make_error(code, message);
    return false;
  };
  if (options.scan_mode != JpegScanMode::sequential &&
      options.scan_mode != JpegScanMode::progressive &&
      options.scan_mode != JpegScanMode::preserve) {
    return fail(JpegWriteErrorCode::invalid_image,
                "The requested JPEG scan mode is invalid.");
  }
  if (image.info.width == 0 || image.info.height == 0 ||
      image.info.width > JPEG_MAX_DIMENSION ||
      image.info.height > JPEG_MAX_DIMENSION) {
    return fail(JpegWriteErrorCode::invalid_image,
                "The JPEG dimensions are outside the supported range.");
  }
  if (image.info.data_precision != BITS_IN_JSAMPLE) {
    return fail(JpegWriteErrorCode::unsupported_format,
                "The JPEG writer supports only 8-bit coefficient data.");
  }
  if (image.info.encoding != JpegEncoding::baseline &&
      image.info.encoding != JpegEncoding::progressive) {
    return fail(JpegWriteErrorCode::invalid_image,
                "The source JPEG scan type is invalid.");
  }

  std::uint8_t maximum_horizontal_factor = 1;
  std::uint8_t maximum_vertical_factor = 1;
  for (const JpegComponent& component : image.components) {
    if (component.horizontal_sampling_factor == 0 ||
        component.vertical_sampling_factor == 0 ||
        component.horizontal_sampling_factor > MAX_SAMP_FACTOR ||
        component.vertical_sampling_factor > MAX_SAMP_FACTOR) {
      return fail(JpegWriteErrorCode::invalid_image,
                  "A JPEG component has invalid sampling factors.");
    }
    maximum_horizontal_factor =
        std::max(maximum_horizontal_factor,
                 component.horizontal_sampling_factor);
    maximum_vertical_factor =
        std::max(maximum_vertical_factor,
                 component.vertical_sampling_factor);
  }
  if (image.info.sampling != JpegSampling::yuv444 &&
      image.info.sampling != JpegSampling::yuv420) {
    return fail(JpegWriteErrorCode::unsupported_format,
                "The JPEG writer supports only YCbCr 4:4:4 and 4:2:0.");
  }

  const std::array<std::array<std::uint8_t, 2>, 3> expected_factors =
      image.info.sampling == JpegSampling::yuv444
          ? std::array<std::array<std::uint8_t, 2>, 3>{{{1, 1}, {1, 1}, {1, 1}}}
          : std::array<std::array<std::uint8_t, 2>, 3>{{{2, 2}, {1, 1}, {1, 1}}};
  std::array<std::uint8_t, 3> component_ids{};
  for (std::size_t index = 0; index < image.components.size(); ++index) {
    const JpegComponent& component = image.components[index];
    if (component.horizontal_sampling_factor != expected_factors[index][0] ||
        component.vertical_sampling_factor != expected_factors[index][1]) {
      return fail(JpegWriteErrorCode::invalid_image,
                  "The component sampling factors do not match the JPEG sampling mode.");
    }
    for (std::size_t prior = 0; prior < index; ++prior) {
      if (component_ids[prior] == component.component_id) {
        return fail(JpegWriteErrorCode::invalid_image,
                    "The JPEG component identifiers are not unique.");
      }
    }
    component_ids[index] = component.component_id;

    const std::uint64_t expected_sample_width =
        (static_cast<std::uint64_t>(image.info.width) *
             component.horizontal_sampling_factor +
         maximum_horizontal_factor - 1) /
        maximum_horizontal_factor;
    const std::uint64_t expected_sample_height =
        (static_cast<std::uint64_t>(image.info.height) *
             component.vertical_sampling_factor +
         maximum_vertical_factor - 1) /
        maximum_vertical_factor;
    const std::uint64_t expected_block_columns =
        (expected_sample_width + DCTSIZE - 1) / DCTSIZE;
    const std::uint64_t expected_block_rows =
        (expected_sample_height + DCTSIZE - 1) / DCTSIZE;
    if (component.sample_width != expected_sample_width ||
        component.sample_height != expected_sample_height ||
        component.block_columns != expected_block_columns ||
        component.block_rows != expected_block_rows ||
        component.blocks.size() != expected_block_columns * expected_block_rows) {
      return fail(JpegWriteErrorCode::invalid_image,
                  "A JPEG component does not contain its complete effective coefficient grid.");
    }
    if (component.quantization_table_id >= NUM_QUANT_TBLS ||
        !image.quantization_tables[component.quantization_table_id].has_value()) {
      return fail(JpegWriteErrorCode::invalid_image,
                  "A JPEG component references a missing quantization table.");
    }
  }

  for (std::size_t table_id = 0; table_id < image.quantization_tables.size();
       ++table_id) {
    if (!image.quantization_tables[table_id].has_value()) {
      continue;
    }
    const JpegQuantizationTable& table = *image.quantization_tables[table_id];
    if (table.id != table_id) {
      return fail(JpegWriteErrorCode::invalid_image,
                  "A quantization table has an inconsistent table identifier.");
    }
    for (const std::uint16_t value : table.values) {
      if (value == 0) {
        return fail(JpegWriteErrorCode::invalid_image,
                    "A quantization table contains a zero entry.");
      }
    }
  }

  for (const JpegMarker& marker : image.markers) {
    if (!is_marker_code_supported(marker.code) ||
        marker.data.size() > 65533 ||
        marker.original_data_length != marker.data.size()) {
      return fail(JpegWriteErrorCode::invalid_image,
                  "A saved APP or COM marker is not complete or writable.");
    }
  }
  return true;
}

void free_raw_result(RawJpegWriteResult* result) {
  if (result == nullptr) {
    return;
  }
  std::free(result->encoded_bytes);
  std::free(result);
}

}  // namespace

std::expected<std::vector<std::uint8_t>, JpegWriteError>
write_jpeg_coefficients(const JpegImage& image, JpegWriteOptions options) {
  JpegWriteError validation_error;
  if (!validate_image(image, options, &validation_error)) {
    return std::unexpected(std::move(validation_error));
  }

  const JpegScanMode scan_mode =
      options.scan_mode == JpegScanMode::preserve
          ? (image.info.encoding == JpegEncoding::progressive
                 ? JpegScanMode::progressive
                 : JpegScanMode::sequential)
          : options.scan_mode;
  RawJpegWriteResult* raw = write_with_libjpeg(&image, scan_mode, false);
  if (raw == nullptr) {
    return std::unexpected(make_error(
        JpegWriteErrorCode::encoding_failure,
        "Not enough memory to allocate JPEG writer state."));
  }
  const std::unique_ptr<RawJpegWriteResult, decltype(&free_raw_result)> guard(
      raw, free_raw_result);
  if (raw->status != RawWriteStatus::success) {
    JpegWriteError error = make_error(
        JpegWriteErrorCode::encoding_failure,
        raw->message[0] == '\0' ? "libjpeg could not encode the coefficients."
                                 : raw->message);
    error.warnings.reserve(raw->warning_count);
    for (unsigned int index = 0; index < raw->warning_count; ++index) {
      error.warnings.emplace_back(raw->warnings[index]);
    }
    return std::unexpected(std::move(error));
  }
  if (raw->encoded_bytes == nullptr || raw->encoded_size == 0 ||
      raw->encoded_size > std::numeric_limits<std::size_t>::max()) {
    return std::unexpected(make_error(
        JpegWriteErrorCode::encoding_failure,
        "libjpeg returned an invalid encoded byte buffer."));
  }

  try {
    return std::vector<std::uint8_t>(raw->encoded_bytes,
                                     raw->encoded_bytes + raw->encoded_size);
  } catch (const std::bad_alloc&) {
    return std::unexpected(make_error(
        JpegWriteErrorCode::encoding_failure,
        "Not enough memory to copy the encoded JPEG bytes."));
  } catch (const std::length_error&) {
    return std::unexpected(make_error(
        JpegWriteErrorCode::encoding_failure,
        "The encoded JPEG stream is too large to retain in memory."));
  }
}

std::expected<std::uint64_t, JpegWriteError> count_jpeg_coefficients(
    const JpegImage& image, JpegWriteOptions options) {
  JpegWriteError validation_error;
  if (!validate_image(image, options, &validation_error)) {
    return std::unexpected(std::move(validation_error));
  }

  const JpegScanMode scan_mode =
      options.scan_mode == JpegScanMode::preserve
          ? (image.info.encoding == JpegEncoding::progressive
                 ? JpegScanMode::progressive
                 : JpegScanMode::sequential)
          : options.scan_mode;
  RawJpegWriteResult* raw = write_with_libjpeg(&image, scan_mode, true);
  if (raw == nullptr) {
    return std::unexpected(make_error(
        JpegWriteErrorCode::encoding_failure,
        "Not enough memory to allocate JPEG writer state."));
  }
  const std::unique_ptr<RawJpegWriteResult, decltype(&free_raw_result)> guard(
      raw, free_raw_result);
  if (raw->status != RawWriteStatus::success) {
    JpegWriteError error = make_error(
        JpegWriteErrorCode::encoding_failure,
        raw->message[0] == '\0'
            ? "libjpeg could not count the encoded coefficients."
            : raw->message);
    error.warnings.reserve(raw->warning_count);
    for (unsigned int index = 0; index < raw->warning_count; ++index) {
      error.warnings.emplace_back(raw->warnings[index]);
    }
    return std::unexpected(std::move(error));
  }
  if (raw->encoded_size == 0) {
    return std::unexpected(make_error(
        JpegWriteErrorCode::encoding_failure,
        "libjpeg returned an invalid encoded byte count."));
  }
  return raw->encoded_size;
}

}  // namespace jpegtool
