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
#include "xls/ir/ir_parser.h"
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
using ::absl_testing::IsOkAndHolds;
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

enum class SharedSumShape { kLadder, kDiamond, kShiftedAggregates };

// Each level adds only one possible rendered child, not two simultaneous
// children. The diamond reaches it through distinct nominal wrappers; the
// aggregates also change its packed offset and position in the rendered text.
std::string SharedSumDeclarations(int64_t depth, SharedSumShape shape) {
  std::string program = "enum S0 { Leaf(u1) }\n";
  for (int64_t i = 1; i <= depth; ++i) {
    const std::string suffix = std::to_string(i);
    const std::string child = "S" + std::to_string(i - 1);
    const std::string left = "Left" + suffix;
    const std::string right = "Right" + suffix;
    if (shape == SharedSumShape::kLadder) {
      program +=
          "enum S" + suffix + " { A(" + child + "), B(" + child + ") }\n";
    } else if (shape == SharedSumShape::kDiamond) {
      program += "enum " + left + " { Wrap(" + child + ") }\n";
      program += "enum " + right + " { Wrap(" + child + ") }\n";
      program += "enum S" + suffix + " { A(" + left + "), B(" + right + ") }\n";
    } else {
      program +=
          "struct " + left + " { before: u1, child: " + child + "[1] }\n";
      program +=
          "struct " + right + " { child: (" + child + ",), after: u2 }\n";
      program += "enum S" + suffix + " { A(" + left + "), B(" + right + ") }\n";
    }
  }
  return program;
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

TEST(FunctionConverterTest,
     ExecutesSignedSumDiscriminantsAtGeneratedRtlBoundary) {
  constexpr std::string_view kProgram = R"(
enum Message: s3 {
  Empty = 0,
  Negative(u8) = -1,
}

fn f(x: Message) -> u8 {
  match x {
    Message::Negative(value) => value,
    Message::Empty => u8:0,
    invalid! => u8:255,
  }
}
)";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));
  Function* function = tm.module->GetFunction("f").value();

  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              ConvertOptions(), /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr, /*is_top=*/true);
  XLS_ASSERT_OK(
      converter.HandleFunction(function, tm.type_info, ParametricEnv{}));
  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * ir_function,
                           package.package->GetFunction("__test_module__f"));

  const Value negative = Value::Tuple(
      {Value(SBits(/*value=*/-1, /*bit_count=*/3)),
       Value::Tuple({Value(UBits(/*value=*/42, /*bit_count=*/8))})});
  const Value malformed = Value::Tuple(
      {Value(UBits(/*value=*/3, /*bit_count=*/3)),
       Value::Tuple({Value(UBits(/*value=*/17, /*bit_count=*/8))})});
  XLS_ASSERT_OK_AND_ASSIGN(InterpreterResult<Value> interpreted_negative,
                           InterpretFunction(ir_function, {negative}));
  EXPECT_EQ(interpreted_negative.value,
            Value(UBits(/*value=*/42, /*bit_count=*/8)));
  XLS_ASSERT_OK_AND_ASSIGN(InterpreterResult<Value> interpreted_malformed,
                           InterpretFunction(ir_function, {malformed}));
  EXPECT_EQ(interpreted_malformed.value,
            Value(UBits(/*value=*/255, /*bit_count=*/8)));

  XLS_ASSERT_OK(package.package->SetTop(ir_function));
  XLS_ASSERT_OK(RunOptimizationPassPipeline(package.package.get()));
  XLS_ASSERT_OK_AND_ASSIGN(
      verilog::CodegenResult generated,
      verilog::GenerateCombinationalModule(
          ir_function, verilog::CodegenOptions().use_system_verilog(false)));
  std::unique_ptr<verilog::VerilogSimulator> verilog_simulator =
      verilog::GetDefaultVerilogSimulator();
  verilog::ModuleSimulator simulator(
      generated.signature, generated.verilog_text, verilog::FileType::kVerilog,
      verilog_simulator.get());
  EXPECT_THAT(simulator.RunFunction(
                  absl::flat_hash_map<std::string, Value>{{"x", negative}}),
              IsOkAndHolds(Value(UBits(/*value=*/42, /*bit_count=*/8))));
  EXPECT_THAT(simulator.RunFunction(
                  absl::flat_hash_map<std::string, Value>{{"x", malformed}}),
              IsOkAndHolds(Value(UBits(/*value=*/255, /*bit_count=*/8))));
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

