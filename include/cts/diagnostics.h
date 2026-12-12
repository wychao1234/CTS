#pragma once

#include <stddef.h>
#include <stdint.h>

#include "cts/export.h"
#include "cts/status.h"

CTS_BEGIN_DECLS

/* 日志等级。与宿主已有的 5 级日志一一对应，**取值已冻结**：
 * CTS_LOG_OFF=0, ERROR=1, WARNING=2, INFO=3, DEBUG=4, TRACE=5。
 *
 * 用 uint8_t 而不是 enum 的理由同 cts_status（见 status.h）。 */
typedef uint8_t cts_log_level;

enum {
    CTS_LOG_OFF = 0,
    CTS_LOG_ERROR = 1,
    CTS_LOG_WARNING = 2,
    CTS_LOG_INFO = 3,
    CTS_LOG_DEBUG = 4,
    CTS_LOG_TRACE = 5,
};

/* 一条日志记录。
 *
 * 中间件**只产出结构化字段，格式化由宿主决定**——宿主已有自己的时间戳与文件滚动
 * 策略，中间件再格式化一遍只会让现场出现两套格式。
 *
 * 所有指针字段都指向中间件内部存储，**只在 cts_log_sink_fn 执行期间有效**。
 */
typedef struct cts_log_record {
    cts_log_level level;
    /* "link" / "router" / "rpc" / "file" / "config"，指向静态字符串。 */
    const char* module;

    /* 消息正文，**不是 NUL 结尾**（可能含内嵌 NUL 或来自非 NUL 结尾的缓冲），
     * 长度由 message_len 给出。 */
    const char* message;
    size_t message_len;

    uint8_t src_node;      /* 与这条日志相关的源节点，无则 0 */
    uint8_t dst_node;      /* 目的节点，无则 0 */
    uint16_t request_id;   /* 相关请求号，无则 0 */

    /* 与这条日志相关的消息长度（字节），无则 0。
     * 路径还原需要 (src, dst, request_id, 长度) 四元组对齐——中继无状态，
     * 没有这条就只能在多个节点的日志里瞎猜。 */
    uint32_t message_bytes;
} cts_log_record;

/* 日志接收函数。
 *
 * 线程：**在中间件线程上执行**。不得阻塞、不得调用任何同步接口、不得重入中间件。
 * 所有权：record 及其指向的字符串只在本次调用期间有效，需要保留必须复制。
 * 错误语义：返回值被忽略；宿主内部出错只能记在自己的日志里。
 */
typedef void (*cts_log_sink_fn)(void* user, const cts_log_record* record);

/* 单条链路的诊断快照。
 *
 * 每个计数器都对应一个具体的失败路径——排查「A 给 C 发消息超时」时，靠它们能定位
 * 到是没发出去、没走到、还是对方收了没回。**计数只增不减，溢出回绕**。
 */
typedef struct cts_link_diag {
    uint8_t link_id;

    uint64_t frames_sent;
    uint64_t frames_received;

    /* 本端主动丢弃的帧（重组满、乱序、非法头）。 */
    uint64_t frames_dropped;

    /* 适配器报告的驱动/内核层丢帧（如 SocketCAN rx_overflow）。
     * 与 frames_dropped 分开——前者是链路的事，后者是我自己的事。 */
    uint64_t driver_drops;

    uint64_t frames_out_of_order;

    /* 目的节点号为 0 或非法而被丢弃的帧。 */
    uint64_t invalid_dst;

    /* 因 split-horizon 被丢弃的帧（下一跳就在收到帧的这条链路上）。 */
    uint64_t split_horizon_drop;

    uint64_t reassembly_expired;   /* 半成品超时 */

    /* 重组缓冲满，淘汰了最旧的半成品（容量问题）。 */
    uint64_t reassembly_full;

    /* 单条消息超过本链路 max_message_bytes 被整份丢弃（对端/配置问题，**不是**
     * 容量问题）。与 reassembly_full 分开：前者说明「有人发了太大的东西」，
     * 后者说明「我的缓冲被挤爆了」。 */
    uint64_t oversized_message;

    /* 同一 (链路, stream_id) 又来 SOT，旧半成品被丢弃重建。
     * 这是「流号区间配错 / 总线上两个发送方撞号」最直接的信号——
     * 正常运行时它应当恒为 0。 */
    uint64_t reassembly_restart;

    uint64_t tx_queue_full;   /* 发送队列满（Send 返回 CTS_WOULD_BLOCK 且重试用尽） */
    uint64_t send_retries;    /* 因 CTS_WOULD_BLOCK 重试的次数 */
    uint64_t ttl_expired;     /* TTL 归零丢弃，配成环的信号 */
    uint64_t no_route;        /* 转发表里没有目的节点 */
    uint64_t send_errors;     /* 适配器上报的链路错误 */

    /* 线格式版本未知或保留标志非零而被丢弃的帧。**不能回传错误**（对端版本未知），
     * 只能在这里计数并打一条日志——逐台 OTA 期间它是「新旧版本混跑」的唯一证据。 */
    uint64_t bad_version;

    /* 最后一个链路帧的 EOT 与端到端头的长度字段不一致而被丢弃的帧。
     * 出现说明对端分片器有 bug 或链路把帧截断了。 */
    uint64_t eot_length_mismatch;

    uint32_t inbound_flows;   /* 当前占用的重组流数 */
    uint32_t tx_queue_depth;

    uint64_t last_rx_ms;      /* 最后收到帧的时刻（单调时钟，基准见 cts_diag_snapshot.now_ms） */
    uint8_t up;               /* 链路当前是否可用，0 或 1 */
} cts_link_diag;

