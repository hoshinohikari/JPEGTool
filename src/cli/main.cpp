#include <argparse/argparse.hpp>
#include <glaze/glaze.hpp>
#include <spdlog/async.h>
#include <spdlog/logger.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/stdout_sinks.h>
#include <spdlog/spdlog.h>

#include "jpegtool/coefficient_compare.hpp"
#include "jpegtool/auto_chroma.hpp"
#include "jpegtool/chroma.hpp"
#include "jpegtool/candidate_search.hpp"
#include "jpegtool/jpeg_reader.hpp"
#include "jpegtool/jpeg_writer.hpp"
#include "jpegtool/memory_budget.hpp"
#include "jpegtool/metadata.hpp"
#include "jpegtool/orientation_transform.hpp"
#include "jpegtool/publish.hpp"
#include "jpegtool/quality_analysis.hpp"
#include "jpegtool/version.hpp"

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace jpegtool::cli {

enum class ExitCode : int {
  success = 0,
  invalid_arguments = 2,
  unsupported_input = 3,
  imperfect_transform = 4,
  file_or_resource = 5,
  encoding_or_verification = 6,
};

struct CliFailure {
  int exit_code{};
  std::string mode;
  std::string message;
};

template <typename T>
using CliResult = std::expected<T, CliFailure>;

struct CommandLine {
  std::string input;
  std::vector<std::string> batch_inputs;
  std::optional<std::string> compare_path;
  std::optional<std::string> output_path;
  std::optional<std::string> log_file;
  std::vector<jpegtool::DirectionTransform> operations;
  std::string encoding{"preserve"};
  std::string orientation{"display"};
  std::string subsampling;
  std::string chroma_filter{"lanczos3"};
  std::string chroma_quality{"auto"};
  std::optional<std::uint8_t> fixed_chroma_quality;
  std::optional<std::uint64_t> memory_limit_mib;
  std::optional<std::string> batch_jobs_argument;
  std::uint64_t batch_jobs{1};
  bool info{};
  bool optimize{};
  bool auto_orient{};
  bool overwrite{};
  bool preserve_timestamps{};
  bool verify{true};
  bool json{};
  bool verbose{};
  bool help{};
  bool version{};
  bool encoding_used{};
  bool orientation_used{};
  bool output_used{};
  bool verify_used{};
  bool no_verify_used{};
  bool subsampling_used{};
  bool chroma_filter_used{};
  bool chroma_quality_used{};
  bool analyze_quality{};
  bool filter_experiment{};
  bool batch{};
  bool recursive{};
  bool batch_redundant_subsampling_skipped{};
  std::optional<std::string> batch_output_directory;
};

struct BatchItemReport {
  std::string input;
  std::string output;
  std::string status;
  std::string detail;
  std::string report_json;
  std::uint64_t input_bytes{};
  std::uint64_t output_bytes{};
  double elapsed_ms{};
  int exit_code{};
};

struct BatchReport {
  std::string mode{"batch"};
  std::string status{"success"};
  std::size_t total{};
  std::size_t succeeded{};
  std::size_t skipped{};
  std::size_t failed{};
  std::uint64_t input_bytes{};
  std::uint64_t output_bytes{};
  std::optional<std::int64_t> saved_bytes;
  std::optional<double> saved_percent;
  double elapsed_ms{};
  std::uint64_t requested_jobs{1};
  std::size_t effective_jobs{};
  std::optional<std::uint64_t> batch_memory_budget_bytes;
  std::optional<std::uint64_t> per_worker_memory_limit_bytes;
  std::vector<BatchItemReport> items;
};

class ScopedStageTimer {
 public:
  ScopedStageTimer(const std::shared_ptr<spdlog::logger>& logger,
                   std::string_view stage)
      : logger_(logger),
        stage_(stage),
        started_(std::chrono::steady_clock::now()) {}

  ScopedStageTimer(const ScopedStageTimer&) = delete;
  ScopedStageTimer& operator=(const ScopedStageTimer&) = delete;

  ~ScopedStageTimer() { finish(); }

  void finish() noexcept {
    if (finished_) {
      return;
    }
    finished_ = true;
    if (!logger_) {
      return;
    }
    const auto elapsed = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - started_)
                             .count();
    try {
      logger_->info("Stage timing: {} = {:.3f} ms", stage_, elapsed);
    } catch (...) {
    }
  }

 private:
  std::shared_ptr<spdlog::logger> logger_;
  std::string_view stage_;
  std::chrono::steady_clock::time_point started_;
  bool finished_{};
};

struct VersionReport {
  std::string application{"JPEGTool"};
  std::string version;
};

struct ErrorReport {
  std::string status{"error"};
  std::string mode;
  int exit_code{};
  std::string message;
};

struct DimensionsReport {
  std::uint32_t width{};
  std::uint32_t height{};
};

struct ComponentInfoReport {
  std::uint8_t id{};
  std::array<std::uint8_t, 2> sampling_factor{};
  std::uint32_t sample_width{};
  std::uint32_t sample_height{};
  std::uint32_t block_columns{};
  std::uint32_t block_rows{};
  std::uint8_t quantization_table_id{};
  std::optional<std::array<std::uint16_t, 64>> quantization_table;
};

struct IccInfoReport {
  std::string status{"absent"};
  std::uint32_t fragment_count{};
  std::uint32_t declared_fragment_count{};
  std::uint64_t payload_bytes{};
};

struct TransformCapabilityReport {
  std::string transform;
  bool executable{};
  std::optional<DimensionsReport> output_size;
  std::optional<std::string> reason;
};

struct InfoReport {
  std::string mode{"info"};
  std::string status{"success"};
  std::string input;
  std::uint64_t input_bytes{};
  DimensionsReport stored_size;
  DimensionsReport display_size;
  std::uint16_t orientation{1};
  bool orientation_present{};
  std::string sampling;
  std::string encoding;
  std::vector<ComponentInfoReport> components;
  IccInfoReport icc_profile;
  std::vector<TransformCapabilityReport> perfect_transforms;
  std::vector<std::string> metadata_warnings;
};

struct FirstCoefficientDifferenceReport {
  std::uint32_t block_x{};
  std::uint32_t block_y{};
  std::uint8_t frequency_u{};
  std::uint8_t frequency_v{};
  std::int16_t left_value{};
  std::int16_t right_value{};
};

struct FirstQuantizationDifferenceReport {
  std::uint8_t frequency_u{};
  std::uint8_t frequency_v{};
  std::uint16_t left_value{};
  std::uint16_t right_value{};
};

struct QuantizationComparisonReport {
  std::uint32_t differing_entry_count{};
  std::optional<FirstQuantizationDifferenceReport> first_difference;
};

struct ComponentComparisonReport {
  std::uint8_t component_id{};
  bool coefficients_comparable{};
  std::optional<std::uint64_t> differing_coefficient_count;
  std::optional<FirstCoefficientDifferenceReport> first_difference;
  std::vector<std::string> incomparable_reasons;
  std::optional<QuantizationComparisonReport> quantization_table;
};

struct IccComparisonReport {
  std::string status;
  std::optional<std::string> left_unavailable_reason;
  std::optional<std::string> right_unavailable_reason;
};

struct CompareReport {
  std::string mode{"compare"};
  std::string status{"success"};
  std::string left;
  std::string right;
  DimensionsReport left_size;
  DimensionsReport right_size;
  bool image_dimensions_match{};
  std::optional<std::string> direction_transform;
  std::vector<ComponentComparisonReport> components;
  IccComparisonReport icc_profile;
};

struct ProcessReport {
  std::string mode{"process"};
  std::string status{"success"};
  std::string input;
  std::string output;
  DimensionsReport input_size;
  DimensionsReport output_size;
  std::uint64_t input_bytes{};
  std::uint64_t output_bytes{};
  std::int64_t size_change_bytes{};
  std::string input_sampling;
  std::string output_sampling;
  std::optional<std::string> chroma_filter;
  std::optional<std::uint8_t> chroma_quality;
  std::optional<std::string> chroma_quality_mode;
  std::uint64_t chroma_candidate_pairs{};
  std::uint32_t chroma_trial_encodes{};
  std::uint32_t final_encodes{1};
  std::optional<std::uint64_t> chroma_q100_bytes;
  std::optional<std::uint64_t> chroma_minimum_measured_bytes;
  std::optional<double> chroma_rmse_slack;
  std::optional<double> chroma_block_max_slack;
  std::optional<double> chroma_sample_error_increment_limit;
  std::optional<std::uint8_t>
      chroma_sample_error_increment_calibration_ticket;
  std::string encoding;
  bool optimized{};
  bool auto_orient{};
  std::vector<std::string> operations;
  std::string direction_transform;
  std::uint16_t input_orientation{1};
  std::uint16_t output_orientation{1};
  std::string verification;
  std::optional<std::uint64_t> y_differing_coefficients;
  std::uint64_t estimated_memory_bytes{};
  std::optional<std::uint64_t> memory_limit_bytes;
  std::vector<std::string> warnings;
  std::optional<jpegtool::QualityAnalysisReport> quality_analysis;
  std::optional<std::string> quality_analysis_error;
};

struct FilterExperimentCaseReport {
  std::string filter;
  std::string edge;
  bool anti_ringing{};
  std::uint8_t chroma_quality{100};
  std::uint64_t output_bytes{};
  double elapsed_ms{};
  std::uint64_t estimated_peak_memory_bytes{};
  std::optional<jpegtool::QualityAnalysisReport> quality;
  std::optional<std::string> error;
};

struct FilterExperimentReport {
  std::string mode{"filter_experiment"};
  std::string status{"success"};
  std::string input_sampling{"444"};
  DimensionsReport input_size;
  std::uint64_t input_bytes{};
  std::uint64_t estimated_source_memory_bytes{};
  std::vector<FilterExperimentCaseReport> cases;
  std::vector<std::string> warnings;
};

struct LoadedJpeg {
  std::filesystem::path path;
  std::vector<std::uint8_t> bytes;
  jpegtool::JpegImage image;
};

struct IccFragment {
  std::uint8_t sequence{};
  std::uint8_t total{};
  std::size_t payload_size{};
};

class LoggingSession {
 public:
  LoggingSession(bool verbose, const std::optional<std::string>& log_file) {
    auto console = std::make_shared<spdlog::sinks::stderr_sink_mt>();
    std::vector<spdlog::sink_ptr> sinks{console};

    if (log_file.has_value()) {
      sinks.push_back(std::make_shared<spdlog::sinks::basic_file_sink_mt>(
          *log_file, false));
    }

    asynchronous_ = verbose || log_file.has_value();
    if (asynchronous_) {
      spdlog::init_thread_pool(8192, 1);
      logger_ = std::make_shared<spdlog::async_logger>(
          "jpegtool", sinks.begin(), sinks.end(), spdlog::thread_pool(),
          spdlog::async_overflow_policy::block);
      logger_->set_level(verbose ? spdlog::level::debug
                                 : spdlog::level::info);
      logger_->flush_on(spdlog::level::err);
    } else {
      logger_ = std::make_shared<spdlog::logger>("jpegtool", console);
      logger_->set_level(spdlog::level::warn);
    }
    logger_->set_pattern("%Y-%m-%d %H:%M:%S.%e [%^%l%$] %v");
  }

  LoggingSession(const LoggingSession&) = delete;
  LoggingSession& operator=(const LoggingSession&) = delete;

  ~LoggingSession() {
    if (asynchronous_) {
      try {
        logger_->flush();
        spdlog::shutdown();
        logger_.reset();
      } catch (...) {
      }
    }
  }

  [[nodiscard]] std::shared_ptr<spdlog::logger> logger() const {
    return logger_;
  }

 private:
  std::shared_ptr<spdlog::logger> logger_;
  bool asynchronous_{};
};

[[nodiscard]] CliFailure failure(ExitCode code, std::string mode,
                                 std::string message) {
  return CliFailure{static_cast<int>(code), std::move(mode),
                    std::move(message)};
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
  const std::u8string value = path.u8string();
  return std::string(reinterpret_cast<const char*>(value.data()),
                     value.size());
}

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
  const auto* data = reinterpret_cast<const char8_t*>(value.data());
  return std::filesystem::path(std::u8string(data, data + value.size()));
}

[[nodiscard]] std::string wide_to_utf8(std::wstring_view value) {
  if (value.empty()) {
    return {};
  }
  if (value.size() > static_cast<std::size_t>(
                         std::numeric_limits<int>::max())) {
    throw std::length_error("A command-line argument is too long.");
  }
  const int input_length = static_cast<int>(value.size());
  const int output_length = WideCharToMultiByte(
      CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), input_length, nullptr, 0,
      nullptr, nullptr);
  if (output_length <= 0) {
    throw std::runtime_error("Unable to convert a command-line argument to UTF-8.");
  }
  std::string result(static_cast<std::size_t>(output_length), '\0');
  if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                          input_length, result.data(), output_length, nullptr,
                          nullptr) != output_length) {
    throw std::runtime_error("Unable to convert a command-line argument to UTF-8.");
  }
  return result;
}

thread_local std::ostream* batch_stdout_override = nullptr;
thread_local std::ostream* batch_stderr_override = nullptr;

[[nodiscard]] std::ostream& cli_stdout() {
  return batch_stdout_override == nullptr ? std::cout
                                          : *batch_stdout_override;
}

[[nodiscard]] std::ostream& cli_stderr() {
  return batch_stderr_override == nullptr ? std::cerr
                                          : *batch_stderr_override;
}

class ScopedCliOutputCapture {
 public:
  ScopedCliOutputCapture()
      : previous_stdout_(batch_stdout_override),
        previous_stderr_(batch_stderr_override) {
    batch_stdout_override = &stdout_;
    batch_stderr_override = &stderr_;
  }

  ~ScopedCliOutputCapture() {
    batch_stdout_override = previous_stdout_;
    batch_stderr_override = previous_stderr_;
  }

  [[nodiscard]] std::string stdout_text() const { return stdout_.str(); }

 private:
  std::ostringstream stdout_;
  std::ostringstream stderr_;
  std::ostream* previous_stdout_{};
  std::ostream* previous_stderr_{};
};

[[nodiscard]] bool write_json(const auto& report) {
  std::string serialized;
  if (glz::write<glz::opts{.skip_null_members = false}>(report, serialized)) {
    return false;
  }
  cli_stdout() << serialized << '\n';
  return static_cast<bool>(cli_stdout());
}

[[nodiscard]] std::string sampling_name(jpegtool::JpegSampling sampling) {
  switch (sampling) {
    case jpegtool::JpegSampling::yuv444:
      return "444";
    case jpegtool::JpegSampling::yuv420:
      return "420";
  }
  return "unknown";
}

[[nodiscard]] std::string encoding_name(jpegtool::JpegEncoding encoding) {
  switch (encoding) {
    case jpegtool::JpegEncoding::baseline:
      return "baseline";
    case jpegtool::JpegEncoding::progressive:
      return "progressive";
  }
  return "unknown";
}

[[nodiscard]] std::string transform_name(
    jpegtool::DirectionTransform transform) {
  const std::string_view name =
      jpegtool::direction_transform_name(transform);
  if (name == "rotate_90_cw") {
    return "rotate_90";
  }
  if (name == "rotate_270_cw") {
    return "rotate_270";
  }
  return std::string(name);
}

[[nodiscard]] std::string transform_suffix(
    jpegtool::DirectionTransform transform) {
  switch (transform) {
    case jpegtool::DirectionTransform::identity:
      return "_identity";
    case jpegtool::DirectionTransform::flip_horizontal:
      return "_fliph";
    case jpegtool::DirectionTransform::rotate_180:
      return "_rot180";
    case jpegtool::DirectionTransform::flip_vertical:
      return "_flipv";
    case jpegtool::DirectionTransform::transpose:
      return "_transpose";
    case jpegtool::DirectionTransform::rotate_90_cw:
      return "_rot90";
    case jpegtool::DirectionTransform::transverse:
      return "_transverse";
    case jpegtool::DirectionTransform::rotate_270_cw:
      return "_rot270";
  }
  return "_identity";
}

[[nodiscard]] jpegtool::DirectionTransform parse_rotation(
    const std::string& value) {
  if (value == "90") {
    return jpegtool::DirectionTransform::rotate_90_cw;
  }
  if (value == "180") {
    return jpegtool::DirectionTransform::rotate_180;
  }
  return jpegtool::DirectionTransform::rotate_270_cw;
}

[[nodiscard]] std::vector<std::string> operation_names(
    const std::vector<jpegtool::DirectionTransform>& operations) {
  std::vector<std::string> names;
  names.reserve(operations.size());
  for (const auto operation : operations) {
    names.push_back(transform_name(operation));
  }
  return names;
}

[[nodiscard]] std::string join_strings(
    const std::vector<std::string>& values, std::string_view separator) {
  std::string result;
  for (const std::string& value : values) {
    if (!result.empty()) {
      result.append(separator);
    }
    result += value;
  }
  return result;
}

[[nodiscard]] std::string icc_status_name(
    jpegtool::IccProfileComparisonStatus status) {
  switch (status) {
    case jpegtool::IccProfileComparisonStatus::identical:
      return "identical";
    case jpegtool::IccProfileComparisonStatus::different:
      return "different";
    case jpegtool::IccProfileComparisonStatus::unavailable:
      return "unavailable";
  }
  return "unavailable";
}

[[nodiscard]] std::string incomparable_reason_name(
    jpegtool::CoefficientIncomparableReason reason) {
  switch (reason) {
    case jpegtool::CoefficientIncomparableReason::image_dimensions_mismatch:
      return "image_dimensions_mismatch";
    case jpegtool::CoefficientIncomparableReason::component_id_mismatch:
      return "component_id_mismatch";
    case jpegtool::CoefficientIncomparableReason::sampling_grid_mismatch:
      return "sampling_grid_mismatch";
    case jpegtool::CoefficientIncomparableReason::sample_dimensions_mismatch:
      return "sample_dimensions_mismatch";
    case jpegtool::CoefficientIncomparableReason::block_grid_mismatch:
      return "block_grid_mismatch";
  }
  return "unknown";
}

[[nodiscard]] DimensionsReport display_dimensions(
    const jpegtool::JpegImage& image, std::uint16_t orientation) {
  const bool swaps_axes = orientation >= 5 && orientation <= 8;
  return swaps_axes
             ? DimensionsReport{image.info.height, image.info.width}
             : DimensionsReport{image.info.width, image.info.height};
}