// Verifies: Executed RTL preserves transport and constructor padding.
// Catches: Wire rewrites and nested wildcards that inspect hidden tags.
TEST(FunctionConverterTest, SumTransportAndShallowObservationAtRtlBoundary) {
  constexpr std::string_view kProgram = R"(
enum Message: u2 { Small(u4) = 0, Big(u8) = 1 }
enum Outer: u1 { Wrapped(Message) = 0, Wide(u16) = 1 }
fn forward(x: Message) -> Message { x }
fn construct(x: Message) -> Message {
  match x { Message::Small(v) => Message::Small(v), Message::Big(v) => Message::Big(v) }
}
fn wrap(x: Message) -> Outer { Outer::Wrapped(x) }
fn unwrap(x: Outer) -> Message {
  match x { Outer::Wrapped(v) => v, Outer::Wide(_) => Message::Small(u4:0) }
}
fn ignore(x: Outer) -> u8 {
  match x { Outer::Wrapped(_) => u8:42, Outer::Wide(_) => u8:0 }
}
fn bind_if(x: Outer) -> Message {
  if let Outer::Wrapped(v) = x { v } else { Message::Small(u4:0) }
}
fn named_arm(x: Message) -> u8 {
  match x { _bound => u8:1, invalid! => u8:2 }
}
fn wildcard_arm(x: Message) -> u8 {
  match x { _ => u8:1, invalid! => u8:2 }
}
fn bind_whole(x: Message) -> Message {
  match x { value => value, invalid! => Message::Small(u4:0) }
}
)";
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));
  const Value canonical =
      Value::Tuple({Value(UBits(0, 2)), Value::Tuple({Value(UBits(0x0a, 8))})});
  const Value dirty =
      Value::Tuple({Value(UBits(0, 2)), Value::Tuple({Value(UBits(0xfa, 8))})});
  const Value malformed =
      Value::Tuple({Value(UBits(3, 2)), Value::Tuple({Value(UBits(0xfa, 8))})});
  const Value wrapped_dirty = Value::Tuple(
      {Value(UBits(0, 1)), Value::Tuple({Value(UBits(0xfa, 16))})});
  const Value wrapped_malformed = Value::Tuple(
      {Value(UBits(0, 1)), Value::Tuple({Value(UBits(0x3fa, 16))})});
  const Value undeclared =
      Value::Tuple({Value(UBits(2, 2)), Value::Tuple({Value(UBits(0xfa, 8))})});
  struct Case {
    Value input;
    Value expected;
  };
  struct FunctionCases {
    std::string_view function;
    std::vector<Case> cases;
  };
  const std::vector<FunctionCases> test_functions = {
      {"forward",
       {{canonical, canonical}, {dirty, dirty}, {malformed, malformed}}},
      {"construct", {{dirty, canonical}}},
      {"wrap", {{dirty, wrapped_dirty}, {malformed, wrapped_malformed}}},
      {"unwrap", {{wrapped_dirty, dirty}, {wrapped_malformed, malformed}}},
      {"ignore", {{wrapped_malformed, Value(UBits(42, 8))}}},
      {"bind_if", {{wrapped_malformed, malformed}}},
      {"named_arm",
       {{undeclared, Value(UBits(2, 8))}, {dirty, Value(UBits(1, 8))}}},
      {"wildcard_arm",
       {{undeclared, Value(UBits(2, 8))}, {dirty, Value(UBits(1, 8))}}},
      {"bind_whole", {{dirty, dirty}}},
  };
  for (const FunctionCases& test_function : test_functions) {
    SCOPED_TRACE(test_function.function);
    Function* function = tm.module->GetFunction(test_function.function).value();
    PackageConversionData package = MakeConversionData("test_module_package");
    PackageData package_data{.conversion_info = &package};
    FunctionConverter converter(package_data, tm.module, &import_data,
                                ConvertOptions(), /*proc_data=*/nullptr,
                                /*channel_scope=*/nullptr, /*is_top=*/true);
    XLS_ASSERT_OK(
        converter.HandleFunction(function, tm.type_info, ParametricEnv{}));
    XLS_ASSERT_OK_AND_ASSIGN(
        xls::Function * ir_function,
        package.package->GetFunction("__test_module__" +
                                     std::string(test_function.function)));
    XLS_ASSERT_OK_AND_ASSIGN(auto jit, FunctionJit::Create(ir_function));
    std::vector<absl::flat_hash_map<std::string, Value>> rtl_inputs;
    std::vector<Value> expected_outputs;
    for (const Case& test_case : test_function.cases) {
      SCOPED_TRACE(test_case.input.ToString());
      XLS_ASSERT_OK_AND_ASSIGN(
          InterpreterResult<Value> interpreted,
          InterpretFunction(ir_function, {test_case.input}));
      EXPECT_EQ(interpreted.value, test_case.expected);
      XLS_ASSERT_OK_AND_ASSIGN(InterpreterResult<Value> jitted,
                               jit->Run({test_case.input}));
      EXPECT_EQ(jitted.value, test_case.expected);
      rtl_inputs.push_back({{"x", test_case.input}});
      expected_outputs.push_back(test_case.expected);
    }
    XLS_ASSERT_OK(package.package->SetTop(ir_function));
    XLS_ASSERT_OK(RunOptimizationPassPipeline(package.package.get()));
    XLS_ASSERT_OK_AND_ASSIGN(std::unique_ptr<Package> simulation_package,
                             ClonePackage(package.package.get()));
    XLS_ASSERT_OK_AND_ASSIGN(
        xls::Function * simulation_function,
        simulation_package->GetFunction(ir_function->name()));
    XLS_ASSERT_OK_AND_ASSIGN(
        verilog::CodegenResult system_verilog,
        verilog::GenerateCombinationalModule(
            ir_function, verilog::CodegenOptions().use_system_verilog(true)));
    // Sum ports carry the entire tag and slot, including inactive padding.
    EXPECT_THAT(system_verilog.verilog_text,
                testing::HasSubstr(
                    test_function.cases.front().input.GetFlatBitCount() == 10
                        ? "[9:0] x"
                        : "[16:0] x"));
    XLS_ASSERT_OK_AND_ASSIGN(
        verilog::CodegenResult generated,
        verilog::GenerateCombinationalModule(
            simulation_function,
            verilog::CodegenOptions().use_system_verilog(false)));
    std::unique_ptr<verilog::VerilogSimulator> verilog_simulator =
        verilog::GetDefaultVerilogSimulator();
    verilog::ModuleSimulator simulator(
        generated.signature, generated.verilog_text,
        verilog::FileType::kVerilog, verilog_simulator.get());
    EXPECT_THAT(simulator.RunBatched(rtl_inputs),
                IsOkAndHolds(expected_outputs));
  }
}

struct SumComparisonCase {
  Value x;
  Value y;
  Value expected;
};

// Compare complete results, including any returned carriers, at each boundary.
void ExpectSumComparisonResults(std::string_view program,
                                absl::Span<const SumComparisonCase> cases) {
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck(program, "test_module.x", "test_module", &import_data));
  PackageConversionData package = MakeConversionData("test_module_package");
  XLS_ASSERT_OK(ConvertOneFunctionIntoPackage(tm.module, "f", &import_data,
                                              /*parametric_env=*/nullptr,
                                              ConvertOptions(), &package));
  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * ir_function,
                           package.package->GetFunction("__test_module__f"));
  std::vector<absl::flat_hash_map<std::string, Value>> rtl_inputs;
  std::vector<Value> expected_outputs;
  XLS_ASSERT_OK_AND_ASSIGN(auto jit, FunctionJit::Create(ir_function));
  for (const SumComparisonCase& test_case : cases) {
    SCOPED_TRACE(test_case.x.ToString());
    SCOPED_TRACE(test_case.y.ToString());
    const std::vector<Value> arguments = {test_case.x, test_case.y};
    XLS_ASSERT_OK_AND_ASSIGN(InterpreterResult<Value> interpreted,
                             InterpretFunction(ir_function, arguments));
    EXPECT_EQ(interpreted.value, test_case.expected);
    EXPECT_THAT(interpreted.events.GetAssertMessages(), testing::IsEmpty());
    XLS_ASSERT_OK_AND_ASSIGN(InterpreterResult<Value> jitted,
                             jit->Run(arguments));
    EXPECT_EQ(jitted.value, test_case.expected);
    EXPECT_THAT(jitted.events.GetAssertMessages(), testing::IsEmpty());
    rtl_inputs.push_back({{"x", test_case.x}, {"y", test_case.y}});
    expected_outputs.push_back(test_case.expected);
  }

  XLS_ASSERT_OK(package.package->SetTop(ir_function));
  XLS_ASSERT_OK(RunOptimizationPassPipeline(package.package.get()));
  XLS_ASSERT_OK_AND_ASSIGN(
      verilog::CodegenResult generated,
      verilog::GenerateCombinationalModule(
          ir_function, verilog::CodegenOptions().use_system_verilog(false)));
  std::unique_ptr<verilog::VerilogSimulator> verilog_simulator =
      verilog::GetDefaultVerilogSimulator();
  verilog::ModuleSimulator simulator(
      generated.signature, generated.verilog_text, verilog::FileType::kVerilog,
      verilog_simulator.get());
  EXPECT_THAT(simulator.RunBatched(rtl_inputs), IsOkAndHolds(expected_outputs));
}

TEST(FunctionConverterTest,
     SemanticSumEqualityIgnoresNestedPaddingAtRtlBoundary) {
  constexpr std::string_view kProgram = R"(#![feature(generics)]
enum Message: u2 { Small(u4) = 0, Big(u8) = 1 }
enum Outer: u1 { Wrapped(Message) = 0, Wide(u16) = 1 }
struct Box { values: Outer[1] }
fn compare<T: type>(x: T, y: T) -> (bool, bool) { (x == y, x != y) }
fn f(x: Outer, y: Outer) -> (bool, bool, Outer, Outer) {
  let (eq, ne) = compare(Box { values: [x] }, Box { values: [y] });
  (eq, ne, x, y)
}
)";
  auto wrapped = [](uint64_t slot) {
    return Value::Tuple(
        {Value::Bool(false), Value::Tuple({Value(UBits(slot, 16))})});
  };
  struct Case {
    uint64_t lhs;
    uint64_t rhs;
    bool equal;
  };
  // The low ten bits hold the Message. Small uses only the low nibble,
  // Big uses the full byte, and tags 2 and 3 use no payload.
  std::vector<SumComparisonCase> cases;
  for (const Case& c : {Case{0xfcfa, 0x000a, true}, Case{0xfcfa, 0x000b, false},
                        Case{0xfdfa, 0x010a, false}, Case{0xfffa, 0x030b, true},
                        Case{0xfffa, 0x020b, false}}) {
    const Value x = wrapped(c.lhs);
    const Value y = wrapped(c.rhs);
    cases.push_back(
        {x, y,
         Value::Tuple({Value::Bool(c.equal), Value::Bool(!c.equal), x, y})});
  }
  ExpectSumComparisonResults(kProgram, cases);
}

