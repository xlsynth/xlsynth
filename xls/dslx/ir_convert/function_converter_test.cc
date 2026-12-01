// Copyright 2023 The XLS Authors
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

#include "xls/dslx/ir_convert/function_converter.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/types/span.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "xls/codegen/combinational_generator.h"
#include "xls/common/proto_test_utils.h"
#include "xls/common/status/matchers.h"
#include "xls/dslx/bytecode/bytecode.h"
#include "xls/dslx/bytecode/bytecode_emitter.h"
#include "xls/dslx/bytecode/bytecode_interpreter.h"
#include "xls/dslx/create_import_data.h"
#include "xls/dslx/frontend/ast.h"
#include "xls/dslx/import_data.h"
#include "xls/dslx/interp_value.h"
#include "xls/dslx/ir_convert/conversion_info.h"
#include "xls/dslx/ir_convert/convert_options.h"
#include "xls/dslx/ir_convert/ir_converter.h"
#include "xls/dslx/ir_convert/test_utils.h"
#include "xls/dslx/parse_and_typecheck.h"
#include "xls/dslx/type_system/parametric_env.h"
#include "xls/dslx/virtualizable_file_system.h"
#include "xls/interpreter/function_interpreter.h"
#include "xls/ir/bits.h"
#include "xls/ir/clone_package.h"
#include "xls/ir/fileno.h"
#include "xls/ir/function.h"
#include "xls/ir/node.h"
#include "xls/ir/nodes.h"
#include "xls/ir/op.h"
#include "xls/ir/package.h"
#include "xls/ir/type.h"
#include "xls/ir/value.h"
#include "xls/ir/xls_ir_interface.pb.h"
#include "xls/jit/function_jit.h"
#include "xls/passes/optimization_pass_pipeline.h"
#include "xls/simulation/default_verilog_simulator.h"
#include "xls/simulation/module_simulator.h"

