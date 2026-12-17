#include "jpegtool/publish.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <limits>
#include <new>
#include <string_view>
#include <utility>

#include "jpegtool/memory_budget.hpp"

namespace jpegtool {
namespace {

std::error_code last_error_code() {
  return {static_cast<int>(GetLastError()), std::system_category()};
}

std::error_code win32_error(DWORD error) {
  return {static_cast<int>(error), std::system_category()};
}

class ScopedHandle {
 public:
  explicit ScopedHandle(HANDLE handle = INVALID_HANDLE_VALUE) : handle_(handle) {}
  ScopedHandle(const ScopedHandle&) = delete;
  ScopedHandle& operator=(const ScopedHandle&) = delete;

  ~ScopedHandle() {
    if (handle_ != INVALID_HANDLE_VALUE && handle_ != nullptr) {
      CloseHandle(handle_);
    }
  }

  [[nodiscard]] HANDLE get() const { return handle_; }
  [[nodiscard]] bool valid() const {
    return handle_ != INVALID_HANDLE_VALUE && handle_ != nullptr;
  }

 private:
  HANDLE handle_;
};

std::uint64_t combine_filetime(const FILETIME& time) {
  return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) |
         static_cast<std::uint64_t>(time.dwLowDateTime);
}

FILETIME split_filetime(std::uint64_t time) {
  return FILETIME{
      .dwLowDateTime = static_cast<DWORD>(time & 0xffffffffULL),
      .dwHighDateTime = static_cast<DWORD>(time >> 32),
  };
}

PublishFileInfoResult inspect_native_file(const std::filesystem::path& path) {
  const HANDLE handle = CreateFileW(
      path.c_str(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    const DWORD error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
      return std::optional<PublishFileInfo>{};
    }
    return std::unexpected(win32_error(error));
  }
  const ScopedHandle guard(handle);

  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(handle, &info)) {
    return std::unexpected(last_error_code());
  }
  const std::uint64_t file_index =
      (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) |
      static_cast<std::uint64_t>(info.nFileIndexLow);
  return std::optional<PublishFileInfo>{PublishFileInfo{
      .identity = FileIdentity{info.dwVolumeSerialNumber, file_index},
      .is_directory = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0,
      .times = FileTimes{combine_filetime(info.ftCreationTime),
                         combine_filetime(info.ftLastWriteTime)},
  }};
}

std::expected<std::uint64_t, std::error_code> native_file_size(
    const std::filesystem::path& path) {
  const HANDLE handle = CreateFileW(
      path.c_str(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return std::unexpected(last_error_code());
  }
  const ScopedHandle guard(handle);

  LARGE_INTEGER size{};
  if (!GetFileSizeEx(handle, &size)) {
    return std::unexpected(last_error_code());
  }
  if (size.QuadPart < 0) {
    return std::unexpected(std::make_error_code(std::errc::file_too_large));
  }
  return static_cast<std::uint64_t>(size.QuadPart);
}

std::expected<std::filesystem::path, std::error_code>
native_create_temporary_file(const std::filesystem::path& target) {
  static std::atomic_uint64_t next_id{};
  auto directory = target.parent_path();
  if (directory.empty()) {
    directory = L".";
  }

  for (std::uint32_t attempt = 0; attempt < 256; ++attempt) {
    const std::wstring name = L".jpegtool-" +
                              std::to_wstring(GetCurrentProcessId()) + L"-" +
                              std::to_wstring(next_id.fetch_add(1)) + L".tmp";
    const std::filesystem::path temporary = directory / name;
    const HANDLE handle = CreateFileW(
        temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (handle != INVALID_HANDLE_VALUE) {
      const BOOL closed = CloseHandle(handle);
      if (!closed) {
        const auto error = last_error_code();
        DeleteFileW(temporary.c_str());
        return std::unexpected(error);
      }
      return temporary;
    }

    const DWORD error = GetLastError();
    if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS) {
      return std::unexpected(win32_error(error));
    }
  }

  return std::unexpected(std::make_error_code(std::errc::file_exists));
}

std::expected<std::uint64_t, std::error_code> native_write_temporary_file(
    const std::filesystem::path& path, std::span<const std::uint8_t> bytes) {
  const HANDLE handle = CreateFileW(
      path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
      FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_SEQUENTIAL_SCAN |
          FILE_FLAG_WRITE_THROUGH,
      nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return std::unexpected(last_error_code());
  }
  const ScopedHandle guard(handle);

  std::uint64_t written_total = 0;
  while (written_total < bytes.size()) {
    const auto remaining = bytes.size() - static_cast<std::size_t>(written_total);
    const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(
        remaining, static_cast<std::size_t>(std::numeric_limits<DWORD>::max())));
    DWORD written = 0;
    if (!WriteFile(handle, bytes.data() + written_total, chunk, &written,
                   nullptr)) {
      return std::unexpected(last_error_code());
    }
    if (written == 0) {
      return std::unexpected(std::make_error_code(std::errc::io_error));
    }
    written_total += written;
  }

  if (!FlushFileBuffers(handle)) {
    return std::unexpected(last_error_code());
  }
  return written_total;
}

