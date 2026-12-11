#pragma once

#include <cstdint>
#include <functional>
#include <string_view>
#include <vector>

namespace cts {

/// 日志等级。与宿主已有的 5 级日志一一对应：
/// kOff=0, kError=1, kWarning=2, kInfo=3, kDebug=4, kTrace=5
enum class LogLevel : std::uint8_t {
  kOff = 0,
  kError = 1,
  kWarning = 2,
  kInfo = 3,
  kDebug = 4,
  kTrace = 5,
};

/// 日志行。中间件只产出结构化字段，**格式化由宿主决定**——宿主已有自己的
/// 时间戳与文件滚动策略，中间件再格式化一遍只会让现场出现两套格式。
struct LogRecord {
  LogLevel level = LogLevel::kInfo;
  const char* module = "";   ///< "link" / "router" / "rpc" / "file" / "config"
  std::string_view message;
  std::uint8_t src_node = 0;  ///< 与这条日志相关的节点，无则 0
  std::uint8_t dst_node = 0;
  std::uint16_t request_id = 0;
  /// 与这条日志相关的消息长度（字节），无则 0。
  /// 路径还原需要 (src, dst, request_id, 长度) 四元组对齐——中继无状态，
  /// 没有这条就只能在多个节点的日志里瞎猜。
  std::uint32_t message_bytes = 0;
};

using LogSink = std::function<void(const LogRecord&)>;

/// 单条链路的诊断快照。
///
/// 每个计数器都对应一个具体的失败路径——排查「A 给 C 发消息超时」时，
/// 靠它们能定位到是没发出去、没走到、还是对方收了没回。
struct LinkDiag {
  std::uint8_t link_id = 0;

  std::uint64_t frames_sent = 0;
  std::uint64_t frames_received = 0;
  /// 本端主动丢弃的帧（重组满、乱序、非法头）。
  std::uint64_t frames_dropped = 0;
  /// 适配器报告的驱动/内核层丢帧（如 SocketCAN rx_overflow）。
  /// 与 `frames_dropped` 分开——前者是链路的事，后者是我自己的事。
  std::uint64_t driver_drops = 0;
  std::uint64_t frames_out_of_order = 0;
  /// 目的节点号为 0 或非法而被丢弃的帧。
  std::uint64_t invalid_dst = 0;
  /// 因 split-horizon 被丢弃的帧（下一跳就在收到帧的这条链路上）。
  std::uint64_t split_horizon_drop = 0;
  std::uint64_t reassembly_expired = 0;  ///< 半成品超时
  /// 重组缓冲满，淘汰了最旧的半成品（容量问题）。
  std::uint64_t reassembly_full = 0;
  /// 单条消息超过本链路 `max_message_bytes` 被整份丢弃（对端/配置问题，**不是**容量问题）。
  /// 与 `reassembly_full` 分开：前者说明「有人发了太大的东西」，后者说明「我的缓冲被挤爆了」。
  std::uint64_t oversized_message = 0;
  /// 同一 `(链路, stream_id)` 又来 SOT，旧半成品被丢弃重建。
  /// 这是「流号区间配错 / 总线上两个发送方撞号」最直接的信号——
  /// 正常运行时它应当恒为 0。
  std::uint64_t reassembly_restart = 0;
  std::uint64_t tx_queue_full = 0;       ///< 发送队列满（Send 返回 kWouldBlock 且重试用尽）
  std::uint64_t send_retries = 0;        ///< 因 kWouldBlock 重试的次数
  std::uint64_t ttl_expired = 0;         ///< TTL 归零丢弃，配成环的信号
  std::uint64_t no_route = 0;            ///< 转发表里没有目的节点
  std::uint64_t send_errors = 0;         ///< 适配器上报的链路错误

  std::uint32_t inbound_flows = 0;  ///< 当前占用的重组流数
  std::uint32_t tx_queue_depth = 0;

  std::uint64_t last_rx_ms = 0;  ///< 最后收到帧的时刻（单调时钟）
  bool up = false;
};

/// 单个对端的诊断快照。`last_rx_ms` 是不做动态发现的替代品：
/// 主控可以用它替代「靠长轮询超时判断代理是否在线」，把「不在线」和
/// 「在线但忙」区分开。
struct PeerDiag {
  std::uint8_t node = 0;
  /// 节点名，指向配置内的字符串，**实例存活期间有效**。
  /// 存它是因为现场排障时「节点 7」远不如「LRU-C」有用。
  const char* name = "";
  std::uint64_t messages_sent = 0;
  std::uint64_t messages_received = 0;
  std::uint64_t request_timeouts = 0;
  std::uint64_t file_transfers = 0;
  std::uint64_t last_rx_ms = 0;
};

/// 整个实例的诊断快照。`Snapshot()` 填充它，可从任意线程调用。
struct DiagSnapshot {
  /// 快照生成时刻（单调时钟毫秒）。所有 `last_rx_ms` 与它同一基准——
  /// 否则「离线判定」会算出负数。
  std::uint64_t now_ms = 0;

  std::uint8_t node_id = 0;
  std::uint8_t app_id = 0;
  std::uint64_t uptime_ms = 0;

  std::uint64_t requests_in_flight = 0;
  std::uint64_t pending_requests = 0;  ///< 长轮询挂起数
  std::uint64_t file_sessions = 0;
  std::uint64_t slow_callbacks = 0;    ///< 超过阈值的回调次数
  std::uint64_t slow_file_io = 0;      ///< 超过 200 µs 的文件读写次数
  std::uint64_t suppressed_logs = 0;   ///< 被限速压制的日志条数（压制不能是静默的）

  /// 迟到的应答：请求号无匹配在途请求而被丢弃。
  /// 出现说明静默期设短了，或对端在请求超时后仍回了应答。
  std::uint64_t stale_responses = 0;
  /// 目的设备上没有该应用而被丢弃的消息（会对请求方回 kNoSuchApp）。
  std::uint64_t no_such_app = 0;
  /// 文件会话因容量不足被拒绝。
  std::uint64_t file_session_full = 0;

  /// 按 06-资源预算 的公式算出的内存上界；启动时即确定，运行期不变。
  std::uint64_t memory_bound_bytes = 0;

  std::vector<LinkDiag> links;
  std::vector<PeerDiag> peers;
};

}  // namespace cts