namespace xls::dslx {
namespace {
using ::testing::Each;
using ::testing::Ne;
using ::testing::Property;
using ::xls::proto_testing::EqualsProto;

void ExpectIr(std::string_view got) {
  return ::xls::dslx::ExpectIr(got, TestName(), "function_converter_test");
}

PackageConversionData MakeConversionData(std::string_view n) {
  return {.package = std::make_unique<Package>(n)};
}

bool NodeExpressionContainsOp(const xls::Node* node, xls::Op op) {
  if (node->op() == op) {
    return true;
  }
  for (const xls::Node* operand : node->operands()) {
    if (NodeExpressionContainsOp(operand, op)) {
      return true;
    }
  }
  return false;
}

bool SelectCaseContainsOp(const xls::Select& select, xls::Op op) {
  for (const xls::Node* case_node : select.cases()) {
    if (NodeExpressionContainsOp(case_node, op)) {
      return true;
    }
  }
  if (select.default_value().has_value()) {
    return NodeExpressionContainsOp(*select.default_value(), op);
  }
  return false;
}

TEST(FunctionConverterTest, ConvertsSimpleFunctionWithoutError) {
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck("fn f() -> u32 { u32:42 }", "test_module.x",
                        "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);
  EXPECT_FALSE(f->extern_verilog_module().has_value());

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{&package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  EXPECT_EQ(package_data.ir_to_dslx.size(), 1);
  EXPECT_EQ(package_data.ir_to_dslx.size(), 1);
  ExpectIr(package.DumpIr());
  EXPECT_THAT(package.interface, EqualsProto(R"pb(
                functions {
                  base { top: true name: "__test_module__f" }
                  result_type { type_enum: BITS bit_count: 32 }
                }
              )pb"));
}
TEST(FunctionConverterTest, ConvertsSimpleFunctionWithAsserts) {
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck(R"(fn f() -> () {
        assert!(u32:42 == u32:31 + u32:1, "foo");
        assert_eq(u32:42, u32:31 + u32:1);
        assert_ne(u32:42, u32:31);
        assert_lt(u32:41, u32:31 + u32:1);
        assert_le(u32:41, u32:31 + u32:1);
        assert_gt(u32:41, u32:31);
        assert_ge(u32:41, u32:31);
      })",
                        "test_module.x", "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);
  EXPECT_FALSE(f->extern_verilog_module().has_value());

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  EXPECT_EQ(package_data.ir_to_dslx.size(), 1);
  ExpectIr(package.DumpIr());
  EXPECT_THAT(package.interface, EqualsProto(R"pb(
                functions {
                  base { top: true name: "__itok__test_module__f" }
                  parameters {
                    name: "__token"
                    type { type_enum: TOKEN }
                  }
                  parameters {
                    name: "__activated"
                    type { type_enum: BITS bit_count: 1 }
                  }
                  result_type {
                    type_enum: TUPLE
                    tuple_elements { type_enum: TOKEN }
                    tuple_elements { type_enum: TUPLE }
                  }
                }
                functions { base { name: "__test_module__f" } }
              )pb"));
}

TEST(FunctionConverterTest, ConvertsSimpleFunctionWithSignedAsserts) {
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck(R"(fn f() -> () {
        assert_lt(s32:-41, s32:31);
        assert_le(s32:-41, s32:31);
        assert_gt(s32:31, s32:-41);
        assert_ge(s32:31, s32:-41);
      })",
                        "test_module.x", "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  EXPECT_EQ(package_data.ir_to_dslx.size(), 1);
  ExpectIr(package.DumpIr());
}

TEST(FunctionConverterTest, TracksMultipleTypeAliasSvType) {
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck(R"(#[sv_type("something::cool")]
                           type FooBar = u32;
                           type Baz = u32;
                           fn f(b: Baz) -> FooBar { b + u32:42 })",
                        "test_module.x", "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);
  EXPECT_FALSE(f->extern_verilog_module().has_value());

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{&package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  EXPECT_EQ(package_data.ir_to_dslx.size(), 1);
  ExpectIr(package.DumpIr());
  EXPECT_THAT(package.interface, EqualsProto(R"pb(
                functions {
                  base { top: true name: "__test_module__f" }
                  parameters {
                    name: "b"
                    type { type_enum: BITS bit_count: 32 }
                  }
                  result_type { type_enum: BITS bit_count: 32 }
                  sv_result_type: "something::cool"
                }
              )pb"));
}

TEST(FunctionConverterTest, TracksTypeAliasSvType) {
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck(R"(#[sv_type("something::cool")]
                           type FooBar = u32;
                           #[sv_type("even::cooler")]
                           type Baz = u32;
                           fn f(b: Baz) -> FooBar { b + u32:42 })",
                        "test_module.x", "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);
  EXPECT_FALSE(f->extern_verilog_module().has_value());

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{&package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  EXPECT_EQ(package_data.ir_to_dslx.size(), 1);
  ExpectIr(package.DumpIr());
  EXPECT_THAT(package.interface, EqualsProto(R"pb(
                functions {
                  base { top: true name: "__test_module__f" }
                  parameters {
                    name: "b"
                    type { type_enum: BITS bit_count: 32 }
                    sv_type: "even::cooler"
                  }
                  result_type { type_enum: BITS bit_count: 32 }
                  sv_result_type: "something::cool"
                }
              )pb"));
}

TEST(FunctionConverterTest, TracksTypeAliasStopsAtFirstSvType) {
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck(R"(
#[sv_type("something::cool")]
type FooBar = u32;
#[sv_type("even::cooler")]
type Baz = FooBar;
fn f(b: Baz) -> FooBar { b + u32:42 })",
                        "test_module.x", "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);
  EXPECT_FALSE(f->extern_verilog_module().has_value());

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{&package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  EXPECT_EQ(package_data.ir_to_dslx.size(), 1);
  ExpectIr(package.DumpIr());
  EXPECT_THAT(package.interface, EqualsProto(R"pb(
                functions {
                  base { top: true name: "__test_module__f" }
                  parameters {
                    name: "b"
                    type { type_enum: BITS bit_count: 32 }
                    sv_type: "even::cooler"
                  }
                  result_type { type_enum: BITS bit_count: 32 }
                  sv_result_type: "something::cool"
                }
              )pb"));
}

TEST(FunctionConverterTest, ExternFunctionAttributePreservedInIR) {
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck(R"(
#[extern_verilog("extern_foobar {fn} (.out({return}));")]
fn f() -> u32 { u32:42 }
)",
                        "test_module.x", "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);
  EXPECT_TRUE(f->extern_verilog_module().has_value());

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{&package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  // We expect a single function, that contains the FFI info for "extern_foobar"
  ASSERT_FALSE(package_data.conversion_info->package->functions().empty());
  ASSERT_TRUE(package_data.conversion_info->package->functions()
                  .front()
                  ->ForeignFunctionData());
  EXPECT_EQ(package_data.conversion_info->package->functions()
                .front()
                ->ForeignFunctionData()
                ->code_template(),
            "extern_foobar {fn} (.out({return}));");
  EXPECT_THAT(package.interface, EqualsProto(R"pb(
                functions {
                  base { top: true name: "__test_module__f" }
                  result_type { type_enum: BITS bit_count: 32 }
                }
              )pb"));
}

TEST(FunctionConverterTest, ConvertsLastExprAndImplicitTokenWithoutError) {
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck(R"(
fn f() {
    let acc: u32 = u32:0;
    for (i, acc): (u32, u32) in u32:0..u32:8 {
        let acc = acc + i;
        trace_fmt!("Do nothing");
        acc
    }(acc);
}
)",
                        "test_module.x", "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);
  EXPECT_FALSE(f->extern_verilog_module().has_value());

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{&package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));
  EXPECT_THAT(package.interface.functions(),
              testing::UnorderedElementsAre(
                  EqualsProto(R"pb(
                    base { top: true name: "__itok__test_module__f" }
                    parameters {
                      name: "__token"
                      type { type_enum: TOKEN }
                    }
                    parameters {
                      name: "__activated"
                      type { type_enum: BITS bit_count: 1 }
                    }
                    result_type {
                      type_enum: TUPLE
                      tuple_elements { type_enum: TOKEN }
                      tuple_elements { type_enum: TUPLE }
                    })pb"),
                  EqualsProto(R"pb(
                    base { name: "____itok__test_module__f_counted_for_0_body" }
                    parameters {
                      name: "i"
                      type { type_enum: BITS bit_count: 32 }
                    }
                    parameters {
                      name: "__token_wrapped"
                      type {
                        type_enum: TUPLE
                        tuple_elements { type_enum: TOKEN }
                        tuple_elements { type_enum: BITS bit_count: 1 }
                        tuple_elements { type_enum: BITS bit_count: 32 }
                      }
                    }
                  )pb"),
                  EqualsProto(R"pb(
                    base { name: "__test_module__f" }
                  )pb")));
}

TEST(FunctionConverterTest,
     ConvertsLastExprAndImplicitTokenWithoutErrorWithProcScopedChannels) {
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck(R"(
fn f() {
    let acc: u32 = u32:0;
    for (i, acc): (u32, u32) in u32:0..u32:8 {
        let acc = acc + i;
        trace_fmt!("Do nothing");
        acc
    }(acc);
}
)",
                        "test_module.x", "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);
  EXPECT_FALSE(f->extern_verilog_module().has_value());

  const ConvertOptions convert_options = {.lower_to_proc_scoped_channels =
                                              true};
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{&package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));
  EXPECT_THAT(package.interface.functions(),
              testing::UnorderedElementsAre(
                  EqualsProto(R"pb(
                    base { top: true name: "__itok__test_module__f" }
                    parameters {
                      name: "__token"
                      type { type_enum: TOKEN }
                    }
                    parameters {
                      name: "__activated"
                      type { type_enum: BITS bit_count: 1 }
                    }
                    result_type {
                      type_enum: TUPLE
                      tuple_elements { type_enum: TOKEN }
                      tuple_elements { type_enum: TUPLE }
                    })pb"),
                  EqualsProto(R"pb(
                    base { name: "____itok__test_module__f_counted_for_0_body" }
                    parameters {
                      name: "i"
                      type { type_enum: BITS bit_count: 32 }
                    }
                    parameters {
                      name: "__token_wrapped"
                      type {
                        type_enum: TUPLE
                        tuple_elements { type_enum: TOKEN }
                        tuple_elements { type_enum: BITS bit_count: 1 }
                        tuple_elements { type_enum: BITS bit_count: 32 }
                      }
                    }
                  )pb"),
                  EqualsProto(R"pb(
                    base { name: "__test_module__f" }
                  )pb")));
}

TEST(FunctionConverterTest, ConvertsFunctionWithZipBuiltin) {
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck(
          "fn f(x: u32[2], y: u64[2]) -> (u32, u64)[2] { zip(x, y) }",
          "test_module.x", "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{&package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  EXPECT_EQ(package_data.ir_to_dslx.size(), 1);
  ExpectIr(package.DumpIr());
  EXPECT_THAT(package.interface, EqualsProto(R"pb(
                functions {
                  base { top: true name: "__test_module__f" }
                  parameters {
                    name: "x"
                    type {
                      type_enum: ARRAY
                      array_size: 2
                      array_element { type_enum: BITS bit_count: 32 }
                    }
                  }
                  parameters {
                    name: "y"
                    type {
                      type_enum: ARRAY
                      array_size: 2
                      array_element { type_enum: BITS bit_count: 64 }
                    }
                  }
                  result_type {
                    type_enum: ARRAY
                    array_size: 2
                    array_element {
                      type_enum: TUPLE
                      tuple_elements { type_enum: BITS bit_count: 32 }
                      tuple_elements { type_enum: BITS bit_count: 64 }
                    }
                  }
                }
              )pb"));
}

TEST(FunctionConverterTest, ConvertsFunctionWithUpdate2DBuiltin) {
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck("fn f(a: u32[2][3]) -> u32[2][3] { update(a, (u1:1, "
                        "u32:0), u32:42) }",
                        "test_module.x", "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  EXPECT_EQ(package_data.ir_to_dslx.size(), 1);
  ExpectIr(package.DumpIr());
  EXPECT_THAT(package.interface, EqualsProto(R"pb(
                functions {
                  base { top: true name: "__test_module__f" }
                  parameters {
                    name: "a"
                    type {
                      type_enum: ARRAY
                      array_size: 3
                      array_element {
                        type_enum: ARRAY
                        array_size: 2
                        array_element { type_enum: BITS bit_count: 32 }
                      }
                    }
                  }
                  result_type {
                    type_enum: ARRAY
                    array_size: 3
                    array_element {
                      type_enum: ARRAY
                      array_size: 2
                      array_element { type_enum: BITS bit_count: 32 }
                    }
                  }
                }
              )pb"));
}

TEST(FunctionConverterTest, ConvertsFunctionWithUpdate2DBuiltinEmptyTuple) {
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck("fn f(a: u32[2][3]) -> u32[2][3] { update(a, (), a) }",
                        "test_module.x", "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  EXPECT_EQ(package_data.ir_to_dslx.size(), 1);
  EXPECT_EQ(package_data.ir_to_dslx.size(), 1);
  ExpectIr(package.DumpIr());
  EXPECT_THAT(package.interface, EqualsProto(R"pb(
                functions {
                  base { top: true name: "__test_module__f" }
                  parameters {
                    name: "a"
                    type {
                      type_enum: ARRAY
                      array_size: 3
                      array_element {
                        type_enum: ARRAY
                        array_size: 2
                        array_element { type_enum: BITS bit_count: 32 }
                      }
                    }
                  }
                  result_type {
                    type_enum: ARRAY
                    array_size: 3
                    array_element {
                      type_enum: ARRAY
                      array_size: 2
                      array_element { type_enum: BITS bit_count: 32 }
                    }
                  }
                }
              )pb"));
}

TEST(FunctionConverterTest, ConvertsCoverResultWhenEmitCoverIsFalse) {
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck(R"(fn f(p: bool) -> () {
  let () = if p { cover!("branch_cover", p) } else { () };
  cover!("tail_cover", !p)
})",
                        "test_module.x", "test_module", &import_data));

  XLS_ASSERT_OK_AND_ASSIGN(Function * f,
                           tm.module->GetMemberOrError<Function>("f"));
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              ConvertOptions{.emit_cover = false},
                              /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr, /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * top_fn,
                           package.package->GetTopAsFunction());
  EXPECT_EQ(top_fn->GetType()->ToString(), "(bits[1]) -> ()");
  XLS_ASSERT_OK_AND_ASSIGN(
      xls::Function * itok_fn,
      package.package->GetFunction("__itok__test_module__f"));
  EXPECT_EQ(itok_fn->GetType()->ToString(),
            "(token, bits[1], bits[1]) -> (token, ())");
  for (const auto& fn : package.package->functions()) {
    EXPECT_THAT(fn->nodes(),
                Each(Property(&xls::Node::op, Ne(xls::Op::kCover))));
  }
}

TEST(FunctionConverterTest, PropagatesParamSourceInfo) {
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck(R"(fn f(x: u32, y: u32) -> u32 {
  assert_eq(x, x);
  x + y
})",
                        "test_module.x", "test_module", &import_data));

  XLS_ASSERT_OK_AND_ASSIGN(Function * f,
                           tm.module->GetMemberOrError<Function>("f"));
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              ConvertOptions{.emit_positions = true},
                              /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr, /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  XLS_ASSERT_OK_AND_ASSIGN(
      xls::Function * itok_fn,
      package.package->GetFunction("__itok__test_module__f"));
  ASSERT_EQ(itok_fn->params().size(), 4);
  ASSERT_FALSE(itok_fn->params()[2]->loc().Empty());
  ASSERT_FALSE(itok_fn->params()[3]->loc().Empty());
  EXPECT_EQ(itok_fn->params()[2]->loc().locations.front().lineno(), Lineno(0));
  EXPECT_EQ(itok_fn->params()[2]->loc().locations.front().colno(), Colno(5));
  EXPECT_EQ(itok_fn->params()[3]->loc().locations.front().lineno(), Lineno(0));
  EXPECT_EQ(itok_fn->params()[3]->loc().locations.front().colno(), Colno(13));

  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * top_fn,
                           package.package->GetTopAsFunction());
  ASSERT_EQ(top_fn->params().size(), 2);
  EXPECT_EQ(top_fn->params()[0]->loc().locations,
            itok_fn->params()[2]->loc().locations);
  EXPECT_EQ(top_fn->params()[1]->loc().locations,
            itok_fn->params()[3]->loc().locations);
}

TEST(FunctionConverterTest,
     ConvertsImportedSumConstantWithoutConstructorDispatch) {
  constexpr std::string_view kImported = R"(
pub enum Option {
  None,
  Some(u32),
}

pub const SOME: Option = Option::Some(u32:7);
)";
  constexpr std::string_view kProgram = R"(
import imported;

fn f() -> imported::Option {
  imported::SOME
}
)";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK(
      ParseAndTypecheck(kImported, "imported.x", "imported", &import_data));
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  EXPECT_EQ(package_data.ir_to_dslx.size(), 1);
}

TEST(FunctionConverterTest, MatchesUseImportedComputedSumConstant) {
  constexpr std::string_view kValues = R"(
pub enum E: u2 { Empty = 0, Bit(bool) = 1, }
fn make(value: bool) -> E { E::Bit(value) }
pub const LAST = make(false);
)";
  constexpr std::string_view kProgram = R"(#![feature(use_syntax)]
use values::E;
use values::LAST;

fn probe(x: E) -> (u4, u4) {
  let selected = match x { LAST => u4:7, _ => u4:3, invalid! => u4:9 };
  let fallback = match x {
    E::Empty => u4:2, E::Bit(true) => u4:3, LAST => u4:7,
  };
  (selected, fallback)
}
)";
  absl::flat_hash_map<std::filesystem::path, std::string> files = {
      {"/values.x", std::string(kValues)}};
  ImportData import_data = CreateImportDataForTest(
      std::make_unique<FakeFilesystem>(std::move(files), /*cwd=*/"/"));
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));
  PackageConversionData package = MakeConversionData("test_module_package");
  XLS_ASSERT_OK(ConvertOneFunctionIntoPackage(tm.module, "probe", &import_data,
                                              /*parametric_env=*/nullptr,
                                              ConvertOptions(), &package));
  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * probe, package.package->GetFunction(
                                                      "__test_module__probe"));
  struct Case {
    uint64_t tag;
    bool payload;
    uint64_t selected;
    uint64_t fallback;
  };
  constexpr Case kCases[] = {
      {1, false, 7, 7}, {1, true, 3, 3}, {0, false, 3, 2}, {3, false, 9, 7}};
  for (const Case& c : kCases) {
    const Value x = Value::Tuple(
        {Value(UBits(c.tag, 2)), Value::Tuple({Value::Bool(c.payload)})});
    XLS_ASSERT_OK_AND_ASSIGN(auto result, InterpretFunction(probe, {x}));
    EXPECT_EQ(result.value, Value::Tuple({Value(UBits(c.selected, 4)),
                                          Value(UBits(c.fallback, 4))}))
        << x;
  }
}

TEST(FunctionConverterTest, LowersSemanticSumAsSharedPayloadSlot) {
  constexpr std::string_view kProgram = R"(
enum Message: u3 {
  Idle = 0,
  Request(u8) = 3,
  Response(u32) = 7,
}

fn f(x: Message) -> Message {
  x
}
)";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  EXPECT_THAT(package.interface, EqualsProto(R"pb(
                functions {
                  base { top: true name: "__test_module__f" }
                  parameters {
                    name: "x"
                    type {
                      type_enum: TUPLE
                      tuple_elements { type_enum: BITS bit_count: 3 }
                      tuple_elements {
                        type_enum: TUPLE
                        tuple_elements { type_enum: BITS bit_count: 32 }
                      }
                    }
                  }
                  result_type {
                    type_enum: TUPLE
                    tuple_elements { type_enum: BITS bit_count: 3 }
                    tuple_elements {
                      type_enum: TUPLE
                      tuple_elements { type_enum: BITS bit_count: 32 }
                    }
                  }
                }
              )pb"));
}

TEST(FunctionConverterTest, ConstexprAndRuntimeSumsShare17BitAbiAcrossEngines) {
  constexpr std::string_view kProgram = R"(
enum E { A((u2, u4, u2)), B(u16) }

const CONST_A: E = E::A((u2:2, u4:10, u2:3));
const CONST_B: E = E::B(u16:0xcdef);

fn f(x: u8, y: u16) -> (E, E, E, E, bool, bool, bool, u16, u16, u32) {
  let runtime_a = E::A((x[6+:u2], x[2+:u4], x[0+:u2]));
  let runtime_b = E::B(y);
  let matched_a = match runtime_a {
    E::A((first, .., last)) => (first ++ u4:0 ++ last) as u16,
    E::B(v) => v,
  };
  let matched_b = match runtime_b {
    E::A((first, middle, last)) => (first ++ middle ++ last) as u16,
    E::B(v) => v,
  };
  (CONST_A, CONST_B, runtime_a, runtime_b,
   runtime_a == CONST_A, runtime_b == CONST_B, runtime_a != runtime_b,
   matched_a, matched_b, bit_count<E>())
}
)";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));
  XLS_ASSERT_OK_AND_ASSIGN(Function * function,
                           tm.module->GetMemberOrError<Function>("f"));
  XLS_ASSERT_OK_AND_ASSIGN(std::unique_ptr<BytecodeFunction> bytecode,
                           BytecodeEmitter::Emit(&import_data, tm.type_info,
                                                 *function, ParametricEnv{}));

  PackageConversionData package = MakeConversionData("test_module_package");
  XLS_ASSERT_OK(ConvertOneFunctionIntoPackage(function, &import_data,
                                              /*parametric_env=*/nullptr,
                                              ConvertOptions(), &package));
  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * ir_function,
                           package.package->GetFunction("__test_module__f"));
  XLS_ASSERT_OK_AND_ASSIGN(auto jit, FunctionJit::Create(ir_function));

