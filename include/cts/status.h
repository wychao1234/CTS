#pragma once

#include <cstdint>

namespace cts {

/// 所有对外接口都返回它。不抛异常：中间件内部不使用异常传播错误。
///
/// **取值已冻结**（显式赋值）——这些数字要进线格式的状态码字段、诊断日志与
/// 测试断言，隐式递增意味着以后插入一个枚举值就会改变在役设备的解释。
///
/// 每个值都注明「谁产生、调用方该怎么做」，因为重试策略由它决定。
enum class Status : std::uint8_t {
  kOk = 0,

  /// 等应答超时。对端可能没收到，也可能收到但没应答——两者本端分不清。
  /// 调用方：**不要自动重试非幂等请求**，先确认对端存活（看 PeerDiag）。
  kTimeout = 1,

  /// 本端转发表里没有目的节点的路径。
  /// 调用方：重试无用，这是配置问题。
  kNoRoute = 2,

  /// 目的节点存在，但它上面没有该应用号的实例。
  /// 调用方：重试无用，检查对方是否启动了对应应用。
  kNoSuchApp = 3,

  /// 本端无法发出：链路未就绪、适配器报告不可用。
  /// 调用方：链路恢复后可重试。
  kUnreachable = 4,

  /// 目的端明确拒绝（handler 返回非 Ok，或应用层业务拒绝）。
  /// 调用方：按业务语义处理，中间件不判断可重试性。
  kRejected = 5,

  /// 参数非法：节点号/应用号为 0、载荷超过本链路上限、长度字段越界。
  /// 调用方：这是调用方违约，重试无用。
  kInvalidArgument = 6,

  /// 本端容量不足：重组缓冲满、请求表满、文件会话满。
  /// 调用方：稍后重试可能成功。
  kNoMemory = 7,

  /// 实例未启动或已关闭。
  kNotRunning = 8,

  /// 被本端主动取消。
  kCancelled = 9,

  /// 文件整份校验失败。
  kChecksum = 10,

  /// 文件读写失败（由应用实现的 FileReader / FileWriter 报告）。
  kIo = 11,

  /// 发送队列暂时满（适配器返回 EAGAIN）。
  /// **与 kUnreachable 区分**：这里链路是好的，只是这一刻发不出去。
  kWouldBlock = 12,

  /// 配置加载或启动校验（C1–C12）失败。
  kConfigError = 13,

  /// 版本不符：线格式版本未知，或文件资源版本与断点不匹配。
  kVersionMismatch = 14,

  /// 对端没有登记该 resource_id（`FILE_OPEN` 指向不存在或已撤销的资源）。
  /// 调用方：重试无用，先确认对方 `ProvideResource` 过。
  kResourceNotFound = 15,
};

const char* ToString(Status status) noexcept;

}  // namespace cts
