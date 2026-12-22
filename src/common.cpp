#include "devils_script/common.h"

#include <atomic>
#include <charconv>
#include <cmath>
#include <memory>
#include <mutex>
#include <vector>

// Shared literal parsing and low-level VM defaults.
//
// Integer literals use the configured script width and recognize decimal, hexadecimal, octal,
// and binary forms. Parsing distinguishes an unrecognized token from an integer that exceeds
// that width so the caller can report the error at the source position. Nullable calls use a
// small mode value to choose the default representation for their expected result type.

namespace devils_script {

namespace {
unsigned integer_literal_base(const std::string_view text) noexcept {
  if (text.size() <= 2 || text[0] != '0') return 10;
  switch (text[1]) {
    case 'x': case 'X': return 16;
    case 'o': case 'O': return 8;
    case 'b': case 'B': return 2;
    default: return 10;
  }
}
}

namespace {
// Copy-on-write: readers load the current table without locking. Superseded tables are kept (types are
// few and registered once) so a reader never sees one freed.
using equality_table = std::vector<std::pair<std::string_view, equality_fn_t>>;
std::atomic<const equality_table*> equality_current{ nullptr };
std::mutex equality_mutex;
std::vector<std::unique_ptr<const equality_table>> equality_tables;
}

void detail::record_equality(const std::string_view type, const equality_fn_t fn) {
  const std::lock_guard lock(equality_mutex);
  const auto* cur = equality_current.load(std::memory_order_acquire);
  if (cur) for (const auto& [name, f] : *cur) if (name == type) return;
  auto next = std::make_unique<equality_table>(cur ? *cur : equality_table{});
  next->emplace_back(type, fn);
  equality_tables.push_back(std::move(next));
  equality_current.store(equality_tables.back().get(), std::memory_order_release);
}

bool stack_values_equal(const std::string_view type, const char* a, const char* b) {
  if (type_is_floating_point(type))
    return std::abs(detail::load_stack_bytes<script_float_t>(a) - detail::load_stack_bytes<script_float_t>(b)) < float_equality_epsilon;
  if (type_is_string(type)) {
    const auto s1 = detail::load_stack_bytes<std::string_view>(a), s2 = detail::load_stack_bytes<std::string_view>(b);
    // The same view needs no content check; an invalid element must not be dereferenced.
    return s1.size() == s2.size() && (s1.data() == s2.data() || s1 == s2);
  }
  if (const auto* cur = equality_current.load(std::memory_order_acquire))
    for (const auto& [name, f] : *cur) if (name.data() == type.data() || name == type) return f(a, b);
  return memcmp(a, b, MAXIMUM_STACK_VAL_SIZE) == 0;
}

int32_t nullable_guard_mode(const std::string_view expected_type) noexcept {
  if (type_is_bool(expected_type)) return 1;
  if (type_is_integral(expected_type)) return 3;
  if (type_is_fundamental(expected_type)) return 2;
  return 0;
}

integer_literal parse_integer_literal(const std::string_view text, script_int_t& value) noexcept {
  const unsigned base = integer_literal_base(text);
  const auto digits = base == 10 ? text : text.substr(2);
  if (digits.empty() || (base != 10 && digits.front() == '-')) return integer_literal::none;
  const auto last = digits.data() + digits.size();
  script_int_t parsed = 0;
  const auto [ptr, ec] = std::from_chars(digits.data(), last, parsed, int(base));
  if (ptr != last) return integer_literal::none;
  if (ec == std::errc::result_out_of_range) return integer_literal::out_of_range;
  if (ec != std::errc()) return integer_literal::none;
  value = parsed;
  return integer_literal::valid;
}

std::string integer_literal_out_of_range_message(const std::string_view text) {
  const auto range = std::format("integer literal '{}' is out of range for int{}", text, sizeof(script_int_t) * 8);
  if (integer_literal_base(text) != 10) return range;
  return std::format("{}; write '{}.0' for a floating-point value", range, text);
}

size_t compute_count1() { return 0; }

int64_t default_command_f(int64_t, context*, const script_container*) { return 0; }

void assert_msg_fn(context*, const script_container*, const std::string_view&, const size_t) {}

}