  // Separate eight-bit and u16 payload slots would use 25 bits. The two
  // constants and two runtime results must each use one shared 16-bit slot.
  ASSERT_TRUE(ir_function->return_type()->IsTuple());
  const xls::TupleType* result_type =
      ir_function->return_type()->AsTupleOrDie();
  for (int64_t i = 0; i < 4; ++i) {
    const xls::Type* sum_type = result_type->element_type(i);
    EXPECT_EQ(sum_type->ToString(), "(bits[1], (bits[16]))");
    EXPECT_EQ(sum_type->GetFlatBitCount(), 17);
  }
  auto encoded_sum = [](bool tag, uint64_t payload) {
    return Value::Tuple(
        {Value::Bool(tag), Value::Tuple({Value(UBits(payload, 16))})});
  };
  struct Case {
    uint64_t x;
    uint64_t y;
    bool a_equals_constant;
    bool b_equals_constant;
  };
  for (const Case& test_case :
       {Case{0xab, 0xcdef, true, true}, Case{0xac, 0xcdee, false, false},
        Case{0xab, 0xab, true, false}}) {
    SCOPED_TRACE(testing::Message() << test_case.x << ", " << test_case.y);
    const Value expected = Value::Tuple(
        {encoded_sum(false, 0xab), encoded_sum(true, 0xcdef),
         encoded_sum(false, test_case.x), encoded_sum(true, test_case.y),
         Value::Bool(test_case.a_equals_constant),
         Value::Bool(test_case.b_equals_constant), Value::Bool(true),
         Value(UBits(test_case.x & 0xc3, 16)), Value(UBits(test_case.y, 16)),
         Value(UBits(17, 32))});

    XLS_ASSERT_OK_AND_ASSIGN(InterpValue bytecode_result,
                             BytecodeInterpreter::Interpret(
                                 &import_data, bytecode.get(),
                                 {InterpValue::MakeUBits(8, test_case.x),
                                  InterpValue::MakeUBits(16, test_case.y)}));
    EXPECT_THAT(bytecode_result.ConvertToIr(),
                ::absl_testing::IsOkAndHolds(expected));

    const std::vector<Value> args = {Value(UBits(test_case.x, 8)),
                                     Value(UBits(test_case.y, 16))};
    XLS_ASSERT_OK_AND_ASSIGN(InterpreterResult<Value> ir_result,
                             InterpretFunction(ir_function, args));
    EXPECT_EQ(ir_result.value, expected);
    XLS_ASSERT_OK_AND_ASSIGN(InterpreterResult<Value> jit_result,
                             jit->Run(args));
    EXPECT_EQ(jit_result.value, expected);
  }
}

TEST(FunctionConverterTest, UsesSemanticDiscriminantsForSparseSumLowering) {
  constexpr std::string_view kProgram = R"(
enum Message: u3 {
  Idle = 0,
  Request(u8) = 3,
  Response(u32) = 7,
}

fn f(x: Message) -> Message {
  match x {
    Message::Request(v) => Message::Request(v),
    Message::Response(v) => Message::Response(v),
    Message::Idle => Message::Idle,
  }
}
)";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  EXPECT_THAT(package.DumpIr(), testing::HasSubstr("literal(value=3"));
  EXPECT_THAT(package.DumpIr(), testing::HasSubstr("literal(value=7"));
}

// Verifies: Function boundaries preserve dirty and malformed sum images.
// Catches: Implicit padding normalization on parameters or returns.
TEST(FunctionConverterTest, PreservesSumBoundaryPaddingAndMalformedImages) {
  constexpr std::string_view kProgram = R"(
enum Message: u2 {
  Small(u4) = 0,
  Big(u8) = 1,
}

fn f(x: Message) -> Message {
  x
}
)";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));
  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));
  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * ir_function,
                           package.package->GetFunction("__test_module__f"));

  const Value noncanonical = Value::Tuple(
      {Value(UBits(/*value=*/0, /*bit_count=*/2)),
       Value::Tuple({Value(UBits(/*value=*/0xfa, /*bit_count=*/8))})});
  XLS_ASSERT_OK_AND_ASSIGN(InterpreterResult<Value> valid_result,
                           InterpretFunction(ir_function, {noncanonical}));
  EXPECT_EQ(valid_result.value, noncanonical);

  const Value malformed = Value::Tuple(
      {Value(UBits(/*value=*/3, /*bit_count=*/2)),
       Value::Tuple({Value(UBits(/*value=*/0xfa, /*bit_count=*/8))})});
  XLS_ASSERT_OK_AND_ASSIGN(InterpreterResult<Value> malformed_result,
                           InterpretFunction(ir_function, {malformed}));
  EXPECT_EQ(malformed_result.value, malformed);
}