[[nodiscard]] IccInfoReport summarize_icc(const jpegtool::JpegImage& image) {
  constexpr std::string_view signature{"ICC_PROFILE\0", 12};
  std::vector<IccFragment> fragments;
  std::uint8_t declared_total = 0;
  bool valid = true;
  std::uint64_t payload_bytes = 0;

  for (const jpegtool::JpegMarker& marker : image.markers) {
    if (marker.code != 0xe2 || marker.data.size() < signature.size() ||
        !std::equal(signature.begin(), signature.end(),
                    marker.data.begin())) {
      continue;
    }
    if (marker.data.size() < 14) {
      valid = false;
      continue;
    }
    const std::uint8_t sequence = marker.data[12];
    const std::uint8_t total = marker.data[13];
    if (sequence == 0 || total == 0 || sequence > total ||
        (declared_total != 0 && declared_total != total)) {
      valid = false;
    }
    if (declared_total == 0) {
      declared_total = total;
    }
    fragments.push_back(
        IccFragment{sequence, total, marker.data.size() - 14});
    payload_bytes += marker.data.size() - 14;
  }

  if (fragments.empty()) {
    return {};
  }

  std::array<bool, 256> seen{};
  for (const IccFragment& fragment : fragments) {
    if (seen[fragment.sequence]) {
      valid = false;
    }
    seen[fragment.sequence] = true;
  }
  if (fragments.size() != declared_total) {
    valid = false;
  }
  for (std::uint16_t index = 1; index <= declared_total; ++index) {
    if (!seen[index]) {
      valid = false;
    }
  }

  return IccInfoReport{
      .status = valid ? "present" : "invalid",
      .fragment_count = static_cast<std::uint32_t>(fragments.size()),
      .declared_fragment_count = declared_total,
      .payload_bytes = payload_bytes,
  };
}

[[nodiscard]] std::expected<std::uint64_t, jpegtool::MemoryBudgetError>
image_memory_bytes(const jpegtool::JpegImage& image) {
  std::uint64_t total = sizeof(image);
  const auto add_bytes = [&](std::uint64_t bytes) {
    if (bytes > std::numeric_limits<std::uint64_t>::max() - total) {
      return false;
    }
    total += bytes;
    return true;
  };
  const auto add_capacity = [&](std::size_t capacity, std::size_t element) {
    if (capacity > std::numeric_limits<std::uint64_t>::max() / element) {
      return false;
    }
    return add_bytes(static_cast<std::uint64_t>(capacity) * element);
  };

  for (const jpegtool::JpegComponent& component : image.components) {
    if (!add_capacity(component.blocks.capacity(),
                      sizeof(jpegtool::JpegBlock))) {
      return std::unexpected(jpegtool::MemoryBudgetError{
          .code = jpegtool::MemoryBudgetErrorCode::overflow,
          .message = "The image memory estimate overflowed.",
          .stage = jpegtool::MemoryStage::transform,
      });
    }
  }
  if (!add_capacity(image.markers.capacity(), sizeof(jpegtool::JpegMarker))) {
    return std::unexpected(jpegtool::MemoryBudgetError{
        .code = jpegtool::MemoryBudgetErrorCode::overflow,
        .message = "The image memory estimate overflowed.",
        .stage = jpegtool::MemoryStage::transform,
    });
  }
  for (const jpegtool::JpegMarker& marker : image.markers) {
    if (!add_bytes(marker.data.capacity())) {
      return std::unexpected(jpegtool::MemoryBudgetError{
          .code = jpegtool::MemoryBudgetErrorCode::overflow,
          .message = "The image memory estimate overflowed.",
          .stage = jpegtool::MemoryStage::transform,
      });
    }
  }
  return total;
}

[[nodiscard]] CliResult<jpegtool::MemoryBudgetPlan> plan_process_memory(
    const LoadedJpeg& source, std::uint64_t target_image_bytes,
    std::uint32_t output_width, std::uint32_t output_height,
    bool direction_requested, bool chroma_conversion, bool auto_chroma,
    bool verify_output, bool analyze_quality,
    std::uint64_t chroma_workspace_bytes,
    const std::optional<std::uint64_t>& memory_limit_mib) {
  const auto source_image_bytes = image_memory_bytes(source.image);
  if (!source_image_bytes) {
    return std::unexpected(failure(ExitCode::file_or_resource, "process",
                                   std::string(source_image_bytes.error().message)));
  }

  const std::uint64_t output_estimate =
      std::max<std::uint64_t>(source.bytes.size(), target_image_bytes);
  const std::uint64_t transformed_image_bytes =
      direction_requested ? target_image_bytes : 0;

  std::uint64_t chroma_basis_bytes = 0;
  if (chroma_conversion) {
    const auto basis_bytes =
        jpegtool::chroma_quantization_basis_memory_bytes(
            output_width, output_height);
    if (!basis_bytes) {
      return std::unexpected(failure(
          ExitCode::file_or_resource, "process",
          std::string(basis_bytes.error().message)));
    }
    chroma_basis_bytes = *basis_bytes;
  }

  std::uint64_t analysis_workspace_bytes = 0;
  if (analyze_quality) {
    const auto analysis_bytes =
        jpegtool::quality_analysis_workspace_memory_bytes(
            output_width, output_height, 16);
    if (!analysis_bytes) {
      return std::unexpected(failure(
          ExitCode::file_or_resource, "process",
          analysis_bytes.error().message));
    }
    analysis_workspace_bytes = *analysis_bytes;
  }

  // These bounded vectors describe candidate tables, pairs, and trial records.
  // Candidate image construction and count-only encoding remain serial, so a
  // single candidate image and destination buffer are included at a time.
  constexpr std::uint64_t kCandidateSearchBookkeepingBytes = 256 * 1024;
  constexpr std::uint64_t kVerificationScratchBytes = 1024 * 1024;

  std::vector<std::vector<jpegtool::MemoryAllocationEstimate>> allocation_sets;
  std::vector<jpegtool::MemoryStageRequest> stages;
  try {
    allocation_sets.reserve(9);
    stages.reserve(9);
    const auto add_stage = [&](jpegtool::MemoryStage stage,
                               std::initializer_list<
                                   jpegtool::MemoryAllocationEstimate> live) {
      allocation_sets.emplace_back(live);
      const auto& allocations = allocation_sets.back();
      stages.push_back(jpegtool::MemoryStageRequest{
          .stage = stage,
          .live_allocations = std::span<const jpegtool::MemoryAllocationEstimate>(
              allocations.data(), allocations.size()),
      });
    };

    add_stage(jpegtool::MemoryStage::reader,
              {{"compressed input", source.bytes.size()},
               {"retained source image", *source_image_bytes}});
    add_stage(jpegtool::MemoryStage::transform,
              {{"compressed input", source.bytes.size()},
               {"retained source image", *source_image_bytes},
               {"transformed image", transformed_image_bytes}});

    if (chroma_conversion) {
      add_stage(jpegtool::MemoryStage::chroma_conversion,
                {{"compressed input", source.bytes.size()},
                 {"retained source image", *source_image_bytes},
                 {"transformed image", transformed_image_bytes},
                 {"converted 4:2:0 image", target_image_bytes},
                 {"unquantized target chroma basis", chroma_basis_bytes},
                 {"chroma row workspace", chroma_workspace_bytes}});
    }

    if (auto_chroma) {
      add_stage(jpegtool::MemoryStage::candidate_search,
                {{"compressed input", source.bytes.size()},
                 {"retained source image", *source_image_bytes},
                 {"transformed image", transformed_image_bytes},
                 {"unquantized target chroma basis", chroma_basis_bytes},
                 {"bounded candidate and interval records",
                  kCandidateSearchBookkeepingBytes}});
      add_stage(jpegtool::MemoryStage::encoding,
                {{"compressed input", source.bytes.size()},
                 {"retained source image", *source_image_bytes},
                 {"transformed image", transformed_image_bytes},
                 {"retained unquantized chroma basis", chroma_basis_bytes},
                 {"Q100 metadata-prepared candidate image",
                  target_image_bytes},
                 {"one serial candidate image", target_image_bytes},
                 {"bounded candidate and trial records",
                  kCandidateSearchBookkeepingBytes},
                 {"count-only destination buffer",
                  jpegtool::kJpegCountDestinationBufferSize},
                 {"encoded output estimate", output_estimate}});
    } else {
      add_stage(jpegtool::MemoryStage::encoding,
                {{"compressed input", source.bytes.size()},
                 {"retained source image", *source_image_bytes},
                 {"transformed image", transformed_image_bytes},
                 {"converted 4:2:0 image",
                  chroma_conversion ? target_image_bytes : 0},
                 {"metadata-prepared image", target_image_bytes},
                 {"encoded output estimate", output_estimate}});
    }

    if (verify_output) {
      add_stage(jpegtool::MemoryStage::verification,
                {{"compressed input", source.bytes.size()},
                 {"retained source image", *source_image_bytes},
                 {"transformed image", transformed_image_bytes},
                 {"converted 4:2:0 image",
                  chroma_conversion ? target_image_bytes : 0},
                 {"metadata-prepared expected image", target_image_bytes},
                 {"prepared encoded JPEG bytes", output_estimate},
                 {"read-back JPEG bytes", output_estimate},
                 {"read-back JPEG coefficient image", target_image_bytes},
                 {"coefficient and metadata comparison scratch",
                  kVerificationScratchBytes}});
    }

    if (analyze_quality) {
      add_stage(jpegtool::MemoryStage::analysis,
                {{"compressed input", source.bytes.size()},
                 {"retained source image", *source_image_bytes},
                 {"transformed image", transformed_image_bytes},
                 {"processed output image",
                  chroma_conversion ? target_image_bytes : 0},
                 {"retained auto chroma basis",
                  auto_chroma ? chroma_basis_bytes : 0},
                 {"published JPEG bytes", output_estimate},
                 {"quality analysis workspace", analysis_workspace_bytes}});
      if (chroma_conversion) {
        add_stage(jpegtool::MemoryStage::analysis,
                  {{"compressed input", source.bytes.size()},
                   {"retained source image", *source_image_bytes},
                   {"transformed image", transformed_image_bytes},
                   {"processed output image", target_image_bytes},
                   {"published JPEG bytes", output_estimate},
                   {"retained auto chroma basis",
                    auto_chroma ? chroma_basis_bytes : 0},
                   {"Q100 conversion basis", chroma_basis_bytes},
                   {"Q100 chroma row workspace", chroma_workspace_bytes},
                   {"Q100 converted image", target_image_bytes}});
        add_stage(jpegtool::MemoryStage::analysis,
                  {{"compressed input", source.bytes.size()},
                   {"retained source image", *source_image_bytes},
                   {"transformed image", transformed_image_bytes},
                   {"processed output image", target_image_bytes},
                   {"published JPEG bytes", output_estimate},
                   {"retained auto chroma basis",
                    auto_chroma ? chroma_basis_bytes : 0},
                   {"Q100 converted image", target_image_bytes},
                   {"Q100 metadata-prepared image", target_image_bytes},
                   {"Q100 encoded JPEG bytes", output_estimate},
                   {"quality analysis workspace", analysis_workspace_bytes}});
      }
    }
  } catch (const std::bad_alloc&) {
    return std::unexpected(failure(
        ExitCode::file_or_resource, "process",
        "Not enough memory to create the processing memory plan."));
  } catch (const std::length_error&) {
    return std::unexpected(failure(
        ExitCode::file_or_resource, "process",
        "The processing memory plan exceeds addressable memory."));
  }

  auto plan = jpegtool::plan_memory_budget(stages, memory_limit_mib);
  if (!plan) {
    std::string message(plan.error().message);
    if (plan.error().stage.has_value()) {
      message += " Peak stage: ";
      message += jpegtool::memory_stage_name(*plan.error().stage);
      message += ".";
    }
    if (plan.error().estimated_memory_bytes != 0) {
      message += " Estimated peak: ";
      message += std::to_string(plan.error().estimated_memory_bytes);
      message += " bytes.";
    }
    if (plan.error().memory_limit_bytes.has_value()) {
      message += " Limit: ";
      message += std::to_string(*plan.error().memory_limit_bytes);
      message += " bytes.";
    }
    return std::unexpected(
        failure(ExitCode::file_or_resource, "process", std::move(message)));
  }
  return *plan;
}

[[nodiscard]] CliResult<jpegtool::MemoryBudgetPlan> plan_compare_memory(
    const LoadedJpeg& left, const LoadedJpeg& right,
    std::uint64_t aligned_right_bytes,
    const std::optional<std::uint64_t>& memory_limit_mib) {
  const auto left_image_bytes = image_memory_bytes(left.image);
  const auto right_image_bytes = image_memory_bytes(right.image);
  if (!left_image_bytes || !right_image_bytes) {
    return std::unexpected(failure(
        ExitCode::file_or_resource, "compare",
        "The coefficient comparison memory estimate overflowed."));
  }

  const std::array<jpegtool::MemoryAllocationEstimate, 4> read_allocations{{
      {"left compressed input", left.bytes.size()},
      {"left retained image", *left_image_bytes},
      {"right compressed input", right.bytes.size()},
      {"right retained image", *right_image_bytes},
  }};
  const std::array<jpegtool::MemoryAllocationEstimate, 5> align_allocations{{
      {"left compressed input", left.bytes.size()},
      {"left retained image", *left_image_bytes},
      {"right compressed input", right.bytes.size()},
      {"right retained image", *right_image_bytes},
      {"aligned right image", aligned_right_bytes},
  }};
  const std::array<jpegtool::MemoryStageRequest, 2> stages{{
      {jpegtool::MemoryStage::reader, read_allocations},
      {jpegtool::MemoryStage::transform, align_allocations},
  }};
  auto plan = jpegtool::plan_memory_budget(stages, memory_limit_mib);
  if (!plan) {
    std::string message(plan.error().message);
    if (plan.error().estimated_memory_bytes != 0) {
      message += " Estimated peak: ";
      message += std::to_string(plan.error().estimated_memory_bytes);
      message += " bytes.";
    }
    if (plan.error().memory_limit_bytes.has_value()) {
      message += " Limit: ";
      message += std::to_string(*plan.error().memory_limit_bytes);
      message += " bytes.";
    }
    return std::unexpected(
        failure(ExitCode::file_or_resource, "compare", std::move(message)));
  }
  return *plan;
}

[[nodiscard]] int read_error_exit_code(
    jpegtool::JpegReadErrorCode code) {
  if (code == jpegtool::JpegReadErrorCode::resource_limit) {
    return static_cast<int>(ExitCode::file_or_resource);
  }
  return static_cast<int>(ExitCode::unsupported_input);
}

[[nodiscard]] int direction_error_exit_code(
    jpegtool::DirectionTransformErrorCode code) {
  if (code == jpegtool::DirectionTransformErrorCode::invalid_exif_metadata) {
    return static_cast<int>(ExitCode::unsupported_input);
  }
  return static_cast<int>(ExitCode::imperfect_transform);
}

[[nodiscard]] int metadata_error_exit_code(
    jpegtool::MetadataErrorCode code) {
  if (code == jpegtool::MetadataErrorCode::resource_limit) {
    return static_cast<int>(ExitCode::file_or_resource);
  }
  return static_cast<int>(ExitCode::unsupported_input);
}

[[nodiscard]] int publish_error_exit_code(
    const jpegtool::PublishError& error) {
  switch (error.code) {
    case jpegtool::PublishErrorCode::invalid_argument:
      return static_cast<int>(ExitCode::invalid_arguments);
    case jpegtool::PublishErrorCode::metadata_failure:
      if (error.metadata_error.has_value()) {
        return metadata_error_exit_code(error.metadata_error->code);
      }
      return static_cast<int>(ExitCode::encoding_or_verification);
    case jpegtool::PublishErrorCode::encoding_failure:
    case jpegtool::PublishErrorCode::verification_read_failure:
    case jpegtool::PublishErrorCode::verification_failed:
    case jpegtool::PublishErrorCode::byte_count_mismatch:
      return static_cast<int>(ExitCode::encoding_or_verification);
    case jpegtool::PublishErrorCode::input_not_found:
    case jpegtool::PublishErrorCode::input_changed:
    case jpegtool::PublishErrorCode::input_alias:
    case jpegtool::PublishErrorCode::target_is_directory:
    case jpegtool::PublishErrorCode::target_exists:
    case jpegtool::PublishErrorCode::target_changed:
    case jpegtool::PublishErrorCode::temporary_file_failure:
    case jpegtool::PublishErrorCode::output_write_failure:
    case jpegtool::PublishErrorCode::filesystem_failure:
    case jpegtool::PublishErrorCode::resource_limit:
      return static_cast<int>(ExitCode::file_or_resource);
  }
  return static_cast<int>(ExitCode::file_or_resource);
}

[[nodiscard]] CliResult<LoadedJpeg> load_jpeg(
    const std::filesystem::path& path,
    const std::optional<std::uint64_t>& memory_limit_bytes,
    std::uint64_t held_memory_bytes, std::string mode) {
  std::error_code file_error;
  const std::uint64_t file_size = std::filesystem::file_size(path, file_error);
  if (file_error) {
    return std::unexpected(failure(
        ExitCode::file_or_resource, std::move(mode),
        "Unable to read the input file: " + file_error.message()));
  }
  if (file_size > std::numeric_limits<std::size_t>::max() ||
      file_size > static_cast<std::uint64_t>(
                      std::numeric_limits<std::streamsize>::max())) {
    return std::unexpected(failure(
        ExitCode::file_or_resource, std::move(mode),
        "The input file is too large for this process to read."));
  }

  std::optional<std::uint64_t> available_memory = memory_limit_bytes;
  if (memory_limit_bytes.has_value()) {
    if (held_memory_bytes >= *memory_limit_bytes) {
      return std::unexpected(failure(
          ExitCode::file_or_resource, std::move(mode),
          "The retained inputs exhaust the configured memory limit."));
    }
    available_memory = *memory_limit_bytes - held_memory_bytes;
    if (file_size > *available_memory) {
      return std::unexpected(failure(
          ExitCode::file_or_resource, std::move(mode),
          "The input bytes exceed the remaining configured memory limit."));
    }
  }

  try {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
      return std::unexpected(failure(
          ExitCode::file_or_resource, std::move(mode),
          "Unable to open the input file."));
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(file_size));
    if (!bytes.empty()) {
      input.read(reinterpret_cast<char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
      if (input.gcount() != static_cast<std::streamsize>(bytes.size())) {
        return std::unexpected(failure(
            ExitCode::file_or_resource, std::move(mode),
            "The input file changed or could not be read completely."));
      }
    }

    jpegtool::JpegReadOptions options{
        .memory_limit_bytes = available_memory,
    };
    auto image = jpegtool::read_jpeg(bytes, options);
    if (!image) {
      const int exit_code = read_error_exit_code(image.error().code);
      std::string message = image.error().message;
      if (image.error().code == jpegtool::JpegReadErrorCode::resource_limit) {
        message += " Estimated reader peak: ";
        message += std::to_string(image.error().estimated_memory_bytes);
        message += " bytes.";
        if (image.error().memory_limit_bytes.has_value()) {
          message += " Limit: ";
          message += std::to_string(*image.error().memory_limit_bytes);
          message += " bytes.";
        }
      }
      return std::unexpected(
          CliFailure{exit_code, std::move(mode), std::move(message)});
    }
    return LoadedJpeg{path, std::move(bytes), std::move(*image)};
  } catch (const std::bad_alloc&) {
    return std::unexpected(failure(
        ExitCode::file_or_resource, std::move(mode),
        "Not enough memory to read the JPEG."));
  } catch (const std::exception& exception) {
    return std::unexpected(failure(
        ExitCode::file_or_resource, std::move(mode),
        "Unable to read the JPEG: " + std::string(exception.what())));
  }
}

