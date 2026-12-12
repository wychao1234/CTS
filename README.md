# CTS · 通信传输服务

跨异构机载网络的应用通信中间件，以动态库形式交付。

## 它解决什么

机载设备分布在 IP、CAN、串口、FC-AE-ASM 等多种网络上。应用原先用 HTTP over IP 寻址，非 IP 设备只能由中间设备的厂家私自定义转发——跨网通信不可观测、不可控制。

CTS 向上提供与网络无关的请求/应答与文件拉取原语，寻址单位是 `(节点号, 应用号)` 而不是 IP:端口；向下经适配器接入各物理网络，并沿静态转发表逐跳转发。

## 文档

| 文件 | 内容 |
|---|---|
| [GLOSSARY.md](GLOSSARY.md) | 领域词汇：设备/节点号/应用/链路/转发表/三层传输单位 |
| [docs/01-模块划分.md](docs/01-模块划分.md) | 外部 seam 两个、内部模块八个、跨线程入口、中继重封装 |
| [docs/02-线格式.md](docs/02-线格式.md) | 10 字节端到端头、CAN 29 位位域、分片重组、请求号生命周期 |
| [docs/03-设计评审结论.md](docs/03-设计评审结论.md) | 第一轮四角色评审的结论与根因 |
| [docs/04-文件传输协议.md](docs/04-文件传输协议.md) | 拉模型、会话号、两层 CRC、常量与算法 |
| [docs/05-配置格式.md](docs/05-配置格式.md) | 文本源→二进制、启动校验 C1/C2/C4–C8/C10/C11/C13/C14（C3/C9/C12 在 `--lint`）+ L1–L10 生成器 lint、A/B 回滚 |
| [docs/06-资源预算.md](docs/06-资源预算.md) | 内存上界公式、过载策略、优先级、文件 I/O 时间约束 |
| [docs/07-诊断与日志.md](docs/07-诊断与日志.md) | 三层诊断快照、失败路径排查顺序、日志规范 |
| [docs/08-交付与ABI.md](docs/08-交付与ABI.md) | 三个版本号、符号可见性、C ABI 与静态 libstdc++、glibc 基线、验收六层 |
| [docs/09-编码规范.md](docs/09-编码规范.md) | C 接口约定、命名分界线、注释四段式、错误处理、所有权、测试组织 |
| [docs/adr/](docs/adr/) | 0001–0007：七条难逆转的决策及其理由 |

## 公共头文件

**纯 C 接口**（ADR-0007）：C11 与 C++17 都能直接 `#include`，不暴露任何 C++ 类型，
不依赖 libstdc++ 的 ABI。

```
include/cts/
├── node.h           cts_node / cts_responder / cts_peer / cts_target / cts_request_handler
├── adapter.h        cts_adapter / cts_receive_sink / cts_link_frame / cts_link_caps
├── file_transfer.h  cts_file_reader / cts_file_writer / cts_transfer_cb
├── diagnostics.h    cts_diag_snapshot / cts_link_diag / cts_peer_diag / cts_log_sink_fn
├── status.h         cts_status（取值已冻结）
├── bytes.h          cts_bytes / cts_mut_bytes
└── export.h         CTS_API / CTS_BEGIN_DECLS
```

## 构建

目标平台：嵌入式 Linux（ARM64 / AMD64）。**公共头是 C11，实现是 C++17**，CMake。

```sh
cmake -S . -B build
cmake --build build
```

开发环境在 WSL（Ubuntu 24.04 / g++ 13.3 / CMake 3.28）上验证。

## 当前状态

**设计与接口草案阶段，尚无实现。** 公共头已按 C11 通过编译检查
（`-Wall -Wextra -Wpedantic -Werror`），并验证 C++17 也能直接 include；线格式结论由
`work/prototype` 的一次性原型验证。每轮改动后跑 `work/verify.sh`。

`work/` 目录是本地试验与临时输出，不入版本库。
