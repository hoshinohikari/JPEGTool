#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "jpegtool/auto_chroma.hpp"
#include "jpegtool/chroma.hpp"
#include "jpegtool/jpeg_reader.hpp"
#include "jpegtool/jpeg_writer.hpp"
#include "jpegtool/metadata.hpp"
#include "jpegtool/orientation_transform.hpp"

namespace {

struct OfflineSelection {
  std::size_t pair_index{};
  std::uint64_t minimum_measured_bytes{};
  std::uint64_t q100_bytes{};
};

[[nodiscard]] bool better_in_volume_band(
    const jpegtool::AutoChromaCandidatePair& left, std::uint64_t left_bytes,
    const jpegtool::AutoChromaCandidatePair& right,
    std::uint64_t right_bytes) {
  const double left_max_rmse =
      std::max(left.metrics[0].rmse, left.metrics[1].rmse);
  const double right_max_rmse =
      std::max(right.metrics[0].rmse, right.metrics[1].rmse);
  if (left_max_rmse != right_max_rmse) {
    return left_max_rmse < right_max_rmse;
  }
  const double left_mean_rmse =
      (left.metrics[0].rmse + left.metrics[1].rmse) / 2.0;
  const double right_mean_rmse =
      (right.metrics[0].rmse + right.metrics[1].rmse) / 2.0;
  if (left_mean_rmse != right_mean_rmse) {
    return left_mean_rmse < right_mean_rmse;
  }
  const double left_sample_increment = std::max(
      left.metrics[0].maximum_sample_error_increment,
      left.metrics[1].maximum_sample_error_increment);
  const double right_sample_increment = std::max(
      right.metrics[0].maximum_sample_error_increment,
      right.metrics[1].maximum_sample_error_increment);
  if (left_sample_increment != right_sample_increment) {
    return left_sample_increment < right_sample_increment;
  }
  if (left_bytes != right_bytes) {
    return left_bytes < right_bytes;
  }
  return left.generation_order < right.generation_order;
}

// Mirrors the production 1% volume band and five ranking keys, but accepts
// all offline measurements instead of the product's capped eight trials.
[[nodiscard]] std::expected<OfflineSelection, std::string>
select_exhaustively(
    std::span<const jpegtool::AutoChromaCandidatePair> pairs,
    std::span<const jpegtool::AutoChromaTrialResult> trials) {
  const auto q100 = std::find_if(
      pairs.begin(), pairs.end(),
      [](const jpegtool::AutoChromaCandidatePair& pair) {
        return pair.is_q100;
      });
  if (q100 == pairs.end()) {
    return std::unexpected("The exhaustive eligible set does not contain Q100.");
  }
  const std::size_t q100_index =
      static_cast<std::size_t>(q100 - pairs.begin());
  std::vector<std::optional<std::uint64_t>> measured(pairs.size());
  for (const auto& trial : trials) {
    if (trial.pair_index >= pairs.size() || trial.encoded_bytes == 0 ||
        measured[trial.pair_index].has_value()) {
      return std::unexpected("An exhaustive pair count is invalid or duplicated.");
    }
    measured[trial.pair_index] = trial.encoded_bytes;
  }
  if (!measured[q100_index].has_value()) {
    return std::unexpected("The exhaustive Q100 pair was not counted.");
  }

  const std::uint64_t q100_bytes = *measured[q100_index];
  std::uint64_t minimum_bytes = q100_bytes;
  for (std::size_t index = 0; index < pairs.size(); ++index) {
    if (!measured[index].has_value()) {
      return std::unexpected("The exhaustive pair set is not fully counted.");
    }
    if (index != q100_index && *measured[index] < q100_bytes) {
      minimum_bytes = std::min(minimum_bytes, *measured[index]);
    }
  }
  const std::uint64_t increase = minimum_bytes / 100;
  const std::uint64_t maximum_band_bytes =
      minimum_bytes > std::numeric_limits<std::uint64_t>::max() - increase
          ? std::numeric_limits<std::uint64_t>::max()
          : minimum_bytes + increase;
  std::optional<std::size_t> selected;
  for (std::size_t index = 0; index < pairs.size(); ++index) {
    const bool eligible = index == q100_index || *measured[index] < q100_bytes;
    if (!eligible || *measured[index] > maximum_band_bytes) {
      continue;
    }
    if (!selected.has_value() ||
        better_in_volume_band(pairs[index], *measured[index], pairs[*selected],
                              *measured[*selected])) {
      selected = index;
    }
  }
  if (!selected.has_value()) {
    return std::unexpected("No exhaustive eligible pair is inside the volume band.");
  }
  return OfflineSelection{*selected, minimum_bytes, q100_bytes};
}

[[nodiscard]] bool write_bytes(const std::filesystem::path& path,
                               std::span<const std::uint8_t> bytes) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!output) {
    std::cerr << "Unable to create offline experiment output.\n";
    return false;
  }
  output.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
  if (!output) {
    std::cerr << "Unable to write offline experiment output.\n";
    return false;
  }
  return true;
}