[[nodiscard]] std::expected<std::vector<std::uint8_t>, std::string>
read_published_jpeg_bytes(
    const std::filesystem::path& path,
    const std::optional<std::uint64_t>& maximum_bytes) {
  std::error_code file_error;
  const std::uint64_t file_size = std::filesystem::file_size(path, file_error);
  if (file_error) {
    return std::unexpected("Unable to read the published JPEG for quality analysis: " +
                           file_error.message());
  }
  if (file_size > std::numeric_limits<std::size_t>::max() ||
      file_size > static_cast<std::uint64_t>(
                      std::numeric_limits<std::streamsize>::max())) {
    return std::unexpected(
        "The published JPEG is too large for quality analysis.");
  }
  if (maximum_bytes.has_value() && file_size > *maximum_bytes) {
    return std::unexpected(
        "The published JPEG bytes exceed the remaining quality analysis memory budget.");
  }

  try {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
      return std::unexpected(
          "Unable to open the published JPEG for quality analysis.");
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(file_size));
    if (!bytes.empty()) {
      input.read(reinterpret_cast<char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
      if (input.gcount() != static_cast<std::streamsize>(bytes.size())) {
        return std::unexpected(
            "The published JPEG changed or could not be read completely for quality analysis.");
      }
    }
    return bytes;
  } catch (const std::bad_alloc&) {
    return std::unexpected(
        "Not enough memory to read the published JPEG for quality analysis.");
  } catch (const std::exception& exception) {
    return std::unexpected("Unable to read the published JPEG for quality analysis: " +
                           std::string(exception.what()));
  }
}

[[nodiscard]] IccComparisonReport icc_comparison_report(
    const jpegtool::IccProfileComparison& comparison) {
  return IccComparisonReport{
      .status = icc_status_name(comparison.status),
      .left_unavailable_reason = comparison.left_unavailable_reason,
      .right_unavailable_reason = comparison.right_unavailable_reason,
  };
}

[[nodiscard]] CompareReport make_compare_report(
    const LoadedJpeg& left, const LoadedJpeg& right,
    const jpegtool::CoefficientComparison& comparison,
    std::optional<jpegtool::DirectionTransform> transform) {
  CompareReport report{
      .left = path_to_utf8(left.path),
      .right = path_to_utf8(right.path),
      .left_size = {left.image.info.width, left.image.info.height},
      .right_size = {right.image.info.width, right.image.info.height},
      .image_dimensions_match = comparison.image_dimensions_match,
      .direction_transform =
          transform.has_value()
              ? std::optional<std::string>(transform_name(*transform))
              : std::nullopt,
      .icc_profile = icc_comparison_report(comparison.icc_profile),
  };
  report.components.reserve(comparison.components.size());
  for (const auto& component : comparison.components) {
    ComponentComparisonReport item{
        .component_id = component.component_id,
        .coefficients_comparable = component.coefficients_comparable,
        .differing_coefficient_count =
            component.differing_coefficient_count,
        .quantization_table = std::nullopt,
    };
    if (component.first_difference.has_value()) {
      const auto& difference = *component.first_difference;
      item.first_difference = FirstCoefficientDifferenceReport{
          .block_x = difference.block_x,
          .block_y = difference.block_y,
          .frequency_u = difference.frequency_u,
          .frequency_v = difference.frequency_v,
          .left_value = difference.left_value,
          .right_value = difference.right_value,
      };
    }
    item.incomparable_reasons.reserve(component.incomparable_reasons.size());
    for (const auto reason : component.incomparable_reasons) {
      item.incomparable_reasons.push_back(incomparable_reason_name(reason));
    }
    if (component.quantization_table.has_value()) {
      QuantizationComparisonReport table{
          .differing_entry_count =
              component.quantization_table->differing_entry_count,
          .first_difference = std::nullopt,
      };
      if (component.quantization_table->first_difference.has_value()) {
        const auto& difference =
            *component.quantization_table->first_difference;
        table.first_difference = FirstQuantizationDifferenceReport{
            .frequency_u = difference.frequency_u,
            .frequency_v = difference.frequency_v,
            .left_value = difference.left_value,
            .right_value = difference.right_value,
        };
      }
      item.quantization_table = std::move(table);
    }
    report.components.push_back(std::move(item));
  }
  return report;
}

[[nodiscard]] InfoReport make_info_report(
    const LoadedJpeg& loaded,
    const jpegtool::ExifOrientationMetadata& orientation) {
  const jpegtool::JpegImage& image = loaded.image;
  InfoReport report{
      .input = path_to_utf8(loaded.path),
      .input_bytes = loaded.bytes.size(),
      .stored_size = {image.info.width, image.info.height},
      .display_size = display_dimensions(image, orientation.orientation),
      .orientation = orientation.orientation,
      .orientation_present = orientation.orientation_present,
      .sampling = sampling_name(image.info.sampling),
      .encoding = encoding_name(image.info.encoding),
      .icc_profile = summarize_icc(image),
  };

  report.components.reserve(image.components.size());
  for (const jpegtool::JpegComponent& component : image.components) {
    ComponentInfoReport item{
        .id = component.component_id,
        .sampling_factor = {component.horizontal_sampling_factor,
                            component.vertical_sampling_factor},
        .sample_width = component.sample_width,
        .sample_height = component.sample_height,
        .block_columns = component.block_columns,
        .block_rows = component.block_rows,
        .quantization_table_id = component.quantization_table_id,
    };
    if (component.quantization_table_id < image.quantization_tables.size() &&
        image.quantization_tables[component.quantization_table_id].has_value()) {
      item.quantization_table =
          image.quantization_tables[component.quantization_table_id]->values;
    }
    report.components.push_back(std::move(item));
  }

  constexpr std::array<jpegtool::DirectionTransform, 8> transforms{
      jpegtool::DirectionTransform::identity,
      jpegtool::DirectionTransform::flip_horizontal,
      jpegtool::DirectionTransform::rotate_180,
      jpegtool::DirectionTransform::flip_vertical,
      jpegtool::DirectionTransform::transpose,
      jpegtool::DirectionTransform::rotate_90_cw,
      jpegtool::DirectionTransform::transverse,
      jpegtool::DirectionTransform::rotate_270_cw,
  };
  for (const auto transform : transforms) {
    const jpegtool::DirectionRequest request{
        .reference = jpegtool::DirectionReference::stored,
        .operations = {transform},
    };
    auto plan = jpegtool::plan_direction_transform(image, request);
    if (!plan) {
      report.perfect_transforms.push_back(TransformCapabilityReport{
          .transform = transform_name(transform),
          .executable = false,
          .output_size = std::nullopt,
          .reason = plan.error().message,
      });
      continue;
    }
    report.perfect_transforms.push_back(TransformCapabilityReport{
        .transform = transform_name(transform),
        .executable = true,
        .output_size =
            DimensionsReport{plan->output_width, plan->output_height},
        .reason = std::nullopt,
    });
  }

  auto metadata = jpegtool::prepare_metadata_for_write(image, image);
  if (!metadata) {
    report.metadata_warnings.push_back(
        "Metadata check: " + metadata.error().message);
  } else {
    for (const auto& warning : metadata->warnings) {
      report.metadata_warnings.push_back(warning.message);
    }
  }
  if (report.icc_profile.status == "invalid") {
    report.metadata_warnings.emplace_back(
        "ICC profile fragments are incomplete or inconsistent.");
  }
  return report;
}

[[nodiscard]] std::filesystem::path automatic_output_path(
    const std::filesystem::path& input,
    const CommandLine& command_line,
    jpegtool::DirectionTransform transform,
    bool direction_requested) {
  std::string suffix;
  if (direction_requested) {
    if (command_line.auto_orient && command_line.operations.empty()) {
      suffix = "_oriented";
    } else {
      suffix = transform_suffix(transform);
    }
  } else if (command_line.subsampling_used && !command_line.optimize) {
    suffix = "_420";
  } else {
    suffix = "_optimized";
  }
  if (command_line.subsampling_used && suffix != "_420") {
    suffix += "_420";
  }
  const std::string filename =
      path_to_utf8(input.stem()) + suffix + path_to_utf8(input.extension());
  return input.parent_path() / path_from_utf8(filename);
}

[[nodiscard]] jpegtool::JpegScanMode scan_mode(
    const std::string& value) {
  if (value == "sequential") {
    return jpegtool::JpegScanMode::sequential;
  }
  if (value == "progressive") {
    return jpegtool::JpegScanMode::progressive;
  }
  return jpegtool::JpegScanMode::preserve;
}

[[nodiscard]] std::string output_encoding_name(
    const CommandLine& command_line, const jpegtool::JpegImage& source) {
  if (command_line.encoding == "sequential") {
    return "baseline";
  }
  if (command_line.encoding == "progressive") {
    return "progressive";
  }
  return encoding_name(source.info.encoding);
}

[[nodiscard]] int emit_failure(
    const CliFailure& error, bool json,
    const std::shared_ptr<spdlog::logger>& logger) {
  if (logger) {
    logger->error("{}", error.message);
  } else {
    cli_stderr() << "error: " << error.message << '\n';
  }
  if (json) {
    const ErrorReport report{
        .mode = error.mode,
        .exit_code = error.exit_code,
        .message = error.message,
    };
    if (!write_json(report)) {
      cli_stderr() << "error: unable to serialize the error report as JSON\n";
      return static_cast<int>(ExitCode::encoding_or_verification);
    }
  }
  return error.exit_code;
}

[[nodiscard]] std::optional<CliFailure> validate_mode(
    const CommandLine& command_line) {
  const bool direction_requested =
      command_line.auto_orient || !command_line.operations.empty();
  if (!command_line.subsampling_used &&
      (command_line.chroma_filter_used || command_line.chroma_quality_used)) {
    return failure(ExitCode::invalid_arguments, "arguments",
                   "--filter and --chroma-quality require --subsampling 420.");
  }
  if (command_line.info && command_line.compare_path.has_value()) {
    return failure(ExitCode::invalid_arguments, "arguments",
                   "--info and --compare cannot be used together.");
  }
  if (command_line.auto_orient && command_line.orientation == "stored") {
    return failure(ExitCode::invalid_arguments, "arguments",
                   "--auto-orient requires the display reference.");
  }

    if (command_line.filter_experiment) {
      if (command_line.info || command_line.compare_path.has_value() ||
          command_line.optimize || direction_requested ||
          command_line.subsampling_used || command_line.chroma_filter_used ||
          command_line.chroma_quality_used || command_line.output_used ||
          command_line.encoding_used || command_line.overwrite ||
          command_line.preserve_timestamps || command_line.verify_used ||
          command_line.no_verify_used || command_line.analyze_quality) {
        return failure(
            ExitCode::invalid_arguments, "filter_experiment",
            "--filter-experiment is a standalone no-output analysis mode.");
      }
      return std::nullopt;
    }

  if (command_line.info) {
    if (command_line.optimize || direction_requested ||
        command_line.subsampling_used || command_line.chroma_filter_used ||
          command_line.chroma_quality_used || command_line.analyze_quality ||
        command_line.output_used || command_line.encoding_used ||
        command_line.overwrite || command_line.preserve_timestamps ||
        command_line.verify_used || command_line.no_verify_used) {
      return failure(ExitCode::invalid_arguments, "info",
                     "--info accepts read-only reporting options only.");
    }
    return std::nullopt;
  }

  if (command_line.compare_path.has_value()) {
    if (command_line.optimize || command_line.auto_orient ||
        command_line.subsampling_used || command_line.chroma_filter_used ||
          command_line.chroma_quality_used || command_line.analyze_quality ||
        command_line.output_used || command_line.encoding_used ||
        command_line.overwrite || command_line.preserve_timestamps ||
        command_line.verify_used || command_line.no_verify_used) {
      return failure(ExitCode::invalid_arguments, "compare",
                     "--compare accepts only direction alignment and reporting options.");
    }
    return std::nullopt;
  }

  if (!command_line.optimize && !direction_requested &&
      !command_line.subsampling_used &&
      !(command_line.batch_redundant_subsampling_skipped &&
        (command_line.encoding_used || command_line.analyze_quality))) {
    return failure(ExitCode::invalid_arguments, "process",
                   "Processing requires --optimize or a direction operation.");
  }
  return std::nullopt;
}

[[nodiscard]] int run_info(
    const CommandLine& command_line,
    const std::optional<std::uint64_t>& memory_limit_bytes,
    const std::shared_ptr<spdlog::logger>& logger) {
  const auto input_path = path_from_utf8(command_line.input);
  auto loaded = load_jpeg(input_path, memory_limit_bytes, 0, "info");
  if (!loaded) {
    return emit_failure(loaded.error(), command_line.json, logger);
  }
  const auto orientation =
      jpegtool::read_exif_orientation_metadata(loaded->image);
  if (!orientation) {
    return emit_failure(
        failure(ExitCode::unsupported_input, "info",
                "Unable to read EXIF orientation: " +
                    orientation.error().message),
        command_line.json, logger);
  }

  InfoReport report = make_info_report(*loaded, *orientation);
  if (logger) {
    logger->info("Read JPEG information for {} ({} x {}).",
                 path_to_utf8(loaded->path), loaded->image.info.width,
                 loaded->image.info.height);
    for (const std::string& warning : report.metadata_warnings) {
      logger->warn("{}", warning);
    }
  }
  if (command_line.json) {
    if (!write_json(report)) {
      return emit_failure(
          failure(ExitCode::encoding_or_verification, "info",
                  "Unable to serialize the info report as JSON."),
          false, logger);
    }
    return static_cast<int>(ExitCode::success);
  }

  cli_stdout() << "JPEG info: " << report.input << '\n'
            << "Bytes: " << report.input_bytes << '\n'
            << "Stored: " << report.stored_size.width << " x "
            << report.stored_size.height << "; display: "
            << report.display_size.width << " x "
            << report.display_size.height << '\n'
            << "Sampling: " << report.sampling << "; encoding: "
            << report.encoding << "; EXIF orientation: "
            << report.orientation
            << (report.orientation_present ? " (present)" : " (default)")
            << '\n';
  for (const ComponentInfoReport& component : report.components) {
    cli_stdout() << "Component " << static_cast<unsigned>(component.id)
              << ": sampling "
              << static_cast<unsigned>(component.sampling_factor[0]) << 'x'
              << static_cast<unsigned>(component.sampling_factor[1])
              << ", sample grid " << component.sample_width << " x "
              << component.sample_height << ", blocks "
              << component.block_columns << " x " << component.block_rows
              << ", quantization table "
              << static_cast<unsigned>(component.quantization_table_id)
              << '\n';
  }
  cli_stdout() << "ICC profile: " << report.icc_profile.status << " ("
            << report.icc_profile.fragment_count << " fragments, "
            << report.icc_profile.payload_bytes << " payload bytes)\n";
  std::vector<std::string> executable_transforms;
  for (const auto& transform : report.perfect_transforms) {
    if (transform.executable) {
      executable_transforms.push_back(transform.transform);
    }
  }
  cli_stdout() << "Perfect transforms: "
            << (executable_transforms.empty()
                    ? "none"
                    : join_strings(executable_transforms, ", "))
            << '\n';
  for (const auto& warning : report.metadata_warnings) {
    cli_stdout() << "Warning: " << warning << '\n';
  }
  return static_cast<int>(ExitCode::success);
}