std::expected<std::vector<std::uint8_t>, std::error_code> native_read_file(
    const std::filesystem::path& path) {
  const HANDLE handle = CreateFileW(
      path.c_str(), GENERIC_READ,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return std::unexpected(last_error_code());
  }
  const ScopedHandle guard(handle);

  LARGE_INTEGER size{};
  if (!GetFileSizeEx(handle, &size)) {
    return std::unexpected(last_error_code());
  }
  if (size.QuadPart < 0 ||
      static_cast<unsigned long long>(size.QuadPart) >
          std::numeric_limits<std::size_t>::max()) {
    return std::unexpected(std::make_error_code(std::errc::file_too_large));
  }

  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size.QuadPart));
  std::size_t read_total = 0;
  while (read_total < bytes.size()) {
    const auto remaining = bytes.size() - read_total;
    const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(
        remaining, static_cast<std::size_t>(std::numeric_limits<DWORD>::max())));
    DWORD read = 0;
    if (!ReadFile(handle, bytes.data() + read_total, chunk, &read, nullptr)) {
      return std::unexpected(last_error_code());
    }
    if (read == 0) {
      return std::unexpected(std::make_error_code(std::errc::io_error));
    }
    read_total += read;
  }
  return bytes;
}

std::expected<void, std::error_code> native_commit_temporary_file(
    const std::filesystem::path& temporary,
    const std::filesystem::path& target,
    std::optional<FileIdentity> expected_target) {
  const auto current_target = inspect_native_file(target);
  if (!current_target) {
    return std::unexpected(current_target.error());
  }
  if (current_target->has_value() != expected_target.has_value() ||
      (current_target->has_value() &&
       current_target->value().identity != expected_target.value())) {
    return std::unexpected(std::make_error_code(std::errc::file_exists));
  }

  if (expected_target.has_value()) {
    if (!ReplaceFileW(target.c_str(), temporary.c_str(), nullptr,
                      REPLACEFILE_WRITE_THROUGH, nullptr, nullptr)) {
      return std::unexpected(last_error_code());
    }
    return {};
  }

  if (!MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH)) {
    return std::unexpected(last_error_code());
  }
  return {};
}

std::expected<void, std::error_code> native_set_times(
    const std::filesystem::path& path, const FileTimes& times) {
  const HANDLE handle = CreateFileW(
      path.c_str(), FILE_WRITE_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return std::unexpected(last_error_code());
  }
  const ScopedHandle guard(handle);

  const FILETIME creation = split_filetime(times.creation_time_100ns);
  const FILETIME modified = split_filetime(times.last_write_time_100ns);
  if (!SetFileTime(handle, &creation, nullptr, &modified)) {
    return std::unexpected(last_error_code());
  }
  return {};
}

std::expected<void, std::error_code> native_remove_file(
    const std::filesystem::path& path) {
  if (DeleteFileW(path.c_str())) {
    return {};
  }
  const DWORD error = GetLastError();
  if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
    return {};
  }
  return std::unexpected(win32_error(error));
}

