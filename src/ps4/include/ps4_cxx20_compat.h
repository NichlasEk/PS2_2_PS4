#pragma once
#ifdef __cplusplus
#include <algorithm>
#include <cstring>
#include <iterator>
#include <type_traits>

namespace std {
template <class To, class From>
constexpr std::enable_if_t<sizeof(To) == sizeof(From), To>
bit_cast(const From &src) noexcept {
    return __builtin_bit_cast(To, src);
}

namespace ranges {
template <class Range, class T>
auto find(Range &&r, const T &value) {
    using std::begin;
    using std::end;
    return std::find(begin(r), end(r), value);
}
} // namespace ranges
} // namespace std
#endif