[[nodiscard]] int run_compare(
    const CommandLine& command_line,
    const std::optional<std::uint64_t>& memory_limit_bytes,
    const std::shared_ptr<spdlog::logger>& logger) {
  const auto left_path = path_from_utf8(command_line.input);
  const auto right_path = path_from_utf8(*command_line.compare_path);
  auto left = load_jpeg(left_path, memory_limit_bytes, 0, "compare");
  if (!left) {
    return emit_failure(left.error(), command_line.json, logger);
  }

  std::uint64_t held_bytes = left->bytes.size();
  if (memory_limit_bytes.has_value()) {
    auto left_memory = image_memory_bytes(left->image);
    if (!left_memory ||
        *left_memory > std::numeric_limits<std::uint64_t>::max() -
                           held_bytes) {
      return emit_failure(
          failure(ExitCode::file_or_resource, "compare",
                  "The coefficient comparison memory estimate overflowed."),
          command_line.json, logger);
    }
    held_bytes += *left_memory;
  }
  auto right = load_jpeg(right_path, memory_limit_bytes, held_bytes, "compare");
  if (!right) {
    return emit_failure(right.error(), command_line.json, logger);
  }

  const bool direction_requested = !command_line.operations.empty();
  const jpegtool::DirectionRequest direction_request{
      .reference = command_line.orientation == "stored"
                      ? jpegtool::DirectionReference::stored
                      : jpegtool::DirectionReference::display,
      .operations = command_line.operations,
  };
  std::optional<jpegtool::DirectionTransform> planned_transform;
  std::uint64_t aligned_image_bytes = 0;
  if (direction_requested) {
    auto direction_plan =
        jpegtool::plan_direction_transform(left->image, direction_request);
    if (!direction_plan) {
      return emit_failure(
          failure(static_cast<ExitCode>(direction_error_exit_code(
                      direction_plan.error().code)),
                  "compare", direction_plan.error().message),
          command_line.json, logger);
    }
    planned_transform = direction_plan->transform;
    auto image_bytes = image_memory_bytes(right->image);
    if (!image_bytes) {
      return emit_failure(
          failure(ExitCode::file_or_resource, "compare",
                  "The aligned image memory estimate overflowed."),
          command_line.json, logger);
    }
    aligned_image_bytes = *image_bytes;
  }

  auto memory_plan = plan_compare_memory(
      *left, *right, aligned_image_bytes, command_line.memory_limit_mib);
  if (!memory_plan) {
    return emit_failure(memory_plan.error(), command_line.json, logger);
  }

  std::expected<jpegtool::CoefficientComparison,
                jpegtool::CoefficientComparisonError>
      direct_comparison = std::unexpected(
          jpegtool::CoefficientComparisonError{});
  std::expected<jpegtool::CoefficientComparison,
                jpegtool::DirectionComparisonError>
      aligned_comparison = std::unexpected(
          jpegtool::DirectionComparisonError{});
  if (direction_requested) {
    aligned_comparison =
        jpegtool::compare_coefficients_after_inverse_transform(
            left->image, right->image, direction_request);
    if (!aligned_comparison) {
      if (aligned_comparison.error().transform_error.has_value()) {
        const auto& transform_error =
            *aligned_comparison.error().transform_error;
        return emit_failure(
            failure(static_cast<ExitCode>(direction_error_exit_code(
                        transform_error.code)),
                    "compare", transform_error.message),
            command_line.json, logger);
      }
      return emit_failure(
          failure(ExitCode::unsupported_input, "compare",
                  aligned_comparison.error().comparison_error->message),
          command_line.json, logger);
    }
  } else {
    direct_comparison =
        jpegtool::compare_coefficients(left->image, right->image);
    if (!direct_comparison) {
      return emit_failure(
          failure(ExitCode::unsupported_input, "compare",
                  direct_comparison.error().message),
          command_line.json, logger);
    }
  }

  const auto& comparison =
      direction_requested ? *aligned_comparison : *direct_comparison;
  CompareReport report =
      make_compare_report(*left, *right, comparison, planned_transform);
  if (logger) {
    logger->info("Compared {} with {}.", path_to_utf8(left->path),
                 path_to_utf8(right->path));
    for (std::size_t index = 0; index < report.components.size(); ++index) {
      const auto& component = report.components[index];
      logger->debug("Component {} comparable: {}; differing coefficients: {}.",
                    component.component_id,
                    component.coefficients_comparable,
                    component.differing_coefficient_count
                        ? std::to_string(
                              *component.differing_coefficient_count)
                        : "unavailable");
    }
  }
  if (command_line.json) {
    if (!write_json(report)) {
      return emit_failure(
          failure(ExitCode::encoding_or_verification, "compare",
                  "Unable to serialize the comparison report as JSON."),
          false, logger);
    }
    return static_cast<int>(ExitCode::success);
  }

  std::cout << "JPEG coefficient comparison: " << report.left << " vs "
            << report.right << '\n';
  for (const auto& component : report.components) {
    std::cout << "Component " << static_cast<unsigned>(component.component_id)
              << ": ";
    if (!component.differing_coefficient_count.has_value()) {
      std::cout << "not directly comparable";
      if (!component.incomparable_reasons.empty()) {
        std::cout << " (" << component.incomparable_reasons.front() << ')';
      }
    } else {
      std::cout << *component.differing_coefficient_count
                << " differing coefficients";
    }
    if (component.quantization_table.has_value()) {
      std::cout << "; " << component.quantization_table->differing_entry_count
                << " differing quantization entries";
    }
    std::cout << '\n';
    if (component.first_difference.has_value()) {
      const auto& difference = *component.first_difference;
      std::cout << "  First coefficient difference: block ("
                << difference.block_x << ", " << difference.block_y
                << "), frequency ("
                << static_cast<unsigned>(difference.frequency_u) << ", "
                << static_cast<unsigned>(difference.frequency_v) << "), "
                << difference.left_value << " vs " << difference.right_value
                << '\n';
    }
  }
  std::cout << "ICC profile: " << report.icc_profile.status << '\n';
  return static_cast<int>(ExitCode::success);
}

