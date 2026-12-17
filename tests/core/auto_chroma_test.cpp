#include <array>
#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

#include "jpegtool/auto_chroma.hpp"

namespace {

jpegtool::AutoChromaCandidatePair make_pair(
    std::size_t generation_order, double cb_rmse, double cr_rmse,
    double maximum_sample_increment, bool is_q100 = false,
    std::uint64_t estimated_entropy_cost = 0) {
  const jpegtool::ChromaCandidateErrorMetrics cb_metrics{
      .rmse = cb_rmse,
      .q100_rmse = 0.0,
      .maximum_block_error_increment = 0.0,
      .maximum_sample_error_increment = maximum_sample_increment,
  };
  const jpegtool::ChromaCandidateErrorMetrics cr_metrics{
      .rmse = cr_rmse,
      .q100_rmse = 0.0,
      .maximum_block_error_increment = 0.0,
      .maximum_sample_error_increment = maximum_sample_increment,
  };
  return jpegtool::AutoChromaCandidatePair{
      .generation_order = generation_order,
      .cb_candidate_index = generation_order,
      .cr_candidate_index = generation_order,
      .tables = {},
      .metrics = {cb_metrics, cr_metrics},
      .estimated_entropy_cost = estimated_entropy_cost,
      .is_q100 = is_q100,
  };
}

jpegtool::JpegQuantizationTable make_table(std::uint8_t id,
                                            std::uint16_t value) {
  jpegtool::JpegQuantizationTable table;
  table.id = id;
  table.values.fill(value);
  return table;
}

jpegtool::ChromaCandidateAssessment make_assessment(
    const jpegtool::JpegQuantizationTable& table, bool is_q100) {
  jpegtool::ChromaCandidateAssessment assessment;
  assessment.table = table;
  assessment.metrics = {
      .rmse = 0.0,
      .q100_rmse = 0.0,
      .maximum_block_error_increment = 0.0,
      .maximum_sample_error_increment = 0.0,
  };
  assessment.qualifies = true;
  if (is_q100) {
    assessment.sources.push_back(jpegtool::ChromaCandidateSource{
        .kind = jpegtool::ChromaCandidateSourceKind::q100,
        .scale = 0.0,
        .quality = 100,
    });
  }
  return assessment;
}

jpegtool::ChromaComponentQuantizationBasis make_basis_component(
    std::uint8_t component_id) {
  jpegtool::ChromaComponentQuantizationBasis basis;
  basis.component_id = component_id;
  basis.sample_width = 8;
  basis.sample_height = 8;
  basis.block_columns = 1;
  basis.block_rows = 1;
  jpegtool::ChromaDctBlock block{};
  block[0] = 8.0;
  block[1] = -3.0;
  basis.unquantized_blocks.push_back(block);
  return basis;
}


TEST(AutoChroma, EstimatesQuantizedEntropyCostDeterministically) {
  jpegtool::ChromaQuantizationBasis basis{
      .components = {make_basis_component(2), make_basis_component(3)},
  };
  jpegtool::ChromaCandidateSearchResult candidates;
  for (auto& component : candidates.components) {
    component.candidates.push_back(make_assessment(make_table(1, 1), true));
    component.candidates.push_back(make_assessment(make_table(2, 2), false));
  }

  const auto first =
      jpegtool::generate_auto_chroma_candidate_pairs(basis, candidates);
  const auto second =
      jpegtool::generate_auto_chroma_candidate_pairs(basis, candidates);
  ASSERT_TRUE(first.has_value())
      << (first.has_value() ? "" : first.error().message);
  ASSERT_TRUE(second.has_value())
      << (second.has_value() ? "" : second.error().message);
  ASSERT_EQ(first->size(), 4);
  ASSERT_EQ(second->size(), first->size());
  EXPECT_TRUE(first->front().is_q100);
  EXPECT_FALSE((*first)[1].is_q100);
  EXPECT_FALSE((*first)[2].is_q100);
  EXPECT_FALSE((*first)[3].is_q100);
  EXPECT_EQ(first->front().estimated_entropy_cost, 36);
  for (std::size_t index = 0; index < first->size(); ++index) {
    EXPECT_EQ((*first)[index].estimated_entropy_cost,
              (*second)[index].estimated_entropy_cost);
    EXPECT_EQ((*first)[index].generation_order, index);
  }
}

TEST(AutoChroma, ReservesQ100AndCapsCountOnlyTrialsAtEight) {
  std::vector<jpegtool::AutoChromaCandidatePair> pairs;
  pairs.reserve(10);
  for (std::size_t index = 0; index < 10; ++index) {
    pairs.push_back(make_pair(index, 0.0, 0.0, 0.0, index == 8,
                              static_cast<std::uint64_t>(10 - index)));
  }

  const auto trials = jpegtool::plan_auto_chroma_trials(pairs);
  ASSERT_TRUE(trials.has_value())
      << (trials.has_value() ? "" : trials.error().message);
  ASSERT_EQ(trials->size(), 8);
  EXPECT_EQ(trials->front(), 8);
  EXPECT_EQ((*trials)[1], 9);
  EXPECT_EQ((*trials)[2], 7);
  EXPECT_EQ((*trials)[3], 6);
  EXPECT_EQ((*trials)[4], 5);
  EXPECT_EQ((*trials)[5], 4);
  EXPECT_EQ((*trials)[6], 3);
  EXPECT_EQ((*trials)[7], 2);
}

TEST(AutoChroma, UsesExactIntegerOnePercentVolumeBoundary) {
  const std::vector<jpegtool::AutoChromaCandidatePair> pairs{
      make_pair(0, 9.0, 9.0, 0.0, true),
      make_pair(1, 3.0, 3.0, 0.0),
      make_pair(2, 1.0, 1.0, 0.0),
      make_pair(3, 0.0, 0.0, 0.0),
  };
  const std::array<jpegtool::AutoChromaTrialResult, 4> trials{{
      {.pair_index = 0, .encoded_bytes = 20000},
      {.pair_index = 1, .encoded_bytes = 10000},
      {.pair_index = 2, .encoded_bytes = 10100},
      {.pair_index = 3, .encoded_bytes = 10101},
  }};

  const auto selection =
      jpegtool::select_auto_chroma_candidate(pairs, trials);
  ASSERT_TRUE(selection.has_value())
      << (selection.has_value() ? "" : selection.error().message);
  EXPECT_EQ(selection->minimum_measured_bytes, 10000);
  EXPECT_EQ(selection->volume_band_pair_indices,
            (std::vector<std::size_t>{1, 2}));
  EXPECT_EQ(selection->pair_index, 2);
}

TEST(AutoChroma, FindsFinalMinimumBeforeBuildingTheVolumeBand) {
  const std::vector<jpegtool::AutoChromaCandidatePair> pairs{
      make_pair(0, 9.0, 9.0, 0.0, true),
      make_pair(1, 0.0, 0.0, 0.0),
      make_pair(2, 5.0, 5.0, 0.0),
      make_pair(3, 8.0, 8.0, 0.0),
  };
  const std::array<jpegtool::AutoChromaTrialResult, 4> trials{{
      {.pair_index = 0, .encoded_bytes = 20000},
      {.pair_index = 1, .encoded_bytes = 10101},
      {.pair_index = 2, .encoded_bytes = 10900},
      {.pair_index = 3, .encoded_bytes = 10000},
  }};

  const auto selection =
      jpegtool::select_auto_chroma_candidate(pairs, trials);
  ASSERT_TRUE(selection.has_value())
      << (selection.has_value() ? "" : selection.error().message);
  EXPECT_EQ(selection->minimum_measured_bytes, 10000);
  EXPECT_EQ(selection->volume_band_pair_indices,
            (std::vector<std::size_t>{3}));
  EXPECT_EQ(selection->pair_index, 3);
}

TEST(AutoChroma, AppliesEveryRankingKeyInOrder) {
  const auto choose = [](jpegtool::AutoChromaCandidatePair first,
                         std::uint64_t first_bytes,
                         jpegtool::AutoChromaCandidatePair second,
                         std::uint64_t second_bytes) {
    const std::vector<jpegtool::AutoChromaCandidatePair> pairs{
        make_pair(0, 9.0, 9.0, 0.0, true), first, second};
    const std::array<jpegtool::AutoChromaTrialResult, 3> trials{{
        {.pair_index = 0, .encoded_bytes = 20000},
        {.pair_index = 1, .encoded_bytes = first_bytes},
        {.pair_index = 2, .encoded_bytes = second_bytes},
    }};
    return jpegtool::select_auto_chroma_candidate(pairs, trials);
  };
  const auto candidate = [](std::size_t generation_order, double cb_rmse,
                            double cr_rmse, double sample_increment) {
    return make_pair(generation_order, cb_rmse, cr_rmse, sample_increment);
  };

  auto by_maximum_rmse = choose(candidate(1, 0.2, 0.1, 0.0), 10000,
                                candidate(2, 0.3, 0.0, 0.0), 10000);
  ASSERT_TRUE(by_maximum_rmse.has_value());
  EXPECT_EQ(by_maximum_rmse->pair_index, 1);

  auto by_mean_rmse = choose(candidate(1, 0.2, 0.0, 0.0), 10000,
                              candidate(2, 0.2, 0.1, 0.0), 10000);
  ASSERT_TRUE(by_mean_rmse.has_value());
  EXPECT_EQ(by_mean_rmse->pair_index, 1);

  auto by_sample_increment = choose(candidate(1, 0.2, 0.1, 0.5), 10000,
                                    candidate(2, 0.2, 0.1, 0.1), 10000);
  ASSERT_TRUE(by_sample_increment.has_value());
  EXPECT_EQ(by_sample_increment->pair_index, 2);

  auto by_bytes = choose(candidate(1, 0.2, 0.1, 0.0), 10001,
                         candidate(2, 0.2, 0.1, 0.0), 10000);
  ASSERT_TRUE(by_bytes.has_value());
  EXPECT_EQ(by_bytes->pair_index, 2);

  auto by_generation_order = choose(candidate(10, 0.2, 0.1, 0.0), 10000,
                                    candidate(3, 0.2, 0.1, 0.0), 10000);
  ASSERT_TRUE(by_generation_order.has_value());
  EXPECT_EQ(by_generation_order->pair_index, 2);
}

}  // namespace
