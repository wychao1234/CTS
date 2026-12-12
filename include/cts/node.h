#pragma once

#include <cstddef>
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
#include "cts/export.h"
#include "cts/status.h"

namespace cts {

/// 延迟应答凭据。
///
/// handler 可以把它留在手里，稍后从任意线程调用 Reply 完成应答。这正是长轮询的
/// 实现基础：主控收到 query_task 但暂无任务时不应立即应答，而是把凭据存进待办表，
/// 等真正下发任务时再 Reply。
///
/// 生命周期：handler 返回 kOk 且未 Reply 时，**必须把它 move 进自己的容器**——
/// 应用持有它，中间件不代管。
///
/// 中间件内部维护的只是「待收尾凭据的弱引用表」，用途仅两个：实例停机、请求超时。
/// 这两件事发生时，中间件把对应 Responder 置为失效（`valid()` 变 false、
/// `Reply`/`Abandon` 返回 `kNotRunning`），但**从不替应用应答**。
///
/// 因此两句话不矛盾：**应用必须持容器；中间件的表只用于收尾。**
class CTS_API Responder {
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
  /// reason 必须非 kOk。
  Status Abandon(Status reason);

  /// 是否仍可应答。被 move 走、已 Reply/Abandon、请求超时、或实例停机后返回 false。
  bool valid() const noexcept;

 private:
  friend class Node;
  struct Impl;
  explicit Responder(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}

  std::shared_ptr<Impl> impl_;
};

/// 一次入站请求的来源信息。
///
/// 中间件已经从端到端头解析出这些字段，**应用不必再把身份写进载荷**——
/// 写在载荷里的身份谁都能伪造。
struct RequestContext {
  std::uint8_t src_node = 0;   ///< 发起方的节点号
  std::uint8_t src_app = 0;    ///< 发起方在该设备上的应用号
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
/// 不得重入中间件。`response` 在回调返回前有效。
using ResponseCallback = std::function<void(Status status, ByteSpan response)>;

/// 中间件实例。一个实例 = 一个 `(节点号, 应用号)`。应用侧唯一的 seam。
///
/// 线程模型：库内部单线程事件循环，全部回调都在该线程上执行。应用从自己的线程
/// 调用 Call / CallSync / ReceiveFile 等接口是安全的；但**同步接口不得在中间件
/// 回调内调用**，否则会自死锁。
///
/// 生命周期：`Create` 只做校验与组装（不碰硬件），`Start` 才启动适配器与事件循环。
/// 这样 `RegisterHandler` / `SetLogSink` 一定在第一个帧到达之前完成。
class CTS_API Node {
 public:
  ~Node();

  Node(const Node&) = delete;
  Node& operator=(const Node&) = delete;

  /// 校验配置、按名字绑定适配器、组装实例。**不启动任何链路**。
  ///
  /// 适配器与配置里的链路按名字绑定（`Adapter::name()` ↔ `links[].name`），
  /// 两边名字集合必须双向相等。失败时返回错误，并把具体原因（哪个名字、
  /// 哪条校验项）写入 `error`——启动校验失败必须有出口，否则现场只看到一个
  /// 冷冰冰的失败码。
  ///
  /// 主文件损坏时会尝试同目录下的 `.bak`，两份都坏才失败。
  static Status Create(const char* config_path,
                       std::vector<std::unique_ptr<Adapter>> adapters,
                       std::unique_ptr<Node>* out, std::string* error);

  /// 启动全部链路与事件循环。可在 Create 之后、注册完 handler 再调用。
  Status Start();

  /// 本节点号（设备身份），来自配置。
  std::uint8_t NodeId() const;

  /// 本实例的应用号（设备内应用身份），来自配置。
  std::uint8_t AppId() const;

  /// 注册应用类型处理函数。`app_type` 取 1–15（线格式里是 4 位）。
  ///
  /// 内部类型（RPC_REQUEST / RPC_RESPONSE / RPC_CANCEL / FILE_*）由中间件自己
  /// 填写与消费，应用不参与，也无法注册。
  Status RegisterHandler(std::uint8_t app_type, RequestHandler handler);

  /// 异步请求。回调在中间件线程执行。回调返回后 `response` 即失效。
  ///
  /// **同步返回 vs 回调状态的分界（写死，不留解释空间）**：
  ///
  /// | 情况 | 返回方式 | 是否会调用 `cb` |
  /// |---|---|---|
  /// | 参数非法（节点/应用号为 0、载荷超本链路上限、超路径消息上限）| 同步 `kInvalidArgument` | **不会** |
  /// | 实例未启动或已关闭 | 同步 `kNotRunning` | **不会** |
  /// | 转发表里没有目的节点 | 同步 `kNoRoute` | **不会** |
  /// | 请求表 / 号空间已满 | 同步 `kNoMemory` | **不会** |
  /// | 其余一切（超时、对端拒收、对端无此应用、链路失败…）| 经 `cb` 上报 | **会，且恰好一次** |
  ///
  /// `request_id` 可空；非空时由 `Call` **在返回前同步回填**，保证返回值一定有效。
  ///
  /// 线程归属：请求号由 `CallManager` 的无锁号池分配，**在调用线程上完成**——
  /// 每号是一个原子状态机（空闲/在途/静默），`Call` 用 CAS 取号，`CallManager`
  /// 在库线程上把号转为静默并在静默期结束后归还。这样既不需要跨线程投递，
  /// 也不违反「除 EventLoop 投递原语外不加锁」的约束。
  ///
  /// 超时后中间件会向对端发 `RPC_CANCEL`，并要求接收侧丢弃无匹配请求号的迟到
  /// 应答。**但中间件不自动重试**——只有调用方知道重复执行是否有害。
  Status Call(std::uint8_t dst_node, std::uint8_t dst_app,
              std::uint8_t app_type, ByteSpan payload,
              std::uint32_t timeout_ms, ResponseCallback cb,
              std::uint16_t* request_id = nullptr);