[[nodiscard]] int run_process(
    const CommandLine& command_line,
    const std::optional<std::uint64_t>& memory_limit_bytes,
    const std::shared_ptr<spdlog::logger>& logger) {
  constexpr double kAutoChromaRmseSlack = 0.25;
  constexpr double kAutoChromaBlockMaxSlack = 2.0;
  constexpr double kAutoChromaSampleErrorIncrementLimit = 3.0;
  ScopedStageTimer total_timer(logger, "process_total_after_cli_validation");
  const std::filesystem::path requested_input =
      path_from_utf8(command_line.input);
  ScopedStageTimer capture_timer(logger, "input_snapshot");
  auto captured = jpegtool::capture_publish_input(requested_input);
  if (!captured) {
    return emit_failure(
        CliFailure{publish_error_exit_code(captured.error()), "process",
                   captured.error().message},
        command_line.json, logger);
  }
  capture_timer.finish();

  ScopedStageTimer coefficient_read_timer(logger, "jpeg_coefficient_read");
  auto loaded =
      load_jpeg(captured->path, memory_limit_bytes, 0, "process");
  if (!loaded) {
    return emit_failure(loaded.error(), command_line.json, logger);
  }
  coefficient_read_timer.finish();
  if (command_line.subsampling_used &&
      loaded->image.info.sampling != jpegtool::JpegSampling::yuv444) {
    return emit_failure(
        failure(ExitCode::invalid_arguments, "process",
                "The input is already 4:2:0; a second chroma downsampling is not allowed."),
        command_line.json, logger);
  }
  const bool auto_chroma = command_line.subsampling_used &&
                           !command_line.fixed_chroma_quality.has_value();
  const bool direction_requested =
      command_line.auto_orient || !command_line.operations.empty();
  const jpegtool::DirectionRequest direction_request{
      .reference = command_line.orientation == "stored"
                      ? jpegtool::DirectionReference::stored
                      : jpegtool::DirectionReference::display,
      .operations = command_line.operations,
  };

  std::optional<jpegtool::DirectionTransformPlan> direction_plan;
  if (direction_requested) {
    ScopedStageTimer direction_plan_timer(logger, "direction_plan");
    auto planned =
        jpegtool::plan_direction_transform(loaded->image, direction_request);
    if (!planned) {
      return emit_failure(
          failure(static_cast<ExitCode>(direction_error_exit_code(
                      planned.error().code)),
                  "process", planned.error().message),
          command_line.json, logger);
    }
    direction_plan = *planned;
  }

  const std::uint64_t target_image_estimate =
      image_memory_bytes(loaded->image).value_or(0);
  const std::uint32_t output_width =
      direction_plan.has_value() ? direction_plan->output_width
                                 : loaded->image.info.width;
  const std::uint32_t output_height =
      direction_plan.has_value() ? direction_plan->output_height
                                 : loaded->image.info.height;
  std::uint64_t chroma_workspace_estimate = 0;
  if (command_line.subsampling_used) {
    const std::uint32_t chroma_source_width =
        direction_plan.has_value() ? direction_plan->output_width
                                   : loaded->image.info.width;
    const jpegtool::ChromaFilter filter =
        command_line.chroma_filter == "box" ? jpegtool::ChromaFilter::box
                                              : jpegtool::ChromaFilter::lanczos3;
    auto workspace =
        jpegtool::chroma_workspace_memory_bytes(chroma_source_width, filter);
    if (!workspace) {
      return emit_failure(
          failure(ExitCode::file_or_resource, "process",
                  workspace.error().message),
          command_line.json, logger);
    }
    chroma_workspace_estimate = *workspace;
  }
  auto memory_plan = plan_process_memory(
      *loaded, target_image_estimate, output_width, output_height,
      direction_requested, command_line.subsampling_used, auto_chroma,
      command_line.verify, command_line.analyze_quality,
      chroma_workspace_estimate, command_line.memory_limit_mib);
  if (!memory_plan) {
    return emit_failure(memory_plan.error(), command_line.json, logger);
  }

  std::optional<jpegtool::JpegImage> transformed_storage;
  const jpegtool::JpegImage* transformed_image = &loaded->image;
  if (direction_plan.has_value()) {
    ScopedStageTimer transform_timer(logger, "direction_transform");
    auto transformed =
        jpegtool::apply_direction_transform(loaded->image, *direction_plan);
    if (!transformed) {
      return emit_failure(
          failure(static_cast<ExitCode>(direction_error_exit_code(
                      transformed.error().code)),
                  "process", transformed.error().message),
          command_line.json, logger);
    }
    transformed_storage.emplace(std::move(*transformed));
    transformed_image = &*transformed_storage;
  }

  const jpegtool::MetadataTransformRequest metadata_request{
      .direction = direction_plan.has_value()
                       ? direction_plan->transform
                       : jpegtool::DirectionTransform::identity,
      .chroma_resampled = command_line.subsampling_used,
      .normalize_orientation = direction_requested,
  };
  const jpegtool::JpegWriteOptions write_options{
      .scan_mode = scan_mode(command_line.encoding),
  };

  std::optional<jpegtool::JpegImage> chroma_storage;
  const jpegtool::JpegImage* process_image = transformed_image;
  std::optional<jpegtool::ChromaQuantizationBasis> auto_chroma_basis;
  std::vector<jpegtool::AutoChromaCandidatePair> auto_chroma_pairs;
  std::vector<jpegtool::AutoChromaTrialResult> auto_chroma_trials;
  std::optional<jpegtool::AutoChromaSelection> auto_chroma_selection;
  std::optional<std::uint64_t> expected_final_encoded_bytes;
  if (command_line.subsampling_used) {
    const jpegtool::ChromaFilter filter =
        command_line.chroma_filter == "box" ? jpegtool::ChromaFilter::box
                                              : jpegtool::ChromaFilter::lanczos3;
    if (auto_chroma) {
      if (logger) {
        logger->debug(
            "Auto chroma calibrated quality limits: RMSE slack {}, block maximum error increment {}, sample increment T={}.",
            kAutoChromaRmseSlack, kAutoChromaBlockMaxSlack,
            kAutoChromaSampleErrorIncrementLimit);
      }

      ScopedStageTimer basis_timer(logger, "chroma_idct_filter_dct_basis");
      auto basis =
          jpegtool::make_chroma_quantization_basis(*transformed_image, filter);
      if (!basis) {
        const ExitCode code =
            basis.error().code ==
                    jpegtool::ChromaConversionErrorCode::allocation_failure
                ? ExitCode::file_or_resource
                : ExitCode::encoding_or_verification;
        return emit_failure(
            failure(code, "process", basis.error().message),
            command_line.json, logger);
      }
      basis_timer.finish();
      if (logger) {
        logger->info("Stage timing: chroma_source_idct = {:.3f} ms.",
                     basis->phase_timings.source_idct_ms);
        logger->info("Stage timing: chroma_horizontal_filter = {:.3f} ms.",
                     basis->phase_timings.horizontal_filter_ms);
        logger->info("Stage timing: chroma_vertical_filter = {:.3f} ms.",
                     basis->phase_timings.vertical_filter_ms);
        logger->info(
            "Stage timing: chroma_target_dct_and_basis_overhead = {:.3f} ms.",
            basis->phase_timings.target_dct_and_basis_overhead_ms);
        logger->info("Stage timing: chroma_basis_internal_total = {:.3f} ms.",
                     basis->phase_timings.basis_total_ms);
      }
      auto_chroma_basis.emplace(std::move(*basis));

      std::array<jpegtool::JpegQuantizationTable, 2> source_chroma_tables;
      for (std::size_t chroma_index = 0; chroma_index < 2; ++chroma_index) {
        const jpegtool::JpegComponent& component =
            transformed_image->components[chroma_index + 1];
        if (component.quantization_table_id >=
                transformed_image->quantization_tables.size() ||
            !transformed_image
                 ->quantization_tables[component.quantization_table_id]
                 .has_value()) {
          return emit_failure(
              failure(ExitCode::unsupported_input, "process",
                      "A source chroma component references a missing quantization table."),
              command_line.json, logger);
        }
        source_chroma_tables[chroma_index] =
            *transformed_image
                 ->quantization_tables[component.quantization_table_id];
      }

      const jpegtool::ChromaCandidateSearchLimits search_limits{
          .rmse_slack = kAutoChromaRmseSlack,
          .block_max_slack = kAutoChromaBlockMaxSlack,
          .sample_error_increment_limit =
              kAutoChromaSampleErrorIncrementLimit,
      };
      ScopedStageTimer candidate_search_timer(
          logger, "chroma_candidate_search_and_error_metrics");
      auto candidate_search = jpegtool::search_chroma_candidates(
          *auto_chroma_basis, source_chroma_tables, search_limits);
      if (!candidate_search) {
        const ExitCode code =
            candidate_search.error().code ==
                    jpegtool::ChromaCandidateSearchErrorCode::allocation_failure
                ? ExitCode::file_or_resource
                : ExitCode::encoding_or_verification;
        return emit_failure(
            failure(code, "process", candidate_search.error().message),
            command_line.json, logger);
      }
      candidate_search_timer.finish();
      if (logger) {
        constexpr std::array<std::string_view, 2> component_names{"Cb", "Cr"};
        for (std::size_t component_index = 0; component_index < 2;
             ++component_index) {
          const auto& component_search =
              candidate_search->components[component_index];
          for (std::size_t candidate_index = 0;
               candidate_index < component_search.candidates.size();
               ++candidate_index) {
            const auto& candidate =
                component_search.candidates[candidate_index];
            std::string reason = candidate.qualifies ? "qualifies" : "rejected:";
            if (!candidate.qualifies) {
              bool has_reason = false;
              if (candidate.metrics.rmse >
                  candidate.metrics.q100_rmse + kAutoChromaRmseSlack) {
                reason += " RMSE exceeds Q100 + 0.25;";
                has_reason = true;
              }
              if (candidate.metrics.maximum_block_error_increment >
                  kAutoChromaBlockMaxSlack) {
                reason += " block maximum error increment exceeds 2.0;";
                has_reason = true;
              }
              if (candidate.metrics.maximum_sample_error_increment >
                  kAutoChromaSampleErrorIncrementLimit) {
                reason += " sample error increment exceeds calibrated T=3.0 (ticket 17);";
                has_reason = true;
              }
              if (!has_reason) {
                reason += " candidate failed the configured quality limits;";
              }
            }
            logger->debug(
                "Auto {} component candidate {} {}: RMSE {}, block increment {}, sample increment {}.",
                component_names[component_index], candidate_index, reason,
                candidate.metrics.rmse,
                candidate.metrics.maximum_block_error_increment,
                candidate.metrics.maximum_sample_error_increment);
          }
        }
      }

      auto pairs = jpegtool::generate_auto_chroma_candidate_pairs(
          *auto_chroma_basis, *candidate_search);
      if (!pairs) {
        const ExitCode code =
            pairs.error().code ==
                    jpegtool::AutoChromaErrorCode::allocation_failure
                ? ExitCode::file_or_resource
                : ExitCode::encoding_or_verification;
        return emit_failure(
            failure(code, "process", pairs.error().message),
            command_line.json, logger);
      }
      auto_chroma_pairs = std::move(*pairs);
      auto trial_plan = jpegtool::plan_auto_chroma_trials(auto_chroma_pairs);
      if (!trial_plan) {
        return emit_failure(
            failure(ExitCode::encoding_or_verification, "process",
                    trial_plan.error().message),
            command_line.json, logger);
      }

      const auto q100_pair = std::find_if(
          auto_chroma_pairs.begin(), auto_chroma_pairs.end(),
          [](const jpegtool::AutoChromaCandidatePair& pair) {
            return pair.is_q100;
          });
      if (q100_pair == auto_chroma_pairs.end()) {
        return emit_failure(
            failure(ExitCode::encoding_or_verification, "process",
                    "The auto chroma candidate set is missing Q100."),
            command_line.json, logger);
      }
      std::optional<jpegtool::MetadataPreparation> metadata_prepared;
      {
        auto q100_image = jpegtool::make_auto_chroma_candidate_image(
            *transformed_image, *auto_chroma_basis, *q100_pair);
        if (!q100_image) {
          return emit_failure(
              failure(ExitCode::encoding_or_verification, "process",
                      q100_image.error().message),
              command_line.json, logger);
        }
        auto prepared = jpegtool::prepare_metadata_for_write(
            loaded->image, *q100_image, metadata_request);
        if (!prepared) {
          return emit_failure(
              failure(ExitCode::encoding_or_verification, "process",
                      "Metadata preflight failed: " +
                          prepared.error().message),
              command_line.json, logger);
        }
        metadata_prepared.emplace(std::move(*prepared));
      }

      ScopedStageTimer trial_encode_timer(logger, "chroma_trial_encoding_total");
      auto_chroma_trials.reserve(trial_plan->size());
      for (const std::size_t pair_index : *trial_plan) {
        auto candidate_image = jpegtool::make_auto_chroma_candidate_image(
            metadata_prepared->image, *auto_chroma_basis,
            auto_chroma_pairs[pair_index]);
        if (!candidate_image) {
          return emit_failure(
              failure(ExitCode::encoding_or_verification, "process",
                      candidate_image.error().message),
              command_line.json, logger);
        }
        auto byte_count = jpegtool::count_jpeg_coefficients(
            *candidate_image, write_options);
        if (!byte_count) {
          return emit_failure(
              failure(ExitCode::encoding_or_verification, "process",
                      "Auto chroma trial encoding failed: " +
                          byte_count.error().message),
              command_line.json, logger);
        }
        auto_chroma_trials.push_back(jpegtool::AutoChromaTrialResult{
            .pair_index = pair_index,
            .encoded_bytes = *byte_count,
        });
      }
      trial_encode_timer.finish();

      auto selection = jpegtool::select_auto_chroma_candidate(
          auto_chroma_pairs, auto_chroma_trials);
      if (!selection) {
        return emit_failure(
            failure(ExitCode::encoding_or_verification, "process",
                    selection.error().message),
            command_line.json, logger);
      }
      auto_chroma_selection.emplace(std::move(*selection));
      const auto selected_trial = std::find_if(
          auto_chroma_trials.begin(), auto_chroma_trials.end(),
          [&](const jpegtool::AutoChromaTrialResult& trial) {
            return trial.pair_index == auto_chroma_selection->pair_index;
          });
      if (selected_trial == auto_chroma_trials.end()) {
        return emit_failure(
            failure(ExitCode::encoding_or_verification, "process",
                    "The selected auto chroma pair has no completed trial."),
            command_line.json, logger);
      }
      expected_final_encoded_bytes = selected_trial->encoded_bytes;
      auto final_candidate = jpegtool::make_auto_chroma_candidate_image(
          *transformed_image, *auto_chroma_basis,
          auto_chroma_pairs[auto_chroma_selection->pair_index]);
      if (!final_candidate) {
        return emit_failure(
            failure(ExitCode::encoding_or_verification, "process",
                    final_candidate.error().message),
            command_line.json, logger);
      }
      chroma_storage.emplace(std::move(*final_candidate));
      process_image = &*chroma_storage;
    } else {
      ScopedStageTimer fixed_chroma_timer(logger,
                                          "fixed_chroma_idct_filter_dct_quantize");
      auto converted = jpegtool::downsample_chroma_to_420(
          *transformed_image,
          {.filter = filter,
           .quality = *command_line.fixed_chroma_quality});
      if (!converted) {
        const ExitCode code =
            converted.error().code ==
                    jpegtool::ChromaConversionErrorCode::allocation_failure
                ? ExitCode::file_or_resource
                : converted.error().code ==
                          jpegtool::ChromaConversionErrorCode::unsupported_sampling
                      ? ExitCode::unsupported_input
                      : ExitCode::encoding_or_verification;
        return emit_failure(
            failure(code, "process", converted.error().message),
            command_line.json, logger);
      }
      fixed_chroma_timer.finish();
      chroma_storage.emplace(std::move(*converted));
      process_image = &*chroma_storage;
    }
  }

  const std::filesystem::path output_path =
      command_line.output_path.has_value()
          ? path_from_utf8(*command_line.output_path)
          : automatic_output_path(
                captured->path, command_line,
                direction_plan.has_value()
                    ? direction_plan->transform
                    : jpegtool::DirectionTransform::identity,
                direction_requested);

  const jpegtool::PublishOptions publish_options{
      .verify = command_line.verify,
      .overwrite = command_line.overwrite,
      .preserve_timestamps = command_line.preserve_timestamps,
      .memory_limit_mib = command_line.memory_limit_mib,
  };

  if (logger) {
    logger->debug("Input: {}", path_to_utf8(loaded->path));
    for (const std::string& operation : operation_names(command_line.operations)) {
      logger->debug("Direction operation: {}", operation);
    }
    if (command_line.auto_orient) {
      logger->debug("Applying the stored EXIF orientation.");
    }
    if (auto_chroma) {
      logger->debug(
          "Auto chroma evaluated {} qualified table pairs with {} count-only trials; final encode follows.",
          auto_chroma_pairs.size(), auto_chroma_trials.size());
      for (std::size_t pair_index = 0;
           pair_index < auto_chroma_pairs.size(); ++pair_index) {
        const jpegtool::AutoChromaCandidatePair& pair =
            auto_chroma_pairs[pair_index];
        const auto trial = std::find_if(
            auto_chroma_trials.begin(), auto_chroma_trials.end(),
            [pair_index](const jpegtool::AutoChromaTrialResult& item) {
              return item.pair_index == pair_index;
            });
        std::string reason;
        if (trial == auto_chroma_trials.end()) {
          reason = "not trialed: outside the eight-trial cost budget";
        } else if (pair.is_q100) {
          reason = "Q100 baseline";
        } else if (trial->encoded_bytes >=
                   auto_chroma_selection->q100_bytes) {
          reason = "rejected: not strictly smaller than Q100";
        } else if (std::find(
                       auto_chroma_selection->volume_band_pair_indices.begin(),
                       auto_chroma_selection->volume_band_pair_indices.end(),
                       pair_index) ==
                   auto_chroma_selection->volume_band_pair_indices.end()) {
          reason = "rejected: outside the final 1% volume band";
        } else if (pair_index == auto_chroma_selection->pair_index) {
          reason = "selected by the five-key ranking";
        } else {
          reason = "inside the volume band; lower-ranked than the winner";
        }
        logger->debug(
            "Auto pair {} estimated entropy cost {}; measured bytes {}; {}.",
            pair.generation_order, pair.estimated_entropy_cost,
            trial == auto_chroma_trials.end()
                ? std::string("not measured")
                : std::to_string(trial->encoded_bytes),
            reason);
      }
    } else if (command_line.subsampling_used) {
      logger->debug("Downsampling chroma with {} at fixed quality {}.",
                    command_line.chroma_filter,
                    static_cast<unsigned>(*command_line.fixed_chroma_quality));
    }
    for (const jpegtool::MemoryStageEstimate& stage : memory_plan->stages) {
      logger->debug("Estimated {} stage: {} bytes.",
                    jpegtool::memory_stage_name(stage.stage),
                    stage.estimated_memory_bytes);
    }
    logger->debug("Estimated processing peak: {} bytes at {} stage.",
                  memory_plan->peak_memory_bytes,
                  memory_plan->peak_stage.has_value()
                      ? jpegtool::memory_stage_name(*memory_plan->peak_stage)
                      : std::string_view{"unknown"});
  }

  ScopedStageTimer final_encode_verify_timer(
      logger, "final_encode_readback_verify_and_publish");
  auto published = jpegtool::write_and_publish_jpeg(
      *captured, output_path, loaded->image, *process_image,
      metadata_request, write_options, publish_options,
      expected_final_encoded_bytes);
  if (!published) {
    return emit_failure(
        CliFailure{publish_error_exit_code(published.error()), "process",
                   published.error().message},
        command_line.json, logger);
  }
  if (logger) {
    logger->info("Stage timing: final_encode = {:.3f} ms.",
                 published->final_encode_elapsed_ms);
    logger->info("Stage timing: readback_verification = {:.3f} ms.",
                 published->readback_verification_elapsed_ms);
    logger->info("Stage timing: staging_and_publish = {:.3f} ms.",
                 published->staging_and_publish_elapsed_ms);
  }
  final_encode_verify_timer.finish();

  std::optional<jpegtool::QualityAnalysisReport> quality_analysis;
  std::optional<std::string> quality_analysis_error;
  if (command_line.analyze_quality) {
    std::optional<std::uint64_t> analysis_memory_limit;
    if (memory_limit_bytes.has_value()) {
      analysis_memory_limit = *memory_limit_bytes;
    }

    auto output_bytes = read_published_jpeg_bytes(
        published->output_path, analysis_memory_limit);
    if (!output_bytes) {
      quality_analysis_error = output_bytes.error();
    } else {
        const jpegtool::QualityAnalysisOptions analysis_options{
            .input_transform =
                direction_plan.has_value()
                    ? direction_plan->transform
                    : jpegtool::DirectionTransform::identity,
            .local_region_size = 16,
            .worst_region_count = 5,
            .memory_limit_bytes = analysis_memory_limit,
        };
        auto analysis = jpegtool::analyze_jpeg_quality(
            loaded->bytes, *output_bytes, analysis_options);
        if (analysis) {
          quality_analysis.emplace(std::move(*analysis));
          if (command_line.subsampling_used) {
            const jpegtool::ChromaFilter filter =
                command_line.chroma_filter == "box"
                    ? jpegtool::ChromaFilter::box
                    : jpegtool::ChromaFilter::lanczos3;
            std::optional<jpegtool::ChromaQuantizationBasis> basis_storage;
            const jpegtool::ChromaQuantizationBasis* basis = nullptr;
            if (auto_chroma_basis.has_value()) {
              basis = &*auto_chroma_basis;
            } else {
              auto generated_basis = jpegtool::make_chroma_quantization_basis(
                  *transformed_image, filter);
              if (!generated_basis) {
                quality_analysis_error =
                    "Unable to calculate quantization-only chroma metrics: " +
                    generated_basis.error().message;
              } else {
                basis_storage.emplace(std::move(*generated_basis));
                basis = &*basis_storage;
              }
            }
            if (basis != nullptr) {
              jpegtool::QualityChromaQuantizationLoss quantization_loss;
              quantization_loss.reference =
                  "Selected and Q100 quantization RMSE against the same unquantized filtered 4:2:0 target plane; image-level Delta E 00 includes both sampling and quantization.";
              constexpr std::array<std::string_view, 2> component_names{
                  "Cb", "Cr"};
              bool metrics_valid = true;
              for (std::size_t component_index = 0;
                   component_index < component_names.size();
                   ++component_index) {
                const jpegtool::JpegComponent& component =
                    process_image->components[component_index + 1];
                if (component.quantization_table_id >=
                        process_image->quantization_tables.size() ||
                    !process_image
                         ->quantization_tables[component.quantization_table_id]
                         .has_value()) {
                  quality_analysis_error =
                      "Unable to find the selected " +
                      std::string(component_names[component_index]) +
                      " quantization table for quality analysis.";
                  metrics_valid = false;
                  break;
                }
                auto measured = jpegtool::measure_chroma_candidate_error(
                    basis->components[component_index],
                    *process_image->quantization_tables[
                        component.quantization_table_id]);
                if (!measured) {
                  quality_analysis_error =
                      "Unable to measure " +
                      std::string(component_names[component_index]) +
                      " quantization-only error: " + measured.error().message;
                  metrics_valid = false;
                  break;
                }
                const jpegtool::QualityChromaQuantizationMetrics metrics{
                    .selected_rmse_to_unquantized = measured->rmse,
                    .q100_rmse_to_unquantized = measured->q100_rmse,
                    .maximum_block_error_increment_vs_q100 =
                        measured->maximum_block_error_increment,
                    .maximum_sample_error_increment_vs_q100 =
                        measured->maximum_sample_error_increment,
                };
                if (component_index == 0) {
                  quantization_loss.cb = metrics;
                } else {
                  quantization_loss.cr = metrics;
                }
              }
              if (metrics_valid) {
                quality_analysis->chroma_quantization_loss =
                    std::move(quantization_loss);
              }
            }

            bool selected_q100 =
                command_line.fixed_chroma_quality.has_value() &&
                *command_line.fixed_chroma_quality == 100;
            if (auto_chroma_selection.has_value() &&
                auto_chroma_selection->pair_index < auto_chroma_pairs.size()) {
              selected_q100 =
                  auto_chroma_pairs[auto_chroma_selection->pair_index].is_q100;
            }
            if (selected_q100) {
              quality_analysis->q100_reference_delta_e00 =
                  quality_analysis->delta_e00;
            } else {
              auto q100_image = jpegtool::downsample_chroma_to_420(
                  *transformed_image,
                  {.filter = filter, .quality = 100});
              if (!q100_image) {
                if (!quality_analysis_error.has_value()) {
                  quality_analysis_error =
                      "Unable to construct the Q100 downsampling reference: " +
                      q100_image.error().message;
                }
              } else {
                auto q100_prepared = jpegtool::prepare_metadata_for_write(
                    loaded->image, *q100_image, metadata_request);
                if (!q100_prepared) {
                  if (!quality_analysis_error.has_value()) {
                    quality_analysis_error =
                        "Q100 reference metadata preflight failed: " +
                        q100_prepared.error().message;
                  }
                } else {
                  auto q100_bytes = jpegtool::write_jpeg_coefficients(
                      q100_prepared->image, write_options);
                  if (!q100_bytes) {
                    if (!quality_analysis_error.has_value()) {
                      quality_analysis_error =
                          "Q100 reference encoding failed: " +
                          q100_bytes.error().message;
                    }
                  } else {
                    std::optional<std::uint64_t> q100_analysis_limit =
                        analysis_memory_limit;
                    bool q100_memory_available = true;
                    if (q100_analysis_limit.has_value()) {
                      if (q100_bytes->size() > *q100_analysis_limit) {
                        q100_memory_available = false;
                      } else {
                        *q100_analysis_limit -= q100_bytes->size();
                      }
                    }
                    if (!q100_memory_available) {
                      if (!quality_analysis_error.has_value()) {
                        quality_analysis_error =
                            "The remaining memory budget cannot hold the Q100 reference JPEG.";
                      }
                    } else {
                      jpegtool::QualityAnalysisOptions q100_options =
                          analysis_options;
                      q100_options.memory_limit_bytes = q100_analysis_limit;
                      auto q100_analysis = jpegtool::analyze_jpeg_quality(
                          loaded->bytes, *q100_bytes, q100_options);
                      if (q100_analysis) {
                        quality_analysis->q100_reference_delta_e00 =
                            q100_analysis->delta_e00;
                      } else if (!quality_analysis_error.has_value()) {
                        quality_analysis_error =
                            "Q100 reference quality analysis failed: " +
                            q100_analysis.error().message;
                      }
                    }
                  }
                }
              }
            }
          }
        } else {
          quality_analysis_error = analysis.error().message;
          if (analysis.error().estimated_memory_bytes != 0) {
            *quality_analysis_error += " Estimated workspace: ";
            *quality_analysis_error +=
                std::to_string(analysis.error().estimated_memory_bytes);
            *quality_analysis_error += " bytes.";
          }
        }
    }
    if (quality_analysis_error.has_value()) {
      const std::string warning =
          "Quality analysis warning: " + *quality_analysis_error +
          " The published JPEG is unchanged.";
      published->warnings.push_back(warning);
      if (logger) {
        logger->warn("{}", warning);
      }
    }
  }

  const auto orientation =
      jpegtool::read_exif_orientation_metadata(*process_image);
  const std::uint16_t output_orientation =
      direction_requested ? 1 : (orientation ? orientation->orientation : 1);
  const std::int64_t input_size =
      static_cast<std::int64_t>(loaded->bytes.size());
  const std::int64_t output_size =
      static_cast<std::int64_t>(published->bytes_written);
  ProcessReport report{
      .input = path_to_utf8(loaded->path),
      .output = path_to_utf8(published->output_path),
      .input_size = {loaded->image.info.width, loaded->image.info.height},
      .output_size = {process_image->info.width, process_image->info.height},
      .input_bytes = loaded->bytes.size(),
      .output_bytes = published->bytes_written,
      .size_change_bytes = output_size - input_size,
      .input_sampling = sampling_name(loaded->image.info.sampling),
      .output_sampling = sampling_name(process_image->info.sampling),
      .chroma_filter = command_line.subsampling_used
                           ? std::optional<std::string>{command_line.chroma_filter}
                           : std::nullopt,
      .chroma_quality = command_line.fixed_chroma_quality,
      .chroma_quality_mode =
          command_line.subsampling_used
              ? std::optional<std::string>{auto_chroma ? "auto" : "fixed"}
              : std::nullopt,
      .chroma_candidate_pairs = auto_chroma_pairs.size(),
      .chroma_trial_encodes =
          static_cast<std::uint32_t>(auto_chroma_trials.size()),
      .final_encodes = 1,
      .chroma_q100_bytes =
          auto_chroma_selection.has_value()
              ? std::optional<std::uint64_t>{auto_chroma_selection->q100_bytes}
              : std::nullopt,
      .chroma_minimum_measured_bytes =
          auto_chroma_selection.has_value()
              ? std::optional<std::uint64_t>{
                    auto_chroma_selection->minimum_measured_bytes}
              : std::nullopt,
      .chroma_rmse_slack =
          auto_chroma ? std::optional<double>{kAutoChromaRmseSlack}
                      : std::nullopt,
      .chroma_block_max_slack =
          auto_chroma ? std::optional<double>{kAutoChromaBlockMaxSlack}
                      : std::nullopt,
      .chroma_sample_error_increment_limit =
          auto_chroma
              ? std::optional<double>{kAutoChromaSampleErrorIncrementLimit}
              : std::nullopt,
      .chroma_sample_error_increment_calibration_ticket =
          auto_chroma ? std::optional<std::uint8_t>{17} : std::nullopt,
      .encoding = output_encoding_name(command_line, loaded->image),
      .optimized = command_line.optimize,
      .auto_orient = command_line.auto_orient,
      .operations = operation_names(command_line.operations),
      .direction_transform =
          direction_plan.has_value()
              ? transform_name(direction_plan->transform)
              : "identity",
      .input_orientation =
          jpegtool::read_exif_orientation_metadata(loaded->image)
              .value_or(jpegtool::ExifOrientationMetadata{})
              .orientation,
      .output_orientation = output_orientation,
      .verification =
          published->verification == jpegtool::PublishVerification::verified
              ? "verified"
              : "skipped",
      .y_differing_coefficients =
          published->verification == jpegtool::PublishVerification::verified
              ? std::optional<std::uint64_t>(0)
              : std::nullopt,
      .estimated_memory_bytes = memory_plan->peak_memory_bytes,
      .memory_limit_bytes = memory_plan->memory_limit_bytes,
      .warnings = published->warnings,
      .quality_analysis = std::move(quality_analysis),
      .quality_analysis_error = std::move(quality_analysis_error),
  };
  if (logger) {
    logger->info("Published {} ({} bytes; verification {}).",
                 report.output, report.output_bytes, report.verification);
    for (const std::string& warning : report.warnings) {
      logger->warn("{}", warning);
    }
  }

  if (command_line.json) {
    if (!write_json(report)) {
      return emit_failure(
          failure(ExitCode::encoding_or_verification, "process",
                  "Unable to serialize the processing report as JSON."),
          false, logger);
    }
    return static_cast<int>(ExitCode::success);
  }

  cli_stdout() << "Wrote " << report.output << '\n'
            << "Dimensions: " << report.input_size.width << " x "
            << report.input_size.height << " -> " << report.output_size.width
            << " x " << report.output_size.height << '\n'
            << "Sampling: " << report.input_sampling << " -> "
            << report.output_sampling << "; encoding: " << report.encoding
            << '\n'
            << "Operations: "
            << (report.operations.empty() ? "none"
                                          : join_strings(report.operations, ", "))
            << "; composite transform: " << report.direction_transform << '\n'
            << "EXIF orientation: " << report.input_orientation << " -> "
            << report.output_orientation << '\n'
            << "Size: " << report.input_bytes << " -> " << report.output_bytes
            << " bytes (change " << report.size_change_bytes << ")\n"
            << "Verification: " << report.verification << "; estimated memory: "
            << report.estimated_memory_bytes << " bytes\n";
  if (report.chroma_filter.has_value()) {
    cli_stdout() << "Chroma conversion: 4:4:4 -> 4:2:0; filter "
              << *report.chroma_filter;
    if (report.chroma_quality_mode == "auto") {
      cli_stdout() << "; auto; candidate pairs "
                << report.chroma_candidate_pairs << "; count-only trials "
                << report.chroma_trial_encodes << "; final encodes "
                << report.final_encodes << '\n'
                << "Auto quality limits: RMSE slack "
                << *report.chroma_rmse_slack
                << "; block maximum error increment "
                << *report.chroma_block_max_slack
                << "; sample-error increment T "
                << *report.chroma_sample_error_increment_limit
                << " (calibrated in ticket "
                << static_cast<unsigned>(
                       *report.chroma_sample_error_increment_calibration_ticket)
                << ")\n";
    } else {
      cli_stdout() << "; fixed quality "
                << static_cast<unsigned>(*report.chroma_quality) << "; trial encodes "
                << report.chroma_trial_encodes << "; final encodes "
                << report.final_encodes << '\n';
    }
  }
  if (report.quality_analysis.has_value()) {
    const auto& quality = *report.quality_analysis;
    const auto psnr = [](const jpegtool::QualityPsnrMetric& metric) {
      return metric.decibels.has_value() ? std::to_string(*metric.decibels)
                                         : std::string{"infinite"};
    };
    cli_stdout() << "Quality analysis: mean/max Delta E 00 "
              << quality.delta_e00.mean << " / "
              << quality.delta_e00.maximum << "; Cb/Cr PSNR "
              << psnr(quality.channels.cb) << " / "
              << psnr(quality.channels.cr) << " dB; decoder "
              << quality.decoder << '\n';
    cli_stdout() << "Chroma overshoot beyond 3x3 input range: Cb above/below "
              << quality.chroma_overshoot.cb_above_local_max << " / "
              << quality.chroma_overshoot.cb_below_local_min
              << "; Cr above/below "
              << quality.chroma_overshoot.cr_above_local_max << " / "
              << quality.chroma_overshoot.cr_below_local_min << '\n';
    for (const auto& region : quality.worst_regions) {
      cli_stdout() << "Worst local region (" << region.x << ", " << region.y
                << ") " << region.width << " x " << region.height
                << ": mean/max Delta E 00 " << region.mean_delta_e00 << " / "
                << region.maximum_delta_e00 << '\n';
    }
  }
  for (const std::string& warning : report.warnings) {
    cli_stdout() << "Warning: " << warning << '\n';
  }
  return static_cast<int>(ExitCode::success);
}

