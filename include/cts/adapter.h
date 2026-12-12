#pragma once

#include <stddef.h>
#include <stdint.h>

#include "cts/bytes.h"
#include "cts/export.h"
#include "cts/status.h"

CTS_BEGIN_DECLS

/* 链路编号，由中间件在启动时按配置分配，取值 0–15。 */
typedef uint8_t cts_link_id;

/* 链路类型码。**取值与 0x0003 链路表的 type 字段一致**（05-配置格式）。
 * 适配器必须在 cts_adapter.type 里申报自己实现的类型；中间件把它与配置比对，
 * 不符就拒绝启动（否则一个 CAN 适配器会按 IP 的布局去解析 params，静默绑错介质）。 */
enum {
    CTS_LINK_TYPE_IP = 1,
    CTS_LINK_TYPE_CAN = 2,
    CTS_LINK_TYPE_SERIAL = 3,
    CTS_LINK_TYPE_FC = 4,
    CTS_LINK_TYPE_LOOPBACK = 5,
};

/* 新链路上的链路帧初始 TTL。每经过一个中继递减，到 0 丢弃并计诊断。
 * CAN 帧 ID 里 TTL 占 3 位，故上限为 7。 */
enum { CTS_INITIAL_TTL = 7 };

/* 链路地址：一条链路上「发给谁」的地址。内容由链路自己解释：
 * - IP：4 字节地址 + 2 字节端口（length = 6）
 * - CAN：不进地址簿，`send` 时本字段不使用（length = 0）
 * - 串口：1 字节端口号（length = 1）
 * - FC-AE-ASM：3 字节 port ID（length = 3）
 * - 回环：bytes[0] = 目标应用号（length = 1）；路径由 (本节点号, 该应用号) 派生
 *
 * length 之后的 bytes 一律为 0（便于整体比较与日志打印）。
 * **本端地址不在这里**——本端从哪发由 `configure` 的 params 决定（见下）。 */
typedef struct cts_link_addr {
    uint8_t bytes[8];
    uint8_t length;
} cts_link_addr;

/* 适配器向中间件声明的能力。**只有两个字段**——每增加一个字段，
 * 适配器作者就多一份实现与验证负担。 */
typedef struct cts_link_caps {
    /* 单个链路帧能承载的**载荷片段**字节数（不含链路头）。 */
    uint16_t max_payload;

    /* 本链路一帧流**最多能切多少片**：合法的 frag_index 取值是
     * 0 .. max_frag_index-1。CAN 上受帧 ID 的 frag 位宽限制（12 位 → 4096 片），
     * IP/串口/FC 上由链路头的 frag 位宽决定（65536 片）。
     *
     * 名字沿用旧版（`index`），语义是**片数上限**——中间件用它判断「这条消息在该
     * 链路上能不能发出」，而不是静默截断 frag_index。 */
    uint32_t max_frag_index;
} cts_link_caps;

/* 一个链路帧。**这是中间件与适配器之间传递的唯一边界单位**。
 *
 * 三个层次不要混：消息（端到端，一条）→ 链路帧（逐跳，N 个）→
 * 物理帧（CAN 帧 / UDP 数据报 / 串口块，由链路自己定义）。
 *
 * **v1 不做帧级重传**：没有 seq/ack 字段。丢帧由端到端发现，控制消息由应用
 * 按幂等键重试，文件传输按块 CRC + 缺块重传恢复。
 */
typedef struct cts_link_frame {
    uint8_t stream_id;
    uint16_t frag_index;
    uint8_t sot;   /* 本消息的第一个链路帧：0 或 1 */
    uint8_t eot;   /* 本消息的最后一个链路帧：0 或 1 */
    uint8_t ttl;

    /* 逻辑优先级 0–7，7 最高。由中间件按消息类别填写（见 06-资源预算）。
     * **CAN 适配器负责取反写入帧 ID**——CAN 仲裁是数值越小越优先，
     * 这层转换只发生在适配器里，中间件侧永远是逻辑值。 */
    uint8_t priority;

    /* 载荷片段；端到端头只在 sot 帧的开头。借用，Send 返回前有效。 */
    cts_bytes payload;
} cts_link_frame;

/* 链路健康面。适配器自己不解释「好/坏」，只如实填数。 */
typedef struct cts_link_stats {
    uint64_t frames_sent;
    uint64_t frames_received;

    /* **驱动或内核层**丢弃的帧数（例如 SocketCAN 的 rx_overflow）。
     * 与中间件主动丢弃（诊断快照里的 frames_dropped）不是一回事。 */
    uint64_t driver_drops;

    uint64_t link_errors;

    uint8_t up;   /* 链路当前是否可用：0 或 1 */
} cts_link_stats;