PublishError make_error(PublishErrorCode code, std::string message) {
  return PublishError{.code = code, .message = std::move(message)};
}

const PublishFileOperations& operations_for(
    const std::shared_ptr<const PublishFileOperations>& provided,
    const PublishFileOperations& native) {
  return provided ? *provided : native;
}

bool operations_are_usable(const PublishFileOperations& operations,
                           bool verify) {
  return operations.inspect && operations.create_temporary_file &&
         operations.write_temporary_file && operations.file_size &&
         operations.commit_temporary_file && operations.remove_file &&
         (!verify || static_cast<bool>(operations.read_file));
}

std::expected<PublishFileInfo, PublishError> inspect_required(
    const PublishFileOperations& operations,
    const std::filesystem::path& path, PublishErrorCode missing_code,
    std::string_view missing_message) {
  auto info = operations.inspect(path);
  if (!info) {
    return std::unexpected(make_error(
        PublishErrorCode::filesystem_failure,
        "Unable to inspect a publish path: " + info.error().message()));
  }
  if (!info->has_value()) {
    return std::unexpected(
        make_error(missing_code, std::string(missing_message)));
  }
  return info->value();
}

std::expected<void, PublishError> check_input_identity(
    const PublishInputFile& input, const PublishFileOperations& operations) {
  auto info = inspect_required(operations, input.path,
                               PublishErrorCode::input_not_found,
                               "The input file no longer exists.");
  if (!info) {
    return std::unexpected(info.error());
  }
  if (info->is_directory || info->identity != input.identity) {
    return std::unexpected(make_error(
        PublishErrorCode::input_changed,
        "The input file identity changed before publication."));
  }
  return {};
}

struct TargetSnapshot {
  bool exists{};
  std::optional<FileIdentity> identity;
};

std::expected<TargetSnapshot, PublishError> inspect_target(
    const PublishInputFile& input, const std::filesystem::path& target,
    const PublishFileOperations& operations, bool overwrite) {
  auto target_info = operations.inspect(target);
  if (!target_info) {
    return std::unexpected(make_error(
        PublishErrorCode::filesystem_failure,
        "Unable to inspect the output target: " +
            target_info.error().message()));
  }
  if (!target_info->has_value()) {
    return TargetSnapshot{};
  }
  if (target_info->value().is_directory) {
    return std::unexpected(make_error(
        PublishErrorCode::target_is_directory,
        "The output target is a directory."));
  }
  if (target_info->value().identity == input.identity) {
    return std::unexpected(make_error(
        PublishErrorCode::input_alias,
        "The output target identifies the input file."));
  }
  if (!overwrite) {
    return std::unexpected(make_error(
        PublishErrorCode::target_exists,
        "The output target already exists; overwrite was not requested."));
  }
  return TargetSnapshot{true, target_info->value().identity};
}

std::expected<std::uint64_t, PublishError> expected_image_memory_bytes(
    const JpegImage& image) {
  std::uint64_t bytes = sizeof(JpegImage);
  const auto add = [&bytes](std::uint64_t value) {
    if (value > std::numeric_limits<std::uint64_t>::max() - bytes) {
      return false;
    }
    bytes += value;
    return true;
  };
  const auto add_vector = [&add](std::size_t capacity, std::size_t item_size) {
    if (capacity > std::numeric_limits<std::uint64_t>::max() / item_size) {
      return false;
    }
    return add(static_cast<std::uint64_t>(capacity) * item_size);
  };

  for (const auto& component : image.components) {
    if (!add(sizeof(JpegComponent)) ||
        !add_vector(component.blocks.capacity(), sizeof(JpegBlock))) {
      return std::unexpected(make_error(
          PublishErrorCode::resource_limit,
          "The expected JPEG structure exceeds addressable memory."));
    }
  }
  for (const auto& marker : image.markers) {
    if (!add(sizeof(JpegMarker)) || !add_vector(marker.data.capacity(), 1)) {
      return std::unexpected(make_error(
          PublishErrorCode::resource_limit,
          "The expected JPEG metadata exceeds addressable memory."));
    }
  }
  return bytes;
}

