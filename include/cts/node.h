#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cts/adapter.h"
#include "cts/bytes.h"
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

  /// Reply 与 Abandon 二选一，各只能成功调用一次。重复调用返回 kInvalidArgument。
  Status Reply(ByteSpan payload);
  void Abandon(Status reason);

  bool valid() const { return impl_ != nullptr; }

 private:
  friend class Node;
  struct Impl;
  explicit Responder(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}

  std::shared_ptr<Impl> impl_;
};

/// 请求处理函数。**在中间件线程上执行**，不得阻塞、不得重入中间件。
///
/// 返回值语义：
///   - kOk     已受理。若未调用 responder.Reply()，视为稍后应答（长轮询）。
///   - 其他    拒收。responder 被自动 Abandon，调用方收到 kRejected。
using RequestHandler =
    std::function<Status(ByteSpan request, Responder& responder)>;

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
  /// 配置校验失败（版本或校验和不符、字段越界）时返回错误且不创建实例——
  /// 带着错误的转发表继续运行，比不启动危险得多。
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

  /// 从对端拉取一个文件。
  Status ReceiveFile(std::uint8_t dst_node, std::uint8_t dst_app,
                     ResourceId id, FileWriter& writer, FileOffset start_offset,
                     TransferCallback cb, TransferId* transfer_id);

  Status CancelTransfer(TransferId transfer_id);

  /// 停止全部链路与内部线程。析构时自动调用，重复调用无害。
  void Shutdown();

 private:
  struct Impl;
  explicit Node(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

}  // namespace cts
