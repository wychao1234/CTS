#pragma once

/* 公共符号导出宏，以及 C / C++ 双语言的声明包裹。
 *
 * 库以 -fvisibility=hidden 编译（见 08-交付与ABI）：**不加 CTS_API 的符号一律不导出**。
 * 公共头不暴露任何 C++ 类型（ADR-0007），调用方可以是 C 也可以是 C++；两者都能
 * 直接 include 本目录的头，不需要额外包装。
 *
 * 所有公共头都这样写：
 *
 *     #include "cts/export.h"
 *     CTS_BEGIN_DECLS
 *     ...声明...
 *     CTS_END_DECLS
 *
 * 漏掉包裹不会编译失败，只会在 C++ 下变成 C++ 修饰名——链接期才报错，且报错信息
 * 指向一个看起来完全正确的函数名。所以这条是硬规矩。
 *
 * 只支持 GCC / Clang：目标是嵌入式 Linux（ARM64/AMD64），开发与交叉编译工具链
 * 都是 GCC 系。没有 Windows 分支——写了也是没人验证的死代码。
 * 换编译器（例如某个私有的嵌入式工具链）需要重新确认这条宏与 08 的 soname 规则。
 */

#if defined(__GNUC__) || defined(__clang__)
#  define CTS_API __attribute__((visibility("default")))
#else
#  define CTS_API
#endif

#ifdef __cplusplus
#  define CTS_BEGIN_DECLS extern "C" {
#  define CTS_END_DECLS }
#else
#  define CTS_BEGIN_DECLS
#  define CTS_END_DECLS
#endif