bool same_image_info(const JpegImageInfo& expected,
                     const JpegImageInfo& actual) {
  return expected.width == actual.width &&
         expected.height == actual.height &&
         expected.data_precision == actual.data_precision &&
         expected.sampling == actual.sampling &&
         expected.encoding == actual.encoding &&
         expected.has_jfif_marker == actual.has_jfif_marker &&
         expected.jfif_major_version == actual.jfif_major_version &&
         expected.jfif_minor_version == actual.jfif_minor_version &&
         expected.density_unit == actual.density_unit &&
         expected.x_density == actual.x_density &&
         expected.y_density == actual.y_density &&
         expected.has_adobe_marker == actual.has_adobe_marker &&
         expected.adobe_transform == actual.adobe_transform;
}

bool same_component_layout(const JpegComponent& expected,
                           const JpegComponent& actual) {
  return expected.component_id == actual.component_id &&
         expected.horizontal_sampling_factor ==
             actual.horizontal_sampling_factor &&
         expected.vertical_sampling_factor == actual.vertical_sampling_factor &&
         expected.sample_width == actual.sample_width &&
         expected.sample_height == actual.sample_height &&
         expected.block_columns == actual.block_columns &&
         expected.block_rows == actual.block_rows;
}

bool same_markers(const std::vector<JpegMarker>& expected,
                  const std::vector<JpegMarker>& actual) {
  if (expected.size() != actual.size()) {
    return false;
  }
  for (std::size_t i = 0; i < expected.size(); ++i) {
    // Sequence values describe source offsets; marker order and payloads are
    // the metadata identity that must survive encoding.
    if (expected[i].code != actual[i].code ||
        expected[i].original_data_length != actual[i].original_data_length ||
        expected[i].data != actual[i].data) {
      return false;
    }
  }
  return true;
}

std::expected<void, PublishError> verify_image(const JpegImage& expected,
                                               const JpegImage& actual) {
  if (!same_image_info(expected.info, actual.info)) {
    return std::unexpected(make_error(
        PublishErrorCode::verification_failed,
        "The read-back JPEG structure differs from the prepared output."));
  }
  for (std::size_t i = 0; i < expected.components.size(); ++i) {
    if (!same_component_layout(expected.components[i], actual.components[i])) {
      return std::unexpected(make_error(
          PublishErrorCode::verification_failed,
          "A read-back JPEG component layout differs from the prepared output."));
    }
  }
  if (!same_markers(expected.markers, actual.markers)) {
    return std::unexpected(make_error(
        PublishErrorCode::verification_failed,
        "A read-back JPEG metadata marker differs from the prepared output."));
  }

  auto comparison = compare_coefficients(expected, actual);
  if (!comparison) {
    return std::unexpected(make_error(
        PublishErrorCode::verification_failed,
        "The read-back coefficient comparison failed: " +
            comparison.error().message));
  }
  if (!comparison->image_dimensions_match) {
    return std::unexpected(make_error(
        PublishErrorCode::verification_failed,
        "Read-back JPEG dimensions differ from the prepared output."));
  }
  for (const auto& component : comparison->components) {
    if (!component.coefficients_comparable ||
        !component.differing_coefficient_count.has_value()) {
      return std::unexpected(make_error(
          PublishErrorCode::verification_failed,
          "Read-back JPEG component coefficients are not comparable."));
    }
    if (*component.differing_coefficient_count != 0) {
      auto error = make_error(
          PublishErrorCode::verification_failed,
          "Read-back JPEG effective coefficients differ from the prepared output.");
      error.coefficient_difference = component.first_difference;
      return std::unexpected(std::move(error));
    }
    if (!component.quantization_table.has_value() ||
        component.quantization_table->differing_entry_count != 0) {
      return std::unexpected(make_error(
          PublishErrorCode::verification_failed,
          "Read-back JPEG effective quantization tables differ from the prepared output."));
    }
  }
  if (comparison->icc_profile.status != IccProfileComparisonStatus::identical) {
    return std::unexpected(make_error(
        PublishErrorCode::verification_failed,
        "Read-back JPEG ICC profile differs from the prepared output."));
  }
  return {};
}

