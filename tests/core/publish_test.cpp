#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <jpeglib.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <system_error>
#include <vector>

#include <gtest/gtest.h>

#include "jpegtool/jpeg_reader.hpp"
#include "jpegtool/jpeg_writer.hpp"
#include "jpegtool/publish.hpp"

namespace {

std::vector<std::uint8_t> make_source_jpeg() {
  jpeg_compress_struct compressor{};
  jpeg_error_mgr error{};
  compressor.err = jpeg_std_error(&error);
  jpeg_create_compress(&compressor);

  unsigned char* encoded = nullptr;
  unsigned long encoded_size = 0;
  jpeg_mem_dest(&compressor, &encoded, &encoded_size);
  compressor.image_width = 19;
  compressor.image_height = 17;
  compressor.input_components = 3;
  compressor.in_color_space = JCS_YCbCr;
  jpeg_set_defaults(&compressor);
  jpeg_set_quality(&compressor, 90, TRUE);
  jpeg_start_compress(&compressor, TRUE);

  const unsigned char app_payload[] = {'p', 'u', 'b', 0, 'l', 'i', 's', 'h'};
  const unsigned char comment_payload[] = {'m', 'e', 't', 'a', 'd', 'a', 't', 'a'};
  jpeg_write_marker(&compressor, JPEG_APP0 + 3, app_payload,
                    sizeof(app_payload));
  jpeg_write_marker(&compressor, JPEG_COM, comment_payload,
                    sizeof(comment_payload));

  std::vector<JSAMPLE> row(compressor.image_width * 3);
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

class TemporaryDirectory {
 public:
  TemporaryDirectory() {
    static std::atomic_uint64_t next_id{};
    path_ = std::filesystem::temp_directory_path() /
            ("jpegtool-publish-test-" +
             std::to_string(next_id.fetch_add(1)));
    std::filesystem::create_directories(path_);
  }

  ~TemporaryDirectory() {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }

  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

void write_bytes(const std::filesystem::path& path,
                 const std::vector<std::uint8_t>& bytes) {
  std::ofstream file(path, std::ios::binary);
  ASSERT_TRUE(file.good());
  file.write(reinterpret_cast<const char*>(bytes.data()),
             static_cast<std::streamsize>(bytes.size()));
  ASSERT_TRUE(file.good());
}

std::vector<std::uint8_t> read_bytes(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(file), {});
}

std::size_t count_staging_files(const std::filesystem::path& directory) {
  std::size_t count = 0;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    if (entry.path().filename().wstring().starts_with(L".jpegtool-")) {
      ++count;
    }
  }
  return count;
}

TEST(JpegPublish, PublishesAndVerifiesPreparedOutputByDefault) {
  TemporaryDirectory directory;
  const auto source_bytes = make_source_jpeg();
  const auto source = jpegtool::read_jpeg(source_bytes);
  ASSERT_TRUE(source.has_value());
  const auto prepared = jpegtool::write_jpeg_coefficients(*source);
  ASSERT_TRUE(prepared.has_value());

  const auto input_path = directory.path() / "input.jpg";
  const auto output_path = directory.path() / "output.jpg";
  write_bytes(input_path, source_bytes);
  const auto input = jpegtool::capture_publish_input(input_path);
  ASSERT_TRUE(input.has_value());

  const auto result = jpegtool::publish_jpeg(*input, output_path, *prepared,
                                             *source);
  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  EXPECT_EQ(result->verification, jpegtool::PublishVerification::verified);
  EXPECT_EQ(result->bytes_written, prepared->size());
  EXPECT_EQ(read_bytes(output_path), *prepared);
}

TEST(JpegPublish, MetadataPreflightAndWriterFeedVerifiedPublication) {
  TemporaryDirectory directory;
  const auto source_bytes = make_source_jpeg();
  const auto source = jpegtool::read_jpeg(source_bytes);
  ASSERT_TRUE(source.has_value());

  const auto input_path = directory.path() / "input.jpg";
  const auto output_path = directory.path() / "output.jpg";
  write_bytes(input_path, source_bytes);
  const auto input = jpegtool::capture_publish_input(input_path);
  ASSERT_TRUE(input.has_value());

  const auto result = jpegtool::write_and_publish_jpeg(
      *input, output_path, *source, *source);
  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  EXPECT_EQ(result->verification, jpegtool::PublishVerification::verified);
  EXPECT_FALSE(result->warnings.empty());
  const auto output = jpegtool::read_jpeg(read_bytes(output_path));
  ASSERT_TRUE(output.has_value());
  ASSERT_EQ(output->markers.size(), source->markers.size());
  for (std::size_t i = 0; i < source->markers.size(); ++i) {
    EXPECT_EQ(output->markers[i].code, source->markers[i].code);
    EXPECT_EQ(output->markers[i].data, source->markers[i].data);
  }
}

TEST(JpegPublish, FinalEncodingCountMismatchFailsBeforeStaging) {
  TemporaryDirectory directory;
  const auto source_bytes = make_source_jpeg();
  const auto source = jpegtool::read_jpeg(source_bytes);
  ASSERT_TRUE(source.has_value());

  const auto input_path = directory.path() / "input.jpg";
  const auto output_path = directory.path() / "output.jpg";
  write_bytes(input_path, source_bytes);
  const auto input = jpegtool::capture_publish_input(input_path);
  ASSERT_TRUE(input.has_value());
  const auto encoded = jpegtool::write_jpeg_coefficients(*source);
  ASSERT_TRUE(encoded.has_value());

  const auto result = jpegtool::write_and_publish_jpeg(
      *input, output_path, *source, *source, {}, {}, {}, encoded->size() + 1);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code,
            jpegtool::PublishErrorCode::byte_count_mismatch);
  EXPECT_FALSE(std::filesystem::exists(output_path));
  EXPECT_EQ(count_staging_files(directory.path()), 0);
}

