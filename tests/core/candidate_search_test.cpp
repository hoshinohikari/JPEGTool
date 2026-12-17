#include "jpegtool/candidate_search.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace {

jpegtool::ChromaQuantizationBasis one_sample_basis(std::size_t frequency,
                                                   double coefficient) {
  jpegtool::ChromaQuantizationBasis basis;
  for (auto& component : basis.components) {
    component.sample_width = 1;
    component.sample_height = 1;
    component.block_columns = 1;
    component.block_rows = 1;
    component.unquantized_blocks.resize(1);
    component.unquantized_blocks[0][frequency] = coefficient;
  }
  return basis;
}

jpegtool::JpegQuantizationTable flat_table(std::uint8_t id,
                                          std::uint16_t value) {
  jpegtool::JpegQuantizationTable table;
  table.id = id;
  table.values.fill(value);
  return table;
}

const jpegtool::ChromaCandidateAssessment* find_scale(
    const jpegtool::ChromaComponentCandidateSearch& result, double scale) {
  for (const auto& candidate : result.candidates) {
    for (const auto& source : candidate.sources) {
      if (source.kind == jpegtool::ChromaCandidateSourceKind::source_scale &&
          source.scale == scale) {
        return &candidate;
      }
    }
  }
  return nullptr;
}

TEST(ChromaCandidateSearch,
     MeasuresQuantizationLossAgainstTheUnquantizedQ100Reference) {
  const auto basis = one_sample_basis(0, 9.0).components[0];
  auto table = flat_table(1, 1);
  table.values[0] = 2;

  const auto metrics = jpegtool::measure_chroma_candidate_error(basis, table);

  ASSERT_TRUE(metrics.has_value())
      << (metrics.has_value() ? "" : metrics.error().message);
  EXPECT_DOUBLE_EQ(metrics->rmse, 0.125);
  EXPECT_DOUBLE_EQ(metrics->q100_rmse, 0.0);
  EXPECT_DOUBLE_EQ(metrics->maximum_block_error_increment, 0.125);
  EXPECT_DOUBLE_EQ(metrics->maximum_sample_error_increment, 0.125);
}

TEST(ChromaCandidateSearch, ScreensComponentsIndependentlyAndKeepsTheBudget) {
  const auto basis = one_sample_basis(0, 6.0);
  const auto cb_table = flat_table(1, 7);
  const auto cr_table = flat_table(2, 200);
  const std::array<jpegtool::JpegQuantizationTable, 2> source_tables{
      cb_table, cr_table};
  const auto result = jpegtool::search_chroma_candidates(
      basis, source_tables,
      {.rmse_slack = 10.0,
       .block_max_slack = 10.0,
       .sample_error_increment_limit = 0.2});

  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  const auto& cb = result->components[0];
  const auto& cr = result->components[1];
  // The 1/8 source scale produces Q100 for this table and is content-deduped.
  EXPECT_EQ(cb.initial_candidate_count, 6U);
  EXPECT_LE(cb.refined_candidate_count, 5U);
  EXPECT_LE(cb.candidates.size(), 12U);
  EXPECT_EQ(cr.initial_candidate_count, 7U);
  EXPECT_EQ(cr.refined_candidate_count, 5U);
  EXPECT_LE(cr.candidates.size(), 12U);

  // Quantization error can move back below the bound at a coarser scale.
  const auto* cb_quarter = find_scale(cb, 0.25);
  const auto* cb_half = find_scale(cb, 0.5);
  const auto* cb_full = find_scale(cb, 1.0);
  ASSERT_NE(cb_quarter, nullptr);
  ASSERT_NE(cb_half, nullptr);
  ASSERT_NE(cb_full, nullptr);
  EXPECT_TRUE(cb_quarter->qualifies);
  EXPECT_FALSE(cb_half->qualifies);
  EXPECT_TRUE(cb_full->qualifies);
  const auto* cb_eighth = find_scale(cb, 0.125);
  ASSERT_NE(cb_eighth, nullptr);
  EXPECT_TRUE(std::any_of(
      cb_eighth->sources.begin(), cb_eighth->sources.end(), [](const auto& source) {
        return source.kind == jpegtool::ChromaCandidateSourceKind::q100;
      }));

  // The same scale choices are screened separately for Cr.
  EXPECT_NE(find_scale(cr, 0.25), nullptr);
  EXPECT_NE(find_scale(cr, 0.5), nullptr);
  EXPECT_NE(find_scale(cr, 1.0), nullptr);
}

