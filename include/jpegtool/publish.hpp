#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include "jpegtool/coefficient_compare.hpp"
#include "jpegtool/jpeg_reader.hpp"
#include "jpegtool/jpeg_writer.hpp"
#include "jpegtool/metadata.hpp"

namespace jpegtool {

struct FileIdentity {
  // Volume serial number and file index obtained from a Windows file handle.
  std::uint32_t volume_serial{};
  std::uint64_t file_index{};

  friend bool operator==(const FileIdentity&, const FileIdentity&) = default;
};

struct FileTimes {
  // Windows FILETIME ticks: 100 ns intervals since 1601-01-01 UTC.
  std::uint64_t creation_time_100ns{};
  std::uint64_t last_write_time_100ns{};
};

struct PublishFileInfo {
  FileIdentity identity;
  bool is_directory{};
  std::optional<FileTimes> times;
};

using PublishFileInfoResult =
    std::expected<std::optional<PublishFileInfo>, std::error_code>;

// These callbacks are a public filesystem seam for deterministic failure-path
// tests. A successful write callback must flush and close the temporary file.
struct PublishFileOperations {
  std::function<PublishFileInfoResult(const std::filesystem::path&)> inspect;
  std::function<std::expected<std::filesystem::path, std::error_code>(
      const std::filesystem::path&)>
      create_temporary_file;
  std::function<std::expected<std::uint64_t, std::error_code>(
      const std::filesystem::path&, std::span<const std::uint8_t>)>
      write_temporary_file;
  std::function<std::expected<std::uint64_t, std::error_code>(
      const std::filesystem::path&)>
      file_size;
  std::function<std::expected<std::vector<std::uint8_t>, std::error_code>(
      const std::filesystem::path&)>
      read_file;
  std::function<std::expected<void, std::error_code>(
      const std::filesystem::path&, const std::filesystem::path&,
      std::optional<FileIdentity>)>
      commit_temporary_file;
  std::function<std::expected<void, std::error_code>(
      const std::filesystem::path&)>
      remove_file;
  std::function<std::expected<void, std::error_code>(
      const std::filesystem::path&, const FileTimes&)>
      set_times;
};

struct PublishInputFile {
  std::filesystem::path path;
  FileIdentity identity;
  std::optional<FileTimes> times;
};

enum class PublishErrorCode {
  invalid_argument,
  input_not_found,
  input_changed,
  input_alias,
  target_is_directory,
  target_exists,
  target_changed,
  temporary_file_failure,
  output_write_failure,
  byte_count_mismatch,
  verification_read_failure,
  verification_failed,
  filesystem_failure,
  resource_limit,
  metadata_failure,
  encoding_failure,
};

struct PublishError {
  PublishErrorCode code{};
  std::string message;
  std::optional<CoefficientDifference> coefficient_difference;
  std::optional<MetadataError> metadata_error;
  std::optional<JpegWriteError> write_error;
  std::optional<JpegReadError> read_error;
};

enum class PublishVerification { verified, skipped };

struct PublishResult {
  std::filesystem::path output_path;
  std::uint64_t bytes_written{};
  PublishVerification verification{PublishVerification::verified};
  std::vector<std::string> warnings;
  double final_encode_elapsed_ms{};
  double readback_verification_elapsed_ms{};
  double staging_and_publish_elapsed_ms{};
};

struct PublishOptions {
  // Disabling verification skips only staged-file readback and comparison.
  bool verify{true};
  bool overwrite{};
  bool preserve_timestamps{};
  std::optional<std::uint64_t> memory_limit_mib;
  std::shared_ptr<const PublishFileOperations> file_operations;
};

[[nodiscard]] PublishFileOperations make_native_publish_file_operations();

// Capture before reading or transforming the source. Publication checks this
// identity again so an input replacement cannot silently change the source.
[[nodiscard]] std::expected<PublishInputFile, PublishError>
capture_publish_input(const std::filesystem::path& path,
                      const PublishFileOperations* file_operations = nullptr);

// Publishes bytes that have already passed metadata preflight. The expected
// image must describe those bytes; use write_and_publish_jpeg to perform that
// preflight and coefficient encoding in this module.
[[nodiscard]] std::expected<PublishResult, PublishError> publish_jpeg(
    const PublishInputFile& input, const std::filesystem::path& target,
    const std::vector<std::uint8_t>& prepared_bytes,
    const JpegImage& expected_image, PublishOptions options = {});

// Performs metadata preflight, coefficient encoding, and then stages and
// publishes the prepared JPEG. Metadata failures occur before file staging.
[[nodiscard]] std::expected<PublishResult, PublishError>
write_and_publish_jpeg(const PublishInputFile& input,
                       const std::filesystem::path& target,
                       const JpegImage& source_image,
                       const JpegImage& transformed_image,
                       MetadataTransformRequest metadata_request = {},
                       JpegWriteOptions write_options = {},
                       PublishOptions publish_options = {},
                       std::optional<std::uint64_t>
                           expected_encoded_byte_count = std::nullopt);

}  // namespace jpegtool