TEST(JpegPublish, InterruptedWritePreservesOldTargetAndCleansStagingFile) {
  TemporaryDirectory directory;
  const auto source_bytes = make_source_jpeg();
  const auto source = jpegtool::read_jpeg(source_bytes);
  ASSERT_TRUE(source.has_value());
  const auto prepared = jpegtool::write_jpeg_coefficients(*source);
  ASSERT_TRUE(prepared.has_value());

  const auto input_path = directory.path() / "input.jpg";
  const auto output_path = directory.path() / "output.jpg";
  const std::vector<std::uint8_t> old_target{1, 2, 3, 4};
  write_bytes(input_path, source_bytes);
  write_bytes(output_path, old_target);
  const auto input = jpegtool::capture_publish_input(input_path);
  ASSERT_TRUE(input.has_value());

  auto operations = std::make_shared<jpegtool::PublishFileOperations>(
      jpegtool::make_native_publish_file_operations());
  operations->write_temporary_file =
      [](const std::filesystem::path& path,
         std::span<const std::uint8_t> bytes)
      -> std::expected<std::uint64_t, std::error_code> {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file.good()) {
      return std::unexpected(std::make_error_code(std::errc::io_error));
    }
    const auto partial_size = bytes.size() / 2;
    file.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(partial_size));
    file.close();
    return std::unexpected(std::make_error_code(std::errc::io_error));
  };

  const auto result = jpegtool::publish_jpeg(
      *input, output_path, *prepared, *source,
      {.overwrite = true, .file_operations = operations});
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code,
            jpegtool::PublishErrorCode::output_write_failure);
  EXPECT_EQ(read_bytes(output_path), old_target);
  EXPECT_EQ(count_staging_files(directory.path()), 0);
}

TEST(JpegPublish, ReadbackMismatchPreservesOldTargetAndCleansStagingFile) {
  TemporaryDirectory directory;
  const auto source_bytes = make_source_jpeg();
  const auto source = jpegtool::read_jpeg(source_bytes);
  ASSERT_TRUE(source.has_value());
  const auto prepared = jpegtool::write_jpeg_coefficients(*source);
  ASSERT_TRUE(prepared.has_value());

  const auto input_path = directory.path() / "input.jpg";
  const auto output_path = directory.path() / "output.jpg";
  const std::vector<std::uint8_t> old_target{5, 4, 3, 2, 1};
  write_bytes(input_path, source_bytes);
  write_bytes(output_path, old_target);
  const auto input = jpegtool::capture_publish_input(input_path);
  ASSERT_TRUE(input.has_value());

  auto incorrect_expectation = *source;
  ++incorrect_expectation.info.width;
  const auto result = jpegtool::publish_jpeg(
      *input, output_path, *prepared, incorrect_expectation,
      {.overwrite = true});
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code,
            jpegtool::PublishErrorCode::verification_failed);
  EXPECT_EQ(read_bytes(output_path), old_target);
  EXPECT_EQ(count_staging_files(directory.path()), 0);
}