/* 适配器把收到的帧交给中间件的入口。**由中间件实现，适配器只调用**。
 *
 * 适配器在 start 里拿到这个指针，**不得保存到 stop 返回之后**：中间件停止后
 * 它指向的对象即被销毁。 */
typedef struct cts_receive_sink {
    /* 中间件自己的上下文，适配器必须原样回传，不得解释。 */
    void* self;

    /* 交付一个收到的链路帧。
     *
     * 线程：**在中间件线程上执行**（由 drain 调用），适配器不得跨越自己的线程边界
     * 调用它。若适配器内部有中断/回调线程或驱动回调，必须先把帧缓冲进自己的队列，
     * 等中间件调用 drain 时再交付。
     * 可重入/阻塞：不得阻塞、不得重入中间件。
     * 可调用接口：**本回调里不得调用任何公共 cts_* 接口**（含同步接口，会自死锁）。
     * 所有权：src 与 frame 及其 payload 在返回前有效；中间件需要保留时自行复制。
     * 帧序：必须与接收顺序一致（见 cts_adapter 的帧序契约）。 */
    void (*on_frame)(void* self, cts_link_id link, const cts_link_addr* src,
                     const cts_link_frame* frame);

    /* 链路状态变化。
     *
     * 线程：**可在任意线程调用**，中间件负责转投到自己的事件循环。
     * 可重入/阻塞：不得阻塞；重复上报同一状态是允许的（幂等）。
     * up：**必须为 0 或 1**。
     * 返回值：无（状态上报不需要确认；中间件失败也不会告诉适配器）。 */
    void (*on_link_state_changed)(void* self, cts_link_id link, uint8_t up);
} cts_receive_sink;

/* 新链路接进中间件的唯一 seam。
 *
 * 这是 C 的函数表（C 没有虚函数）。**这张表的成员顺序与签名是 ABI 的一部分**：
 * 增删成员或改签名必须同时升 soname（见 08-交付与ABI）。我们的适配器都是随库
 * 发布的，所以不引进「结构体大小」版本字段——那只会多一条每个作者都可能填错的规矩。
 *
 * 生命周期：结构体与其 self 必须存活到 cts_node_destroy 返回之后。中间件只保存
 * 指针，不复制、不释放。（`cts_node_create` 的 adapters **数组**本身只被读一次，
 * 返回后即可释放。）
 *
 * **一个适配器实例只服务一条链路**：适配器表里只有一个 `name`、一个 `type`，
 * `send` / `stop` / `drain` 都不带链路编号——它没有能力区分同一实例上的多条链路。
 * 所以「实例接入 N 条链路」= 注册 N 个适配器结构体（各自独立的 self 与 name），
 * N 必须等于配置 0x0003 里该实例的链路数（C6 的双向相等就是这个意思）。
 * 同一类型的多条链路（例如两个 CAN 接口）也要两个实例。
 *
 * 线程契约：适配器**不得**自己调用 sink->on_frame。若适配器内部有中断/回调线程或
 * 驱动回调，必须先把帧缓冲进自己的队列，等中间件在它自己的线程上调用 drain。
 *
 * 帧序契约：中间件要求交给分片重组模块的链路帧**按序**。适配器必须保证交付顺序与
 * 接收顺序一致——CAN、串行链路、回环都天然满足；无法保证的链路（如并行多通道）
 * 必须由适配器自行重排后再交付。
 *
 * **成员缺失的处理**：除逐个注明「可为 NULL」的成员外，其余成员**必须提供**（不为
 * NULL）。缺失或非法（例如 capabilities 返回 NULL、max_payload 为 0）时
 * `cts_node_create` 失败，返回 `CTS_CONFIG_ERROR`，并在 err_buffer 里写明是哪个
 * 适配器（按 name，name 本身缺失时按数组下标）缺哪个成员。
 */