// Padding may be unknown even when every tag and active field is known.
// Case equality catches both lost X bits in transport and Xs leaking into
// semantic matching or equality; the two-state Value API cannot express either.
TEST(FunctionConverterTest, SemanticSumUnknownPaddingAtRtlBoundary) {
  constexpr std::string_view kProgram = R"(
enum Message: u2 { Small(u4) = 0, Big(u8) = 1 }
enum Outer: u1 { Wrapped(Message) = 0, Wide(u16) = 1 }
fn f(x: Message, y: Outer) ->
    (Message, u8, bool, bool, Outer, u8, bool, bool, bool, bool, bool, bool) {
  let matched = match x {
    Message::Small(v) => v as u8,
    Message::Big(v) => v,
  };
  let nested_matched = match y {
    Outer::Wrapped(inner) => match inner {
      Message::Small(v) => v as u8,
      Message::Big(v) => v,
    },
    Outer::Wide(_) => u8:0,
  };
  let small_ten = Message::Small(u4:10);
  let wrapped_ten = Outer::Wrapped(small_ten);
  let peer = match y {
    Outer::Wrapped(inner) => inner,
    Outer::Wide(_) => small_ten,
  };
  let wrapped_x = Outer::Wrapped(x);
  (x, matched, x == small_ten, x != small_ten,
   y, nested_matched, y == wrapped_ten, y != wrapped_ten,
   x == peer, x != peer, y == wrapped_x, y != wrapped_x)
}
)";
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));
  Function* function = tm.module->GetFunction("f").value_or(nullptr);
  ASSERT_NE(function, nullptr);
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              ConvertOptions(), /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr, /*is_top=*/true);
  XLS_ASSERT_OK(
      converter.HandleFunction(function, tm.type_info, ParametricEnv{}));
  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * ir_function,
                           package.package->GetFunction("__test_module__f"));
  XLS_ASSERT_OK(package.package->SetTop(ir_function));
  XLS_ASSERT_OK(RunOptimizationPassPipeline(package.package.get()));

  // Run the generated dialect the simulator supports. The Icarus wrapper only
  // accepts Verilog, which still supports literal X bits and case equality.
  auto simulator = verilog::GetDefaultVerilogSimulator();
  const bool use_system_verilog = simulator->DoesSupportSystemVerilog();
  const verilog::FileType file_type = use_system_verilog
                                          ? verilog::FileType::kSystemVerilog
                                          : verilog::FileType::kVerilog;
  XLS_ASSERT_OK_AND_ASSIGN(
      verilog::CodegenResult generated,
      verilog::GenerateCombinationalModule(
          ir_function, verilog::CodegenOptions()
                           .use_system_verilog(use_system_verilog)
                           .module_name("sum_unknown_padding")));
  constexpr std::string_view kTestbench = R"(
module testbench;
  reg [9:0] x;
  reg [16:0] y;
  // Tuple fields are flattened MSB-first in the DSLX return order.
  wire [50:0] result;
  sum_unknown_padding dut(.x(x), .y(y), .out(result));
  initial begin
    // y has six outer padding bits and four inactive bits in its inner Message.
    // Distinct active payloads separate the top-level and nested observations.
    x = 10'b00_xxxx_1010;
    y = 17'b0_xxxxxx_00_xxxx_1011;
    #1;
    $display("ten_ok=%b result=%b", result === {
      10'b00_xxxx_1010, 8'd10, 1'b1, 1'b0,
      17'b0_xxxxxx_00_xxxx_1011, 8'd11, 1'b0, 1'b1, 4'b0101
    }, result);
    x = 10'b00_xxxx_1011;
    y = 17'b0_xxxxxx_00_xxxx_1010;
    #1;
    $display("eleven_ok=%b result=%b", result === {
      10'b00_xxxx_1011, 8'd11, 1'b0, 1'b1,
      17'b0_xxxxxx_00_xxxx_1010, 8'd10, 1'b1, 1'b0, 4'b0101
    }, result);
    // The final Big match arm exposes the raw payload on an undeclared
    // tag. Both direct and wrapped comparisons must still be known.
    x = 10'b11_xxxx_xxxx;
    y = 17'b0_xxxxxx_11_0000_1011;
    #1;
    $display("same_tag_ok=%b result=%b", result === {
      10'b11_xxxx_xxxx, 8'bxxxx_xxxx, 1'b0, 1'b1,
      17'b0_xxxxxx_11_0000_1011, 8'd11, 1'b0, 1'b1, 4'b1010
    }, result);
    y = 17'b0_xxxxxx_10_xxxx_xxxx;
    #1;
    $display("different_tags_ok=%b result=%b", result === {
      10'b11_xxxx_xxxx, 8'bxxxx_xxxx, 1'b0, 1'b1,
      17'b0_xxxxxx_10_xxxx_xxxx, 8'bxxxx_xxxx, 1'b0, 1'b1, 4'b0101
    }, result);
    $finish;
  end
endmodule
)";
  XLS_ASSERT_OK_AND_ASSIGN(
      auto stdout_stderr,
      simulator->Run(generated.verilog_text + std::string(kTestbench),
                     file_type));
  EXPECT_THAT(stdout_stderr.first, testing::HasSubstr("ten_ok=1 result="));
  EXPECT_THAT(stdout_stderr.first, testing::HasSubstr("eleven_ok=1 result="));
  EXPECT_THAT(stdout_stderr.first, testing::HasSubstr("same_tag_ok=1 result="));
  EXPECT_THAT(stdout_stderr.first,
              testing::HasSubstr("different_tags_ok=1 result="));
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

fn f(x: Outer, y: Outer) -> (u4, bool) {
  let image = match x {
    Outer::Wrap(_) => u4:0,
    invalid!(raw) => raw,
  };
  (image, x == y)
}
)";
  auto outer = [](uint64_t tag, uint64_t slot) {
    return Value::Tuple(
        {Value(UBits(tag, 1)), Value::Tuple({Value(UBits(slot, 3))})});
  };
  // Only a declared Wrap observes the low bit of its payload.
  ExpectSumComparisonResults(
      kProgram,
      {{outer(1, 3), outer(1, 2),
        Value::Tuple({Value(UBits(0b1011, 4)), Value::Bool(true)})},
       {outer(0, 3), outer(0, 2),
        Value::Tuple({Value(UBits(0, 4)), Value::Bool(false)})},
       {outer(1, 3), outer(0, 3),
        Value::Tuple({Value(UBits(0b1011, 4)), Value::Bool(false)})}});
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