TEST(ChromaCandidateSearch, AllowsOnlyQ100ToQualifyForOneComponent) {
  auto basis = one_sample_basis(0, 0.0);
  basis.components[1].unquantized_blocks[0][63] = 17.0;
  const std::array<jpegtool::JpegQuantizationTable, 2> source_tables{
      flat_table(1, 200), flat_table(2, 200)};
  const auto result = jpegtool::search_chroma_candidates(
      basis, source_tables,
      {.rmse_slack = 10.0,
       .block_max_slack = 10.0,
       .sample_error_increment_limit = 0.0});

  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  EXPECT_GT(std::count_if(result->components[0].candidates.begin(),
                          result->components[0].candidates.end(),
                          [](const auto& candidate) {
                            return candidate.qualifies;
                          }),
             1);
  const auto& cr = result->components[1];
  ASSERT_EQ(std::count_if(cr.candidates.begin(), cr.candidates.end(),
                          [](const auto& candidate) {
                            return candidate.qualifies;
                          }),
             1);
  EXPECT_EQ(cr.candidates.front().sources.front().kind,
            jpegtool::ChromaCandidateSourceKind::q100);
}

TEST(ChromaCandidateSearch, IncludesExactSampleLimitAndRejectsBeyondIt) {
  auto basis = one_sample_basis(0, 4.0);
  const auto source_table = flat_table(1, 3);
  const std::array<jpegtool::JpegQuantizationTable, 2> source_tables{
      source_table, source_table};
  const auto screen_with_limit = [&](double limit) {
    return jpegtool::search_chroma_candidates(
        basis, source_tables,
        {.rmse_slack = 10.0,
         .block_max_slack = 10.0,
         .sample_error_increment_limit = limit});
  };

  const auto exact = screen_with_limit(0.125);
  const auto below = screen_with_limit(0.124);
  ASSERT_TRUE(exact.has_value());
  ASSERT_TRUE(below.has_value());
  const auto* exact_candidate = find_scale(exact->components[0], 1.0);
  const auto* rejected_candidate = find_scale(below->components[0], 1.0);
  ASSERT_NE(exact_candidate, nullptr);
  ASSERT_NE(rejected_candidate, nullptr);
  EXPECT_NEAR(exact_candidate->metrics.maximum_sample_error_increment,
              0.125, 1e-14);
  EXPECT_TRUE(exact_candidate->qualifies);
  EXPECT_FALSE(rejected_candidate->qualifies);
}

TEST(ChromaCandidateSearch, ExcludesReplicatedTargetBlockPaddingFromMetrics) {
  auto basis = one_sample_basis(63, 0.6);
  auto source_table = flat_table(1, 1);
  source_table.values[63] = 2;
  const std::array<jpegtool::JpegQuantizationTable, 2> source_tables{
      source_table, source_table};
  const auto result = jpegtool::search_chroma_candidates(
      basis, source_tables,
      {.rmse_slack = 10.0,
       .block_max_slack = 10.0,
       .sample_error_increment_limit = 1.0});
  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  const auto* candidate = find_scale(result->components[0], 1.0);
  ASSERT_NE(candidate, nullptr);

  constexpr double kPi = 3.141592653589793238462643383279502884;
  const double last_frequency_at_first_sample =
      0.5 * std::cos(kPi * 0.5 * 7.0 / 8.0);
  const double visible_weight =
      last_frequency_at_first_sample * last_frequency_at_first_sample;
  EXPECT_NEAR(candidate->metrics.rmse, 0.6 * visible_weight, 1e-14);
  EXPECT_NEAR(candidate->metrics.q100_rmse, 0.4 * visible_weight, 1e-14);
  EXPECT_NEAR(candidate->metrics.maximum_sample_error_increment,
              0.2 * visible_weight, 1e-14);
}