class TemporaryFileCleanup {
 public:
  TemporaryFileCleanup(const PublishFileOperations& operations,
                       std::filesystem::path path)
      : operations_(operations), path_(std::move(path)) {}
  TemporaryFileCleanup(const TemporaryFileCleanup&) = delete;
  TemporaryFileCleanup& operator=(const TemporaryFileCleanup&) = delete;

  ~TemporaryFileCleanup() { (void)cleanup(); }

  std::expected<void, std::error_code> cleanup() noexcept {
    if (!active_) {
      return {};
    }
    try {
      auto removed = operations_.remove_file(path_);
      if (!removed) {
        return std::unexpected(removed.error());
      }
      active_ = false;
      return {};
    } catch (...) {
      return std::unexpected(std::make_error_code(std::errc::io_error));
    }
  }

  void release() noexcept { active_ = false; }

 private:
  const PublishFileOperations& operations_;
  std::filesystem::path path_;
  bool active_{true};
};

std::expected<void, PublishError> ensure_same_directory(
    const std::filesystem::path& temporary,
    const std::filesystem::path& target,
    const PublishFileOperations& operations) {
  auto target_parent = target.parent_path();
  auto temporary_parent = temporary.parent_path();
  if (target_parent.empty()) {
    target_parent = L".";
  }
  if (temporary_parent.empty()) {
    temporary_parent = L".";
  }
  auto target_directory = inspect_required(
      operations, target_parent, PublishErrorCode::filesystem_failure,
      "The output directory does not exist.");
  auto temporary_directory = inspect_required(
      operations, temporary_parent, PublishErrorCode::temporary_file_failure,
      "The temporary output directory does not exist.");
  if (!target_directory) {
    return std::unexpected(target_directory.error());
  }
  if (!temporary_directory) {
    return std::unexpected(temporary_directory.error());
  }
  if (!target_directory->is_directory ||
      !temporary_directory->is_directory ||
      target_directory->identity != temporary_directory->identity) {
    return std::unexpected(make_error(
        PublishErrorCode::temporary_file_failure,
        "The staging file is not in the target directory."));
  }
  return {};
}

}  // namespace

PublishFileOperations make_native_publish_file_operations() {
  return PublishFileOperations{
      .inspect = inspect_native_file,
      .create_temporary_file = native_create_temporary_file,
      .write_temporary_file = native_write_temporary_file,
      .file_size = native_file_size,
      .read_file = native_read_file,
      .commit_temporary_file = native_commit_temporary_file,
      .remove_file = native_remove_file,
      .set_times = native_set_times,
  };
}

std::expected<PublishInputFile, PublishError> capture_publish_input(
    const std::filesystem::path& path,
    const PublishFileOperations* file_operations) {
  try {
    const PublishFileOperations native = make_native_publish_file_operations();
    const auto& operations = file_operations == nullptr ? native : *file_operations;
    if (!operations.inspect) {
      return std::unexpected(make_error(
          PublishErrorCode::invalid_argument,
          "The file operations do not provide an inspection callback."));
    }
    std::error_code absolute_error;
    const auto absolute_path = std::filesystem::absolute(path, absolute_error);
    if (absolute_error) {
      return std::unexpected(make_error(
          PublishErrorCode::filesystem_failure,
          "Unable to resolve the input path: " + absolute_error.message()));
    }
    auto info = operations.inspect(absolute_path);
    if (!info) {
      return std::unexpected(make_error(
          PublishErrorCode::filesystem_failure,
          "Unable to inspect the input file: " + info.error().message()));
    }
    if (!info->has_value()) {
      return std::unexpected(make_error(PublishErrorCode::input_not_found,
                                        "The input file does not exist."));
    }
    if (info->value().is_directory) {
      return std::unexpected(make_error(PublishErrorCode::invalid_argument,
                                        "The input path is a directory."));
    }
    return PublishInputFile{absolute_path, info->value().identity,
                            info->value().times};
  } catch (const std::bad_alloc&) {
    return std::unexpected(make_error(PublishErrorCode::resource_limit,
                                      "Not enough memory to inspect the input."));
  } catch (const std::exception& exception) {
    return std::unexpected(make_error(
        PublishErrorCode::filesystem_failure,
        "Unable to inspect the input file: " + std::string(exception.what())));
  }
}