[[nodiscard]] int run_filter_experiment(
    const CommandLine& command_line,
    const std::optional<std::uint64_t>& memory_limit_bytes,
    const std::shared_ptr<spdlog::logger>& logger) {
  auto loaded = load_jpeg(path_from_utf8(command_line.input),
                          memory_limit_bytes, 0, "filter_experiment");
  if (!loaded) {
    return emit_failure(loaded.error(), command_line.json, logger);
  }
  if (loaded->image.info.sampling != jpegtool::JpegSampling::yuv444) {
    return emit_failure(
        failure(ExitCode::unsupported_input, "filter_experiment",
                "The filter experiment requires a 4:4:4 input JPEG."),
        command_line.json, logger);
  }

  struct FilterSetting {
    jpegtool::ChromaFilter filter;
    jpegtool::ChromaEdgeRule edge;
    bool anti_ringing;
  };
  constexpr std::array<FilterSetting, 8> settings{{
      {jpegtool::ChromaFilter::box, jpegtool::ChromaEdgeRule::replicate, false},
      {jpegtool::ChromaFilter::bilinear, jpegtool::ChromaEdgeRule::replicate,
       false},
      {jpegtool::ChromaFilter::bicubic, jpegtool::ChromaEdgeRule::replicate,
       false},
      {jpegtool::ChromaFilter::lanczos2, jpegtool::ChromaEdgeRule::replicate,
       false},
      {jpegtool::ChromaFilter::lanczos3, jpegtool::ChromaEdgeRule::replicate,
       false},
      {jpegtool::ChromaFilter::mitchell_netravali,
       jpegtool::ChromaEdgeRule::replicate, false},
      {jpegtool::ChromaFilter::lanczos3, jpegtool::ChromaEdgeRule::mirror,
       false},
      {jpegtool::ChromaFilter::lanczos3, jpegtool::ChromaEdgeRule::replicate,
       true},
  }};
  const auto filter_name = [](jpegtool::ChromaFilter filter) {
    return std::string(jpegtool::chroma_filter_name(filter));
  };
  const auto edge_name = [](jpegtool::ChromaEdgeRule edge) {
    return edge == jpegtool::ChromaEdgeRule::replicate
               ? std::string{"replicate"}
               : std::string{"mirror"};
  };
  const auto add_bytes = [](std::uint64_t& total,
                            std::uint64_t amount) noexcept {
    if (amount > std::numeric_limits<std::uint64_t>::max() - total) {
      return false;
    }
    total += amount;
    return true;
  };

  FilterExperimentReport report{
      .input_size = {loaded->image.info.width, loaded->image.info.height},
      .input_bytes = loaded->bytes.size(),
      .estimated_source_memory_bytes =
          image_memory_bytes(loaded->image).value_or(0),
  };
  if (report.input_bytes > std::numeric_limits<std::uint64_t>::max() -
                               report.estimated_source_memory_bytes) {
    return emit_failure(
        failure(ExitCode::file_or_resource, "filter_experiment",
                "The filter experiment source memory estimate overflows."),
        command_line.json, logger);
  }
  const std::uint64_t source_and_input_memory =
      report.estimated_source_memory_bytes + report.input_bytes;
  const std::uint64_t target_image_estimate =
      image_memory_bytes(loaded->image).value_or(0);
  const jpegtool::QualityAnalysisOptions base_analysis_options{
      .input_transform = jpegtool::DirectionTransform::identity,
      .local_region_size = 16,
      .worst_region_count = 5,
      .memory_limit_bytes = std::nullopt,
  };
  const jpegtool::JpegWriteOptions write_options{};
  report.cases.reserve(settings.size());

  for (const FilterSetting& setting : settings) {
    FilterExperimentCaseReport result{
        .filter = filter_name(setting.filter),
        .edge = edge_name(setting.edge),
        .anti_ringing = setting.anti_ringing,
        .chroma_quality = 100,
    };
    const auto started = std::chrono::steady_clock::now();
    auto workspace = jpegtool::chroma_workspace_memory_bytes(
        loaded->image.info.width, setting.filter);
    auto basis_estimate = jpegtool::chroma_quantization_basis_memory_bytes(
        loaded->image.info.width, loaded->image.info.height);
    if (!workspace || !basis_estimate) {
      result.error = !workspace ? workspace.error().message
                                : basis_estimate.error().message;
      report.status = "partial";
      report.warnings.push_back(result.filter + " memory estimate failed: " +
                                *result.error);
      result.elapsed_ms =
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - started)
              .count();
      report.cases.push_back(std::move(result));
      continue;
    }

    std::uint64_t conversion_floor = source_and_input_memory;
    if (!add_bytes(conversion_floor, *workspace) ||
        !add_bytes(conversion_floor, *basis_estimate) ||
        !add_bytes(conversion_floor, target_image_estimate)) {
      result.error = "The estimated filter conversion workspace overflows.";
    } else if (memory_limit_bytes.has_value() &&
               conversion_floor > *memory_limit_bytes) {
      result.error =
          "The estimated filter conversion workspace exceeds the configured memory limit.";
    }
    if (result.error.has_value()) {
      report.status = "partial";
      report.warnings.push_back(result.filter + " skipped: " + *result.error);
      result.estimated_peak_memory_bytes = conversion_floor;
      result.elapsed_ms =
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - started)
              .count();
      report.cases.push_back(std::move(result));
      continue;
    }

    struct EncodedCandidate {
      std::vector<std::uint8_t> bytes;
      std::uint64_t image_memory_bytes{};
    };
    auto encode_candidate = [&]()
        -> std::expected<EncodedCandidate, std::string> {
      auto converted = jpegtool::downsample_chroma_to_420(
          loaded->image,
          {.filter = setting.filter,
           .quality = 100,
           .edge = setting.edge,
           .anti_ringing = setting.anti_ringing});
      if (!converted) {
        return std::unexpected(converted.error().message);
      }
      const auto image_memory = image_memory_bytes(*converted);
      if (!image_memory.has_value()) {
        return std::unexpected(
            "Unable to estimate the converted JPEG image memory.");
      }
      auto encoded = jpegtool::write_jpeg_coefficients(*converted, write_options);
      if (!encoded) {
        return std::unexpected("JPEG encoding failed: " +
                               encoded.error().message);
      }
      return EncodedCandidate{.bytes = std::move(*encoded),
                              .image_memory_bytes = *image_memory};
    };

    auto encoded = encode_candidate();
    if (!encoded) {
      result.error = encoded.error();
      report.status = "partial";
      report.warnings.push_back(result.filter + " failed: " + *result.error);
      result.elapsed_ms =
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - started)
              .count();
      report.cases.push_back(std::move(result));
      continue;
    }
    result.output_bytes = encoded->bytes.size();

    std::uint64_t conversion_peak = source_and_input_memory;
    if (!add_bytes(conversion_peak, *workspace) ||
        !add_bytes(conversion_peak, *basis_estimate) ||
        !add_bytes(conversion_peak, encoded->image_memory_bytes) ||
        !add_bytes(conversion_peak, result.output_bytes)) {
      result.error = "The filter experiment peak estimate overflows.";
      report.status = "partial";
      report.warnings.push_back(result.filter + " analysis failed: " +
                                *result.error);
      result.estimated_peak_memory_bytes =
          std::numeric_limits<std::uint64_t>::max();
      result.elapsed_ms =
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - started)
              .count();
      report.cases.push_back(std::move(result));
      continue;
    }
    if (memory_limit_bytes.has_value() &&
        conversion_peak > *memory_limit_bytes) {
      result.error =
          "The converted image and encoded bytes exceed the configured memory limit.";
      report.status = "partial";
      report.warnings.push_back(result.filter + " analysis skipped: " +
                                *result.error);
      result.estimated_peak_memory_bytes = conversion_peak;
      result.elapsed_ms =
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - started)
              .count();
      report.cases.push_back(std::move(result));
      continue;
    }

    std::optional<std::uint64_t> analysis_budget;
    if (memory_limit_bytes.has_value()) {
      analysis_budget = *memory_limit_bytes -
                        source_and_input_memory - result.output_bytes;
    }
    jpegtool::QualityAnalysisOptions analysis_options = base_analysis_options;
    analysis_options.memory_limit_bytes = analysis_budget;
    auto quality = jpegtool::analyze_jpeg_quality(
        loaded->bytes, encoded->bytes, analysis_options);
    if (quality) {
      result.quality.emplace(std::move(*quality));
      result.quality->q100_reference_delta_e00 = result.quality->delta_e00;
      std::uint64_t analysis_peak = source_and_input_memory;
      if (!add_bytes(analysis_peak, result.output_bytes) ||
          !add_bytes(analysis_peak,
                     result.quality->estimated_memory_bytes)) {
        result.estimated_peak_memory_bytes =
            std::numeric_limits<std::uint64_t>::max();
      } else {
        result.estimated_peak_memory_bytes =
            std::max(conversion_peak, analysis_peak);
      }
    } else {
      result.error = quality.error().message;
      report.status = "partial";
      report.warnings.push_back(result.filter + " quality analysis failed: " +
                                *result.error);
      result.estimated_peak_memory_bytes = conversion_peak;
    }
    result.elapsed_ms =
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - started)
            .count();
    report.cases.push_back(std::move(result));
  }

  if (logger) {
    logger->info("Filter experiment completed {} Q100 variants; status {}.",
                 report.cases.size(), report.status);
  }
  if (command_line.json) {
    if (!write_json(report)) {
      return emit_failure(
          failure(ExitCode::encoding_or_verification, "filter_experiment",
                  "Unable to serialize the filter experiment report as JSON."),
          false, logger);
    }
  } else {
    std::cout << "Filter experiment: " << report.cases.size()
              << " Q100 variants; input " << report.input_size.width << " x "
              << report.input_size.height << "; status " << report.status
              << '\n';
    for (const FilterExperimentCaseReport& item : report.cases) {
      std::cout << item.filter << ", " << item.edge
                << ", anti-ringing " << (item.anti_ringing ? "on" : "off");
      if (item.quality.has_value()) {
        std::cout << ": " << item.output_bytes << " bytes; mean/max Delta E 00 "
                  << item.quality->delta_e00.mean << " / "
                  << item.quality->delta_e00.maximum;
      } else if (item.error.has_value()) {
        std::cout << ": error: " << *item.error;
      }
      std::cout << '\n';
    }
  }
  return report.status == "success"
             ? static_cast<int>(ExitCode::success)
             : static_cast<int>(ExitCode::encoding_or_verification);
}

[[nodiscard]] std::string json_escape(std::string_view value) {
  std::string escaped;
  for (const unsigned char character : value) {
    switch (character) {
      case '"': escaped += "\\\""; break;
      case '\\': escaped += "\\\\"; break;
      case '\b': escaped += "\\b"; break;
      case '\f': escaped += "\\f"; break;
      case '\n': escaped += "\\n"; break;
      case '\r': escaped += "\\r"; break;
      case '\t': escaped += "\\t"; break;
      default:
        if (character < 0x20) {
          constexpr char digits[] = "0123456789abcdef";
          escaped += "\\u00";
          escaped += digits[character >> 4];
          escaped += digits[character & 0x0f];
        } else {
          escaped += static_cast<char>(character);
        }
    }
  }
  return escaped;
}

[[nodiscard]] std::string json_message(std::string_view json) {
  constexpr std::string_view marker = "\"message\":\"";
  const auto start = json.find(marker);
  if (start == std::string_view::npos) {
    return std::string(json);
  }
  std::string message;
  bool escaped = false;
  for (char value : json.substr(start + marker.size())) {
    if (escaped) {
      switch (value) {
        case 'n': message.push_back('\n'); break;
        case 'r': message.push_back('\r'); break;
        case 't': message.push_back('\t'); break;
        default: message.push_back(value); break;
      }
      escaped = false;
    } else if (value == '\\') {
      escaped = true;
    } else if (value == '"') {
      break;
    } else {
      message.push_back(value);
    }
  }
  return message;
}

[[nodiscard]] std::string path_key(const std::filesystem::path& path) {
  std::error_code error;
  auto normalized = std::filesystem::weakly_canonical(path, error);
  if (error) {
    normalized = path.lexically_normal();
  }
  const std::wstring wide_path = normalized.native();
  if (wide_path.size() <=
      static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    const int path_length = static_cast<int>(wide_path.size());
    const int lowercase_length = LCMapStringEx(
        LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, wide_path.data(), path_length,
        nullptr, 0, nullptr, nullptr, 0);
    if (lowercase_length > 0) {
      std::wstring lowercase_path(static_cast<std::size_t>(lowercase_length),
                                  L'\0');
      if (LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
                        wide_path.data(), path_length, lowercase_path.data(),
                        lowercase_length, nullptr, nullptr, 0) > 0) {
        return path_to_utf8(std::filesystem::path(lowercase_path));
      }
    }
  }
  std::string key = path_to_utf8(normalized);
  std::transform(key.begin(), key.end(), key.begin(), [](unsigned char value) {
    return static_cast<char>(std::tolower(value));
  });
  return key;
}

[[nodiscard]] bool paths_refer_to_same_file(
    const std::filesystem::path& left, const std::filesystem::path& right) {
  if (path_key(left) == path_key(right)) {
    return true;
  }
  std::error_code error;
  return std::filesystem::exists(left, error) && !error &&
         std::filesystem::exists(right, error) && !error &&
         std::filesystem::equivalent(left, right, error) && !error;
}

using FileIdentity = std::pair<std::uint64_t, std::uint64_t>;

[[nodiscard]] std::optional<FileIdentity> file_identity(
    const std::filesystem::path& path) {
  HANDLE file = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                             FILE_SHARE_READ | FILE_SHARE_WRITE |
                                 FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING,
                             FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return std::nullopt;
  }
  BY_HANDLE_FILE_INFORMATION information{};
  const BOOL read = GetFileInformationByHandle(file, &information);
  CloseHandle(file);
  if (!read) {
    return std::nullopt;
  }
  const std::uint64_t file_index =
      (static_cast<std::uint64_t>(information.nFileIndexHigh) << 32) |
      information.nFileIndexLow;
  return FileIdentity{information.dwVolumeSerialNumber, file_index};
}

[[nodiscard]] bool is_within_directory(
    const std::filesystem::path& path,
    const std::filesystem::path& directory) {
  const auto path_name = path_key(path);
  auto directory_name = path_key(directory);
  if (path_name == directory_name) {
    return true;
  }
  if (!directory_name.empty() && directory_name.back() != '\\' &&
      directory_name.back() != '/') {
    directory_name.push_back(std::filesystem::path::preferred_separator);
  }
  return path_name.starts_with(directory_name);
}

[[nodiscard]] bool has_jpeg_extension(const std::filesystem::path& path) {
  auto extension = path.extension().string();
  std::transform(extension.begin(), extension.end(), extension.begin(),
                 [](unsigned char value) {
                   return static_cast<char>(std::tolower(value));
                 });
  return extension == ".jpg" || extension == ".jpeg" ||
         extension == ".jpe" || extension == ".jfif";
}

[[nodiscard]] bool is_default_batch_output_directory(
    const std::filesystem::path& path) {
  std::string name = path.filename().string();
  constexpr std::string_view output_directory = "JPEGTool_Output";
  if (name.size() != output_directory.size()) {
    return false;
  }
  return std::equal(name.begin(), name.end(), output_directory.begin(),
                    [](unsigned char left, unsigned char right) {
                      return std::tolower(left) == std::tolower(right);
                    });
}

