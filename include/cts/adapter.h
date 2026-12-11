#pragma once

#include <cstddef>
#include <cstdint>

#include "cts/bytes.h"
#include "cts/status.h"

namespace cts {

/// 链路编号，由 Node 在 Start 时分配。取值 0–15。
using LinkId = std::uint8_t;

/// 新链路上的链路帧初始 TTL。每经过一个中继递减，到 0 丢弃并计诊断。
/// CAN 的帧 ID 里 TTL 占 3 位，故上限为 7。
constexpr std::uint8_t kInitialTtl = 7;

/// 链路地址。内容由链路自己解释：IP 放 4 字节地址 + 2 字节端口，
/// CAN 放 4 字节 CAN ID，串口放 1 字节端口号，FC 放 3 字节 port ID。
struct LinkAddress {
  std::uint8_t bytes[8] = {};
  std::uint8_t length = 0;
};

/// 适配器向中间件声明的能力。三个字段是全部——每增加一个字段，
/// 适配器作者就多一份实现与验证负担。
struct LinkCapabilities {
  /// 单个链路帧能承载的**载荷片段**字节数（不含链路头）。
  /// 这是唯一决定分片粒度的量，单位不含糊。
  std::uint16_t max_payload = 0;

  /// **本链路是否需要帧级重传**。
  ///
  /// 不是"链路是否可靠"——那个说法有歧义。语义是：丢一帧之后，是否由
  /// 本层重发该帧。为真时链路头追加 seq/ack 两字节，中间件在该链路上
  /// 实例化重传器；为假时不做帧级重传，丢帧只能由端到端发现。
  ///
  /// - CAN / FC-AE-ASM / 1394：**为假**。总线层有 CRC 与自动重传，但
  ///   内核到应用之间仍可能丢（如 SocketCAN 的 rx_overflow），这种情况
  ///   由端到端兜底——代价是整条消息重传。
  /// - UDP / RS-422：**为真**。无链路层校验/重传，必须自己补。
  bool frame_arq = false;

  bool has_return_path = false;
};

/// 一个链路帧。**这是中间件与适配器之间传递的唯一边界单位**。
///
/// 三个层次不要混：消息（端到端，一条）→ 链路帧（逐跳，N 个）→
/// 物理帧（CAN 帧 / UDP 数据报 / 串口块，由链路自己定义）。
struct LinkFrame {
  std::uint8_t stream_id = 0;
  std::uint16_t frag_index = 0;
  bool sot = false;   ///< 本消息的第一个链路帧
  bool eot = false;   ///< 本消息的最后一个链路帧
  std::uint8_t ttl = kInitialTtl;
  ByteSpan payload;   ///< 载荷片段；端到端头只在 sot 帧的开头
};

/// 链路健康面。评审要求：链路故障不能只表现为应用超时。
struct LinkStats {
  std::uint64_t frames_sent = 0;
  std::uint64_t frames_received = 0;
  /// 驱动或内核层丢弃的帧数（例如 SocketCAN 的 rx_overflow）。
  std::uint64_t frames_dropped = 0;
  /// 链路层错误（bus-off、校验错、驱动上报的错误）。
  std::uint64_t link_errors = 0;
  bool up = false;
};

/// 适配器把收到的帧交给中间件的入口。由中间件实现，适配器只调用。
class ReceiveSink {
 public:
  virtual ~ReceiveSink() = default;

  /// **在中间件线程上执行**（由 Drain 调用），适配器不得跨越自己的线程边界调用。
  /// `frame.payload` 在返回前有效；中间件需要保留时自行复制。
  virtual void OnFrame(LinkId link, const LinkAddress& src,
                       const LinkFrame& frame) = 0;

  /// 链路状态变化。**可在任意线程调用**，中间件负责转投事件循环。
  virtual void OnLinkStateChanged(LinkId link, bool up) = 0;
};

/// 新链路接进中间件的唯一 seam。
///
/// 线程契约：适配器**不得**自己调用 OnFrame。若适配器内部有中断/回调线程或
/// 驱动回调，必须先把帧缓冲进自己的队列，等中间件在它自己的线程上调用 Drain。
/// 中间件因此保持单线程、无锁。
///
/// 帧序契约：中间件要求交给 Fragmenter 的链路帧**按序**。`frame_arq` 为真的
/// 链路由重传器接收侧负责重排；为假的链路必须由链路本身保证帧序（CAN、
/// 串行链路、回环都满足）。适配器无需额外声明该能力。
class Adapter {
 public:
  virtual ~Adapter() = default;

  /// 链路名，必须与配置 `links[].name` 一致。
  ///
  /// `Node::Create` 按**名字**把适配器与配置里的链路绑定，而不是按传入
  /// 向量的下标——下标绑定意味着少注册、多注册或顺序变化都会导致全机
  /// 转发错乱，且启动自检查不出来。名字不匹配直接拒绝启动。
  virtual const char* name() const = 0;

  virtual LinkCapabilities capabilities() const = 0;

  /// 若本链路有可轮询的描述符（eventfd / socket / tty），返回它，中间件用它
  /// 做事件等待与唤醒；没有则返回 -1，中间件退化为按定时器 Drain。
  virtual int wake_fd() const { return -1; }

  /// 由 Node 调用一次。link 为分配到的编号，sink 用于交付帧与状态变化。
  virtual Status Start(LinkId link, ReceiveSink& sink) = 0;

  /// 由 Node 调用一次。返回后不得再通过 sink 交付任何东西。
  virtual void Stop() = 0;

  /// 由中间件在其线程上调用：把已到达的帧通过 sink 交付出去。
  /// 返回本次交付的链路帧数。
  virtual std::size_t Drain() = 0;

  /// 发一个链路帧。dst 的格式由本链路自己解释。
  ///
  /// 契约：返回后适配器不得再引用 frame.payload——要么已把字节交给驱动，
  /// 要么已复制。中间件会立即复用它。
  virtual Status Send(const LinkAddress& dst, const LinkFrame& frame) = 0;

  /// 链路健康与计数。可在任意线程调用，需内部保证一致性。
  virtual LinkStats stats() const = 0;
};

}  // namespace cts