std::expected<PublishResult, PublishError> publish_jpeg(
    const PublishInputFile& input, const std::filesystem::path& target,
    const std::vector<std::uint8_t>& prepared_bytes,
    const JpegImage& expected_image, PublishOptions options) {
  PublishFileOperations native;
  try {
    native = make_native_publish_file_operations();
  } catch (const std::bad_alloc&) {
    return std::unexpected(make_error(PublishErrorCode::resource_limit,
                                      "Not enough memory to initialize file operations."));
  } catch (const std::exception& exception) {
    return std::unexpected(make_error(
        PublishErrorCode::filesystem_failure,
        "Unable to initialize file operations: " +
            std::string(exception.what())));
  }
  const auto& operations = operations_for(options.file_operations, native);
  std::optional<TemporaryFileCleanup> cleanup;
  const auto publish_started = std::chrono::steady_clock::now();
  double readback_verification_elapsed_ms = 0.0;

  const auto fail = [&](PublishError error)
      -> std::expected<PublishResult, PublishError> {
    if (cleanup.has_value()) {
      auto removed = cleanup->cleanup();
      if (!removed) {
        error.message += " Temporary file cleanup also failed: ";
        error.message += removed.error().message();
      }
    }
    return std::unexpected(std::move(error));
  };

  try {
    if (target.empty() || input.path.empty() || prepared_bytes.empty()) {
      return fail(make_error(PublishErrorCode::invalid_argument,
                             "Input, target, and prepared JPEG bytes must be non-empty."));
    }
    if (!operations_are_usable(operations, options.verify)) {
      return fail(make_error(
          PublishErrorCode::invalid_argument,
          "The supplied publish file operations are incomplete."));
    }

    auto input_identity = check_input_identity(input, operations);
    if (!input_identity) {
      return fail(input_identity.error());
    }
    auto initial_target = inspect_target(input, target, operations,
                                         options.overwrite);
    if (!initial_target) {
      return fail(initial_target.error());
    }

    auto temporary = operations.create_temporary_file(target);
    if (!temporary) {
      return fail(make_error(
          PublishErrorCode::temporary_file_failure,
          "Unable to create a unique staging file: " +
              temporary.error().message()));
    }
    cleanup.emplace(operations, *temporary);

    auto same_directory =
        ensure_same_directory(*temporary, target, operations);
    if (!same_directory) {
      return fail(same_directory.error());
    }
    auto temporary_info = operations.inspect(*temporary);
    if (!temporary_info || !temporary_info->has_value() ||
        temporary_info->value().is_directory) {
      return fail(make_error(
          PublishErrorCode::temporary_file_failure,
          "The staging file could not be inspected."));
    }
    if (temporary_info->value().identity == input.identity ||
        (initial_target->identity.has_value() &&
         temporary_info->value().identity == initial_target->identity)) {
      return fail(make_error(
          PublishErrorCode::temporary_file_failure,
          "The staging file aliases an input or existing output file."));
    }

    auto written = operations.write_temporary_file(*temporary, prepared_bytes);
    if (!written) {
      return fail(make_error(
          PublishErrorCode::output_write_failure,
          "Unable to write the complete staging file: " +
              written.error().message()));
    }
    if (*written != prepared_bytes.size()) {
      return fail(make_error(
          PublishErrorCode::byte_count_mismatch,
          "The staging write byte count differs from the prepared output."));
    }
    auto staged_size = operations.file_size(*temporary);
    if (!staged_size) {
      return fail(make_error(
          PublishErrorCode::filesystem_failure,
          "Unable to check the staging file size: " +
              staged_size.error().message()));
    }
    if (*staged_size != prepared_bytes.size()) {
      return fail(make_error(
          PublishErrorCode::byte_count_mismatch,
          "The staging file size differs from the prepared output."));
    }

    PublishVerification verification = PublishVerification::skipped;
    if (options.verify) {
      const auto verification_started = std::chrono::steady_clock::now();
      std::optional<std::uint64_t> reader_memory_limit;
      if (options.memory_limit_mib.has_value()) {
        auto limit_bytes = memory_limit_bytes_from_mib(*options.memory_limit_mib);
        if (!limit_bytes) {
          const auto code =
              limit_bytes.error().code == MemoryBudgetErrorCode::invalid_limit ||
                      limit_bytes.error().code == MemoryBudgetErrorCode::overflow
                  ? PublishErrorCode::invalid_argument
                  : PublishErrorCode::resource_limit;
          return fail(make_error(code, std::string(limit_bytes.error().message)));
        }
        auto expected_bytes = expected_image_memory_bytes(expected_image);
        if (!expected_bytes) {
          return fail(expected_bytes.error());
        }
        const std::array<MemoryAllocationEstimate, 2> live_allocations{{
            {"prepared JPEG expectation", *expected_bytes},
            {"read-back JPEG bytes", *staged_size},
        }};
        const std::array<MemoryStageRequest, 1> stages{{
            {MemoryStage::verification, live_allocations},
        }};
        auto plan = plan_memory_budget(stages, options.memory_limit_mib);
        if (!plan) {
          return fail(make_error(PublishErrorCode::resource_limit,
                                 std::string(plan.error().message)));
        }
        if (*expected_bytes >= *limit_bytes) {
          return fail(make_error(
              PublishErrorCode::resource_limit,
              "The expected output structure exhausts the verification memory limit."));
        }
        reader_memory_limit = *limit_bytes - *expected_bytes;
        if (*staged_size > *reader_memory_limit) {
          return fail(make_error(
              PublishErrorCode::resource_limit,
              "The read-back JPEG bytes exceed the verification memory limit."));
        }
      }

      auto readback_bytes = operations.read_file(*temporary);
      if (!readback_bytes) {
        return fail(make_error(
            PublishErrorCode::verification_read_failure,
            "Unable to read the staging file for verification: " +
                readback_bytes.error().message()));
      }
      if (readback_bytes->size() != prepared_bytes.size()) {
        return fail(make_error(
            PublishErrorCode::byte_count_mismatch,
            "The read-back byte count differs from the prepared output."));
      }
      JpegReadOptions read_options;
      read_options.memory_limit_bytes = reader_memory_limit;
      auto readback = read_jpeg(*readback_bytes, read_options);
      if (!readback) {
        auto error = make_error(
            readback.error().code == JpegReadErrorCode::resource_limit
                ? PublishErrorCode::resource_limit
                : PublishErrorCode::verification_read_failure,
            "Unable to read the staging JPEG for verification: " +
                readback.error().message);
        error.read_error = readback.error();
        return fail(std::move(error));
      }
      auto verified = verify_image(expected_image, *readback);
      if (!verified) {
        return fail(verified.error());
      }
      verification = PublishVerification::verified;
      readback_verification_elapsed_ms =
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - verification_started)
              .count();
    }

    std::vector<std::string> warnings;
    if (options.preserve_timestamps) {
      if (!input.times.has_value() || !operations.set_times) {
        warnings.emplace_back(
            "The source timestamps could not be read or restored completely.");
      } else {
        auto set = operations.set_times(*temporary, *input.times);
        if (!set) {
          warnings.emplace_back(
              "The source timestamps could not be restored: " +
              set.error().message());
        }
      }
    }

    auto still_same_input = check_input_identity(input, operations);
    if (!still_same_input) {
      return fail(still_same_input.error());
    }
    auto current_target = operations.inspect(target);
    if (!current_target) {
      return fail(make_error(
          PublishErrorCode::filesystem_failure,
          "Unable to recheck the output target: " +
              current_target.error().message()));
    }
    if (current_target->has_value() != initial_target->exists ||
        (current_target->has_value() &&
         current_target->value().identity != initial_target->identity)) {
      return fail(make_error(
          PublishErrorCode::target_changed,
          "The output target changed while the JPEG was being prepared."));
    }
    if (current_target->has_value() &&
        current_target->value().identity == input.identity) {
      return fail(make_error(PublishErrorCode::input_alias,
                             "The output target now identifies the input file."));
    }

    auto committed = operations.commit_temporary_file(
        *temporary, target, initial_target->identity);
    if (!committed) {
      const bool raced = committed.error() == std::errc::file_exists ||
                         committed.error() == std::errc::state_not_recoverable ||
                         committed.error() == std::errc::no_such_file_or_directory;
      return fail(make_error(
          raced ? PublishErrorCode::target_changed
                : PublishErrorCode::filesystem_failure,
          "Unable to publish the verified JPEG: " +
              committed.error().message()));
    }
    cleanup->release();

    const double total_publish_elapsed_ms =
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - publish_started)
            .count();
    return PublishResult{
        .output_path = target,
        .bytes_written = *staged_size,
        .verification = verification,
        .warnings = std::move(warnings),
        .readback_verification_elapsed_ms = readback_verification_elapsed_ms,
        .staging_and_publish_elapsed_ms =
            std::max(0.0, total_publish_elapsed_ms -
                              readback_verification_elapsed_ms),
    };
  } catch (const std::bad_alloc&) {
    return fail(make_error(PublishErrorCode::resource_limit,
                           "Not enough memory to stage or verify the JPEG."));
  } catch (const std::exception& exception) {
    return fail(make_error(PublishErrorCode::filesystem_failure,
                           "JPEG publication failed: " +
                               std::string(exception.what())));
  } catch (...) {
    return fail(make_error(PublishErrorCode::filesystem_failure,
                           "JPEG publication failed with an unknown error."));
  }
}

