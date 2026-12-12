#pragma once

/// 公共符号导出宏。
///
/// 库以 `-fvisibility=hidden` 编译（见 08-交付与ABI）：**不加这个宏的符号一律
/// 不导出**。所有跨 ABI 的类与自由函数都必须标注。
#if defined(_WIN32)
#  define CTS_API __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#  define CTS_API __attribute__((visibility("default")))
#else
#  define CTS_API
#endif
