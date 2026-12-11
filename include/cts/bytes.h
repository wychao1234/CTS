#pragma once

#include <cstddef>
#include <cstdint>

namespace cts {

/// 只读字节视图。C++17 没有 std::span，自定义一个最小版本。
struct ByteSpan {
  const std::uint8_t* data = nullptr;
  std::size_t size = 0;

  ByteSpan() = default;
  ByteSpan(const std::uint8_t* d, std::size_t n) : data(d), size(n) {}
};

/// 可写字节视图。
struct MutableByteSpan {
  std::uint8_t* data = nullptr;
  std::size_t size = 0;

  MutableByteSpan() = default;
  MutableByteSpan(std::uint8_t* d, std::size_t n) : data(d), size(n) {}
};

}  // namespace cts