// Verifies: Aggregate forwarding preserves each nested sum's complete image.
// Catches: Recursive boundary normalization in tuples, structs, or arrays.
TEST(FunctionConverterTest,
     PreservesSemanticSumsNestedInStructsTuplesAndArrays) {
  constexpr std::string_view kProgram = R"(
enum Message: u2 {
  Small(u4) = 0,
  Big(u8) = 1,
}

struct Wrapper {
  first: Message,
  rest: (Message[1],),
}

fn f(x: Wrapper) -> Wrapper {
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
  const Value aggregate = Value::Tuple(
      {noncanonical, Value::Tuple({Value::ArrayOrDie({noncanonical})})});

  XLS_ASSERT_OK_AND_ASSIGN(InterpreterResult<Value> result,
                           InterpretFunction(ir_function, {aggregate}));
  EXPECT_EQ(result.value, aggregate);
}

TEST(FunctionConverterTest, SemanticSumTraceFormatsSignedPayloadAsSigned) {
  constexpr std::string_view kProgram = R"(
enum SignedValue {
  Value(s8),
}

fn f(x: SignedValue) -> SignedValue {
  trace_fmt!("{}", x);
  x
}
)";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));
  Function* function = tm.module->GetFunction("f").value();
  ASSERT_NE(function, nullptr);

  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              ConvertOptions{}, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr, /*is_top=*/true);
  XLS_ASSERT_OK(
      converter.HandleFunction(function, tm.type_info, ParametricEnv{}));
  XLS_ASSERT_OK_AND_ASSIGN(
      xls::Function * ir_function,
      package.package->GetFunction("__itok__test_module__f"));
  const Value sum =
      Value::Tuple({Value(UBits(/*value=*/0, /*bit_count=*/0)),
                    Value::Tuple({Value(UBits(/*value=*/255,
                                              /*bit_count=*/8))})});
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpreterResult<Value> result,
      InterpretFunction(ir_function, {Value::Token(), Value::Bool(true), sum}));
  EXPECT_THAT(result.events.GetTraceMessageStrings(),
              testing::ElementsAre("SignedValue::Value(-1)"));
}

TEST(FunctionConverterTest, SharedSumTraceGrowthTracksRenderedDepth) {
  for (SharedSumShape shape :
       {SharedSumShape::kLadder, SharedSumShape::kDiamond,
        SharedSumShape::kShiftedAggregates}) {
    SCOPED_TRACE(static_cast<int>(shape));
    std::vector<int64_t> node_counts;
    std::vector<int64_t> format_step_counts;
    for (int64_t depth : {4, 8}) {
      SCOPED_TRACE(depth);
      const std::string root = "S" + std::to_string(depth);
      const std::string program = SharedSumDeclarations(depth, shape) +
                                  "fn f(x: " + root + ") -> " + root +
                                  " { trace_fmt!(\"{}\", x); x }";
      ImportData import_data = CreateImportDataForTest();
      XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                               ParseAndTypecheck(program, "test_module.x",
                                                 "test_module", &import_data));
      PackageConversionData package = MakeConversionData("test_module_package");
      PackageData package_data{.conversion_info = &package};
      FunctionConverter converter(package_data, tm.module, &import_data,
                                  ConvertOptions{}, /*proc_data=*/nullptr,
                                  /*channel_scope=*/nullptr, /*is_top=*/true);
      XLS_ASSERT_OK(converter.HandleFunction(
          tm.module->GetFunction("f").value(), tm.type_info, ParametricEnv{}));
      XLS_ASSERT_OK_AND_ASSIGN(
          xls::Function * function,
          package.package->GetFunction("__itok__test_module__f"));
      node_counts.push_back(function->node_count());
      int64_t trace_count = 0;
      int64_t assert_count = 0;
      for (xls::Node* node : function->nodes()) {
        if (node->Is<xls::Trace>()) {
          ++trace_count;
          format_step_counts.push_back(node->As<xls::Trace>()->format().size());
        } else if (node->Is<xls::Assert>()) {
          ++assert_count;
        }
      }
      EXPECT_EQ(trace_count, 1);
      EXPECT_EQ(assert_count, 1);
    }
    // Doubling depth may add quadratically many distinct output positions in
    // the shifted case. Expanding constructor paths instead multiplies by 16.
    EXPECT_LT(node_counts.at(1), 6 * node_counts.at(0));
    ASSERT_EQ(format_step_counts.size(), 2);
    EXPECT_LT(format_step_counts.at(1), 6 * format_step_counts.at(0));
  }
}

TEST(FunctionConverterTest, SharedSumEqualityGrowthTracksPackedSubvalues) {
  for (SharedSumShape shape :
       {SharedSumShape::kLadder, SharedSumShape::kDiamond,
        SharedSumShape::kShiftedAggregates}) {
    SCOPED_TRACE(static_cast<int>(shape));
    std::vector<int64_t> node_counts;
    for (int64_t depth : {4, 8}) {
      SCOPED_TRACE(depth);
      const std::string root = "S" + std::to_string(depth);
      const std::string program = SharedSumDeclarations(depth, shape) +
                                  "fn f(x: " + root + ", y: " + root +
                                  ") -> bool { x == y }";
      ImportData import_data = CreateImportDataForTest();
      XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                               ParseAndTypecheck(program, "test_module.x",
                                                 "test_module", &import_data));
      PackageConversionData package = MakeConversionData("test_module_package");
      PackageData package_data{.conversion_info = &package};
      FunctionConverter converter(package_data, tm.module, &import_data,
                                  ConvertOptions{}, /*proc_data=*/nullptr,
                                  /*channel_scope=*/nullptr, /*is_top=*/true);
      XLS_ASSERT_OK(converter.HandleFunction(
          tm.module->GetFunction("f").value(), tm.type_info, ParametricEnv{}));
      XLS_ASSERT_OK_AND_ASSIGN(
          xls::Function * function,
          package.package->GetFunction("__test_module__f"));
      node_counts.push_back(function->node_count());
      for (xls::Node* node : function->nodes()) {
        EXPECT_FALSE(node->Is<xls::Assert>());
      }
    }
    EXPECT_LT(node_counts.at(1), 6 * node_counts.at(0));
  }
}

TEST(FunctionConverterTest, SharedSumTracePreservesShiftedAggregateText) {
  constexpr std::string_view kProgram = R"(
enum R: u2 { Small(s5) = 1, Wide(u8) = 2 }
struct Left { before: u1, values: R[2], empty: () }
struct Right { empty: (), values: (R, R), after: u3 }
enum S: u2 { A(Left) = 0, B(Right) = 1, None = 2 }
fn f(x: S) -> S { trace_fmt!("x = {}", x); x }
)";
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              ConvertOptions{}, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr, /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(tm.module->GetFunction("f").value(),
                                         tm.type_info, ParametricEnv{}));
  // Exercise the existing serialized Trace grammar, not just in-memory nodes.
  XLS_ASSERT_OK_AND_ASSIGN(auto round_trip,
                           Parser::ParsePackage(package.package->DumpIr()));
  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * function,
                           round_trip->GetFunction("__itok__test_module__f"));
  XLS_ASSERT_OK_AND_ASSIGN(auto jit, FunctionJit::Create(function));

  // R's raw image is (tag:2, slot:8). Small observes the low five payload
  // bits. Arrays put their first element in the low bits; tuples put it high.
  constexpr uint64_t kSmallDirty = 0x1ff;  // Padding 0b111, signed payload -1.
  constexpr uint64_t kWide = 0x280;
  constexpr uint64_t kLeft =
      (3 << 21) | (1 << 20) | (kWide << 10) | kSmallDirty;
  constexpr uint64_t kRight = ((kSmallDirty << 10) | kWide) << 3 | 5;
  constexpr uint64_t kSmallPositiveDirty = 0x1ec;  // Same padding, payload +12.
  constexpr uint64_t kLeftPositive =
      (3 << 21) | (1 << 20) | (kWide << 10) | kSmallPositiveDirty;
  constexpr uint64_t kRightPositive =
      ((kSmallPositiveDirty << 10) | kWide) << 3 | 5;
  struct Case {
    bool enabled;
    uint64_t tag;
    uint64_t slot;
    std::string text;
    int64_t assert_count;
  };
  // Signed-negative RTL text has an inherited ordinary-backend defect, with
  // its failing reproduction retained separately. Keep -1 expectations in
  // IR/JIT; positive signed values exercise the same layouts and events in RTL.
  const std::vector<Case> ir_only_cases = {
      {true, 0, kLeft,
       "x = S::A(Left{before: 1, values: [R::Small(-1), R::Wide(128)], empty: "
       "()})",
       0},
      {true, 1, kRight,
       "x = S::B(Right{empty: (), values: (R::Small(-1), R::Wide(128)), after: "
       "5})",
       0},
  };
  const std::vector<Case> rtl_cases = {
      {true, 0, kLeftPositive,
       "x = S::A(Left{before: 1, values: [R::Small(12), R::Wide(128)], empty: "
       "()})",
       0},
      {true, 1, kRightPositive,
       "x = S::B(Right{empty: (), values: (R::Small(12), R::Wide(128)), after: "
       "5})",
       0},
      {true, 2, 0x7fffff, "x = S::None", 0},
      {true, 3, kLeft, "", 1},
      {true, 0, kLeft | 0x200, "", 1},
      {false, 0, kLeft | 0x200, "", 0},
  };
  std::vector<Case> ir_cases = ir_only_cases;
  ir_cases.insert(ir_cases.end(), rtl_cases.begin(), rtl_cases.end());
  std::string testbench = R"(