[[nodiscard]] bool is_directory_link(
    const std::filesystem::directory_entry& entry) {
  std::error_code error;
  if (entry.is_symlink(error) && !error) {
    return true;
  }
  const DWORD attributes = GetFileAttributesW(entry.path().c_str());
  return attributes != INVALID_FILE_ATTRIBUTES &&
         (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
         (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

struct BatchWorkItem {
  std::filesystem::path input;
  std::filesystem::path root;
  std::filesystem::path output;
  std::string status{"pending"};
  std::string detail;
};

struct BatchPlan {
  std::vector<BatchWorkItem> items;
  std::optional<std::string> initialization_error;
  ExitCode initialization_exit_code{ExitCode::file_or_resource};
};

[[nodiscard]] BatchPlan make_batch_plan(const CommandLine& command_line) {
  BatchPlan plan;
  const auto explicit_output =
      command_line.batch_output_directory.has_value()
          ? std::optional{
                path_from_utf8(*command_line.batch_output_directory)}
          : std::nullopt;
  std::set<std::string> seen_inputs;
  std::error_code error;

  auto add_input = [&](const std::filesystem::path& input,
                       const std::filesystem::path& root) {
    if (seen_inputs.insert(path_key(input)).second) {
      plan.items.push_back(BatchWorkItem{.input = input, .root = root});
    }
  };

  for (const auto& input_argument : command_line.batch_inputs) {
    const auto path = path_from_utf8(input_argument);
    error.clear();
    if (std::filesystem::is_directory(path, error) && !error) {
      const auto root = std::filesystem::weakly_canonical(path, error);
      if (error) {
        plan.initialization_error =
            "Unable to inspect input directory " + input_argument + ".";
        return plan;
      }
      const auto output_root =
          command_line.info
              ? std::filesystem::path{}
              : explicit_output.value_or(root / "JPEGTool_Output");
      const bool output_is_nested =
          !command_line.info && path_key(output_root) != path_key(root) &&
          is_within_directory(output_root, root);
      auto should_process = [&](const std::filesystem::directory_entry& entry) {
        std::error_code type_error;
        const bool symlink = entry.is_symlink(type_error) && !type_error;
        type_error.clear();
        const bool directory = entry.is_directory(type_error) && !type_error;
        if (directory) {
          return !is_directory_link(entry) &&
                 !is_default_batch_output_directory(entry.path()) &&
                 (!output_is_nested ||
                  !is_within_directory(entry.path(), output_root));
        }
        type_error.clear();
        return (entry.is_regular_file(type_error) || symlink) &&
               has_jpeg_extension(entry.path());
      };

      if (command_line.recursive) {
        std::filesystem::recursive_directory_iterator iterator(
            root, std::filesystem::directory_options::skip_permission_denied,
            error);
        if (error) {
          plan.initialization_error =
              "Unable to scan input directory " + input_argument + ".";
          return plan;
        }
        const std::filesystem::recursive_directory_iterator end;
        while (iterator != end) {
          const bool process = should_process(*iterator);
          std::error_code type_error;
          const bool directory = iterator->is_directory(type_error);
          if (directory && (!process || iterator->is_symlink(type_error))) {
            iterator.disable_recursion_pending();
          }
          if (process && !directory) {
            add_input(iterator->path(), root);
          }
          iterator.increment(error);
          if (error) {
            plan.initialization_error =
                "Unable to scan input directory " + input_argument + ".";
            return plan;
          }
        }
      } else {
        std::filesystem::directory_iterator iterator(
            root, std::filesystem::directory_options::skip_permission_denied,
            error);
        if (error) {
          plan.initialization_error =
              "Unable to scan input directory " + input_argument + ".";
          return plan;
        }
        for (const auto& entry : iterator) {
          if (should_process(entry)) {
            std::error_code type_error;
            if (!entry.is_directory(type_error)) {
              add_input(entry.path(), root);
            }
          }
        }
      }
      continue;
    }

    error.clear();
    const auto absolute_path = std::filesystem::absolute(path, error);
    if (error) {
      plan.initialization_error =
          "Unable to resolve input path " + input_argument + ".";
      return plan;
    }
    add_input(absolute_path, absolute_path.parent_path());
  }

  for (BatchWorkItem& item : plan.items) {
    const auto relative = item.input.lexically_relative(item.root);
    const auto output_root =
        explicit_output.value_or(item.root / "JPEGTool_Output");
    item.output = output_root / relative;
  }
  std::sort(plan.items.begin(), plan.items.end(),
            [](const BatchWorkItem& left, const BatchWorkItem& right) {
              return path_key(left.input) < path_key(right.input);
            });

  if (plan.items.empty()) {
    plan.initialization_error =
        "No JPEG files were found in the batch inputs.";
    plan.initialization_exit_code = ExitCode::invalid_arguments;
    return plan;
  }

  if (!command_line.info) {
    std::set<std::string> input_paths;
    std::set<FileIdentity> input_identities;
    std::map<std::string, std::vector<std::size_t>> output_paths;
    std::map<FileIdentity, std::vector<std::size_t>> output_identities;
    for (std::size_t index = 0; index < plan.items.size(); ++index) {
      input_paths.insert(path_key(plan.items[index].input));
      if (const auto identity = file_identity(plan.items[index].input)) {
        input_identities.insert(*identity);
      }
      output_paths[path_key(plan.items[index].output)].push_back(index);
      if (const auto identity = file_identity(plan.items[index].output)) {
        output_identities[*identity].push_back(index);
      }
    }
    auto mark_conflicts = [&](const auto& groups) {
      for (const auto& [key, indices] : groups) {
        static_cast<void>(key);
        if (indices.size() < 2) {
          continue;
        }
        for (const std::size_t index : indices) {
          plan.items[index].status = "failed";
          plan.items[index].detail =
              "Output path conflicts with another input.";
        }
      }
    };
    mark_conflicts(output_paths);
    mark_conflicts(output_identities);
    for (BatchWorkItem& item : plan.items) {
      const bool path_conflict = input_paths.contains(path_key(item.output));
      const auto identity = file_identity(item.output);
      if (path_conflict ||
          (identity.has_value() && input_identities.contains(*identity))) {
        item.status = "failed";
        item.detail = "Output path refers to a batch source image.";
      }
    }
  }
  if (command_line.log_file.has_value()) {
    const auto log = path_from_utf8(*command_line.log_file);
    for (const BatchWorkItem& item : plan.items) {
      if (paths_refer_to_same_file(log, item.input) ||
          (!command_line.info && paths_refer_to_same_file(log, item.output))) {
        plan.initialization_error =
            "The log file conflicts with a batch input or output.";
        return plan;
      }
    }
  }
  return plan;
}

[[nodiscard]] int write_batch_json(const BatchReport& report) {
  std::ostringstream output;
  output << "{\"mode\":\"batch\",\"status\":\"" << report.status
         << "\",\"total\":" << report.total << ",\"succeeded\":"
         << report.succeeded << ",\"skipped\":" << report.skipped
         << ",\"failed\":" << report.failed << ",\"requested_jobs\":"
         << report.requested_jobs << ",\"effective_jobs\":"
         << report.effective_jobs << ",\"batch_memory_budget_bytes\":";
  if (report.batch_memory_budget_bytes.has_value()) {
    output << *report.batch_memory_budget_bytes;
  } else {
    output << "null";
  }
  output << ",\"per_worker_memory_limit_bytes\":";
  if (report.per_worker_memory_limit_bytes.has_value()) {
    output << *report.per_worker_memory_limit_bytes;
  } else {
    output << "null";
  }
  output << ",\"input_bytes\":"
         << report.input_bytes << ",\"output_bytes\":" << report.output_bytes
         << ",\"saved_bytes\":";
  if (report.saved_bytes.has_value()) {
    output << *report.saved_bytes;
  } else {
    output << "null";
  }
  output << ",\"saved_percent\":";
  if (report.saved_percent.has_value()) {
    output << *report.saved_percent;
  } else {
    output << "null";
  }
  output << ",\"elapsed_ms\":" << report.elapsed_ms << ",\"items\":[";
  for (std::size_t index = 0; index < report.items.size(); ++index) {
    if (index != 0) {
      output << ',';
    }
    const BatchItemReport& item = report.items[index];
    output << "{\"input\":\"" << json_escape(item.input) << "\",\"output\":\""
           << json_escape(item.output) << "\",\"status\":\""
           << json_escape(item.status) << "\",\"detail\":\""
           << json_escape(item.detail) << "\",\"exit_code\":"
           << item.exit_code << ",\"input_bytes\":" << item.input_bytes
           << ",\"output_bytes\":" << item.output_bytes
           << ",\"elapsed_ms\":" << item.elapsed_ms << ",\"report\":";
    if (item.report_json.empty()) {
      output << "null";
    } else {
      output << item.report_json;
    }
    output << '}';
  }
  output << "]}\n";
  std::cout << output.str();
  return std::cout ? static_cast<int>(ExitCode::success)
                   : static_cast<int>(ExitCode::encoding_or_verification);
}

[[nodiscard]] int run_single_json(
    CommandLine& command_line,
    const std::optional<std::uint64_t>& memory_limit_bytes,
    const std::shared_ptr<spdlog::logger>& logger, std::string& report) {
  ScopedCliOutputCapture capture;
  int result = 0;
  try {
    result = command_line.info
                 ? run_info(command_line, memory_limit_bytes, logger)
                 : run_process(command_line, memory_limit_bytes, logger);
  } catch (const std::bad_alloc&) {
    result = emit_failure(
        failure(ExitCode::file_or_resource, "process",
                "Not enough memory to process the JPEG."),
        command_line.json, logger);
  } catch (const std::exception& error) {
    result = emit_failure(
        failure(ExitCode::file_or_resource, "process",
                "JPEGTool failed: " + std::string(error.what())),
        command_line.json, logger);
  }
  report = capture.stdout_text();
  return result;
}

[[nodiscard]] BatchItemReport run_batch_item(
    const CommandLine& command_line, const BatchWorkItem& work,
    const std::optional<std::uint64_t>& memory_limit_bytes,
    const std::optional<std::uint64_t>& memory_limit_mib,
    const std::shared_ptr<spdlog::logger>& logger) {
  const auto item_started = std::chrono::steady_clock::now();
  BatchItemReport item;
  try {
    item.input = path_to_utf8(work.input);
    item.output = command_line.info ? std::string{} : path_to_utf8(work.output);

    if (work.status == "failed") {
      item.status = "failed";
      item.detail = work.detail;
      item.exit_code = static_cast<int>(ExitCode::file_or_resource);
    } else if (work.status == "skipped") {
      item.status = "skipped";
      item.detail = work.detail;
    } else {
      std::error_code target_error;
      const bool output_exists =
          !command_line.info &&
          std::filesystem::exists(work.output, target_error);
      if (target_error) {
        item.status = "failed";
        item.detail = "Unable to inspect the output path.";
        item.exit_code = static_cast<int>(ExitCode::file_or_resource);
      } else if (output_exists && !command_line.overwrite) {
        item.status = "skipped";
        item.detail = "Output already exists.";
      } else {
        std::error_code file_error;
        const auto input_size =
            std::filesystem::file_size(work.input, file_error);
        if (!file_error) {
          item.input_bytes = input_size;
        }

        CommandLine single = command_line;
        single.input = item.input;
        single.output_path = command_line.info
                                 ? std::nullopt
                                 : std::optional{path_to_utf8(work.output)};
        single.output_used = !command_line.info;
        single.json = true;
        single.memory_limit_mib = memory_limit_mib;
        if (command_line.subsampling_used && !command_line.info) {
          single.info = true;
          std::string info_json;
          const int info_status = run_single_json(
              single, memory_limit_bytes, logger, info_json);
          single.info = false;
          if (info_status == static_cast<int>(ExitCode::success) &&
              info_json.find("\"sampling\":\"420\"") != std::string::npos) {
            if (command_line.optimize || command_line.auto_orient ||
                !command_line.operations.empty() ||
                command_line.encoding_used || command_line.analyze_quality) {
              single.subsampling_used = false;
              single.subsampling.clear();
              single.chroma_filter_used = false;
              single.chroma_quality_used = false;
              single.fixed_chroma_quality.reset();
              single.batch_redundant_subsampling_skipped = true;
            } else {
              item.status = "skipped";
              item.detail = "Input is already 4:2:0.";
            }
          } else if (info_status != static_cast<int>(ExitCode::success)) {
            item.status = "failed";
            item.exit_code = info_status;
            item.detail = json_message(info_json);
            item.report_json = std::move(info_json);
          }
        }

        if (item.status.empty()) {
          item.status = "pending";
        }
        if (item.status == "pending") {
          const int process_status =
              run_single_json(single, memory_limit_bytes, logger,
                              item.report_json);
          item.exit_code = process_status;
          if (process_status == static_cast<int>(ExitCode::success)) {
            item.status = "succeeded";
            if (!command_line.info) {
              file_error.clear();
              const auto output_size =
                  std::filesystem::file_size(work.output, file_error);
              if (!file_error) {
                item.output_bytes = output_size;
              }
            }
          } else {
            item.status = "failed";
            item.detail = json_message(item.report_json);
          }
        }

      }
    }
  } catch (const std::bad_alloc&) {
    ScopedCliOutputCapture capture;
    item.exit_code = emit_failure(
        failure(ExitCode::file_or_resource, "process",
                "Not enough memory to process the JPEG."),
        true, logger);
    item.report_json = capture.stdout_text();
    item.status = "failed";
    item.detail = json_message(item.report_json);
  } catch (const std::exception& error) {
    ScopedCliOutputCapture capture;
    item.exit_code = emit_failure(
        failure(ExitCode::file_or_resource, "process",
                "JPEGTool failed: " + std::string(error.what())),
        true, logger);
    item.report_json = capture.stdout_text();
    item.status = "failed";
    item.detail = json_message(item.report_json);
  }
  item.elapsed_ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - item_started)
                        .count();
  return item;
}

void write_batch_progress(const BatchItemReport& item, std::size_t index,
                          std::size_t total, bool info_mode,
                          std::mutex& progress_mutex) {
  std::lock_guard<std::mutex> lock(progress_mutex);
  std::cerr << '[' << index + 1 << '/' << total << "] " << item.status << ' '
            << item.input;
  if (!item.detail.empty()) {
    std::cerr << ' ' << item.detail;
  } else if (item.status == "succeeded" && !info_mode) {
    std::cerr << ' ' << item.input_bytes << " -> " << item.output_bytes
              << " bytes";
  }
  std::cerr << " (" << item.elapsed_ms << " ms)\n";
}

[[nodiscard]] CliResult<std::uint64_t> automatic_batch_memory_budget_bytes() {
  MEMORYSTATUSEX memory_status{};
  memory_status.dwLength =
      static_cast<DWORD>(sizeof(memory_status));
  if (!GlobalMemoryStatusEx(&memory_status)) {
    return std::unexpected(failure(
        ExitCode::file_or_resource, "batch",
        "Unable to query available physical memory. Specify --memory-limit."));
  }
  constexpr std::uint64_t bytes_per_mib = 1024ULL * 1024ULL;
  const std::uint64_t budget_mib =
      (memory_status.ullAvailPhys / 2) / bytes_per_mib;
  if (budget_mib == 0) {
    return std::unexpected(failure(
        ExitCode::file_or_resource, "batch",
        "Available memory is too low for parallel batch work. Specify --memory-limit."));
  }
  return budget_mib * bytes_per_mib;
}

[[nodiscard]] int run_batch_with_jobs(
    const CommandLine& command_line, BatchPlan plan,
    const std::optional<std::uint64_t>& memory_limit_bytes,
    const std::shared_ptr<spdlog::logger>& logger) {
  if (plan.initialization_error.has_value()) {
    return emit_failure(
        failure(plan.initialization_exit_code, "batch",
                *plan.initialization_error),
        command_line.json, logger);
  }

  constexpr std::uint64_t bytes_per_mib = 1024ULL * 1024ULL;
  const auto started = std::chrono::steady_clock::now();
  BatchReport report;
  report.total = plan.items.size();
  report.requested_jobs = command_line.batch_jobs;
  report.batch_memory_budget_bytes = memory_limit_bytes;

  std::vector<bool> actionable(plan.items.size(), false);
  std::size_t actionable_count = 0;
  for (std::size_t index = 0; index < plan.items.size(); ++index) {
    BatchWorkItem& item = plan.items[index];
    if (item.status == "failed") {
      continue;
    }
    std::error_code error;
    const bool output_exists =
        !command_line.info && std::filesystem::exists(item.output, error);
    if (error) {
      return emit_failure(
          failure(ExitCode::file_or_resource, "batch",
                  "Unable to inspect a batch output path."),
          command_line.json, logger);
    }
    if (output_exists && !command_line.overwrite) {
      item.status = "skipped";
      item.detail = "Output already exists.";
      continue;
    }
    actionable[index] = true;
    ++actionable_count;
  }

  std::optional<std::uint64_t> per_worker_memory_limit_bytes;
  std::optional<std::uint64_t> per_worker_memory_limit_mib =
      command_line.memory_limit_mib;
  if (command_line.batch_jobs == 1) {
    report.effective_jobs = actionable_count == 0 ? 0 : 1;
    per_worker_memory_limit_bytes = memory_limit_bytes;
  } else if (actionable_count > 0) {
    std::uint64_t batch_memory_budget_bytes = 0;
    if (memory_limit_bytes.has_value()) {
      batch_memory_budget_bytes = *memory_limit_bytes;
    } else {
      auto automatic_budget = automatic_batch_memory_budget_bytes();
      if (!automatic_budget) {
        return emit_failure(automatic_budget.error(), command_line.json,
                            logger);
      }
      batch_memory_budget_bytes = *automatic_budget;
    }
    report.batch_memory_budget_bytes = batch_memory_budget_bytes;

    const std::uint64_t budget_mib =
        batch_memory_budget_bytes / bytes_per_mib;
    const std::uint64_t detected_workers =
        std::max(1U, std::thread::hardware_concurrency());
    const std::uint64_t effective_worker_ceiling =
        std::min({command_line.batch_jobs,
                  static_cast<std::uint64_t>(actionable_count),
                  detected_workers, budget_mib});
    if (effective_worker_ceiling == 0) {
      return emit_failure(
          failure(ExitCode::file_or_resource, "batch",
                  "The batch memory budget is too small for a worker."),
          command_line.json, logger);
    }
    per_worker_memory_limit_mib = budget_mib / effective_worker_ceiling;
    per_worker_memory_limit_bytes =
        *per_worker_memory_limit_mib * bytes_per_mib;
    report.effective_jobs =
        static_cast<std::size_t>(effective_worker_ceiling);
  } else if (memory_limit_bytes.has_value()) {
    report.batch_memory_budget_bytes = memory_limit_bytes;
  }
  report.per_worker_memory_limit_bytes = per_worker_memory_limit_bytes;

  for (std::size_t index = 0; index < plan.items.size(); ++index) {
    if (!actionable[index] || command_line.info) {
      continue;
    }
    std::error_code error;
    std::filesystem::create_directories(plan.items[index].output.parent_path(),
                                        error);
    if (error) {
      return emit_failure(
          failure(ExitCode::file_or_resource, "batch",
                  "Unable to create batch output directories."),
          command_line.json, logger);
    }
  }

  CommandLine single_template = command_line;
  single_template.batch_inputs.clear();
  single_template.batch_output_directory.reset();
  single_template.batch_jobs_argument.reset();
  report.items.resize(plan.items.size());

  std::mutex progress_mutex;
  std::atomic<std::size_t> next_index{};
  auto process_items = [&] {
    while (true) {
      const std::size_t index =
          next_index.fetch_add(1, std::memory_order_relaxed);
      if (index >= plan.items.size()) {
        return;
      }
      BatchItemReport item = run_batch_item(
          single_template, plan.items[index], per_worker_memory_limit_bytes,
          per_worker_memory_limit_mib, logger);
      report.items[index] = std::move(item);
      write_batch_progress(report.items[index], index, report.total,
                           command_line.info, progress_mutex);
    }
  };

  if (report.effective_jobs <= 1) {
    report.effective_jobs = actionable_count == 0 ? 0 : 1;
    process_items();
  } else {
    std::vector<std::jthread> workers;
    try {
      workers.reserve(report.effective_jobs);
      for (std::size_t index = 0; index < report.effective_jobs; ++index) {
        workers.emplace_back(process_items);
      }
    } catch (const std::exception& error) {
      if (logger) {
        logger->warn("Created {} of {} batch workers: {}",
                     workers.size(), report.effective_jobs, error.what());
      }
    }

    if (workers.empty()) {
      report.effective_jobs = 1;
      per_worker_memory_limit_bytes = report.batch_memory_budget_bytes;
      if (report.batch_memory_budget_bytes.has_value()) {
        per_worker_memory_limit_mib =
            *report.batch_memory_budget_bytes / bytes_per_mib;
      }
      report.per_worker_memory_limit_bytes = per_worker_memory_limit_bytes;
      process_items();
    } else {
      report.effective_jobs = workers.size();
      for (std::jthread& worker : workers) {
        worker.join();
      }
    }
  }

  std::uint64_t successful_input_bytes = 0;
  for (const BatchItemReport& item : report.items) {
    if (item.status == "succeeded") {
      ++report.succeeded;
      if (!command_line.info) {
        successful_input_bytes += item.input_bytes;
        report.input_bytes += item.input_bytes;
        report.output_bytes += item.output_bytes;
      }
    } else if (item.status == "skipped") {
      ++report.skipped;
    } else {
      ++report.failed;
    }
  }

  report.status = report.failed == 0 ? "success" : "partial";
  if (!command_line.info) {
    report.saved_bytes =
        static_cast<std::int64_t>(successful_input_bytes) -
        static_cast<std::int64_t>(report.output_bytes);
  }
  if (!command_line.info && successful_input_bytes > 0) {
    report.saved_percent =
        (static_cast<double>(successful_input_bytes) -
         static_cast<double>(report.output_bytes)) * 100.0 /
        static_cast<double>(successful_input_bytes);
  }
  report.elapsed_ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - started)
                          .count();
  if (command_line.json) {
    const int serialization_status = write_batch_json(report);
    if (serialization_status != static_cast<int>(ExitCode::success)) {
      return serialization_status;
    }
    return report.failed == 0 ? 0 : 1;
  }

  std::cout << "Batch summary\n"
            << "  Total: " << report.total << '\n'
            << "  Succeeded: " << report.succeeded << '\n'
            << "  Skipped: " << report.skipped << '\n'
            << "  Failed: " << report.failed << '\n'
            << "  Jobs: " << report.effective_jobs << " of "
            << report.requested_jobs << '\n';
  if (report.batch_memory_budget_bytes.has_value()) {
    std::cout << "  Batch memory budget: "
              << *report.batch_memory_budget_bytes << " bytes\n";
  }
  if (report.per_worker_memory_limit_bytes.has_value()) {
    std::cout << "  Per-worker memory limit: "
              << *report.per_worker_memory_limit_bytes << " bytes\n";
  }
  if (!command_line.info) {
    std::cout << "  Input size: " << report.input_bytes << " bytes\n"
              << "  Output size: " << report.output_bytes << " bytes\n";
  }
  if (report.saved_bytes.has_value()) {
    std::cout << "  Saved: " << *report.saved_bytes << " bytes";
    if (report.saved_percent.has_value()) {
      std::cout << " (" << *report.saved_percent << "%)";
    }
    std::cout << '\n';
  }
  std::cout << "  Elapsed: " << report.elapsed_ms << " ms\n";
  return report.failed == 0 ? 0 : 1;
}

[[nodiscard]] int run_command(const std::vector<std::string>& arguments) {
  CommandLine command_line;
  command_line.batch =
      arguments.size() > 1 && arguments[1] == "batch";
  std::vector<std::string> parsed_arguments = arguments;
  if (command_line.batch) {
    parsed_arguments.erase(parsed_arguments.begin() + 1);
  }
  argparse::ArgumentParser program(
      "jpegtool", std::string{jpegtool::version()},
      argparse::default_arguments::none);

  program.add_argument("-h", "--help")
      .flag()
      .help("Show this help message and exit.");
  program.add_argument("--version")
      .flag()
      .help("Show the JPEGTool version and exit.");
  program.add_argument("--json")
      .flag()
      .help("Write one machine-readable JSON report to standard output.");
  program.add_argument("--verbose")
      .flag()
      .help("Write detailed diagnostics to standard error.");
  program.add_argument("--log-file")
      .metavar("PATH")
      .help("Also write detailed diagnostics to this file.");
  if (command_line.batch) {
    program.add_argument("input")
        .metavar("INPUTS")
        .nargs(0, -1)
        .help("One or more JPEG files or directories.");
    program.add_argument("--recursive")
        .flag()
        .store_into(command_line.recursive)
        .help("Recursively scan input directories.");
    program.add_argument("--output-dir")
        .metavar("PATH")
        .help("Write results to this output directory.");
    program.add_argument("--jobs")
        .metavar("COUNT")
        .store_into(command_line.batch_jobs_argument.emplace())
        .help("Maximum number of photos to process at the same time.");
  } else {
    program.add_argument("input")
        .metavar("JPEG")
        .default_value(std::string{})
        .nargs(0, 1)
        .help("Input JPEG path. Use the batch subcommand for multiple inputs.");
  }
  program.add_argument("--info")
      .flag()
      .help("Show JPEG information without creating an output file.");
  program.add_argument("--compare")
      .metavar("PATH")
      .help("Compare the input JPEG with another JPEG.");
  program.add_argument("-o", "--output")
      .metavar("PATH")
      .help("Single-image output path. Batch mode uses --output-dir.");
  program.add_argument("--optimize")
      .flag()
      .help("Optimize the JPEG coding while preserving its coefficients.");
  program.add_argument("--subsampling")
      .metavar("420")
      .choices("420")
      .store_into(command_line.subsampling)
      .help("Convert 4:4:4 chroma to 4:2:0.");
  program.add_argument("--filter")
      .metavar("box|lanczos3")
      .default_value(std::string{"lanczos3"})
      .choices("box", "lanczos3")
      .store_into(command_line.chroma_filter)
      .help("Choose the chroma downsampling filter.");
  program.add_argument("--chroma-quality")
      .metavar("auto|1..100")
      .default_value(std::string{"auto"})
      .store_into(command_line.chroma_quality)
      .help("Choose chroma quality; fixed values encode once.");
  program.add_argument("--rotate")
      .choices("90", "180", "270")
      .append()
      .action([&](const std::string& value) {
        command_line.operations.push_back(parse_rotation(value));
      })
      .help("Rotate clockwise by 90, 180, or 270 degrees. May be repeated.");
  program.add_argument("--flip")
      .choices("horizontal", "vertical")
      .append()
      .action([&](const std::string& value) {
        command_line.operations.push_back(
            value == "horizontal"
                ? jpegtool::DirectionTransform::flip_horizontal
                : jpegtool::DirectionTransform::flip_vertical);
      })
      .help("Flip horizontally or vertically. May be repeated.");
  program.add_argument("--transpose")
      .default_value(false)
      .implicit_value(true)
      .nargs(0)
      .append()
      .action([&](const std::string&) {
        command_line.operations.push_back(
            jpegtool::DirectionTransform::transpose);
      })
      .help("Transpose across the main diagonal.");
  program.add_argument("--transverse")
      .default_value(false)
      .implicit_value(true)
      .nargs(0)
      .append()
      .action([&](const std::string&) {
        command_line.operations.push_back(
            jpegtool::DirectionTransform::transverse);
      })
      .help("Transpose across the anti-diagonal.");
  program.add_argument("--auto-orient")
      .flag()
      .action([&](const std::string&) { command_line.auto_orient = true; })
      .help("Apply the input EXIF display orientation to the coefficients.");
  program.add_argument("--orientation")
      .default_value(std::string{"display"})
      .choices("display", "stored")
      .store_into(command_line.orientation)
      .help("Use displayed or stored orientation as the direction reference.");
  program.add_argument("--encoding")
      .default_value(std::string{"preserve"})
      .choices("preserve", "sequential", "progressive")
      .store_into(command_line.encoding)
      .help("Preserve the input scan type or select sequential/progressive.");
  program.add_argument("--overwrite")
      .flag()
      .help("Replace an existing output after validation.");
  program.add_argument("--preserve-timestamps")
      .flag()
      .help("Preserve the input file creation and modification times.");
  program.add_argument("--memory-limit")
      .metavar("MIB")
      .store_into(command_line.memory_limit_mib.emplace())
      .help("Set a positive memory limit in MiB.");
  program.add_argument("--verify")
      .flag()
      .help("Verify the staged output before publishing (the default).");
  program.add_argument("--no-verify")
      .flag()
      .help("Skip staged-file readback verification.");
    program.add_argument("--analyze-quality")
        .flag()
        .help("Compare the published JPEG with the input using ICC-aware quality metrics.");
    program.add_argument("--filter-experiment")
        .flag()
        .help("Compare six Q100 chroma filters and Lanczos3 edge/anti-ringing variants without writing files.");

  if (parsed_arguments.size() == 1 && !command_line.batch) {
    std::cout << program;
    return static_cast<int>(ExitCode::success);
  }
  try {
    program.parse_args(parsed_arguments);
  } catch (const std::exception& error) {
    if (command_line.batch &&
        std::find(parsed_arguments.begin(), parsed_arguments.end(), "--json") !=
            parsed_arguments.end()) {
      return emit_failure(
          failure(ExitCode::invalid_arguments, "arguments", error.what()),
          true, nullptr);
    }
    std::cerr << "error: " << error.what() << "\n\n" << program;
    return static_cast<int>(ExitCode::invalid_arguments);
  }

  command_line.help = program.get<bool>("--help");
  command_line.version = program.get<bool>("--version");
  if (command_line.help) {
    std::cout << program;
    return static_cast<int>(ExitCode::success);
  }
  if (command_line.version) {
    if (!program.get<bool>("--json")) {
      std::cout << "JPEGTool " << jpegtool::version() << '\n';
      return static_cast<int>(ExitCode::success);
    }
    const VersionReport report{
        .version = std::string{jpegtool::version()},
    };
    if (!write_json(report)) {
      std::cerr << "error: unable to serialize version information as JSON\n";
      return static_cast<int>(ExitCode::encoding_or_verification);
    }
    return static_cast<int>(ExitCode::success);
  }

  if (command_line.batch) {
    command_line.batch_inputs = program.get<std::vector<std::string>>("input");
    if (program.is_used("--output-dir")) {
      command_line.batch_output_directory =
          program.get<std::string>("--output-dir");
    }
  } else {
    command_line.input = program.get<std::string>("input");
  }
  if (!command_line.batch && command_line.input.empty()) {
    std::cerr << "error: an input JPEG path is required.\n\n" << program;
    return static_cast<int>(ExitCode::invalid_arguments);
  }
  command_line.info = program.get<bool>("--info");
  command_line.json = program.get<bool>("--json");
  command_line.verbose = program.get<bool>("--verbose");
  command_line.optimize = program.get<bool>("--optimize");
    command_line.analyze_quality = program.get<bool>("--analyze-quality");
    command_line.filter_experiment = program.get<bool>("--filter-experiment");
  command_line.overwrite = program.get<bool>("--overwrite");
  command_line.preserve_timestamps =
      program.get<bool>("--preserve-timestamps");
  command_line.verify_used = program.is_used("--verify");
  command_line.no_verify_used = program.is_used("--no-verify");
  command_line.subsampling_used = program.is_used("--subsampling");
  command_line.chroma_filter_used = program.is_used("--filter");
  command_line.chroma_quality_used = program.is_used("--chroma-quality");
  command_line.verify = !command_line.no_verify_used;
  command_line.encoding_used = program.is_used("--encoding");
  command_line.orientation_used = program.is_used("--orientation");
  command_line.output_used = program.is_used("--output");
  command_line.orientation = program.get<std::string>("--orientation");
  command_line.encoding = program.get<std::string>("--encoding");
  command_line.chroma_filter = program.get<std::string>("--filter");
  command_line.chroma_quality =
      program.get<std::string>("--chroma-quality");
  if (command_line.chroma_quality != "auto") {
    int quality = 0;
    const char* first = command_line.chroma_quality.data();
    const char* last = first + command_line.chroma_quality.size();
    const auto [end, parse_error] = std::from_chars(first, last, quality);
    if (parse_error != std::errc{} || end != last || quality < 1 ||
        quality > 100) {
      return emit_failure(
          failure(ExitCode::invalid_arguments, "arguments",
                  "--chroma-quality must be auto or an integer from 1 to 100."),
          command_line.json, nullptr);
    }
    command_line.fixed_chroma_quality = static_cast<std::uint8_t>(quality);
  }
  if (program.is_used("--compare")) {
    command_line.compare_path = program.get<std::string>("--compare");
  }
  if (command_line.output_used) {
    command_line.output_path = program.get<std::string>("--output");
  }
  if (program.is_used("--log-file")) {
    command_line.log_file = program.get<std::string>("--log-file");
  }
  if (command_line.batch && program.is_used("--jobs")) {
    const std::string& value =
        program.get<std::string>("--jobs");
    const char* first = value.data();
    const char* last = first + value.size();
    const auto [end, parse_error] =
        std::from_chars(first, last, command_line.batch_jobs);
    if (parse_error != std::errc{} || end != last ||
        command_line.batch_jobs == 0) {
      return emit_failure(
          failure(ExitCode::invalid_arguments, "arguments",
                  "--jobs must be a positive integer."),
          command_line.json, nullptr);
    }
  }
  if (program.is_used("--memory-limit")) {
    if (*command_line.memory_limit_mib == 0) {
      if (command_line.batch) {
        return emit_failure(
            failure(ExitCode::invalid_arguments, "arguments",
                    "--memory-limit must be a positive integer MiB value."),
            command_line.json, nullptr);
      }
      std::cerr << "error: --memory-limit must be a positive integer MiB value.\n";
      return static_cast<int>(ExitCode::invalid_arguments);
    }
  } else {
    command_line.memory_limit_mib.reset();
  }

  if (command_line.verify_used && command_line.no_verify_used) {
    if (command_line.batch) {
      return emit_failure(
          failure(ExitCode::invalid_arguments, "arguments",
                  "--verify and --no-verify cannot be combined."),
          command_line.json, nullptr);
    }
    std::cerr << "error: --verify and --no-verify cannot be combined.\n";
    return static_cast<int>(ExitCode::invalid_arguments);
  }
  if (command_line.batch &&
      (command_line.output_used || command_line.compare_path.has_value() ||
       command_line.filter_experiment ||
       (command_line.info &&
        command_line.batch_output_directory.has_value()))) {
    return emit_failure(
        failure(ExitCode::invalid_arguments, "batch",
                "Batch mode does not accept --output, --compare, or --filter-experiment."),
        command_line.json, nullptr);
  }
  if (command_line.batch && command_line.batch_inputs.empty()) {
    return emit_failure(
        failure(ExitCode::invalid_arguments, "batch",
                "Batch mode requires at least one input path."),
        command_line.json, nullptr);
  }
  if (const auto invalid = validate_mode(command_line); invalid.has_value()) {
    return emit_failure(*invalid, command_line.json, nullptr);
  }

  std::optional<BatchPlan> batch_plan;
  if (command_line.batch) {
    batch_plan.emplace(make_batch_plan(command_line));
    if (batch_plan->initialization_error.has_value()) {
      return emit_failure(
          failure(batch_plan->initialization_exit_code, "batch",
                  *batch_plan->initialization_error),
          command_line.json, nullptr);
    }
  }

  std::optional<std::uint64_t> memory_limit_bytes;
  if (command_line.memory_limit_mib.has_value()) {
    auto converted =
        jpegtool::memory_limit_bytes_from_mib(*command_line.memory_limit_mib);
    if (!converted) {
      return emit_failure(
          failure(ExitCode::invalid_arguments, "arguments",
                  std::string(converted.error().message)),
          command_line.json, nullptr);
    }
    memory_limit_bytes = *converted;
  }

  std::optional<LoggingSession> logging;
  try {
    logging.emplace(command_line.verbose, command_line.log_file);
  } catch (const std::exception& error) {
    return emit_failure(
        failure(ExitCode::file_or_resource, "logging",
                "Unable to initialize logging: " + std::string(error.what())),
        command_line.json, nullptr);
  }
  const auto logger = logging->logger();

  try {
    if (command_line.batch) {
      return run_batch_with_jobs(command_line, std::move(*batch_plan),
                                 memory_limit_bytes, logger);
    }
    if (command_line.info) {
      return run_info(command_line, memory_limit_bytes, logger);
    }
    if (command_line.compare_path.has_value()) {
      return run_compare(command_line, memory_limit_bytes, logger);
    }
      if (command_line.filter_experiment) {
        return run_filter_experiment(command_line, memory_limit_bytes, logger);
      }
    return run_process(command_line, memory_limit_bytes, logger);
  } catch (const std::bad_alloc&) {
    return emit_failure(
        failure(ExitCode::file_or_resource, "process",
                "Not enough memory to process the JPEG."),
        command_line.json, logger);
  } catch (const std::exception& error) {
    return emit_failure(
        failure(ExitCode::file_or_resource, "process",
                "JPEGTool failed: " + std::string(error.what())),
        command_line.json, logger);
  }
}

}  // namespace jpegtool::cli