typedef struct cts_adapter {
    /* 实现方自己的上下文，原样回传给下面每个成员。**可为 NULL**。 */
    void* self;

    /* 【必需】本适配器实现的链路类型，取 `CTS_LINK_TYPE_*` 之一。
     *
     * 中间件用它做两件校验（都返回 CTS_CONFIG_ERROR，err_buffer 写明名字）：
     * 配置 0x0003 里该链路的 `type` 必须等于它；`params` 长度必须等于该类型的定长
     * （`fc` 除外，它自带 len(2) 前缀，由适配器自行校验）。
     * 申报类型与实现不符是**配置事故的常见来源**（例如把 CAN 适配器挂到 ip 链路上）。 */
    uint8_t type;

    /* 【必需】链路名，必须与配置 links[].name 一致。
     *
     * 中间件在启动时按**名字**把适配器与配置里的链路绑定，而不是按传入数组的
     * 下标——下标绑定意味着少注册、多注册或顺序变化都会导致全机转发错乱，
     * 且启动自检查不出来。名字不匹配直接拒绝启动（CTS_CONFIG_ERROR）。
     *
     * 返回 NUL 结尾的静态字符串，实例存活期间有效、内容不得变。 */
    const char* (*name)(void* self);

    /* 【必需】本链路能力。
     *
     * 线程：在启动阶段由中间件调用，之后可能再次调用（诊断）；适配器应算好并返回
     * 指向自身成员的指针（**不得每次调用返回不同的值**）。
     * 所有权：返回适配器自己持有的存储，**中间件不释放**；start 之后数据不得再变。
     * 返回 NULL 或 max_payload == 0 视为配置错误，`cts_node_create` 失败。 */
    const cts_link_caps* (*capabilities)(void* self);

    /* 【可为 NULL，等价于总是返回 CTS_OK】接收本链路的绑定信息，由中间件在 start
     * 之前调用一次。
     *
     * 参数含义：
     * - link       本链路的编号（配置里分配，0–15）
     * - node_id / app_id  本实例身份（回环适配器靠它派生自己的 socket 路径）
     * - params     **本端链路参数块**，按 `type` 定长（见 05-配置格式）。这是适配器
     *              唯一的「从哪发」来源：IP 据此 bind，串口据此打开 /dev/ttySx，
     *              FC 据此绑定 port ID，CAN 据此打开接口并取 id_base。适配器自己
     *              解析这个块，**中间件不解释其内容、也不做校验**。
     *
     * 参数本身归中间件内部所有：适配器需要保留必须在返回前复制。
     * 返回非 CTS_OK 会让 cts_node_create 失败（映射为 CTS_CONFIG_ERROR）。 */
    cts_status (*configure)(void* self, cts_link_id link, uint8_t node_id,
                            uint8_t app_id, cts_bytes params);

    /* 【可为 NULL，等价于恒返回 -1】若本链路有可轮询的描述符（eventfd / socket /
     * tty），返回它；没有返回 -1。
     *
     * 语义：**电平触发**——只要还有帧可读就必须保持可读。所谓「读空」由 drain
     * 保证：drain 返回 0 表示当前确实没有帧了。无 fd 的链路退化为按配置的定时器 drain。 */
    int (*wake_fd)(void* self);

    /* 【必需】由中间件调用一次。link 为配置里分配的编号，sink 用于交付帧与状态变化。
     *
     * sink 指针在 stop 返回之前有效，适配器不得保存超过这个范围。
     * 返回非 CTS_OK 会让 `cts_node_start` 失败；**已 start 成功的其他适配器会被
     * 依次 stop**，不会留下半个启动的实例。 */
    cts_status (*start)(void* self, cts_link_id link, const cts_receive_sink* sink);

    /* 【必需】由中间件调用一次。**返回后不得再通过 sink 交付任何东西**。
     * 未 start 的适配器也允许调用（应实现为空操作）。 */
    void (*stop)(void* self);

    /* 【必需】由中间件在其线程上调用：最多交付 max_frames 个链路帧。
     * 返回本次实际交付数；返回值应小于等于 max_frames。
     *
     * 上限的存在是为了让事件循环能执行「每链路每轮配额」（06-资源预算）——
     * 否则一条积压几千帧的链路会独占整轮时间预算。 */
    size_t (*drain)(void* self, size_t max_frames);

    /* 【必需】发一个链路帧。dst 的格式由本链路自己解释（见 cts_link_addr）。
     *
     * 契约：
     * - **必须非阻塞**。返回后适配器不得再引用 frame->payload。
     * - 队列暂满返回 CTS_WOULD_BLOCK（中间件会重试，并计入诊断的重试计数）；
     *   链路本身不可用返回 CTS_UNREACHABLE（两者语义不同）。
     * - 返回 CTS_OK 表示已交给底层发送，不表示对端收到了。 */
    cts_status (*send)(void* self, const cts_link_addr* dst,
                       const cts_link_frame* frame);

    /* 【必需】链路健康与计数。**可在任意线程调用**，适配器需内部保证一致性。
     *
     * 必须填满 out 的**全部**字段（包括 up：0 或 1）——中间件不预填默认值，
     * 漏填等于上报了一个错误的状态。
     * 用出参而不是返回指针：中间件要的是一份一致的拷贝，返回内部指针会在
     * 并发读写时撕裂。 */
    void (*stats)(void* self, cts_link_stats* out);
} cts_adapter;

CTS_END_DECLS