TEST(JpegPublish, RejectsOutputPathThatAliasesInput) {
  TemporaryDirectory directory;
  const auto source_bytes = make_source_jpeg();
  const auto source = jpegtool::read_jpeg(source_bytes);
  ASSERT_TRUE(source.has_value());
  const auto prepared = jpegtool::write_jpeg_coefficients(*source);
  ASSERT_TRUE(prepared.has_value());

  const auto input_path = directory.path() / "input.jpg";
  write_bytes(input_path, source_bytes);
  const auto input = jpegtool::capture_publish_input(input_path);
  ASSERT_TRUE(input.has_value());

  const auto result = jpegtool::publish_jpeg(
      *input, input_path, *prepared, *source, {.overwrite = true});
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, jpegtool::PublishErrorCode::input_alias);
  EXPECT_EQ(read_bytes(input_path), source_bytes);
  EXPECT_EQ(count_staging_files(directory.path()), 0);
}

TEST(JpegPublish, RejectsHardLinkToInputAsOutput) {
  TemporaryDirectory directory;
  const auto source_bytes = make_source_jpeg();
  const auto source = jpegtool::read_jpeg(source_bytes);
  ASSERT_TRUE(source.has_value());
  const auto prepared = jpegtool::write_jpeg_coefficients(*source);
  ASSERT_TRUE(prepared.has_value());

  const auto input_path = directory.path() / "input.jpg";
  const auto output_path = directory.path() / "hard-link.jpg";
  write_bytes(input_path, source_bytes);
  ASSERT_NE(CreateHardLinkW(output_path.c_str(), input_path.c_str(), nullptr),
            FALSE);
  const auto input = jpegtool::capture_publish_input(input_path);
  ASSERT_TRUE(input.has_value());

  const auto result = jpegtool::publish_jpeg(
      *input, output_path, *prepared, *source, {.overwrite = true});
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, jpegtool::PublishErrorCode::input_alias);
  EXPECT_EQ(read_bytes(input_path), source_bytes);
  EXPECT_EQ(read_bytes(output_path), source_bytes);
  EXPECT_EQ(count_staging_files(directory.path()), 0);
}

TEST(JpegPublish, TargetCreatedDuringStagingIsPreserved) {
  TemporaryDirectory directory;
  const auto source_bytes = make_source_jpeg();
  const auto source = jpegtool::read_jpeg(source_bytes);
  ASSERT_TRUE(source.has_value());
  const auto prepared = jpegtool::write_jpeg_coefficients(*source);
  ASSERT_TRUE(prepared.has_value());

  const auto input_path = directory.path() / "input.jpg";
  const auto output_path = directory.path() / "output.jpg";
  const std::vector<std::uint8_t> raced_target{8, 6, 7, 5};
  write_bytes(input_path, source_bytes);
  const auto input = jpegtool::capture_publish_input(input_path);
  ASSERT_TRUE(input.has_value());

  auto operations = std::make_shared<jpegtool::PublishFileOperations>(
      jpegtool::make_native_publish_file_operations());
  const auto inspect = operations->inspect;
  std::size_t target_inspections = 0;
  operations->inspect = [&, inspect](const std::filesystem::path& path) {
    if (path == output_path && ++target_inspections == 2) {
      write_bytes(output_path, raced_target);
    }
    return inspect(path);
  };

  const auto result = jpegtool::publish_jpeg(
      *input, output_path, *prepared, *source,
      {.file_operations = operations});
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, jpegtool::PublishErrorCode::target_changed);
  EXPECT_EQ(read_bytes(output_path), raced_target);
  EXPECT_EQ(count_staging_files(directory.path()), 0);
}

TEST(JpegPublish, ReplacedTargetDuringOverwriteIsPreserved) {
  TemporaryDirectory directory;
  const auto source_bytes = make_source_jpeg();
  const auto source = jpegtool::read_jpeg(source_bytes);
  ASSERT_TRUE(source.has_value());
  const auto prepared = jpegtool::write_jpeg_coefficients(*source);
  ASSERT_TRUE(prepared.has_value());

  const auto input_path = directory.path() / "input.jpg";
  const auto output_path = directory.path() / "output.jpg";
  const std::vector<std::uint8_t> old_target{1, 2, 3};
  const std::vector<std::uint8_t> raced_target{9, 8, 7, 6};
  write_bytes(input_path, source_bytes);
  write_bytes(output_path, old_target);
  const auto input = jpegtool::capture_publish_input(input_path);
  ASSERT_TRUE(input.has_value());

  auto operations = std::make_shared<jpegtool::PublishFileOperations>(
      jpegtool::make_native_publish_file_operations());
  const auto inspect = operations->inspect;
  std::size_t target_inspections = 0;
  operations->inspect = [&, inspect](const std::filesystem::path& path) {
    if (path == output_path && ++target_inspections == 2) {
      std::filesystem::remove(output_path);
      write_bytes(output_path, raced_target);
    }
    return inspect(path);
  };

  const auto result = jpegtool::publish_jpeg(
      *input, output_path, *prepared, *source,
      {.overwrite = true, .file_operations = operations});
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, jpegtool::PublishErrorCode::target_changed);
  EXPECT_EQ(read_bytes(output_path), raced_target);
  EXPECT_EQ(count_staging_files(directory.path()), 0);
}

