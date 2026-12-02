#
# Copyright 2026 The XLS Authors
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# pylint: disable=g-redundant-test-module-docstring

"""Tests for eval_dslx_main."""

import subprocess

from absl.testing import parameterized
from xls.common import runfiles
from xls.common import test_base

EVAL_DSLX_MAIN_PATH = runfiles.get_path('xls/tools/eval_dslx_main')

_NESTED_SUM_MATCH = """
enum Inner: u2 { A() = 0, B(s8) = 1 }
enum Outer: u2 { Wrap(Inner) = 0, Unit = 1 }
fn main(x: Outer) -> s8 {
  match x {
    Outer::Wrap(Inner::B(n)) => n >> u32:1,
    _ => s8:40,
    invalid! => s8:99,
  }
}
"""

_AGGREGATE_WITH_SUM = """
#![feature(generics)]
enum Inner: u2 { A() = 0, B(s8) = 1 }
enum Flavor: u2 { Plain = 0, Rich = 1 }
struct Packet { items: Inner[1], flavor: Flavor, number: s8 }
fn identity<T: type>(x: T) -> T { x }
fn main(x: (Packet, token)) -> (Inner, Flavor, s8) {
  let (packet, _tok) = x;
  (identity(packet.items[u32:0]), packet.flavor, packet.number)
}
"""

_GENERIC_COMPARISON = """
#![feature(generics)]
enum Inner: u2 { Byte(u8) = 0, End = 1 }
fn compare<T: type>(x: T, y: T) -> (bool, bool, T, T) {
  (x == y, x != y, x, y)
}
fn main(p: u8, q: u8, a: Inner, b: Inner)
    -> ((bool, bool, u8, u8), (bool, bool, Inner, Inner)) {
  (compare(p, q), compare(a, b))
}
"""

_COMPARE_ENUM_AND_SUM = """
enum Flavor: u2 { Plain = 0, Rich = 1 }
enum Inner: u2 { Byte(u8) = 0, End = 1 }
fn main(a: (Flavor, Inner), b: (Flavor, Inner)) -> (bool, bool) {
  (a == b, a != b)
}
"""

_COMPARE_PROJECTED_SUMS = """
enum Inner: u2 { Byte(u8) = 0, End = 1 }
fn main(x: ((token, Inner), (token, Inner))) -> (bool, bool) {
  let ((_, a), (_, b)) = x;
  (a == b, a != b)
}
"""