TEST(FunctionConverterTest, PreservesMalformedExplicitSingleVariantSumImage) {
  constexpr std::string_view kProgram = R"(
enum Inner {
  Small(u1),
  Big(u2),
}

enum Outer: u1 {
  Wrap(Inner) = 0,
}

fn f(x: Outer) -> u4 {
  match x {
    Outer::Wrap(_) => u4:0,
    invalid!(raw) => raw,
  }
}
)";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));
  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr, /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));
  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * ir_function,
                           package.package->GetFunction("__test_module__f"));

  const Value malformed = Value::Tuple(
      {Value(UBits(/*value=*/1, /*bit_count=*/1)),
       Value::Tuple({Value(UBits(/*value=*/0b011, /*bit_count=*/3))})});
  XLS_ASSERT_OK_AND_ASSIGN(InterpreterResult<Value> result,
                           InterpretFunction(ir_function, {malformed}));
  EXPECT_EQ(result.value, Value(UBits(/*value=*/0b1011, /*bit_count=*/4)));
}

TEST(FunctionConverterTest, NestedSumMatchSelectsOneArmForValueAndTrace) {
  constexpr std::string_view kProgram = R"(
enum Leaf: u2 { Yes() = 0, No() = 1, }
enum Inner: u2 { B(Leaf) = 0, A = 1, }
enum Outer: u2 { Wrap(Inner) = 0, Unit = 1, }

fn f(x: Outer, y: Outer) -> u6 {
  match x {
    y | Outer::Wrap(Inner::B(Leaf::Yes())) => { trace_fmt!("group"); u6:4 },
    Outer::Wrap(Inner::A) => { trace_fmt!("A"); u6:1 },
    Outer::Wrap(Inner::B(_)) => { trace_fmt!("B"); u6:2 },
    _ => { trace_fmt!("wildcard"); u6:3 },
    invalid!(raw) => { trace_fmt!("invalid"); raw },
  }
}
)";
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));
  PackageConversionData package = MakeConversionData("test_module_package");
  XLS_ASSERT_OK(ConvertOneFunctionIntoPackage(tm.module, "f", &import_data,
                                              /*parametric_env=*/nullptr,
                                              ConvertOptions(), &package));
  XLS_ASSERT_OK_AND_ASSIGN(
      xls::Function * ir_function,
      package.package->GetFunction("__itok__test_module__f"));
  struct Case {
    uint64_t outer_tag;
    uint64_t payload;
    bool same_input;
    uint64_t expected;
    std::string_view trace;
  };
  for (const Case& c : std::vector<Case>{
           {0, 0b0111, true, 4, "group"},           // First alternative.
           {0, 0b0000, false, 4, "group"},          // Second alternative.
           {0, 0b0000, true, 4, "group"},           // Both alternatives match.
           {0, 0b0111, false, 1, "A"},              // A with dirty padding.
           {0, 0b0010, false, 2, "B"},              // B with an invalid leaf.
           {0, 0b1011, false, 3, "wildcard"},       // Invalid inner tag.
           {2, 0b0111, true, 0b100111, "invalid"},  // Equal invalid roots.
       }) {
    SCOPED_TRACE(testing::Message() << c.outer_tag << "/" << c.payload);
    const Value x = Value::Tuple({Value(UBits(c.outer_tag, 2)),
                                  Value::Tuple({Value(UBits(c.payload, 4))})});
    const Value y = c.same_input
                        ? x
                        : Value::Tuple({Value(UBits(1, 2)),
                                        Value::Tuple({Value(UBits(0, 4))})});
    XLS_ASSERT_OK_AND_ASSIGN(
        auto result, InterpretFunction(ir_function, {Value::Token(),
                                                     Value::Bool(true), x, y}));
    EXPECT_EQ(result.value.element(1), Value(UBits(c.expected, 6)));
    EXPECT_THAT(result.events.GetTraceMessageStrings(),
                testing::ElementsAre(c.trace));
  }
}

