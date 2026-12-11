#pragma once

#include <cstdint>

namespace cts {

/// 所有对外接口都返回它。不抛异常：中间件内部不使用异常传播错误。
enum class Status : std::uint8_t {
  kOk = 0,
  kTimeout,          ///< 等应答超时：对端可能未收到，也可能收到但未应答
  kUnreachable,      ///< 本端无法发送：无可用路径、链路未就绪、发送队列满
  kRejected,         ///< 对端明确拒绝（对端返回了非 Ok，或 handler 返回非 Ok）
  kInvalidArgument,  ///< 参数非法（节点号为 0、应用号为 0、载荷超限等）
  kNotFound,         ///< 目的节点不存在于转发表；或目的节点上无该应用
  kNoMemory,         ///< 内部资源耗尽（重组缓冲、请求表、文件会话已满）
  kNotRunning,       ///< 实例未启动或已关闭
  kCancelled,        ///< 被本端取消
  kChecksum,         ///< 文件整份校验失败
  kIo,               ///< 文件读写失败
};

const char* ToString(Status status) noexcept;

}  // namespace cts
