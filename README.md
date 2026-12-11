# CTS · 通信传输服务

跨异构机载网络的应用通信中间件，以动态库形式交付。

## 它解决什么

机载设备分布在 IP、CAN、串口、IEEE 1394、FC-AE-ASM 等多种网络上。应用原先用 HTTP over IP 寻址，非 IP 设备只能由中间设备的厂家私自定义转发——跨网通信不可观测、不可控制。

CTS 向上提供与网络无关的请求/应答与文件传输原语，寻址单位是 `(节点号, 应用号)` 而不是 IP:端口；向下经适配器接入各物理网络，并沿静态转发表逐跳转发。

## 目录

```
include/cts/        公共头文件（应用只依赖这些）
├── node.h          Node / Responder / RequestHandler
├── adapter.h       Adapter / LinkCapabilities / LinkAddress
├── file_transfer.h FileReader / FileWriter / TransferCallback
├── status.h        Status
└── bytes.h         ByteSpan / MutableByteSpan

docs/
├── 01-模块划分.md           模块边界与深度判断
├── 02-线格式.md             端到端头、链路头、CAN 帧 ID 位域、完整例子
└── adr/                     已定决策及其理由

examples/
└── api_usage_check.cpp      API 形状的编译验证

work/               本地试验与临时输出（不入版本库）
```

## 构建

目标平台为嵌入式 Linux（ARM64 / AMD64），C++17，CMake。

```sh
cmake -S . -B build -DCMAKE_CXX_STANDARD=17
cmake --build build
```

开发环境在 WSL（Ubuntu 24.04 / g++ 13.3 / CMake 3.28）上验证。

## 当前状态

设计与接口草案阶段。尚无实现。

- 领域词汇：[GLOSSARY.md](GLOSSARY.md)
- 已定决策：[ADR 0001–0004](docs/adr/)