  /// 同步请求。**只能在应用线程调用**；在中间件回调内调用会自死锁。
  ///
  /// 应答长度写入 `response_len`。若应答超过 `response_out.size()`，返回
  /// `kInvalidArgument` 且 **`response_len` 会被填成所需长度**——调用方据此
  /// 扩容后重试即可，不必盲猜。
  Status CallSync(std::uint8_t dst_node, std::uint8_t dst_app,
                  std::uint8_t app_type, ByteSpan payload,
                  std::uint32_t timeout_ms, MutableByteSpan response_out,
                  std::size_t* response_len);

  /// 撤销一个在途请求。`request_id` 来自 `Call` 的出参。
  ///
  /// 请求号按 `(源应用, 目的应用)` 对独立编号（02-线格式），两个不同目的应用
  /// 可以同时持有同一个号，所以**必须连目的端一起给**才能唯一定位。
  Status Cancel(std::uint8_t dst_node, std::uint8_t dst_app,
                std::uint16_t request_id);

  /// **登记一个可被对端拉取的资源**（拉模型）。
  ///
  /// 发送方不主动推文件，只声明「我这儿有 resource_id 这个资源」。对端发
  /// `FILE_OPEN` 时中间件用这个 reader 供数。`reader` 必须存活到
  /// `WithdrawResource` 或实例停机之后。
  Status ProvideResource(ResourceId id, FileReader& reader);

  /// 撤销登记。
  ///
  /// **对在途会话的处理已定义**：若该资源上仍有活跃的拉取会话，中间件立即向对端
  /// 发 `FILE_ABORT(kCancelled)`，并在**本方法返回前**停止调用该 reader 的任何方法。
  /// 因此本方法返回后，调用方可以立即析构 `reader`。
  ///
  /// 若资源不存在，返回 `kResourceNotFound`。
  Status WithdrawResource(ResourceId id);

  /// 从对端**拉取**一个文件。
  ///
  /// `expected_version` 用于校验续传边界是否为同一版本（0 表示不做版本化）。
  /// **版本不符是异步发现的**（要等对端回 `FILE_OPEN_ACK`），因此不会体现在本
  /// 方法的返回值里——它通过 `TransferCallback` 以
  /// `(kFailed, kVersionMismatch)` 报回，调用方此时必须从 `start_offset = 0` 重来。
  ///
  /// 本方法同步返回的只有参数错误与容量不足两类。
  ///
  /// `writer` 必须存活到 `TransferCallback` 收到终态（且该回调返回）之后。
  /// 中间件在**事件循环线程**上调用 `FileWriter::Write`，实现必须保证
  /// 单次调用 200 µs 内返回（见 06-资源预算「文件 I/O 时间约束」）。
  Status ReceiveFile(std::uint8_t dst_node, std::uint8_t dst_app,
                     ResourceId id, std::uint32_t expected_version,
                     FileWriter& writer, FileOffset start_offset,
                     TransferCallback cb, TransferId* transfer_id);

  Status CancelTransfer(TransferId transfer_id);

  /// 当前挂起的入站请求数（长轮询用），只读计数。
  ///
  /// **应用必须自己持有 Responder 容器**（见 Responder 的生命周期说明）——这个
  /// 方法只是让应用能观测「现在积压了多少」，不能代替容器。
  std::size_t PendingRequestCount() const;

  /// 取一份诊断快照。可从任意线程调用。
  void Snapshot(DiagSnapshot* out) const;

  /// 接管日志。传空 sink 表示关闭。可在 Start 之前调用。
  ///
  /// 中间件只产出结构化字段，**不负责时间戳与文件滚动**——宿主已有自己的日志
  /// 体系，两边格式不同会让一次故障要在两份日志里对时间。
  void SetLogSink(LogSink sink, LogLevel level);

  /// 停止事件循环与全部链路。析构时自动调用，重复调用无害。
  ///
  /// **阻塞直到事件循环线程退出**。返回后不会再有任何回调被调用：挂起的入站请求
  /// 以 kNotRunning 结束，出站的 Call / ReceiveFile 回调以 kNotRunning 收尾。
  /// 应用可以在此之后安全销毁 FileReader / FileWriter。
  void Shutdown();

 private:
  struct Impl;
  explicit Node(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

}  // namespace cts
