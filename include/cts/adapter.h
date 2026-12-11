#pragma once

#include <cstdint>
#include <functional>

#include "cts/bytes.h"
#include "cts/status.h"

namespace cts {

/// 链路编号，由 Node 在 Start 时分配。取值范围 0–15。
using LinkId = std::uint8_t;

/// 链路地址。内容由链路自己解释：IP 放 4 字节地址 + 2 字节端口，
/// CAN 放 4 字节 CAN ID，串口放 1 字节端口号，FC 放 3 字节 port ID。
struct LinkAddress {
  std::uint8_t bytes[8] = {};
  std::uint8_t length = 0;
};

/// 适配器向中间件声明的能力。四个字段是全部——每增加一个字段，
/// 适配器作者就多一份实现与验证负担。
struct LinkCapabilities {
  std::uint16_t max_frame_size = 0;  ///< 单帧可承载的最大字节数（含链路头）
  bool reliable = false;             ///< 链路层是否保证帧不丢（CAN / FC / 1394 / 回环为真）
  bool ordered = false;              ///< 链路层是否保证帧按序到达
  bool has_return_path = false;      ///< 是否存在反向通路
};

/// 收到一帧时回调。**在中间件线程上执行**，不得阻塞、不得重入中间件。
using ReceiveCallback =
    std::function<void(LinkId link, const LinkAddress& src, ByteSpan frame)>;

/// 新链路接进中间件的唯一 seam。
///
/// 实现约束：
/// - 只收发单帧，不做分片、不做重传、不解释内容（ADR-0003）。
/// - Send 必须非阻塞：要么立刻发出并返回 kOk，要么返回 kUnreachable，
///   不得在 Send 内部等待链路就绪。
/// - 收到帧后调用 Start 时传入的 ReceiveCallback；该回调接管帧的所有权
///   语义由实现约定（推荐：回调返回前帧内存仍有效）。
class Adapter {
 public:
  virtual ~Adapter() = default;

  virtual LinkCapabilities capabilities() const = 0;

  /// 由 Node 调用。link 为分配到的编号，on_frame 为收帧回调。
  virtual Status Start(LinkId link, ReceiveCallback on_frame) = 0;

  /// 由 Node 调用。返回后不得再调用 on_frame。
  virtual void Stop() = 0;

  /// 发一帧。dst 的格式由本链路自己解释。
  virtual Status Send(const LinkAddress& dst, ByteSpan frame) = 0;
};

}  // namespace cts