TEST(JpegPublish, RequiresOverwriteConsentAndReplacesOnlyAfterVerification) {
  TemporaryDirectory directory;
  const auto source_bytes = make_source_jpeg();
  const auto source = jpegtool::read_jpeg(source_bytes);
  ASSERT_TRUE(source.has_value());
  const auto prepared = jpegtool::write_jpeg_coefficients(*source);
  ASSERT_TRUE(prepared.has_value());

  const auto input_path = directory.path() / "input.jpg";
  const auto output_path = directory.path() / "output.jpg";
  const std::vector<std::uint8_t> old_target{1, 3, 3, 7};
  write_bytes(input_path, source_bytes);
  write_bytes(output_path, old_target);
  const auto input = jpegtool::capture_publish_input(input_path);
  ASSERT_TRUE(input.has_value());

  const auto denied = jpegtool::publish_jpeg(*input, output_path, *prepared,
                                             *source);
  ASSERT_FALSE(denied.has_value());
  EXPECT_EQ(denied.error().code, jpegtool::PublishErrorCode::target_exists);
  EXPECT_EQ(read_bytes(output_path), old_target);
  EXPECT_EQ(count_staging_files(directory.path()), 0);

  const auto allowed = jpegtool::publish_jpeg(
      *input, output_path, *prepared, *source, {.overwrite = true});
  ASSERT_TRUE(allowed.has_value())
      << (allowed.has_value() ? "" : allowed.error().message);
  EXPECT_EQ(allowed->verification, jpegtool::PublishVerification::verified);
  EXPECT_EQ(read_bytes(output_path), *prepared);
  EXPECT_EQ(count_staging_files(directory.path()), 0);
}

TEST(JpegPublish, MetadataFailureLeavesTargetUntouchedBeforeStaging) {
  TemporaryDirectory directory;
  const auto source_bytes = make_source_jpeg();
  const auto source = jpegtool::read_jpeg(source_bytes);
  ASSERT_TRUE(source.has_value());

  const auto input_path = directory.path() / "input.jpg";
  const auto output_path = directory.path() / "output.jpg";
  const std::vector<std::uint8_t> old_target{2, 4, 6, 8};
  write_bytes(input_path, source_bytes);
  write_bytes(output_path, old_target);
  const auto input = jpegtool::capture_publish_input(input_path);
  ASSERT_TRUE(input.has_value());

  auto malformed = *source;
  malformed.markers.push_back(jpegtool::JpegMarker{
      .code = 0xe1,
      .sequence = 99,
      .original_data_length = 6,
      .data = {'E', 'x', 'i', 'f', 0, 0},
  });
  const auto result = jpegtool::write_and_publish_jpeg(
      *input, output_path, malformed, malformed, {}, {}, {.overwrite = true});
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code,
            jpegtool::PublishErrorCode::metadata_failure);
  EXPECT_TRUE(result.error().metadata_error.has_value());
  EXPECT_EQ(read_bytes(output_path), old_target);
  EXPECT_EQ(count_staging_files(directory.path()), 0);
}

TEST(JpegPublish, VerifyFalseSkipsOnlyReadbackAndReportsUnverified) {
  TemporaryDirectory directory;
  const auto source_bytes = make_source_jpeg();
  const auto source = jpegtool::read_jpeg(source_bytes);
  ASSERT_TRUE(source.has_value());
  const auto prepared = jpegtool::write_jpeg_coefficients(*source);
  ASSERT_TRUE(prepared.has_value());

  const auto input_path = directory.path() / "input.jpg";
  const auto output_path = directory.path() / "output.jpg";
  write_bytes(input_path, source_bytes);
  const auto input = jpegtool::capture_publish_input(input_path);
  ASSERT_TRUE(input.has_value());

  auto operations = std::make_shared<jpegtool::PublishFileOperations>(
      jpegtool::make_native_publish_file_operations());
  bool readback_called = false;
  operations->read_file = [&](const std::filesystem::path&)
      -> std::expected<std::vector<std::uint8_t>, std::error_code> {
    readback_called = true;
    return std::unexpected(std::make_error_code(std::errc::io_error));
  };

  const auto result = jpegtool::publish_jpeg(
      *input, output_path, *prepared, *source,
      {.verify = false, .file_operations = operations});
  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  EXPECT_EQ(result->verification, jpegtool::PublishVerification::skipped);
  EXPECT_FALSE(readback_called);
  EXPECT_EQ(read_bytes(output_path), *prepared);
}

