// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <type_traits>
#include <vector>

namespace idroid {

// Per-call scratch: ordinary MIG arguments stay on the host stack. Larger inputs
// retain their original size and use a vector; output sizes are clamped by the caller.
template <typename T, size_t N>
class InlineBuffer {
  static_assert(std::is_trivial_v<T>);

 public:
  void resize(size_t n) {
    if (n > N) {
      heap_.resize(n);
      if (size_ <= N) {
        std::copy_n(stack_.data(), size_, heap_.data());
        std::fill(heap_.begin() + size_, heap_.end(), T{});
      }
    } else if (size_ > N) {
      std::copy_n(heap_.data(), n, stack_.data());
    } else if (n > size_) {
      std::fill(stack_.begin() + size_, stack_.begin() + n, T{});
    }
    size_ = n;
  }
  void assign(const T* p, size_t n) {
    if (n > N) heap_.assign(p, p + n);
    else if (n) std::copy_n(p, n, stack_.data());
    size_ = n;
  }
  T* data() { return size_ > N ? heap_.data() : stack_.data(); }
  size_t size() const { return size_; }
  std::span<T> view() { return {data(), size_}; }
  T& operator[](size_t i) { return data()[i]; }

 private:
  std::array<T, N> stack_;
  std::vector<T> heap_;
  size_t size_ = 0;
};

}  // namespace idroid