std::expected<PublishResult, PublishError> write_and_publish_jpeg(
    const PublishInputFile& input, const std::filesystem::path& target,
    const JpegImage& source_image, const JpegImage& transformed_image,
    MetadataTransformRequest metadata_request,
    JpegWriteOptions write_options, PublishOptions publish_options,
    std::optional<std::uint64_t> expected_encoded_byte_count) {
  auto metadata =
      prepare_metadata_for_write(source_image, transformed_image,
                                 metadata_request);
  if (!metadata) {
    auto error = make_error(PublishErrorCode::metadata_failure,
                            "Metadata preflight failed: " +
                                metadata.error().message);
    error.metadata_error = metadata.error();
    return std::unexpected(std::move(error));
  }

  const auto encode_started = std::chrono::steady_clock::now();
  auto encoded = write_jpeg_coefficients(metadata->image, write_options);
  const double final_encode_elapsed_ms =
      std::chrono::duration<double, std::milli>(
          std::chrono::steady_clock::now() - encode_started)
          .count();
  if (!encoded) {
    auto error = make_error(PublishErrorCode::encoding_failure,
                            "JPEG encoding failed: " + encoded.error().message);
    error.write_error = encoded.error();
    return std::unexpected(std::move(error));
  }
  if (expected_encoded_byte_count.has_value() &&
      encoded->size() != *expected_encoded_byte_count) {
    return std::unexpected(make_error(
        PublishErrorCode::byte_count_mismatch,
        "The final encoded byte count differs from the selected auto trial."));
  }

  JpegImage expected = std::move(metadata->image);
  if (write_options.scan_mode == JpegScanMode::sequential) {
    expected.info.encoding = JpegEncoding::baseline;
  } else if (write_options.scan_mode == JpegScanMode::progressive) {
    expected.info.encoding = JpegEncoding::progressive;
  }

  auto result = publish_jpeg(input, target, *encoded, expected,
                             std::move(publish_options));
  if (result) {
    result->final_encode_elapsed_ms = final_encode_elapsed_ms;
    for (const auto& warning : metadata->warnings) {
      result->warnings.push_back(warning.message);
    }
  }
  return result;
}

}  // namespace jpegtool