TEST(FunctionConverterTest, InvalidRawPatternBindsTagThenPayloadBits) {
  constexpr std::string_view kProgram = R"(
enum Option: u2 {
  None = 0,
  Some(u32) = 1,
}

enum Outer: u2 { Wrap(Option) = 0, Empty = 1, }

fn f(x: Outer) -> u36 {
  match x {
    Outer::Wrap(Option::None) => u36:0,
    Outer::Wrap(Option::Some(_)) => u36:0,
    Outer::Empty => u36:0,
    invalid!(raw) => raw,
  }
}
)";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * ir_function,
                           package.package->GetFunction("__test_module__f"));
  // An invalid outer tag and a valid outer tag with no matching ordinary arm
  // both expose the whole outer value through invalid!(raw).
  for (uint64_t raw : {0xf12345678ull, 0x212345678ull}) {
    const Value x =
        Value::Tuple({Value(UBits(raw >> 34, 2)),
                      Value::Tuple({Value(UBits(raw & 0x3ffffffff, 34))})});
    XLS_ASSERT_OK_AND_ASSIGN(auto result, InterpretFunction(ir_function, {x}));
    EXPECT_EQ(result.value, Value(UBits(raw, 36)));
  }
}

TEST(FunctionConverterTest,
     MalformedSumEqualityUsesLastConstructorPayloadAndTag) {
  constexpr std::string_view kProgram = R"(
enum Message: u2 {
  Wide(u8) = 0,
  Narrow(u4) = 1,
}

fn f(x: Message, y: Message) -> bool {
  x == y
}
)";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));
  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));
  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * ir_function,
                           package.package->GetFunction("__test_module__f"));

  const Value malformed = Value::Tuple(
      {Value(UBits(/*value=*/3, /*bit_count=*/2)),
       Value::Tuple({Value(UBits(/*value=*/0xfa, /*bit_count=*/8))})});
  const Value same_tag_and_active_payload = Value::Tuple(
      {Value(UBits(/*value=*/3, /*bit_count=*/2)),
       Value::Tuple({Value(UBits(/*value=*/0x0a, /*bit_count=*/8))})});
  const Value other_invalid_tag = Value::Tuple(
      {Value(UBits(/*value=*/2, /*bit_count=*/2)),
       Value::Tuple({Value(UBits(/*value=*/0xfa, /*bit_count=*/8))})});

  XLS_ASSERT_OK_AND_ASSIGN(
      InterpreterResult<Value> equal,
      InterpretFunction(ir_function, {malformed, same_tag_and_active_payload}));
  EXPECT_EQ(equal.value, Value(UBits(/*value=*/1, /*bit_count=*/1)));

  XLS_ASSERT_OK_AND_ASSIGN(
      InterpreterResult<Value> unequal,
      InterpretFunction(ir_function, {malformed, other_invalid_tag}));
  EXPECT_EQ(unequal.value, Value(UBits(/*value=*/0, /*bit_count=*/1)));
}