class EvalDslxMainTest(parameterized.TestCase):

  def _eval(self, dslx, inputs):
    source = self.create_tempfile('test.x', content=dslx)
    return subprocess.run(
        [
            EVAL_DSLX_MAIN_PATH,
            source.full_path,
            '--entry=main',
            f'--input={inputs}',
        ],
        capture_output=True,
        text=True,
        check=False,
    )

  @parameterized.parameters(('s8', 's8:-64'), ('u8', 'u8:64'))
  def test_right_shift_uses_parameter_signedness(self, param_type, expected):
    result = self._eval(
        f'fn main(x: {param_type}) -> {param_type} {{ x >> u32:1 }}',
        'bits[8]:0x80',
    )
    self.assertEqual(result.returncode, 0, result.stderr)
    self.assertEqual(result.stdout.strip(), f'Result: {expected}')

  def test_nested_and_multiple_arguments(self):
    result = self._eval(
        'fn main(x: (s8[2], u8), y: s8) -> ((s8[2], u8), s8) { (x, y) }',
        '([bits[8]:0x80, bits[8]:0xff], bits[8]:0x80); bits[8]:0xfe',
    )
    self.assertEqual(result.returncode, 0, result.stderr)
    self.assertEqual(
        result.stdout.strip(), 'Result: (([s8:-128, s8:-1], u8:128), s8:-2)'
    )

  @parameterized.named_parameters(
      ('wrong_element_width', '[bits[7]:1, bits[7]:2]'),
      ('wrong_array_length', '[bits[8]:1]'),
      ('bits_instead_of_array', 'bits[8]:1'),
      ('tuple_instead_of_array', '(bits[8]:1, bits[8]:2)'),
      ('too_many_arguments', '[bits[8]:1, bits[8]:2]; bits[8]:3'),
  )
  def test_rejects_mismatched_arguments(self, inputs):
    result = self._eval('fn main(x: s8[2]) -> s8[2] { x }', inputs)
    self.assertEqual(result.returncode, 1, result.stderr)
    self.assertIn('INVALID_ARGUMENT', result.stderr)

  def test_parametric_entry_requires_wrapper(self):
    result = self._eval(
        'fn main<N: u32>(x: sN[N]) -> sN[N] { x }', 'bits[8]:0x80'
    )
    self.assertEqual(result.returncode, 1, result.stderr)
    self.assertIn('Use a non-parametric wrapper', result.stderr)

  def test_signed_identity_through_concrete_wrapper(self):
    result = self._eval(
        'fn identity<N: u32>(x: sN[N]) -> sN[N] { x }\n'
        'fn main(x: s8) -> s8 { identity(x) }',
        'bits[8]:0xff',
    )
    self.assertEqual(result.returncode, 0, result.stderr)
    self.assertEqual(result.stdout.strip(), 'Result: s8:-1')

  @parameterized.named_parameters(
      ('different_bytes', 0, 0, False),
      ('different_end_padding', 1, 1, True),
      ('same_invalid_tag', 3, 3, True),
      ('different_invalid_tags', 2, 3, False),
  )
  def test_generic_bits_and_sum_comparisons(self, left_tag, right_tag, equal):
    result = self._eval(
        _GENERIC_COMPARISON,
        f'bits[8]:1; bits[8]:2; (bits[2]:{left_tag}, (bits[8]:1));'
        f' (bits[2]:{right_tag}, (bits[8]:2))',
    )
    self.assertEqual(result.returncode, 0, result.stderr)
    self.assertEqual(
        result.stdout.strip(),
        'Result: ((u1:0, u1:1, u8:1, u8:2),'
        f' (u1:{int(equal)}, u1:{int(not equal)},'
        f' (u2:{left_tag}, (u8:1)), (u2:{right_tag}, (u8:2))))',
    )

  @parameterized.named_parameters(
      ('same_flavor', 0, 3, True),
      ('different_flavors', 1, 3, False),
      ('valid_end', 0, 1, True),
  )
  def test_tuple_equality_with_enum_and_sum(self, flavor, tag, equal):
    result = self._eval(
        _COMPARE_ENUM_AND_SUM,
        f'(bits[2]:0, (bits[2]:{tag}, (bits[8]:1)));'
        f' (bits[2]:{flavor}, (bits[2]:{tag}, (bits[8]:2)))',
    )
    self.assertEqual(result.returncode, 0, result.stderr)
    self.assertEqual(
        result.stdout.strip(), f'Result: (u1:{int(equal)}, u1:{int(not equal)})'
    )

  def test_token_identity(self):
    result = self._eval('fn main(t: token) -> token { t }', 'token')
    self.assertEqual(result.returncode, 0, result.stderr)
    self.assertStartsWith(result.stdout, 'Result: token:')

  def test_compares_only_sums_projected_from_tuples_with_tokens(self):
    result = self._eval(
        _COMPARE_PROJECTED_SUMS,
        '((token, (bits[2]:3, (bits[8]:1))),'
        ' (token, (bits[2]:3, (bits[8]:2))))',
    )
    self.assertEqual(result.returncode, 0, result.stderr)
    self.assertEqual(result.stdout.strip(), 'Result: (u1:1, u1:0)')

  @parameterized.named_parameters(
      ('short', '(token)', 1),
      ('long', '(token, (bits[2]:3, (bits[8]:1)), bits[8]:0)', 3),
  )
  def test_rejects_wrong_nested_tuple_arity(self, first, count):
    result = self._eval(
        _COMPARE_PROJECTED_SUMS, f'({first}, (token, (bits[2]:3, (bits[8]:2))))'
    )
    self.assertEqual(result.returncode, 1, result.stderr)
    self.assertIn('INVALID_ARGUMENT', result.stderr)
    self.assertIn(f'expected 2 elements; got {count}', result.stderr)

  @parameterized.named_parameters(
      ('signed_payload', '0x180', 's8:-64'),
      ('invalid_inner_tag_falls_through_to_wildcard', '0x300', 's8:40'),
  )
  def test_match_nested_sum(self, payload, expected):
    result = self._eval(
        _NESTED_SUM_MATCH, f'(bits[2]:0, (bits[10]:{payload}))'
    )
    self.assertEqual(result.returncode, 0, result.stderr)
    self.assertEqual(result.stdout.strip(), f'Result: {expected}')

  def test_invalid_outer_tag_fails_at_match(self):
    result = self._eval(_NESTED_SUM_MATCH, '(bits[2]:3, (bits[10]:0))')
    self.assertEqual(result.returncode, 1, result.stderr)
    self.assertIn(
        'Semantic sum observer received a malformed value', result.stderr
    )

  def test_preserves_raw_sum_and_typed_siblings_in_aggregate(self):
    result = self._eval(
        _AGGREGATE_WITH_SUM,
        '(([(bits[2]:3, (bits[8]:0xa5))], bits[2]:1, bits[8]:0xff), token)',
    )
    self.assertEqual(result.returncode, 0, result.stderr)
    self.assertEqual(
        result.stdout.strip(), 'Result: ((u2:3, (u8:165)), Flavor:1, s8:-1)'
    )

  def test_rejects_undeclared_enum_member_beside_raw_sum(self):
    result = self._eval(
        _AGGREGATE_WITH_SUM,
        '(([(bits[2]:3, (bits[8]:0xa5))], bits[2]:3, bits[8]:0xff), token)',
    )
    self.assertEqual(result.returncode, 1, result.stderr)
    self.assertIn('expected a declared member', result.stderr)

  @parameterized.named_parameters(
      ('missing_payload_tuple', '(bits[2]:0, bits[10]:0)', 'payload tuple'),
      ('wrong_tag_width', '(bits[1]:0, (bits[10]:0))', 'expected a 2-bit tag'),
      (
          'wrong_payload_width',
          '(bits[2]:0, (bits[9]:0))',
          'expected a 10-bit payload slot',
      ),
  )
  def test_rejects_malformed_sum_representation(self, inputs, diagnostic):
    result = self._eval(_NESTED_SUM_MATCH, inputs)
    self.assertEqual(result.returncode, 1, result.stderr)
    self.assertIn('INVALID_ARGUMENT', result.stderr)
    self.assertIn(diagnostic, result.stderr)


if __name__ == '__main__':
  test_base.main()
