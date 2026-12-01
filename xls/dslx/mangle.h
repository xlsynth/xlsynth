// Copyright 2021 The XLS Authors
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

#ifndef XLS_DSLX_MANGLE_H_
#define XLS_DSLX_MANGLE_H_

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "absl/container/btree_set.h"
#include "absl/status/statusor.h"
#include "xls/dslx/interp_value.h"
#include "xls/dslx/type_system/parametric_env.h"

namespace xls::dslx {

class Type;
class TypeAnnotation;

enum class CallingConvention : uint8_t {
  // The IR converted parameters are identical to the DSL parameters in their
  // type, number, and name.
  kTypical,

  // DSL functions that have `fail!()` operations inside are IR converted to
  // automatically take a `(seq: token, activated: bool)` as initial parameters,
  // so that caller contexts can say whether the function is activated (such
  // that an assertion should actually cause a failure when the predicate is
  // false).
  kImplicitToken,

  // The IR calling convention for a proc next function.
  kProcNext,
};

// Encodes a checked type for use as a specialization argument in an IR name.
// Equivalent specializations share an encoding. Returns an error for
// unresolved dimensions or unsupported types or bindings.
absl::StatusOr<std::string> MangleType(const Type& type);

// Binds an annotation to a checked type, using its specialization identity
// for comparison and MangleType for naming. The caller owns the annotation.
InterpValue MakeCheckedTypeReference(const TypeAnnotation* annotation,
                                     std::unique_ptr<const Type> type);
// Binds a checked identity without expanding a nominal argument's members.
InterpValue MakeCheckedTypeReference(
    const TypeAnnotation* annotation,
    std::shared_ptr<const SpecializationType> identity);

// Returns the mangled name of a function with the given parametric bindings.
absl::StatusOr<std::string> MangleDslxName(
    std::string_view module_name, std::string_view function_name,
    CallingConvention convention,
    const absl::btree_set<std::string>& free_keys = {},
    const ParametricEnv& parametric_env = {}, std::string_view scope = "");
}  // namespace xls::dslx

#endif  // XLS_DSLX_MANGLE_H_