TEST(FunctionConverterTest, ConstMatchBindsNestedPayloadInBytecodeAndIr) {
  constexpr std::string_view kProgram = R"(
enum Inner: u2 { Pair { left: u4, right: u4 } = 0 }
enum Outer: u2 { Wrap(Inner) = 0, Unit = 1 }
fn pair<R: u4>(x: u4) -> u4 {
  const X = Outer::Wrap(Inner::Pair { left: u4:11, right: R });
  const match X {
    Outer::Wrap(Inner::Pair { right: n, left: n }) => n + x,
    _ => u4:0,
  }
}
fn f(x: u4) -> (u4, u4) { (pair<u4:11>(x), pair<u4:3>(x)) }
)";
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));
  XLS_ASSERT_OK_AND_ASSIGN(Function * f,
                           tm.module->GetMemberOrError<Function>("f"));
  XLS_ASSERT_OK_AND_ASSIGN(
      auto bytecode,
      BytecodeEmitter::Emit(&import_data, tm.type_info, *f, ParametricEnv{}));
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue interpreted,
      BytecodeInterpreter::Interpret(&import_data, bytecode.get(),
                                     {InterpValue::MakeUBits(4, 2)}));
  const Value expected =
      Value::Tuple({Value(UBits(13, 4)), Value(UBits(0, 4))});
  EXPECT_THAT(interpreted.ConvertToIr(),
              ::absl_testing::IsOkAndHolds(expected));

  XLS_ASSERT_OK_AND_ASSIGN(
      auto package,
      ConvertModuleToPackage(tm.module, &import_data, ConvertOptions()));
  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * ir,
                           package.package->GetFunction("__test_module__f"));
  XLS_ASSERT_OK_AND_ASSIGN(auto result,
                           InterpretFunction(ir, {Value(UBits(2, 4))}));
  EXPECT_EQ(result.value, expected);
}

TEST(FunctionConverterTest, ConstMatchBindsAggregateContainingEmptyArray) {
  constexpr std::string_view kProgram = R"(
enum E { V((u4[0], u4)) }
const X = E::V((u4[0]:[], u4:11));
fn f() -> (u4[0], u4) {
  const match X { E::V(p) => p }
}
)";
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));
  PackageConversionData package = MakeConversionData("test_module_package");
  XLS_ASSERT_OK(ConvertOneFunctionIntoPackage(tm.module, "f", &import_data,
                                              /*parametric_env=*/nullptr,
                                              ConvertOptions(), &package));
  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * ir,
                           package.package->GetFunction("__test_module__f"));
  EXPECT_EQ(ir->return_type()->ToString(), "(bits[4][0], bits[4])");
  // The JIT uses the declared type for the empty array, which occupies no
  // bytes.
  XLS_ASSERT_OK_AND_ASSIGN(auto jit, FunctionJit::Create(ir));
  ASSERT_EQ(jit->GetReturnTypeSize(), 1);
  uint8_t result = 0;
  InterpreterEvents events;
  XLS_ASSERT_OK(jit->RunWithViews({}, absl::MakeSpan(&result, 1), &events));
  EXPECT_EQ(result, 11);
}

