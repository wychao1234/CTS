# ADR-0007（未决）：静态 libstdc++ 与 C++ 公共类型冲突

> **状态：待决策。** 这条不是「已定决策的记录」，而是「已识别、必须由项目负责人拍板」的开放问题。冻结公共头之前必须收口。

## 冲突

`08-交付与ABI` 同时要求两件事：

1. **`libstdc++` 静态链接进 `libcts.so`**——理由是嵌入式目标机常常缺对应版本的 `libstdc++.so`。
2. **公共头暴露 C++ 标准库类型**——`std::function`（`RequestHandler` / `ResponseCallback` / `TransferCallback` / `LogSink`）、`std::string`（`Node::Create` 的 error 出参）、`std::vector`（`Node::Create` 的 adapters、`DiagSnapshot`）、`std::string_view`（`LogRecord`）。

两者组合有未定义行为风险：库与宿主各带一份 C++ 运行时，跨 ABI 传递容器与函数对象时，分配/释放可能落在不同堆、`typeinfo` 可能不唯一（`-fvisibility=hidden` 会加剧），`std::function` 的小对象优化布局也可能不一致。

## 两条路

### A. 公共头改成 C 接口

不透明句柄 + 回调函数指针 + 定长结构体。ABI 最稳，可以放心静态链接。

代价：

- `Responder` 的值语义要改成句柄 + `release` 语义；
- 所有回调要从 `std::function` 改成 `(void* user, ...)` 形态；
- 错误出参 `std::string*` 要改成 `char* buf, size_t cap`；
- `DiagSnapshot` 的 `std::vector` 要改成「调用方给数组、库填 count」；
- 接口整体变笨重，示例代码也变长。

### B. 放弃静态链接，公共头保持 C++

要求宿主与库使用**同一个 libstdc++**，并在交付文档里写明基线（glibc、GCC 版本、`_GLIBCXX_USE_CXX11_ABI=1`）。

代价：

- 目标机必须自带匹配的 `libstdc++.so`（很多嵌入式 rootfs 只带 `libstdc++.so.6`，需确认版本）；
- 逐台 OTA 期间库与宿主必须**同时**升级，不能只升一个——这与 `08` 的「库与配置作为同一个包发布」一致，但把约束扩大到了「库与所有使用它的应用」。

## 建议

**倾向 B。** 理由：宿主是同一次固件发布的自研程序，不是第三方插件；为 ABI 隔离付出整套 C 接口的代价，在这个场景里不划算。

但这条会写进交付契约，并且决定公共头是否要整体重做——**必须在写第一行实现之前定**。

## 决策后要做的事

- 选 A：公共头 6 个文件全部重做，示例同步，`09` 的接口规范补一节 C 接口约定。
- 选 B：`08` 删掉「静态链接 libstdc++」，补「宿主与库必须同 libstdc++ 基线」的硬约束；`09` 明写「公共头暴露 C++ 标准库类型是有意为之，不做 ABI 隔离」。
- 无论选哪个，都要在 `08` 的 ABI 约束表里补一行：**应用回调与适配器实现不得抛出异常**（当前 `09` 只禁了适配器与 `FileReader/FileWriter`，漏了 `RequestHandler` / `ResponseCallback` / `TransferCallback` / `LogSink`）。