/* 单个对端的诊断快照。
 *
 * last_rx_ms 是「不做动态发现」的替代品：主控可以用它替代「靠长轮询超时判断代理
 * 是否在线」，把「不在线」和「在线但忙」区分开。
 */
typedef struct cts_peer_diag {
    uint8_t node;

    /* 节点名，指向配置内的字符串，**实例存活期间有效**。
     * 存它是因为现场排障时「节点 7」远不如「LRU-C」有用。 */
    const char* name;

    uint64_t messages_sent;
    uint64_t messages_received;
    uint64_t request_timeouts;
    uint64_t file_transfers;
    uint64_t last_rx_ms;
} cts_peer_diag;

/* 整个实例的诊断快照。
 *
 * 用法（C 里没有 vector，数组由调用方提供）：
 *
 *     cts_link_diag  links[16];
 *     cts_peer_diag  peers[32];
 *     cts_diag_snapshot snapshot;
 *     cts_snapshot_init(&snapshot, links, 16, peers, 32);
 *     cts_node_snapshot(node, &snapshot);
 *     if (snapshot.links_total > snapshot.links_written) { 截断了，扩容再取一次 }
 *
 * 线程：cts_node_snapshot 可从任意线程调用。
 * 所有权：结构体与两个数组都归调用方；中间件只写不持有。
 * 错误语义：不会失败。数组不够时**快照仍然有效**，只是数组部分被截断，用
 * links_total / peers_total 判断。
 *
 * **数组容量怎么算**：
 * - links_total 上限 = 配置 0x0003 链路表的条目数（≤ 16）；
 * - peers_total 上限 = 配置 0x0007 节点名表的条目数（不含本机；最坏 254）。
 *   对端集合就取自这张表——它是「全机节点名表」，不是动态发现的，因此容量可预算。
 */
typedef struct cts_diag_snapshot {
    /* ---- 入参：调用方提供的输出数组，可为 NULL（此时容量必须为 0）---- */
    cts_link_diag* links;
    size_t links_capacity;
    cts_peer_diag* peers;
    size_t peers_capacity;

    /* ---- 出参 ---- */

    /* 快照生成时刻（单调时钟毫秒）。所有 last_rx_ms 与它同一基准——
     * 否则「离线判定」会算出负数。 */
    uint64_t now_ms;

    uint8_t node_id;
    uint8_t app_id;
    uint64_t uptime_ms;

    uint64_t requests_in_flight;
    uint64_t pending_requests;   /* 长轮询挂起数 */
    uint64_t file_sessions;
    uint64_t slow_callbacks;     /* 超过阈值的回调次数 */
    uint64_t slow_file_io;       /* 超过 200 µs 的文件读写次数 */
    uint64_t suppressed_logs;    /* 被限速压制的日志条数（压制不能是静默的） */

    /* 迟到的应答：请求号无匹配在途请求而被丢弃。
     * 出现说明静默期设短了，或对端在请求超时后仍回了应答。 */
    uint64_t stale_responses;

    /* 目的设备上没有该应用而被丢弃的消息（会对请求方回 CTS_NO_SUCH_APP）。 */
    uint64_t no_such_app;

    /* 文件会话因容量不足被拒绝。 */
    uint64_t file_session_full;

    /* 挂起请求表满（长轮询把 0x0009.pending_requests 个槽位占满）而拒绝的入站请求数。
     * 与 `suppressed_logs` 分开：它是**容量**问题，不是日志限速。 */
    uint64_t pending_full;

    /* 按 06-资源预算 的公式算出的内存上界；启动时即确定，运行期不变。 */
    uint64_t memory_bound_bytes;

    /* 数组填充结果：written 是实际写入条数（<= capacity），total 是实际总数。
     * total > written 表示被截断。 */
    size_t links_written;
    size_t links_total;
    size_t peers_written;
    size_t peers_total;
} cts_diag_snapshot;

/* 初始化一份快照结构体并挂上调用方的数组。
 *
 * links / peers 可为 NULL（此时对应容量按 0 处理）。其余字段被清零。
 * 线程：任意线程（只碰调用方自己的内存）。
 * 错误语义：不会失败；参数为 NULL 时按「容量 0」处理。
 */
CTS_API void cts_snapshot_init(cts_diag_snapshot* snapshot,
                               cts_link_diag* links, size_t links_capacity,
                               cts_peer_diag* peers, size_t peers_capacity);

CTS_END_DECLS