TEST(JpegPublish, VerifyFalseStillRejectsIncorrectByteCount) {
  TemporaryDirectory directory;
  const auto source_bytes = make_source_jpeg();
  const auto source = jpegtool::read_jpeg(source_bytes);
  ASSERT_TRUE(source.has_value());
  const auto prepared = jpegtool::write_jpeg_coefficients(*source);
  ASSERT_TRUE(prepared.has_value());

  const auto input_path = directory.path() / "input.jpg";
  const auto output_path = directory.path() / "output.jpg";
  const std::vector<std::uint8_t> old_target{4, 4, 4, 4};
  write_bytes(input_path, source_bytes);
  write_bytes(output_path, old_target);
  const auto input = jpegtool::capture_publish_input(input_path);
  ASSERT_TRUE(input.has_value());

  auto operations = std::make_shared<jpegtool::PublishFileOperations>(
      jpegtool::make_native_publish_file_operations());
  const auto write = operations->write_temporary_file;
  operations->write_temporary_file = [write](
      const std::filesystem::path& path,
      std::span<const std::uint8_t> bytes)
      -> std::expected<std::uint64_t, std::error_code> {
    auto written = write(path, bytes);
    if (!written) {
      return std::unexpected(written.error());
    }
    return *written - 1;
  };

  const auto result = jpegtool::publish_jpeg(
      *input, output_path, *prepared, *source,
      {.verify = false, .overwrite = true, .file_operations = operations});
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code,
            jpegtool::PublishErrorCode::byte_count_mismatch);
  EXPECT_EQ(read_bytes(output_path), old_target);
  EXPECT_EQ(count_staging_files(directory.path()), 0);
}

TEST(JpegPublish, TimestampFailureIsReportedAsWarningAfterSuccessfulPublish) {
  TemporaryDirectory directory;
  const auto source_bytes = make_source_jpeg();
  const auto source = jpegtool::read_jpeg(source_bytes);
  ASSERT_TRUE(source.has_value());
  const auto prepared = jpegtool::write_jpeg_coefficients(*source);
  ASSERT_TRUE(prepared.has_value());

  const auto input_path = directory.path() / "input.jpg";
  const auto output_path = directory.path() / "output.jpg";
  write_bytes(input_path, source_bytes);
  const auto input = jpegtool::capture_publish_input(input_path);
  ASSERT_TRUE(input.has_value());

  auto operations = std::make_shared<jpegtool::PublishFileOperations>(
      jpegtool::make_native_publish_file_operations());
  operations->set_times = [](const std::filesystem::path&,
                             const jpegtool::FileTimes&)
      -> std::expected<void, std::error_code> {
    return std::unexpected(std::make_error_code(std::errc::permission_denied));
  };

  const auto result = jpegtool::publish_jpeg(
      *input, output_path, *prepared, *source,
      {.preserve_timestamps = true, .file_operations = operations});
  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  EXPECT_FALSE(result->warnings.empty());
  EXPECT_EQ(read_bytes(output_path), *prepared);
  EXPECT_EQ(count_staging_files(directory.path()), 0);
}

TEST(JpegPublish, InvalidMemoryLimitLeavesNoPublishedOrStagingFile) {
  TemporaryDirectory directory;
  const auto source_bytes = make_source_jpeg();
  const auto source = jpegtool::read_jpeg(source_bytes);
  ASSERT_TRUE(source.has_value());
  const auto prepared = jpegtool::write_jpeg_coefficients(*source);
  ASSERT_TRUE(prepared.has_value());

  const auto input_path = directory.path() / "input.jpg";
  const auto output_path = directory.path() / "output.jpg";
  write_bytes(input_path, source_bytes);
  const auto input = jpegtool::capture_publish_input(input_path);
  ASSERT_TRUE(input.has_value());

  const auto result = jpegtool::publish_jpeg(
      *input, output_path, *prepared, *source, {.memory_limit_mib = 0});
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, jpegtool::PublishErrorCode::invalid_argument);
  EXPECT_FALSE(std::filesystem::exists(output_path));
  EXPECT_EQ(count_staging_files(directory.path()), 0);
}

}  // namespace