TEST(FunctionConverterTest, NamedPayloadPatternsProjectDeclaredSlices) {
  constexpr std::string_view kProgram = R"(
enum Inner: u2 { Pair { marker: (u2, u1), left: u4, right: u4 } = 0 }
enum Outer: u2 { Wrap(Inner) = 0, Unit = 1 }
fn f(x: Outer) -> (u4, u4) {
  let reversed = match x {
    Outer::Unit => u4:0,
    Outer::Wrap(Inner::Pair { right: n, left: n, marker: _ }) => n,
    Outer::Wrap(Inner::Pair { right: r, left: _, marker: (m, _) }) => r + m as u4,
  };
  let declared = match x {
    Outer::Unit => u4:0,
    Outer::Wrap(Inner::Pair { marker: _, left: n, right: n }) => n,
    Outer::Wrap(Inner::Pair { marker: (m, _), left: l, right: _ }) => l + m as u4,
  };
  (reversed, declared)
}
)";
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));
  PackageConversionData package = MakeConversionData("test_module_package");
  XLS_ASSERT_OK(ConvertOneFunctionIntoPackage(tm.module, "f", &import_data,
                                              /*parametric_env=*/nullptr,
                                              ConvertOptions(), &package));
  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * f,
                           package.package->GetFunction("__test_module__f"));
  struct Case {
    int outer_tag;
    int payload;
    int reversed;
    int declared;
  };
  // Payload bits are inner tag, marker tuple, left, right (2 + 3 + 4 + 4).
  for (const Case& c :
       {Case{0, 0b00'010'1010'1010, 10, 10},    // Equal pair.
        Case{0, 0b00'100'0011'1010, 12, 5},     // Unequal pair.
        Case{0, 0b10'010'1010'1010, 11, 11},    // Invalid inner.
        Case{3, 0b00'010'1010'0011, 4, 11}}) {  // Invalid outer.
    const Value x = Value::Tuple({Value(UBits(c.outer_tag, 2)),
                                  Value::Tuple({Value(UBits(c.payload, 13))})});
    XLS_ASSERT_OK_AND_ASSIGN(auto result, InterpretFunction(f, {x}));
    EXPECT_EQ(result.value, Value::Tuple({Value(UBits(c.reversed, 4)),
                                          Value(UBits(c.declared, 4))}));
  }
}

TEST(FunctionConverterTest, MalformedSumUsesFinalConstructorPayloadFallback) {
  constexpr std::string_view kProgram = R"(
enum Inner: u2 { A(u4) = 0, B = 1, }
enum Outer: u2 { Wrap(Inner) = 0, Unit = 1, }

fn f(x: Outer) -> u4 {
  match x {
    Outer::Unit => u4:0,
    Outer::Wrap(Inner::B) => u4:1,
    Outer::Wrap(Inner::A(n)) => n,
  }
}
)";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));
  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));
  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * ir_function,
                           package.package->GetFunction("__test_module__f"));

  struct Case {
    uint64_t outer_tag;
    uint64_t payload;
    uint64_t expected;
  };
  for (const Case& c : std::vector<Case>{
           {0, 0b00'1011, 11},  // Ordinary match binds n.
           {0, 0b10'1011, 11},  // Invalid inner tag, same n wires.
           {0, 0b10'0010, 2},   // Changing only n changes the fallback.
           {3, 0b01'1010, 10},  // Invalid outer tag, declared inner B tag.
           {0, 0b01'1010, 1},   // Ordinary B ignores padding.
       }) {
    const Value x = Value::Tuple({Value(UBits(c.outer_tag, 2)),
                                  Value::Tuple({Value(UBits(c.payload, 6))})});
    XLS_ASSERT_OK_AND_ASSIGN(auto result, InterpretFunction(ir_function, {x}));
    EXPECT_EQ(result.value, Value(UBits(c.expected, 4)));
  }
}

TEST(FunctionConverterTest, ExpandsSemanticSumEqIntoTagAndPayloadChecks) {
  constexpr std::string_view kProgram = R"(
enum Option {
  None,
  Some(u32),
  Pair(u32, u32),
}

fn f(x: Option, y: Option) -> bool {
  x == y
}
)";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * ir_function,
                           package.package->GetFunction("__test_module__f"));
  int64_t tuple_index_count = 0;
  int64_t eq_count = 0;
  int64_t eq_literal_count = 0;
  int64_t equality_select_count = 0;
  bool has_direct_param_eq = false;
  for (xls::Node* node : ir_function->nodes()) {
    if (node->op() == xls::Op::kTupleIndex) {
      ++tuple_index_count;
    }
    if (node->op() == xls::Op::kSel) {
      const auto* select = node->As<xls::Select>();
      if (SelectCaseContainsOp(*select, xls::Op::kEq)) {
        ++equality_select_count;
      }
    }
    if (node->op() == xls::Op::kEq) {
      ++eq_count;
      if (node->operand(0)->op() == xls::Op::kLiteral ||
          node->operand(1)->op() == xls::Op::kLiteral) {
        ++eq_literal_count;
      }
      if (node->operand(0)->op() == xls::Op::kParam &&
          node->operand(1)->op() == xls::Op::kParam) {
        has_direct_param_eq = true;
      }
    }
  }
  EXPECT_GE(tuple_index_count, 4);
  EXPECT_GT(eq_count, 1);
  EXPECT_GE(equality_select_count, 2);
  EXPECT_GT(eq_literal_count, 0);
  EXPECT_FALSE(has_direct_param_eq);
}

TEST(FunctionConverterTest, SemanticSumMatchUsesPhase2FallbackWithoutToken) {
  constexpr std::string_view kProgram = R"(
enum Option {
  None,
  Some(u32),
}

fn f(x: Option) -> u32 {
  match x {
    Option::Some(v) => v,
    _ => u32:0,
  }
}
)";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);
  EXPECT_FALSE(tm.type_info->GetRequiresImplicitToken(*f).value_or(false));

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  EXPECT_THAT(package.DumpIr(), testing::Not(testing::HasSubstr("assert(")));
  EXPECT_THAT(package.DumpIr(),
              testing::Not(testing::HasSubstr("__itok__test_module__f")));
  std::string interface_text = package.interface.DebugString();
  EXPECT_THAT(
      interface_text,
      testing::Not(testing::HasSubstr("name: \"__itok__test_module__f\"")));
  EXPECT_THAT(interface_text, testing::HasSubstr("name: \"__test_module__f\""));
}

TEST(FunctionConverterTest,
     ExhaustiveSemanticSumMatchWithoutWildcardUsesPhase2FallbackWithoutToken) {
  constexpr std::string_view kProgram = R"(
enum Option {
  None,
  Some(u32),
}

fn f(x: Option) -> u32 {
  match x {
    Option::Some(v) => v,
    Option::None => u32:0,
  }
}
)";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);
  EXPECT_FALSE(tm.type_info->GetRequiresImplicitToken(*f).value_or(false));

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  EXPECT_THAT(package.DumpIr(), testing::Not(testing::HasSubstr("assert(")));
  EXPECT_THAT(package.DumpIr(),
              testing::Not(testing::HasSubstr("__itok__test_module__f")));
  std::string interface_text = package.interface.DebugString();
  EXPECT_THAT(
      interface_text,
      testing::Not(testing::HasSubstr("name: \"__itok__test_module__f\"")));
  EXPECT_THAT(interface_text, testing::HasSubstr("name: \"__test_module__f\""));
}

TEST(FunctionConverterTest, BoundEmptySumArrayAgreesWithFallbackType) {
  constexpr std::string_view kProgram = R"(
enum Inner { A(u3), B(u5) }
struct Record { nested: Inner, marker: u2 }
enum Message { Data(Record[0]), Other(u1) }
fn f(x: Message, fallback: Record[0]) -> (Record[0], bool) {
  match x { Message::Data(a) => (a, true), _ => (fallback, false) }
}
)";
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));
  PackageConversionData package = MakeConversionData("test_module_package");
  XLS_ASSERT_OK(ConvertOneFunctionIntoPackage(
      tm.module->GetFunction("f").value(), &import_data,
      /*parametric_env=*/nullptr, ConvertOptions(), &package));
  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * function,
                           package.package->GetFunction("__test_module__f"));
  ASSERT_TRUE(function->return_type()->IsTuple());
  xls::Type* returned_array =
      function->return_type()->AsTupleOrDie()->element_type(0);
  EXPECT_EQ(returned_array, function->param(1)->GetType());
  EXPECT_EQ(returned_array->ToString(), "((bits[1], (bits[5])), bits[2])[0]");

  // Value and the IR interpreter cannot represent empty arrays. The JIT views
  // use their declared types; the boolean identifies which match arm ran.
  XLS_ASSERT_OK_AND_ASSIGN(auto jit, FunctionJit::Create(function));
  ASSERT_EQ(jit->GetArgTypeSize(0), 2);  // Tag and one-bit payload storage.
  ASSERT_EQ(jit->GetArgTypeSize(1), 0);
  ASSERT_EQ(jit->GetReturnTypeSize(), 1);
  for (int tag : {0, 1}) {
    uint8_t input[] = {static_cast<uint8_t>(tag), 0};
    uint8_t fallback = 0;
    uint8_t result[] = {static_cast<uint8_t>(tag)};
    InterpreterEvents events;
    XLS_ASSERT_OK(
        jit->RunWithViews({input, &fallback}, absl::MakeSpan(result), &events));
    EXPECT_EQ(result[0], 1 - tag);
    EXPECT_THAT(events.GetAssertMessages(), testing::IsEmpty());
  }
}