[[nodiscard]] bool write_candidate(
    const std::filesystem::path& path, const jpegtool::JpegImage& base_image,
    const jpegtool::ChromaQuantizationBasis& basis,
    const jpegtool::AutoChromaCandidatePair& pair,
    std::uint64_t expected_bytes) {
  auto candidate = jpegtool::make_auto_chroma_candidate_image(
      base_image, basis, pair);
  if (!candidate) {
    std::cerr << candidate.error().message << '\n';
    return false;
  }
  auto encoded = jpegtool::write_jpeg_coefficients(*candidate);
  if (!encoded) {
    std::cerr << encoded.error().message << '\n';
    return false;
  }
  if (encoded->size() != expected_bytes) {
    std::cerr << "The re-encoded experiment winner changed byte count.\n";
    return false;
  }
  return write_bytes(path, *encoded);
}

template <typename T, typename E>
[[nodiscard]] bool report_error(const std::expected<T, E>& result) {
  if (result) {
    return false;
  }
  std::cerr << result.error().message << '\n';
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::cerr << "usage: jpegtool_ticket15_exhaustive INPUT.jpg OUTPUT_DIR\n";
    return 2;
  }

  try {
    const std::filesystem::path input_path(argv[1]);
    const std::filesystem::path output_dir(argv[2]);
    const std::uint64_t input_size = std::filesystem::file_size(input_path);
    if (input_size > std::numeric_limits<std::size_t>::max()) {
      std::cerr << "Input JPEG exceeds addressable memory.\n";
      return 3;
    }
    std::ifstream input(input_path, std::ios::binary);
    if (!input) {
      std::cerr << "Unable to open the experiment input JPEG.\n";
      return 3;
    }
    std::vector<std::uint8_t> input_bytes(
        static_cast<std::size_t>(input_size));
    input.read(reinterpret_cast<char*>(input_bytes.data()),
                static_cast<std::streamsize>(input_bytes.size()));
    if (!input) {
      std::cerr << "Unable to read the experiment input JPEG.\n";
      return 3;
    }

    auto source = jpegtool::read_jpeg(input_bytes);
    if (!source) {
      std::cerr << source.error().message << '\n';
      return 3;
    }
    if (source->info.sampling != jpegtool::JpegSampling::yuv444) {
      std::cerr << "Exhaustive ticket15 input must be supported 4:4:4 JPEG.\n";
      return 3;
    }

    auto basis = jpegtool::make_chroma_quantization_basis(
        *source, jpegtool::ChromaFilter::lanczos3);
    if (!basis) {
      std::cerr << basis.error().message << '\n';
      return 3;
    }

    std::array<jpegtool::JpegQuantizationTable, 2> source_tables{};
    for (std::size_t index = 0; index < source_tables.size(); ++index) {
      const std::uint8_t table_id = source->components[index + 1].quantization_table_id;
      if (table_id >= source->quantization_tables.size() ||
          !source->quantization_tables[table_id].has_value()) {
        std::cerr << "The input chroma component has no quantization table.\n";
        return 3;
      }
      source_tables[index] = *source->quantization_tables[table_id];
    }

    const jpegtool::ChromaCandidateSearchLimits limits{
        .rmse_slack = 0.25,
        .block_max_slack = 2.0,
        .sample_error_increment_limit = 3.0,
    };
    auto candidates = jpegtool::search_chroma_candidates(
        *basis, source_tables, limits);
    if (report_error(candidates)) {
      return 3;
    }
    auto pairs = jpegtool::generate_auto_chroma_candidate_pairs(
        *basis, *candidates);
    if (report_error(pairs)) {
      return 3;
    }
    auto bounded_indices = jpegtool::plan_auto_chroma_trials(*pairs, 8);
    if (report_error(bounded_indices)) {
      return 3;
    }

    const auto q100_pair = std::find_if(
        pairs->begin(), pairs->end(),
        [](const jpegtool::AutoChromaCandidatePair& pair) {
          return pair.is_q100;
        });
    if (q100_pair == pairs->end()) {
      std::cerr << "The eligible set does not contain Q100.\n";
      return 3;
    }
    auto q100_image = jpegtool::make_auto_chroma_candidate_image(
        *source, *basis, *q100_pair);
    if (report_error(q100_image)) {
      return 3;
    }
    auto q100_prepared = jpegtool::prepare_metadata_for_write(
        *source, *q100_image,
        {.direction = jpegtool::DirectionTransform::identity,
         .chroma_resampled = true});
    if (report_error(q100_prepared)) {
      return 3;
    }

    std::vector<jpegtool::AutoChromaTrialResult> exhaustive_trials;
    exhaustive_trials.reserve(pairs->size());
    for (std::size_t pair_index = 0; pair_index < pairs->size();
         ++pair_index) {
      auto candidate = jpegtool::make_auto_chroma_candidate_image(
          q100_prepared->image, *basis, (*pairs)[pair_index]);
      if (report_error(candidate)) {
        return 3;
      }
      auto bytes = jpegtool::count_jpeg_coefficients(*candidate);
      if (report_error(bytes)) {
        return 3;
      }
      exhaustive_trials.push_back(jpegtool::AutoChromaTrialResult{
          .pair_index = pair_index,
          .encoded_bytes = *bytes,
      });
    }

    std::vector<jpegtool::AutoChromaTrialResult> bounded_trials;
    bounded_trials.reserve(bounded_indices->size());
    for (const std::size_t pair_index : *bounded_indices) {
      bounded_trials.push_back(exhaustive_trials[pair_index]);
    }
    auto bounded_selection = jpegtool::select_auto_chroma_candidate(
        *pairs, bounded_trials);
    if (report_error(bounded_selection)) {
      return 3;
    }
    auto exhaustive_selection = select_exhaustively(*pairs, exhaustive_trials);
    if (!exhaustive_selection) {
      std::cerr << exhaustive_selection.error() << '\n';
      return 3;
    }
    if (exhaustive_trials.size() <= 8) {
      auto production_selection = jpegtool::select_auto_chroma_candidate(
          *pairs, exhaustive_trials);
      if (!production_selection ||
          production_selection->pair_index != exhaustive_selection->pair_index ||
          production_selection->minimum_measured_bytes !=
              exhaustive_selection->minimum_measured_bytes ||
          production_selection->q100_bytes != exhaustive_selection->q100_bytes) {
        std::cerr << "Offline exhaustive ranking differs from the product selector.\n";
        return 3;
      }
    }

    std::filesystem::create_directories(output_dir);
    const std::size_t q100_pair_index =
        static_cast<std::size_t>(q100_pair - pairs->begin());
    if (!write_candidate(output_dir / "q100-420.jpg", q100_prepared->image,
                         *basis, *q100_pair,
                         exhaustive_trials[q100_pair_index].encoded_bytes) ||
        !write_candidate(output_dir / "bounded-winner-420.jpg",
                         q100_prepared->image, *basis,
                         (*pairs)[bounded_selection->pair_index],
                         exhaustive_trials[bounded_selection->pair_index]
                             .encoded_bytes) ||
        !write_candidate(output_dir / "exhaustive-winner-420.jpg",
                         q100_prepared->image, *basis,
                         (*pairs)[exhaustive_selection->pair_index],
                         exhaustive_trials[exhaustive_selection->pair_index]
                             .encoded_bytes)) {
      return 3;
    }

    std::cout << "{\"width\":" << source->info.width
              << ",\"height\":" << source->info.height
              << ",\"filter\":\"lanczos3\""
              << ",\"rmse_slack\":0.25"
              << ",\"block_max_slack\":2.0"
              << ",\"sample_error_increment_limit\":3.0"
              << ",\"eligible_pair_count\":" << pairs->size()
              << ",\"bounded_trial_count\":" << bounded_indices->size()
              << ",\"exhaustively_counted_pair_count\":"
              << exhaustive_trials.size()
              << ",\"counted_outside_bounded_budget\":"
              << pairs->size() - bounded_indices->size()
              << ",\"bounded_winner_pair_index\":"
              << bounded_selection->pair_index
              << ",\"bounded_winner_bytes\":"
              << exhaustive_trials[bounded_selection->pair_index].encoded_bytes
              << ",\"bounded_minimum_bytes\":"
              << bounded_selection->minimum_measured_bytes
              << ",\"exhaustive_winner_pair_index\":"
              << exhaustive_selection->pair_index
              << ",\"exhaustive_winner_bytes\":"
              << exhaustive_trials[exhaustive_selection->pair_index].encoded_bytes
              << ",\"exhaustive_minimum_bytes\":"
              << exhaustive_selection->minimum_measured_bytes
              << ",\"missed_minimum\":"
              << (bounded_selection->minimum_measured_bytes >
                  exhaustive_selection->minimum_measured_bytes
                      ? "true"
                      : "false")
              << ",\"missed_in_band_winner\":"
              << (bounded_selection->pair_index !=
                          exhaustive_selection->pair_index
                      ? "true"
                      : "false")
              << ",\"q100_bytes\":" << exhaustive_selection->q100_bytes
              << ",\"pairs\":[";
    for (std::size_t index = 0; index < pairs->size(); ++index) {
      if (index != 0) {
        std::cout << ',';
      }
      std::cout << "{\"pair_index\":" << index
                << ",\"estimated_entropy_cost\":"
                << (*pairs)[index].estimated_entropy_cost
                << ",\"is_q100\":"
                << ((*pairs)[index].is_q100 ? "true" : "false")
                << ",\"encoded_bytes\":"
                << exhaustive_trials[index].encoded_bytes << '}';
    }
    std::cout << "]}\n";
    return 0;
  } catch (const std::exception& exception) {
    std::cerr << exception.what() << '\n';
    return 3;
  }
}