module testbench;
  reg enabled;
  reg [24:0] x;
  shared_sum_trace dut(.__activated(enabled), .x(x));
  initial begin
    $display("TRACE_TEST_BEGIN");
    enabled = 0;
    x = 0;
    #1;
)";
  std::string expected_stdout;
  for (const Case& test_case : ir_cases) {
    SCOPED_TRACE(test_case.tag);
    SCOPED_TRACE(test_case.slot);
    const Value sum =
        Value::Tuple({Value(UBits(test_case.tag, 2)),
                      Value::Tuple({Value(UBits(test_case.slot, 23))})});
    const std::vector<Value> args = {Value::Token(),
                                     Value::Bool(test_case.enabled), sum};
    const Value expected_value = Value::Tuple({Value::Token(), sum});
    const std::vector<std::string> messages =
        test_case.text.empty() ? std::vector<std::string>{}
                               : std::vector<std::string>{test_case.text};
    XLS_ASSERT_OK_AND_ASSIGN(auto interpreted,
                             InterpretFunction(function, args));
    EXPECT_EQ(interpreted.value, expected_value);
    EXPECT_EQ(interpreted.events.GetTraceMessageStrings(), messages);
    EXPECT_EQ(interpreted.events.GetAssertMessages().size(),
              test_case.assert_count);
    XLS_ASSERT_OK_AND_ASSIGN(auto jitted, jit->Run(args));
    EXPECT_EQ(jitted.value, expected_value);
    EXPECT_EQ(jitted.events.GetTraceMessageStrings(), messages);
    EXPECT_EQ(jitted.events.GetAssertMessages().size(), test_case.assert_count);
  }
  for (const Case& test_case : rtl_cases) {
    // Set the data with tracing disabled, then enable one settled event. The
    // raw simulator output also detects extra lines and partial invalid traces.
    testbench += "    x = 25'd" +
                 std::to_string((test_case.tag << 23) | test_case.slot) +
                 "; #1; enabled = " + (test_case.enabled ? "1" : "0") +
                 "; #1; enabled = 0; #1;\n";
    if (!test_case.text.empty()) {
      expected_stdout += test_case.text + "\n";
    }
  }
  testbench += R"(
    $display("TRACE_TEST_END");
    $finish;
  end
endmodule
)";
  XLS_ASSERT_OK(round_trip->SetTop(function));
  XLS_ASSERT_OK(RunOptimizationPassPipeline(round_trip.get()));
  XLS_ASSERT_OK_AND_ASSIGN(
      verilog::CodegenResult generated,
      verilog::GenerateCombinationalModule(
          function,
          verilog::CodegenOptions().use_system_verilog(false).module_name(
              "shared_sum_trace")));
  auto simulator = verilog::GetDefaultVerilogSimulator();
  XLS_ASSERT_OK_AND_ASSIGN(auto stdout_stderr,
                           simulator->Run(generated.verilog_text + testbench,
                                          verilog::FileType::kVerilog));
  std::string_view output = stdout_stderr.first;
  constexpr std::string_view kBegin = "TRACE_TEST_BEGIN\n";
  constexpr std::string_view kEnd = "TRACE_TEST_END\n";
  const size_t begin = output.find(kBegin);
  ASSERT_NE(begin, std::string_view::npos) << output;
  output.remove_prefix(begin + kBegin.size());
  const size_t end = output.find(kEnd);
  ASSERT_NE(end, std::string_view::npos) << output;
  EXPECT_EQ(output.substr(0, end), expected_stdout);
}

TEST(FunctionConverterTest, SharedSumEqualityAndGenericAssertionEvents) {
  constexpr std::string_view kProgram = R"(#![feature(generics)]
enum Code: u2 { Ok = 0 }
enum R: u2 { Wide(u8) = 0, Flag(Code) = 2, Narrow(u4) = 1 }
enum Left { Wrap((R, R)) }
enum Right { Wrap(R[2]) }
enum S: u2 { A(Left) = 0, B(Right) = 1 }
const K = S::A(Left::Wrap((R::Narrow(u4:10), R::Wide(u8:37))));
fn check<T: type>(x: T, y: T) {
  assert_eq(x, y);
  assert_ne(x, y)
}
fn f(x: S, y: S) -> (bool, bool, bool) {
  check(x, y);
  (x == y, x != y, match x { K => true, _ => false })
}
)";
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));
  auto sum = [](uint64_t tag, uint64_t payload) {
    return Value::Tuple(
        {Value(UBits(tag, 2)), Value::Tuple({Value(UBits(payload, 20))})});
  };
  struct Case {
    Value lhs;
    Value rhs;
    bool equal;
    bool matches_constant;
  };
  const std::vector<Case> cases = {
      {sum(0, (0x1fa << 10) | 37), sum(0, (0x10a << 10) | 37), true, true},
      // Equal first members cannot substitute for unequal second members.
      {sum(0, (0x1fa << 10) | 37), sum(0, (0x10a << 10) | 38), false, true},
      {sum(1, (37 << 10) | 0x1fa), sum(1, (37 << 10) | 0x10a), true, false},
      // Compare an undeclared child in an active tuple and array.
      {sum(0, (0x3fa << 10) | 37), sum(0, (0x30b << 10) | 37), true, false},
      {sum(1, (37 << 10) | 0x3fa), sum(1, (37 << 10) | 0x30b), true, false},
      // Flag compares the two active Code bits even for undeclared code 2.
      {sum(0, (0x202 << 10) | 37), sum(0, (0x2fe << 10) | 37), true, false},
      {sum(0, (0x202 << 10) | 37), sum(0, (0x200 << 10) | 37), false, false},
      // An undeclared outer tag ignores even the different Wide bytes.
      {sum(3, (37 << 10) | 0x3fa), sum(3, (38 << 10) | 0x30b), true, false},
      {sum(3, (37 << 10) | 0x3fa), sum(2, (37 << 10) | 0x3fa), false, false},
  };
  for (bool emit_assert : {true, false}) {
    SCOPED_TRACE(emit_assert);
    ConvertOptions options;
    options.emit_assert = emit_assert;
    PackageConversionData package = MakeConversionData("test_module_package");
    XLS_ASSERT_OK(ConvertOneFunctionIntoPackage(tm.module, "f", &import_data,
                                                /*parametric_env=*/nullptr,
                                                options, &package));
    XLS_ASSERT_OK_AND_ASSIGN(xls::Function * function,
                             package.package->GetFunction("__test_module__f"));
    int64_t assert_count = 0;
    for (const auto& fn : package.package->functions()) {
      for (xls::Node* node : fn->nodes()) {
        assert_count += node->Is<xls::Assert>();
      }
    }
    EXPECT_EQ(assert_count, emit_assert ? 2 : 0);
    XLS_ASSERT_OK_AND_ASSIGN(auto jit, FunctionJit::Create(function));
    for (const Case& c : cases) {
      SCOPED_TRACE(c.lhs.ToString());
      SCOPED_TRACE(c.rhs.ToString());
      const Value expected =
          Value::Tuple({Value::Bool(c.equal), Value::Bool(!c.equal),
                        Value::Bool(c.matches_constant)});
      const std::vector<Value> args = {c.lhs, c.rhs};
      XLS_ASSERT_OK_AND_ASSIGN(auto interpreted,
                               InterpretFunction(function, args));
      XLS_ASSERT_OK_AND_ASSIGN(auto jitted, jit->Run(args));
      for (const auto* result : {&interpreted, &jitted}) {
        EXPECT_EQ(result->value, expected);
        if (emit_assert) {
          EXPECT_THAT(result->events.GetAssertMessages(),
                      testing::ElementsAre(testing::HasSubstr(
                          c.equal ? "assert_ne" : "assert_eq")));
        } else {
          EXPECT_THAT(result->events.GetAssertMessages(), testing::IsEmpty());
        }
      }
    }
  }
}

