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

#include "xls/dslx/frontend/semantics_analysis.h"

#include <filesystem>
#include <memory>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "xls/common/status/matchers.h"
#include "xls/dslx/create_import_data.h"
#include "xls/dslx/frontend/ast.h"
#include "xls/dslx/frontend/module.h"
#include "xls/dslx/import_data.h"
#include "xls/dslx/parse_and_typecheck.h"
#include "xls/dslx/warning_collector.h"

namespace xls::dslx {
namespace {

using ::testing::ElementsAre;

TEST(SemanticsAnalysisTest, LambdaCapturesInDefinitionOrder) {
  // Each kind of capture is defined in an order that differs from both
  // alphabetical order and the order of first use in the lambda.
  constexpr std::string_view kProgram = R"(
fn main(xs: u8[2], z: u8, a: u8) -> u8[2] {
  type Wide = u16;
  type Byte = u8;
  const SCALE: u8 = u8:3;
  const OFFSET: u8 = u8:1;
  let m = a ^ z;
  map(xs, |v: u8| {
    let t: Byte = v + m + OFFSET;
    let scaled = (t as Wide) * (SCALE as Wide);
    (scaled as u8) + a + z
  })
}
)";
  auto import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck(kProgram, "fake_path.x", "the_module", &import_data));

  const std::vector<StructDef*> structs = tm.module->GetStructDefs();
  ASSERT_EQ(structs.size(), 1);
  const StructDef* capture = structs.front();
  EXPECT_THAT(capture->GetMemberNames(), ElementsAre("z", "a", "m"));

  std::vector<std::string_view> bindings;
  for (const ParametricBinding* binding : capture->parametric_bindings()) {
    bindings.push_back(binding->name_def()->identifier());
  }
  EXPECT_THAT(bindings,
              ElementsAre("Wide_ls", "Byte_ls", "parametric_type_for_SCALE",
                          "SCALE_lm", "parametric_type_for_OFFSET", "OFFSET_lm",
                          "parametric_type_for_z", "parametric_type_for_a",
                          "parametric_type_for_m"));
}

TEST(SemanticsAnalysisTest, StatefulProcDoubleTypecheck) {
  constexpr std::string_view kProgram = R"(
#![feature(explicit_state_access)]
proc Counter {
    state: u32,
}
)";
  auto import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck(kProgram, "fake_path.x", "the_module", &import_data));

  // Run semantics analysis on the module again. This runs ProcStateVisitor.
  // It should succeed and not double-wrap the state member.
  WarningCollector warnings(import_data.enabled_warnings());
  auto dummy_typecheck =
      [](std::unique_ptr<Module>,
         std::filesystem::path) -> absl::StatusOr<std::unique_ptr<ModuleInfo>> {
    return absl::InternalError("Dummy typecheck should not be called");
  };
  SemanticsAnalysis semantics_analysis;
  XLS_EXPECT_OK(semantics_analysis.RunPreTypeCheckPass(
      *tm.module, warnings, import_data, dummy_typecheck));

  // Verify structurally that the member is not double-wrapped.
  XLS_ASSERT_OK_AND_ASSIGN(ProcDef * proc,
                           tm.module->GetMemberOrError<ProcDef>("Counter"));
  ASSERT_EQ(proc->members().size(), 1);
  StructMemberNode* member = proc->members()[0];
  EXPECT_EQ(member->type()->ToString(), "BuiltinProcState<u32>");
}

}  // namespace
}  // namespace xls::dslx