TEST(ChromaCandidateSearch, AppliesRmseAndPerBlockSlackIndependently) {
  const auto basis = one_sample_basis(0, 4.0);
  const auto source_table = flat_table(1, 3);
  const std::array<jpegtool::JpegQuantizationTable, 2> source_tables{
      source_table, source_table};
  const auto screen = [&](double rmse_slack, double block_slack) {
    return jpegtool::search_chroma_candidates(
        basis, source_tables,
        {.rmse_slack = rmse_slack,
         .block_max_slack = block_slack,
         .sample_error_increment_limit = 1.0});
  };

  const auto rmse_at_limit = screen(0.125, 1.0);
  const auto rmse_beyond_limit = screen(0.124, 1.0);
  const auto block_at_limit = screen(1.0, 0.125);
  const auto block_beyond_limit = screen(1.0, 0.124);
  ASSERT_TRUE(rmse_at_limit.has_value());
  ASSERT_TRUE(rmse_beyond_limit.has_value());
  ASSERT_TRUE(block_at_limit.has_value());
  ASSERT_TRUE(block_beyond_limit.has_value());
  EXPECT_TRUE(find_scale(rmse_at_limit->components[0], 1.0)->qualifies);
  EXPECT_FALSE(find_scale(rmse_beyond_limit->components[0], 1.0)->qualifies);
  EXPECT_TRUE(find_scale(block_at_limit->components[0], 1.0)->qualifies);
  EXPECT_FALSE(find_scale(block_beyond_limit->components[0], 1.0)->qualifies);
  EXPECT_NEAR(
      find_scale(block_at_limit->components[0], 1.0)
          ->metrics.maximum_block_error_increment,
      0.125, 1e-14);
}

TEST(ChromaCandidateSearch, RequiresAnExplicitSampleIncrementThreshold) {
  const auto basis = one_sample_basis(0, 0.0);
  const std::array<jpegtool::JpegQuantizationTable, 2> source_tables{
      flat_table(1, 20), flat_table(2, 20)};
  const auto result = jpegtool::search_chroma_candidates(
      basis, source_tables,
      {.rmse_slack = 0.25,
       .block_max_slack = 1.0,
       .sample_error_increment_limit = std::nullopt});

  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code,
            jpegtool::ChromaCandidateSearchErrorCode::invalid_limits);
}

TEST(ChromaCandidateSearch, EvaluatesSevenCoarseAndAtMostFiveRefinedTables) {
  const auto basis = one_sample_basis(0, 0.0);
  const std::array<jpegtool::JpegQuantizationTable, 2> source_tables{
      flat_table(1, 200), flat_table(2, 200)};
  const auto result = jpegtool::search_chroma_candidates(
      basis, source_tables,
      {.rmse_slack = 0.25,
       .block_max_slack = 1.0,
       .sample_error_increment_limit = 0.0});

  ASSERT_TRUE(result.has_value())
      << (result.has_value() ? "" : result.error().message);
  for (const auto& component : result->components) {
    EXPECT_EQ(component.initial_candidate_count, 7U);
    EXPECT_EQ(component.refined_candidate_count, 5U);
    EXPECT_EQ(component.candidates.size(), 12U);
    ASSERT_EQ(component.candidates[5].sources.front().kind,
              jpegtool::ChromaCandidateSourceKind::standard_quality);
    ASSERT_EQ(component.candidates[5].sources.front().quality, 99);
    ASSERT_EQ(component.candidates[6].sources.front().quality, 98);
    const auto q99 = jpegtool::standard_chroma_quantization_table(99, 1);
    const auto q98 = jpegtool::standard_chroma_quantization_table(98, 1);
    ASSERT_TRUE(q99.has_value());
    ASSERT_TRUE(q98.has_value());
    EXPECT_EQ(component.candidates[5].table.values, q99->values);
    EXPECT_EQ(component.candidates[6].table.values, q98->values);
  }
}

}  // namespace