TEST(FunctionConverterTest,
     SemanticSumTraceRejectsMalformedActiveValuesWithoutPartialOutput) {
  constexpr std::string_view kProgram = R"(
enum Inner: u2 {
  A(),
  B(),
}

enum Outer: u2 {
  None(),
  Wrap(Inner),
}

fn f(x: Outer) -> Outer {
  trace_fmt!("x = {}", x);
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
  XLS_ASSERT_OK_AND_ASSIGN(
      xls::Function * ir_function,
      package.package->GetFunction("__itok__test_module__f"));

  auto evaluate = [&](bool enabled, uint64_t outer_tag, uint64_t inner_tag) {
    const Value sum =
        Value::Tuple({Value(UBits(outer_tag, 2)),
                      Value::Tuple({Value(UBits(inner_tag, 2))})});
    return InterpretFunction(ir_function,
                             {Value::Token(), Value(UBits(enabled, 1)), sum});
  };

  XLS_ASSERT_OK_AND_ASSIGN(auto valid, evaluate(true, 1, 1));
  EXPECT_THAT(valid.events.GetAssertMessages(), testing::IsEmpty());
  EXPECT_THAT(valid.events.GetTraceMessageStrings(),
              testing::ElementsAre("x = Outer::Wrap(Inner::B())"));

  XLS_ASSERT_OK_AND_ASSIGN(auto malformed_outer, evaluate(true, 3, 3));
  EXPECT_THAT(
      malformed_outer.events.GetAssertMessages(),
      testing::ElementsAre("Cannot trace malformed semantic sum value."));
  EXPECT_THAT(malformed_outer.events.GetTraceMessageStrings(),
              testing::IsEmpty());

  XLS_ASSERT_OK_AND_ASSIGN(auto malformed_inner, evaluate(true, 1, 3));
  EXPECT_THAT(
      malformed_inner.events.GetAssertMessages(),
      testing::ElementsAre("Cannot trace malformed semantic sum value."));
  EXPECT_THAT(malformed_inner.events.GetTraceMessageStrings(),
              testing::IsEmpty());

  XLS_ASSERT_OK_AND_ASSIGN(auto inactive_payload, evaluate(true, 0, 3));
  EXPECT_THAT(inactive_payload.events.GetAssertMessages(), testing::IsEmpty());
  EXPECT_THAT(inactive_payload.events.GetTraceMessageStrings(),
              testing::ElementsAre("x = Outer::None()"));

  XLS_ASSERT_OK_AND_ASSIGN(auto inactive_trace, evaluate(false, 1, 3));
  EXPECT_THAT(inactive_trace.events.GetAssertMessages(), testing::IsEmpty());
  EXPECT_THAT(inactive_trace.events.GetTraceMessageStrings(),
              testing::IsEmpty());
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

Value ByteMessage(uint64_t raw) {
  return Value::Tuple(
      {Value(UBits(raw >> 8, 2)), Value::Tuple({Value(UBits(raw & 0xff, 8))})});
}

TEST(FunctionConverterTest, SumEqualityIgnoresUndeclaredPayloadInEitherOrder) {
  std::vector<SumComparisonCase> cases;
  for (uint64_t lhs_tag = 0; lhs_tag < 4; ++lhs_tag) {
    for (uint64_t rhs_tag = 0; rhs_tag < 4; ++rhs_tag) {
      for (uint64_t rhs_byte : {0xfa, 0x0b}) {
        const uint64_t raw = (lhs_tag << 8) | 0xfa;
        const Value x = ByteMessage(raw);
        const Value y = ByteMessage((rhs_tag << 8) | rhs_byte);
        const bool equal =
            lhs_tag == rhs_tag && (lhs_tag != 0 || rhs_byte == 0xfa);
        // A nested value pattern compares even undeclared tags. At the
        // match root, an undeclared tag always selects invalid!(raw).
        const uint64_t root = lhs_tag >= 2 ? raw : equal;
        cases.push_back(
            {x, y,
             Value::Tuple({Value::Bool(equal), Value::Bool(!equal),
                           Value::Bool(equal), Value(UBits(root, 10)), x, y})});
      }
    }
  }
  for (const std::string variants :
       {"Byte(u8) = 0, End = 1", "End = 1, Byte(u8) = 0"}) {
    SCOPED_TRACE(variants);
    const std::string program = "enum Message: u2 { " + variants + R"( }
enum Outer: u2 { Wrap(Message) = 0, Empty = 1 }
fn f(x: Message, y: Message) -> (bool, bool, bool, u10, Message, Message) {
  let nested = match Outer::Wrap(x) { Outer::Wrap(y) => true, _ => false };
  let root = match x { y => u10:1, _ => u10:0, invalid!(raw) => raw };
  (x == y, x != y, nested, root, x, y)
}
)";
    ExpectSumComparisonResults(program, cases);
  }
}

TEST(FunctionConverterTest, ConstMatchBindsNestedPayloadInBytecodeAndIr) {
  constexpr std::string_view kProgram = R"(
enum Inner: u2 { Pair { left: u4, right: u4 } = 0 }
enum Outer: u2 { Wrap(Inner) = 0, Unit = 1 }
fn pair<R: u4>(x: u4) -> u4 {
  const X = Outer::Wrap(Inner::Pair { left: u4:11, right: R });
  const match X {
    Outer::Wrap(Inner::Pair { right: n, left: n }) => n + x,
    Outer::Wrap(Inner::Pair { right: n, left: _ }) => n,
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
      Value::Tuple({Value(UBits(13, 4)), Value(UBits(3, 4))});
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

TEST(FunctionConverterTest, EmptyNamedPatternMatchesUnitInBytecodeAndIr) {
  constexpr std::string_view kProgram = R"(
enum Msg { End, Byte(u8) }
fn f(x: Msg) -> bool {
  match x { Msg::End {} => true, _ => false }
}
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
      auto package,
      ConvertModuleToPackage(tm.module, &import_data, ConvertOptions()));
  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * ir,
                           package.package->GetFunction("__test_module__f"));
  for (int64_t tag : {0, 1}) {
    SCOPED_TRACE(tag);
    const InterpValue input = InterpValue::MakeTuple(
        {InterpValue::MakeUBits(1, tag),
         InterpValue::MakeTuple({InterpValue::MakeUBits(8, tag == 0 ? 0 : 7)})});
    EXPECT_THAT(BytecodeInterpreter::Interpret(&import_data, bytecode.get(),
                                               {input}),
                IsOkAndHolds(InterpValue::MakeBool(tag == 0)));
    XLS_ASSERT_OK_AND_ASSIGN(Value arg, input.ConvertToIr());
    XLS_ASSERT_OK_AND_ASSIGN(auto result, InterpretFunction(ir, {arg}));
    EXPECT_EQ(result.value, Value::Bool(tag == 0));
  }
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

TEST(FunctionConverterTest, NamedPatternsPreserveFirstDeclaredImage) {
  constexpr std::string_view kProgram = R"(
enum Inner: u2 { End = 1, Byte(u8) = 0 }
enum Message: u2 {
  Pair { left: (bool, u3, Inner), right: Inner } = 0,
  Unit = 1,
}
fn f(x: Message, y: Inner) -> (Inner, Inner, Inner, Inner, Inner) {
  let reversed = match x {
    Message::Pair { right: n, left: (.., n) } => n,
    _ => Inner::End,
  };
  let declared = match x {
    Message::Pair { left: (.., n), right: n } => n,
    _ => Inner::End,
  };
  let chained = if let Message::Unit = x {
    Inner::End
  } else if let Message::Pair { right, left: (.., right) } = x {
    right
  } else {
    Inner::End
  };
  let expected = y;
  let prebound = match x {
    Message::Pair { right: expected, left: (.., expected) } => expected,
    _ => Inner::End,
  };
  let fallback = match x {
    Message::Unit => Inner::End,
    Message::Pair { left: (.., Inner::End), right: _ } => Inner::End,
    Message::Pair { left: (.., Inner::Byte(_)), right: _ } => Inner::End,
    Message::Pair { right: n, left: (.., n) } => n,
  };
  (reversed, declared, chained, prebound, fallback)
}
)";
  struct Case {
    uint64_t tag;
    uint64_t left;
    uint64_t right;
    uint64_t y;
    uint64_t selected;
    uint64_t prebound;
    uint64_t fallback;
  };
  // The last constructor pattern is the hardware fallback after all valid
  // inputs are covered. Its binding comes from the left even on a mismatch.
  std::vector<SumComparisonCase> cases;
  for (const Case& c : {
           Case{0, 0x101, 0x102, 0x103, 0x101, 0x103, 0x100},
           Case{0, 0x3fa, 0x30b, 0x301, 0x3fa, 0x301, 0x3fa},
           Case{0, 0x3fa, 0x20b, 0x3fa, 0x100, 0x100, 0x3fa},
           Case{0, 0x007, 0x007, 0x009, 0x007, 0x100, 0x100},
           Case{3, 0x007, 0x009, 0x007, 0x100, 0x100, 0x007},
       }) {
    const uint64_t slot = (0xb << 20) | (c.left << 10) | c.right;
    const Value pair = Value::Tuple(
        {Value(UBits(c.tag, 2)), Value::Tuple({Value(UBits(slot, 24))})});
    const Value selected = ByteMessage(c.selected);
    cases.push_back(
        {pair, ByteMessage(c.y),
         Value::Tuple({selected, selected, selected, ByteMessage(c.prebound),
                       ByteMessage(c.fallback)})});
  }
  ExpectSumComparisonResults(kProgram, cases);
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

TEST(FunctionConverterTest, SingleVariantSemanticSumEqSkipsTagSelect) {
  constexpr std::string_view kProgram = R"(
enum Box {
  Wrap(u32),
}

fn f(x: Box, y: Box) -> bool {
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
  int64_t equality_select_count = 0;
  for (xls::Node* node : ir_function->nodes()) {
    if (node->op() == xls::Op::kSel) {
      const auto* select = node->As<xls::Select>();
      if (SelectCaseContainsOp(*select, xls::Op::kEq)) {
        ++equality_select_count;
      }
    }
  }
  EXPECT_EQ(equality_select_count, 0);
}

TEST(FunctionConverterTest,
     SingleVariantSemanticSumMatchNeedsNoTagSelectOrToken) {
  constexpr std::string_view kProgram = R"(
enum Box {
  Wrap(u32),
}

fn f(x: Box) -> u32 {
  match x {
    Box::Wrap(v) => v,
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

  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * ir_function,
                           package.package->GetFunction("__test_module__f"));
  int64_t tag_select_count = 0;
  for (xls::Node* node : ir_function->nodes()) {
    if (node->op() == xls::Op::kSel && node->operand(0)->op() == xls::Op::kEq) {
      ++tag_select_count;
    }
  }
  EXPECT_EQ(tag_select_count, 0);
  EXPECT_THAT(package.DumpIr(), testing::Not(testing::HasSubstr("assert(")));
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

// Verifies: ignored arrays stay packed across tuple/rest and named patterns.
// Catches: array-sized IR growth, wrong offsets, and dropped member predicates.
TEST(FunctionConverterTest, IgnoredSumPayloadDoesNotExpandArrays) {
  struct TestCase {
    std::string variant;
    std::string pattern;
    std::string result;
    int64_t bytes_before;
    int64_t bytes_after;
    int64_t expected;
  };
  const TestCase kCases[] = {
      {"Data(Payload)", "Data(_)", "u8:9", 0, 0, 9},
      {"Data(Payload, u8)", "Data(_, n)", "n", 0, 1, 9},
      {"Data(u8, Payload, u8)", "Data(first, _, last)", "first + last", 1, 1,
       16},
      {"Data((Payload, u8))", "Data((_, n))", "n", 0, 1, 9},
      {"Data((Payload, u8))", "Data((_, u8:9))", "u8:1", 0, 1, 1},
      {"Data((Payload, u8))", "Data((_, u8:7))", "u8:1", 0, 1, 0},
      {"Data((u8, Payload, u8))", "Data((first, .., last))", "first + last", 1,
       1, 16},
      {"Data((u8, Payload, u8))", "Data((.., last))", "last", 1, 1, 9},
      {"Data((u8, Payload, u8))", "Data((first, ..))", "first", 1, 1, 7},
      {"Data { bytes: Payload, number: u8 }", "Data { bytes: _, number: n }",
       "n", 0, 1, 9},
      {"Data { bytes: Payload, number: u8 }", "Data { number: n, bytes: _ }",
       "n", 0, 1, 9},
  };
  for (const TestCase& test_case : kCases) {
    SCOPED_TRACE(test_case.pattern);
    std::vector<int64_t> node_counts;
    for (int64_t size : {4, 1024}) {
      SCOPED_TRACE(size);
      const std::string program =
          "type Payload = u8[" + std::to_string(size) +
          "];\n"
          "enum Message { " +
          test_case.variant +
          ", Empty }\n"
          "fn f(x: Message) -> u8 { match x { Message::" +
          test_case.pattern + " => " + test_case.result + ", _ => u8:0 } }";
      ImportData import_data = CreateImportDataForTest();
      XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                               ParseAndTypecheck(program, "test_module.x",
                                                 "test_module", &import_data));
      PackageConversionData package = MakeConversionData("test_module_package");
      PackageData package_data{.conversion_info = &package};
      FunctionConverter converter(package_data, tm.module, &import_data,
                                  ConvertOptions{}, /*proc_data=*/nullptr,
                                  /*channel_scope=*/nullptr, /*is_top=*/true);
      XLS_ASSERT_OK(converter.HandleFunction(
          tm.module->GetFunction("f").value(), tm.type_info, ParametricEnv{}));
      XLS_ASSERT_OK_AND_ASSIGN(
          xls::Function * function,
          package.package->GetFunction("__test_module__f"));
      node_counts.push_back(function->node_count());
      for (xls::Node* node : function->nodes()) {
        EXPECT_NE(node->op(), xls::Op::kArray);
      }

      // Tuple and struct members are packed MSB-first; BitsRope appends LSbs
      // first. The large array is intentionally surrounded by different bytes.
      BitsRope payload(8 *
                       (test_case.bytes_before + size + test_case.bytes_after));
      if (test_case.bytes_after != 0) {
        payload.push_back(UBits(9, 8));
      }
      payload.push_back(Bits::AllOnes(8 * size));
      if (test_case.bytes_before != 0) {
        payload.push_back(UBits(7, 8));
      }
      const Value input = Value::Tuple(
          {Value(UBits(0, 1)), Value::Tuple({Value(payload.Build())})});
      XLS_ASSERT_OK_AND_ASSIGN(InterpreterResult<Value> interpreted,
                               InterpretFunction(function, {input}));
      EXPECT_EQ(interpreted.value, Value(UBits(test_case.expected, 8)));
      XLS_ASSERT_OK_AND_ASSIGN(auto jit, FunctionJit::Create(function));
      XLS_ASSERT_OK_AND_ASSIGN(InterpreterResult<Value> jitted,
                               jit->Run({input}));
      EXPECT_EQ(jitted.value, interpreted.value);
    }
    EXPECT_EQ(node_counts.at(0), node_counts.at(1));
  }
}

// Verifies: an array bound by a sum pattern is available to the arm.
// Catches: dropping demanded data while skipping ignored payloads.
TEST(FunctionConverterTest, BoundArraySumPayloadRemainsAvailable) {
  constexpr std::string_view kProgram = R"(
enum Message { Data(u8[2]), Empty }
fn f(x: Message) -> u8 {
  match x { Message::Data(a) => a[u32:1], _ => u8:0 }
}
)";
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));
  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              ConvertOptions{}, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr, /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(tm.module->GetFunction("f").value(),
                                         tm.type_info, ParametricEnv{}));
  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * function,
                           package.package->GetFunction("__test_module__f"));
  const Value input = Value::Tuple(
      {Value(UBits(0, 1)), Value::Tuple({Value(UBits(0x0703, 16))})});
  XLS_ASSERT_OK_AND_ASSIGN(InterpreterResult<Value> interpreted,
                           InterpretFunction(function, {input}));
  EXPECT_EQ(interpreted.value, Value(UBits(7, 8)));
  XLS_ASSERT_OK_AND_ASSIGN(auto jit, FunctionJit::Create(function));
  XLS_ASSERT_OK_AND_ASSIGN(InterpreterResult<Value> jitted, jit->Run({input}));
  EXPECT_EQ(jitted.value, interpreted.value);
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
     AggregateContainedSemanticSumMatchUsesPhase2FallbackWithoutToken) {
  constexpr std::string_view kProgram = R"(
enum Option {
  None,
  Some(u32),
}

fn f(x: (Option,)) -> u32 {
  match x {
    (Option::Some(v),) => v,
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

TEST(FunctionConverterTest, SemanticSumChainedIfLetLowersDistinctSumTypes) {
  constexpr std::string_view kProgram = R"(
enum First {
  Missing,
  Found(u32),
}

enum Second {
  Absent,
  Present(u32),
}

fn f(first: First, second: Second) -> u32 {
  if let First::Found(value) = first {
    value
  } else if let Second::Present(value) = second {
    value
  } else {
    u32:0
  }
}
)";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kProgram, "test_module.x",
                                             "test_module", &import_data));
  Function* function = tm.module->GetFunction("f").value();
  ASSERT_NE(function, nullptr);
  EXPECT_FALSE(
      tm.type_info->GetRequiresImplicitToken(*function).value_or(false));

  PackageConversionData package = MakeConversionData("test_module_package");
  PackageData package_data{.conversion_info = &package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              ConvertOptions{}, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr, /*is_top=*/true);
  XLS_ASSERT_OK(
      converter.HandleFunction(function, tm.type_info, ParametricEnv{}));
  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * ir_function,
                           package.package->GetFunction("__test_module__f"));

  auto make_sum = [](uint64_t tag, uint64_t payload) {
    return Value::Tuple(
        {Value(UBits(tag, 1)), Value::Tuple({Value(UBits(payload, 32))})});
  };
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpreterResult<Value> first,
      InterpretFunction(ir_function, {make_sum(1, 7), make_sum(1, 9)}));
  EXPECT_EQ(first.value, Value(UBits(7, 32)));
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpreterResult<Value> second,
      InterpretFunction(ir_function, {make_sum(0, 0), make_sum(1, 9)}));
  EXPECT_EQ(second.value, Value(UBits(9, 32)));
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpreterResult<Value> neither,
      InterpretFunction(ir_function, {make_sum(0, 0), make_sum(0, 0)}));
  EXPECT_EQ(neither.value, Value(UBits(0, 32)));
}

