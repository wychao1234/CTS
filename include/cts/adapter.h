#pragma once

#include <cstddef>
#include <cstdint>

#include "cts/bytes.h"
#include "cts/export.h"
#include "cts/status.h"

namespace cts {

/// 链路编号，由 Node 在 Start 时按配置分配。取值 0–15。
using LinkId = std::uint8_t;

/// 新链路上的链路帧初始 TTL。每经过一个中继递减，到 0 丢弃并计诊断。
/// CAN 帧 ID 里 TTL 占 3 位，故上限为 7。
constexpr std::uint8_t kInitialTtl = 7;

/// 链路地址。内容由链路自己解释：
/// - IP：4 字节地址 + 2 字节端口
/// - CAN：本端接口标识（CAN 帧里没有对端地址位，见 02-线格式）
/// - 串口：1 字节端口号
/// - FC-AE-ASM：3 字节 port ID
/// - 回环：本机应用端点标识
struct LinkAddress {
  std::uint8_t bytes[8] = {};
  std::uint8_t length = 0;
};

/// 适配器向中间件声明的能力。**只有两个字段**——每增加一个字段，
/// 适配器作者就多一份实现与验证负担。
struct LinkCapabilities {
  /// 单个链路帧能承载的**载荷片段**字节数（不含链路头）。
  std::uint16_t max_payload = 0;

  /// 该链路一帧流最多能切多少片。CAN 上受帧 ID 的 frag 位宽限制（4096），
  /// IP/串口/FC 上由链路头的 16 位 frag 决定（65536）。
  ///
  /// 中间件据此判断「这条消息在该链路上能不能发出」，而不是静默截断 frag_index。
  std::uint32_t max_frag_index = 65536;
};

/// 一个链路帧。**这是中间件与适配器之间传递的唯一边界单位**。
///
/// 三个层次不要混：消息（端到端，一条）→ 链路帧（逐跳，N 个）→
/// 物理帧（CAN 帧 / UDP 数据报 / 串口块，由链路自己定义）。
///
/// **v1 不做帧级重传**：没有 seq/ack 字段。丢帧由端到端发现，控制消息由应用
/// 按幂等键重试，文件传输按块 CRC + 缺块重传恢复。
struct LinkFrame {
  std::uint8_t stream_id = 0;
  std::uint16_t frag_index = 0;
  bool sot = false;   ///< 本消息的第一个链路帧
  bool eot = false;   ///< 本消息的最后一个链路帧
  std::uint8_t ttl = kInitialTtl;

  /// 逻辑优先级 0–7，7 最高。由中间件按消息类别填写（见 06-资源预算）。
  /// **CAN 适配器负责取反写入帧 ID**——CAN 仲裁是数值越小越优先，
  /// 这层转换只发生在适配器里，中间件侧永远是逻辑值。
  std::uint8_t priority = 0;

  ByteSpan payload;  ///< 载荷片段；端到端头只在 sot 帧的开头
};

/// 链路健康面。
struct LinkStats {
  std::uint64_t frames_sent = 0;
  std::uint64_t frames_received = 0;
  /// **驱动或内核层**丢弃的帧数（例如 SocketCAN 的 rx_overflow）。
  /// 与中间件主动丢弃（诊断快照里的 frames_dropped）不是一回事。
  std::uint64_t driver_drops = 0;
  std::uint64_t link_errors = 0;
  bool up = false;
};

/// 适配器把收到的帧交给中间件的入口。由中间件实现，适配器只调用。
class CTS_API ReceiveSink {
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
///
/// 帧序契约：中间件要求交给 Fragmenter 的链路帧**按序**。适配器必须保证
/// 交付顺序与接收顺序一致——CAN、串行链路、回环都天然满足；无法保证的链路
/// （如并行多通道）必须由适配器自行重排后再交付。
class CTS_API Adapter {
 public:
  virtual ~Adapter() = default;

  /// 链路名，必须与配置 `links[].name` 一致。
  ///
  /// `Node::Start` 按**名字**把适配器与配置里的链路绑定，而不是按传入向量的
  /// 下标——下标绑定意味着少注册、多注册或顺序变化都会导致全机转发错乱，
  /// 且启动自检查不出来。名字不匹配直接拒绝启动。
  virtual const char* name() const = 0;

  virtual LinkCapabilities capabilities() const = 0;

  /// 接收本链路的绑定信息。由 Node 在 Start 之前调用一次。
  ///
  /// 参数含义：
  /// - `link`     本链路的编号（配置里分配，0–15）
  /// - `node_id` / `app_id`  本实例身份（回环适配器靠它派生自己的 socket 路径）
  /// - `local`    **本端链路地址**——IP 适配器据此 bind `addr:port`，串口据此打开
  ///              `/dev/ttySx`，FC 据此绑定 port ID。这是适配器唯一的地址来源，
  ///              它自己不会去读配置文件。
  /// - `params`   本链路的硬件参数块（按 `type` 定长，见 05-配置格式）
  ///
  /// 三者都不会被适配器持有引用的必要——实现应在返回前把它需要的部分复制走。
  virtual Status Configure(LinkId link, std::uint8_t node_id,
                           std::uint8_t app_id, const LinkAddress& local,
                           ByteSpan params) {
    (void)link;
    (void)node_id;
    (void)app_id;
    (void)local;
    (void)params;
    return Status::kOk;
  }

  /// 若本链路有可轮询的描述符（eventfd / socket / tty），返回它；没有返回 -1。
  ///
  /// 语义：**电平触发**——只要还有帧可读就必须保持可读。所谓「读空」由
  /// `Drain` 保证：Drain 返回 0 表示当前确实没有帧了。
  /// 无 fd 的链路退化为按配置的定时器 Drain。
  virtual int wake_fd() const { return -1; }

  /// 由 Node 调用一次。link 为配置里分配的编号，sink 用于交付帧与状态变化。
  virtual Status Start(LinkId link, ReceiveSink& sink) = 0;

  /// 由 Node 调用一次。返回后不得再通过 sink 交付任何东西。
  virtual void Stop() = 0;

  /// 由中间件在其线程上调用：最多交付 `max_frames` 个链路帧。
  /// 返回本次实际交付数；返回值应小于等于 max_frames。
  ///
  /// 上限的存在是为了让事件循环能执行「每链路每轮配额」（06-资源预算）——
  /// 否则一条积压几千帧的链路会独占整轮时间预算。
  virtual std::size_t Drain(std::size_t max_frames) = 0;

  /// 发一个链路帧。dst 的格式由本链路自己解释。
  ///
  /// 契约：
  /// - **必须非阻塞**。返回后适配器不得再引用 frame.payload。
  /// - 队列暂满返回 `kWouldBlock`（中间件会重试，并计入诊断的重试计数）；
  ///   链路本身不可用返回 `kUnreachable`（两者语义不同）。
  virtual Status Send(const LinkAddress& dst, const LinkFrame& frame) = 0;

  /// 链路健康与计数。可在任意线程调用，需内部保证一致性。
  virtual LinkStats stats() const = 0;
};

}  // namespace cts
