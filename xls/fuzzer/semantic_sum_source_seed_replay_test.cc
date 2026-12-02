// Copyright 2026 The XLS Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "xls/fuzzer/semantic_sum_source_seed_replay.h"

#include <filesystem>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "xls/common/file/filesystem.h"
#include "xls/common/file/get_runfile_path.h"
#include "xls/common/file/temp_directory.h"
#include "xls/common/status/matchers.h"
#include "xls/common/status/status_macros.h"
#include "xls/tests/testvector.pb.h"

namespace xls {
namespace {

using ::testing::ElementsAre;
using ::testing::HasSubstr;

std::filesystem::path GetManifestPath() {
  return GetXlsRunfilePath(
             "xls/fuzzer/testdata/semantic_sum_phase1/manifest.textproto")
      .value();
}

TEST(SemanticSumSourceSeedReplayTest, ReplaysPassingAndFailingSourceSeeds) {
  XLS_ASSERT_OK_AND_ASSIGN(auto temp_dir, TempDirectory::Create());

  SampleOptions sample_options;
  sample_options.set_input_is_dslx(true);
  sample_options.set_sample_type(fuzzer::SAMPLE_TYPE_FUNCTION);
  sample_options.set_ir_converter_args({"--top=main"});
  sample_options.set_convert_to_ir(true);
  sample_options.set_optimize_ir(true);
  sample_options.set_disable_unopt_interpreter(false);
  sample_options.set_use_jit(true);
  sample_options.set_calls_per_sample(3);

  XLS_ASSERT_OK_AND_ASSIGN(auto stats,
                           ReplaySemanticSumSourceSeeds(
                               GetManifestPath(), sample_options,
                               /*seed=*/0, temp_dir.path()));

  EXPECT_EQ(stats.passing_seed_count, 10);
  EXPECT_EQ(stats.failing_seed_count, 5);

  XLS_ASSERT_OK_AND_ASSIGN(
      auto failing_diagnostic,
      GetFileContents(temp_dir.path() /
                      "seed-source_or_pattern_binding_nonfinal" /
                      "diagnostic.txt"));
  EXPECT_THAT(failing_diagnostic,
              HasSubstr("Cannot bind names in a match arm with multiple patterns"));

  std::filesystem::path passing_seed_dir =
      temp_dir.path() /
      "seed-source_exhaustive_constructor_match_without_wildcard";
  EXPECT_TRUE(std::filesystem::exists(passing_seed_dir / "sample.x"));
  EXPECT_TRUE(std::filesystem::exists(passing_seed_dir / "sample.ir"));
  EXPECT_TRUE(std::filesystem::exists(passing_seed_dir / "sample.opt.ir"));

  std::filesystem::path phase2_seed_dir =
      temp_dir.path() /
      "seed-source_phase2_signed_sparse_if_let_and_invalid_fallback";
  EXPECT_TRUE(std::filesystem::exists(phase2_seed_dir / "sample.x"));
  EXPECT_TRUE(std::filesystem::exists(phase2_seed_dir / "sample.ir"));
  EXPECT_TRUE(std::filesystem::exists(phase2_seed_dir / "sample.opt.ir"));

  const std::filesystem::path raw_seed_dir =
      temp_dir.path() / "seed-raw_boundary_valid_enum_payload";
  // A skipped sample can return OK but leaves an exception in the run
  // directory.
  EXPECT_FALSE(std::filesystem::exists(raw_seed_dir / "exception.txt"));
  XLS_ASSERT_OK_AND_ASSIGN(auto inputs,
                           ParseTextProtoFile<testvector::SampleInputsProto>(
                               raw_seed_dir / "testvector.pbtxt"));
  EXPECT_THAT(inputs.function_args().args(),
              ElementsAre("(bits[2]:0x1, (bits[16]:0x1))",
                          "(bits[2]:0x3, (bits[16]:0x2))"));
  // The runner compares interpreter and JIT rows in memory before returning.
  // Each IR file has one shared results path. Both inputs must satisfy x == x.
  for (const char* artifact :
       {"sample.x.results", "sample.ir.results", "sample.opt.ir.results"}) {
    SCOPED_TRACE(artifact);
    XLS_ASSERT_OK_AND_ASSIGN(auto results,
                             GetFileContents(raw_seed_dir / artifact));
    EXPECT_EQ(results, "bits[1]:0x1\nbits[1]:0x1\n");
  }
}

}  // namespace
}  // namespace xls