TEST(FunctionConverterTest, SemanticSumIfLetDoesNotRequireImplicitToken) {
  constexpr std::string_view kProgram = R"(
enum Option {
  None,
  Some(u32),
}

fn f(x: Option) -> u32 {
  if let Option::Some(v) = x { v } else { u32:0 }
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

TEST(FunctionConverterTest,
     AllowsActiveAnnotatedEmptySumPayloadVariantInPhase2WithoutToken) {
  constexpr std::string_view kProgram = R"(
enum Empty: u2 {
}

enum MaybeImpossible {
  Unit,
  Impossible(Empty),
}

fn f(x: MaybeImpossible) -> u32 {
  match x {
    MaybeImpossible::Unit => u32:0,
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
  PackageData package_data{&package};
  FunctionConverter converter(package_data, tm.module, &import_data,
                              convert_options, /*proc_data=*/nullptr,
                              /*channel_scope=*/nullptr,
                              /*is_top=*/true);
  XLS_ASSERT_OK(converter.HandleFunction(f, tm.type_info, ParametricEnv{}));

  EXPECT_THAT(package.DumpIr(), testing::Not(testing::HasSubstr("assert(")));
}

TEST(FunctionConverterTest,
     Phase2FallbackDoesNotObserveInactiveEnumPayloadMembers) {
  constexpr std::string_view kProgram = R"(
enum Flavor: u2 {
  Vanilla = u2:1,
  Mint = u2:2,
}

enum Choice {
  Unit,
  Some(Flavor),
}

fn f(x: Choice) -> u32 {
  match x {
    Choice::Unit => u32:0,
    _ => u32:1,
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

  XLS_ASSERT_OK_AND_ASSIGN(xls::Function * ir_function,
                           package.package->GetFunction("__test_module__f"));
  auto matches_payload_member = [](xls::Node* node, uint64_t value) {
    if (node->op() != xls::Op::kEq) {
      return false;
    }
    auto has_literal_value = [&](xls::Node* operand) {
      return operand->op() == xls::Op::kLiteral &&
             operand->As<xls::Literal>()->value() ==
                 xls::Value(xls::UBits(value, 2));
    };
    return has_literal_value(node->operand(0)) ||
           has_literal_value(node->operand(1));
  };
  int64_t enum_member_eq_count = 0;
  for (xls::Node* node : ir_function->nodes()) {
    if (matches_payload_member(node, /*value=*/1) ||
        matches_payload_member(node, /*value=*/2)) {
      ++enum_member_eq_count;
    }
  }
  EXPECT_EQ(enum_member_eq_count, 0) << package.DumpIr();
}

}  // namespace
}  // namespace xls::dslx
