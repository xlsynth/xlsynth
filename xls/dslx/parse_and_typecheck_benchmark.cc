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

#include <cstdint>
#include <string>

#include "benchmark/benchmark.h"
#include "absl/strings/str_cat.h"
#include "xls/common/benchmark_support.h"
#include "xls/common/init_xls.h"
#include "xls/dslx/create_import_data.h"
#include "xls/dslx/import_data.h"
#include "xls/dslx/parse_and_typecheck.h"

namespace xls::dslx {
namespace {

void BM_ParseAndTypecheckSliceConcats(benchmark::State& state) {
  const int64_t count = state.range(0);
  std::string source = "fn main(v0: u32) -> u32 {\n";
  for (int64_t i = 1; i <= count; ++i) {
    absl::StrAppend(&source, "  let v", i, " = v", i - 1,
                    "[0+:u16] ++ v", i - 1, "[16+:u16];\n");
  }
  absl::StrAppend(&source, "  v", count, "\n}\n");

  for (auto _ : state) {
    ImportData imports = CreateImportDataForTest();
    const auto result =
        ParseAndTypecheck(source, "bench.x", "bench", &imports);
    if (!result.ok()) {
      state.SkipWithError(result.status().ToString().c_str());
      return;
    }
  }
  state.SetItemsProcessed(state.iterations() * count);
}

BENCHMARK(BM_ParseAndTypecheckSliceConcats)->Arg(64)->Arg(512);

}  // namespace
}  // namespace xls::dslx

int main(int argc, char* argv[]) {
  xls::InitXls(argv[0], argc, argv);
  xls::RunSpecifiedBenchmarks(/*default_spec=*/"all");
  return 0;
}