int wmain(int argc, wchar_t* argv[]) {
  // CLI messages are UTF-8. Match the console code page while this process
  // writes to an actual console; redirected output remains UTF-8 bytes.
  DWORD console_mode = 0;
  const HANDLE stdout_handle = GetStdHandle(STD_OUTPUT_HANDLE);
  const HANDLE stderr_handle = GetStdHandle(STD_ERROR_HANDLE);
  const bool has_console =
      (stdout_handle != INVALID_HANDLE_VALUE &&
       GetConsoleMode(stdout_handle, &console_mode)) ||
      (stderr_handle != INVALID_HANDLE_VALUE &&
       GetConsoleMode(stderr_handle, &console_mode));
  struct ConsoleCodePageGuard {
    UINT previous{};
    ~ConsoleCodePageGuard() {
      std::cout.flush();
      std::cerr.flush();
      if (previous != 0) {
        SetConsoleOutputCP(previous);
      }
    }
  } code_page;
  if (has_console) {
    const UINT previous = GetConsoleOutputCP();
    if (previous != 0 && previous != CP_UTF8 && SetConsoleOutputCP(CP_UTF8)) {
      code_page.previous = previous;
    }
  }
  try {
    std::vector<std::string> arguments;
    arguments.reserve(static_cast<std::size_t>(argc));
    for (int index = 0; index < argc; ++index) {
      arguments.push_back(jpegtool::cli::wide_to_utf8(argv[index]));
    }
    return jpegtool::cli::run_command(arguments);
  } catch (const std::exception& error) {
    std::cerr << "error: " << error.what() << '\n';
    return static_cast<int>(jpegtool::cli::ExitCode::invalid_arguments);
  } catch (...) {
    std::cerr << "error: JPEGTool failed with an unknown error\n";
    return static_cast<int>(jpegtool::cli::ExitCode::file_or_resource);
  }
}
