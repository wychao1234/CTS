#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cts/adapter.h"
#include "cts/bytes.h"
#include "cts/diagnostics.h"
#include "cts/file_transfer.h"
#include "cts/status.h"

namespace cts {

/// 延迟应答凭据。
///
/// handler 可以把它留在手里，稍后从任意线程调用 Reply 完成应答。这正是长轮询的
/// 实现基础：主控收到 query_task 但暂无任务时不应立即应答，而是把凭据存进待办表，
/// 等真正下发任务时再 Reply。
class Responder {
 public:
  Responder() = default;
  Responder(Responder&&) noexcept = default;
  Responder& operator=(Responder&&) noexcept = default;
  Responder(const Responder&) = delete;
  Responder& operator=(const Responder&) = delete;

  /// 完成应答。**载荷在返回前被复制**，调用方不必保留自己的缓冲。
  /// 可从任意线程调用。只能成功一次：再次调用返回 kInvalidArgument；
  /// 实例已停机或该请求已超时则返回 kNotRunning。
  Status Reply(ByteSpan payload);

  /// 放弃这次请求，调用方会收到 kRejected。同样只能成功一次。
  Status Abandon(Status reason);

  /// 是否仍可应答。被 move 走、已 Reply/Abandon、或实例停机后返回 false。
  bool valid() const noexcept { return impl_ != nullptr; }

 private:
  friend class Node;
  struct Impl;
  explicit Responder(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}

  std::shared_ptr<Impl> impl_;
};

/// 一次入站请求的来源信息。
///
/// 中间件已经从端到端头解析出这些字段，**应用不必再把身份写进载荷**——
/// 那正是评审指出的问题：写在载荷里的身份谁都能伪造。
struct RequestContext {
  std::uint8_t src_node = 0;   ///< 发起方的节点号
  std::uint8_t src_app = 0;    ///< 发起方的应用号
  std::uint8_t app_type = 0;   ///< 应用类型（注册时的那个编号）
  std::uint16_t request_id = 0;
};

/// 请求处理函数。**在中间件线程上执行**，不得阻塞、不得重入中间件。
///
/// 返回值语义：
///   - kOk     已受理。若未调用 responder.Reply()，视为稍后应答（长轮询）。
///   - 其他    拒收。responder 被自动 Abandon，调用方收到 kRejected。
using RequestHandler = std::function<Status(const RequestContext& ctx,
                                            ByteSpan request,
                                            Responder& responder)>;

/// 异步调用的应答回调。**在中间件线程上执行**，不得阻塞、不得调用任何同步接口、
/// 不得重入中间件。
using ResponseCallback = std::function<void(Status status, ByteSpan response)>;

/// 中间件实例。应用侧唯一的 seam。
///
/// 线程模型：库内部单线程事件循环，全部回调都在该线程上执行。应用从自己的线程
/// 调用 Call / CallSync / SendFile 等接口是安全的；但**同步接口不得在中间件回调
/// 内调用**，否则会自死锁。
class Node {
 public:
  ~Node();

  Node(const Node&) = delete;
  Node& operator=(const Node&) = delete;

  /// 创建实例。config_path 指向配置生成器产出的二进制配置文件。
  ///
  /// 适配器与配置里的链路**按名字绑定**（`Adapter::name()` 与 `links[].name`），
  /// 两边的名字集合必须双向相等；不匹配即返回错误并指出是哪个名字。
  ///
  /// 配置校验失败（版本或校验和不符、字段越界）时返回错误且不创建实例——
  /// 带着错误的转发表继续运行，比不启动危险得多。主文件损坏时会尝试同目录
  /// 下的 `.bak` 备份，两份都坏才失败。
  static Status Create(const char* config_path,
                       std::vector<std::unique_ptr<Adapter>> adapters,
                       std::unique_ptr<Node>* out);

  /// 本节点号，来自配置。
  std::uint8_t NodeId() const;

  /// 本实例的应用号，来自配置。
  std::uint8_t AppId() const;

  /// 注册应用类型处理函数。`app_type` 取 1–15（线格式里是 4 位）。
  ///
  /// 内部类型（RPC_REQUEST / RPC_RESPONSE / RPC_CANCEL / FILE_*）由中间件自己
  /// 填写与消费，应用不参与，也无法注册。
  Status RegisterHandler(std::uint8_t app_type, RequestHandler handler);

  /// 异步请求。回调在中间件线程执行。回调返回后，response 的字节即失效，
  /// 需要保留时必须自行拷贝。
  Status Call(std::uint8_t dst_node, std::uint8_t dst_app,
              std::uint8_t app_type, ByteSpan payload,
              std::uint32_t timeout_ms, ResponseCallback cb);

  /// 同步请求。**只能在应用线程调用**；在中间件回调内调用会自死锁。
  /// 应答长度写入 response_len；响应缓冲区不足时返回 kInvalidArgument。
  Status CallSync(std::uint8_t dst_node, std::uint8_t dst_app,
                  std::uint8_t app_type, ByteSpan payload,
                  std::uint32_t timeout_ms, MutableByteSpan response_out,
                  std::size_t* response_len);

  /// 发送一个文件。start_offset 非 0 表示续传——断点由应用持久化，
  /// 中间件实例重启后不记得任何传输状态。
  Status SendFile(std::uint8_t dst_node, std::uint8_t dst_app, ResourceId id,
                  FileReader& reader, FileOffset start_offset,
                  TransferCallback cb, TransferId* transfer_id);

  /// 从对端拉取一个文件。`expected_version` 用于校验续传边界是否为同一版本
  /// （0 表示不做版本化）；不符时对端拒绝，本端必须从 `start_offset = 0` 重来。
  Status ReceiveFile(std::uint8_t dst_node, std::uint8_t dst_app,
                     ResourceId id, std::uint32_t expected_version,
                     FileWriter& writer, FileOffset start_offset,
                     TransferCallback cb, TransferId* transfer_id);

  Status CancelTransfer(TransferId transfer_id);

  /// 当前挂起的入站请求数（长轮询用）。
  ///
  /// **挂起表由中间件持有**，应用不需要自己维护容器。应用只需把 Responder
  /// 存进自己的业务结构（例如「等哪个任务来了再回」），中间件负责在停机或
  /// 请求超时时把它收尾。
  std::size_t PendingRequestCount() const;

  /// 取一份诊断快照。可从任意线程调用。
  ///
  /// 这是部署现场唯一的观测入口——没有它，「A 给 C 发消息超时」只能靠猜。
  void Snapshot(DiagSnapshot* out) const;

  /// 接管日志。传空 sink 表示关闭。
  ///
  /// 中间件只产出结构化字段（等级、模块、消息、相关节点与请求号），
  /// **不负责时间戳与文件滚动**——宿主已有自己的日志体系，两边格式不同
  /// 会让一次故障要在两份日志里对时间。
  void SetLogSink(LogSink sink, LogLevel level);

  /// 停止全部链路与内部线程。析构时自动调用，重复调用无害。
  ///
  /// 停机时会把所有挂起请求以 kNotRunning 结束，此后对它们的
  /// Responder::Reply 返回 kNotRunning、valid() 变为 false。
  void Shutdown();

 private:
  struct Impl;
  explicit Node(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

}  // namespace cts