TEST(FunctionConverterTest,
     RejectsBindingInLaterSemanticSumOrPatternBeforeConversion) {
  constexpr std::string_view kProgram = R"(
enum Option {
  None,
  Some(u32),
}

fn f(x: Option) -> u32 {
  match x {
    Option::None | Option::Some(v) => v,
    _ => u32:0,
  }
}
)";

  ImportData import_data = CreateImportDataForTest();
  EXPECT_THAT(
      ParseAndTypecheck(kProgram, "test_module.x", "test_module", &import_data),
      ::absl_testing::StatusIs(
          absl::StatusCode::kInvalidArgument,
          testing::AllOf(
              testing::HasSubstr("Cannot bind names in a match arm with "
                                 "multiple patterns"),
              testing::HasSubstr("bound: v"))));
}

TEST(FunctionConverterTest, SemanticSumComparisonsDoNotRequireImplicitToken) {
  auto check = [](const char* expression, const char* phase1_label) {
    SCOPED_TRACE(expression);
    const std::string program = std::string(R"(
enum Option {
  None,
  Some(u32),
}

fn f(x: Option, y: Option) -> bool {
  )") + expression + R"(
}
)";

    ImportData import_data = CreateImportDataForTest();
    XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                             ParseAndTypecheck(program, "test_module.x",
                                               "test_module", &import_data));

    Function* f = tm.module->GetFunction("f").value();
    ASSERT_NE(f, nullptr);
    EXPECT_FALSE(tm.type_info->GetRequiresImplicitToken(*f).value_or(false));

    const ConvertOptions convert_options;
    PackageConversionData package = MakeConversionData("test_module_package");
    PackageData package_data{.conversion_info = &package};
    FunctionConverter converter(package_data, tm.module, &import_data,
                                convert_options, /*proc_data=*/nullptr,
                                /*channel_scope=*/nullptr,
                                /*is_top=*/true);
    XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

    EXPECT_THAT(package.DumpIr(),
                testing::Not(testing::HasSubstr(phase1_label)));
    EXPECT_THAT(package.DumpIr(),
                testing::Not(testing::HasSubstr("__itok__test_module__f")));
  };
  check("x == y", "phase1_sum_equality");
  check("x != y", "phase1_sum_inequality");
}

TEST(FunctionConverterTest,
     SemanticSumAssertEqOmitsPhase1WellFormednessAssert) {
  constexpr std::string_view kProgram = R"(
enum Option {
  None,
  Some(u32),
}

fn f(x: Option, y: Option) -> () {
  assert_eq(x, y)
}
)";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);
  EXPECT_TRUE(tm.type_info->GetRequiresImplicitToken(*f).value_or(false));

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  EXPECT_THAT(package.DumpIr(), testing::HasSubstr("assert("));
  EXPECT_THAT(package.DumpIr(),
              testing::Not(testing::HasSubstr("phase1_sum_assert_eq")));
}

TEST(FunctionConverterTest, AssertNeIgnoresInactiveSumPayloadBits) {
  constexpr std::string_view kProgram = R"(
enum Choice: u4 { Narrow(u8) = 2, Wide(u16) = 9 }
fn f(x: Choice, y: Choice) { assert_ne(x, y) }
)";
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));
  XLS_ASSERT_OK_AND_ASSIGN(Function * f,
                           tm.module->GetMemberOrError<Function>("f"));
  PackageConversionData package = MakeConversionData("test_module_package");
  XLS_ASSERT_OK(ConvertOneFunctionIntoPackage(f, &import_data,
                                              /*parametric_env=*/nullptr,
                                              ConvertOptions(), &package));
  XLS_ASSERT_OK_AND_ASSIGN(
      xls::Function * ir_function,
      package.package->GetFunction("__itok__test_module__f"));
  auto narrow = [](uint64_t payload) {
    return Value::Tuple(
        {Value(UBits(2, 4)), Value::Tuple({Value(UBits(payload, 16))})});
  };
  const Value lhs = narrow(0x00a5);
  XLS_ASSERT_OK_AND_ASSIGN(
      auto equal, InterpretFunction(ir_function, {Value::Token(),
                                                  Value::Bool(true), lhs,
                                                  narrow(0xffa5)}));
  EXPECT_THAT(equal.events.GetAssertMessages(),
              testing::ElementsAre(testing::HasSubstr("assert_ne")));
  XLS_ASSERT_OK_AND_ASSIGN(
      auto different, InterpretFunction(ir_function, {Value::Token(),
                                                      Value::Bool(true), lhs,
                                                      narrow(0xffa4)}));
  EXPECT_THAT(different.events.GetAssertMessages(), testing::IsEmpty());
}

TEST(FunctionConverterTest, UsesAggregateEqForNonSumArrayPayloadSubtrees) {
  constexpr std::string_view kProgram = R"(
enum Option {
  None,
  Some(u32),
}

fn f(x: (Option, u32[4]), y: (Option, u32[4])) -> bool {
  x == y
}
)";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);

  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * ir_function,
                           package.package->GetTopAsFunction());
  int64_t array_index_count = 0;
  for (xls::Node* node : ir_function->nodes()) {
    if (node->op() == xls::Op::kArrayIndex) {
      ++array_index_count;
    }
  }
  EXPECT_EQ(array_index_count, 0);
}

TEST(FunctionConverterTest,
     ConvertsSemanticSumConstructorWithInactiveEmptySumPayloadInPhase1) {
  constexpr std::string_view kProgram = R"(
enum Empty {
}

enum Outer {
  Wrapped(Empty),
  Nothing,
}

fn f() -> Outer {
  Outer::Nothing
}
  )";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);
  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{&package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));
}

TEST(
    FunctionConverterTest,
    ConvertsSemanticSumConstructorWithInactiveAnnotatedEmptySumPayloadInPhase1) {
  constexpr std::string_view kProgram = R"(
enum Empty: u2 {
}

enum MaybeImpossible {
  Unit,
  Impossible(Empty),
}

fn f() -> MaybeImpossible {
  MaybeImpossible::Unit
}
  )";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));

  Function* f = tm.module->GetFunction("f").value();
  ASSERT_NE(f, nullptr);
  const ConvertOptions convert_options;
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{&package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));
}

}  // namespace
}  // namespace xls::dslx
