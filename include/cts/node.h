#pragma once

#include <stddef.h>
#include <stdint.h>

#include "cts/adapter.h"
#include "cts/bytes.h"
#include "cts/diagnostics.h"
#include "cts/export.h"
#include "cts/file_transfer.h"
#include "cts/status.h"

CTS_BEGIN_DECLS

/* 中间件实例。一个实例 = 一个 (节点号, 应用号)。应用侧唯一的 seam。
 *
 * 不透明类型：定义在 src/ 里，应用只能通过下面的函数碰它。 */
typedef struct cts_node cts_node;

/* 一个 (节点号, 应用号) 对——寻址的基本单位。 */
typedef struct cts_peer {
    uint8_t node;   /* 节点号 = 设备身份，一台设备一个 */
    uint8_t app;    /* 应用号 = 设备内应用身份 */
} cts_peer;

/* 一次调用的完整目标：对端身份 + 对端应用类型。
 *
 * **为什么把三个参数合成一个结构体**：C 没有强类型，`cts_node_call(node, 2, 1, 1, ...)`
 * 里三个相邻的小整数可以任意错位且编译器不管。合成结构体后参数个数从三变一，
 * 错位从「顺序写错」降为「字段名写错」——而字段名在编译期是有检查的。 */
typedef struct cts_target {
    cts_peer peer;
    uint8_t app_type;   /* 应用类型（对端注册 handler 时用的那个编号，1–15） */
} cts_target;

/* 延迟应答凭据（即设计文档里的 Responder）。
 *
 * **它是不透明的不带符号 64 位值，不是指针也不是句柄**：可以自由复制、存进任何容器、
 * 跨线程传递，应用不需要（也无法）释放它。真正的状态在中间件里，由内部 pending 表
 * 持有；这个值是表项的不透明标识，失效后**永不复用**。
 *
 * 因此 C 里没有「谁负责 destroy」这个问题——应用不需要释放任何东西，中间件也不会
 * 因为应用忘了什么而泄漏或崩溃。这是相对「不透明指针 + destroy」的刻意选择，
 * 理由见 ADR-0007「为什么 Responder 是值型 token，而不是「不透明句柄 + destroy」」。
 *
 * **它不携带 node 指针**（那样会在 cts_node_destroy 之后变成悬垂指针）。代价是应答时
 * 要把 node 一起传进来——而应用手里本来就有 node。
 *
 * 有效性范围：token 只对**产生它的那个实例**有效。拿到别的实例上用不会打到无关请求，
 * 而是返回 CTS_NOT_RUNNING（token 里有实例标识）。
 */
typedef uint64_t cts_responder;

/* 一次入站请求的来源信息。
 *
 * 中间件已经从端到端头解析出这些字段，**应用不必再把身份写进载荷**——
 * 写在载荷里的身份谁都能伪造。 */
typedef struct cts_request_context {
    cts_target source;    /* 发起方：source.peer.node / source.peer.app / source.app_type */
    uint16_t request_id;
} cts_request_context;

/* 请求处理函数。
 *
 * 线程：**在中间件线程上执行**，不得阻塞、不得重入中间件、不得调用任何同步接口
 * （cts_node_call_sync 等会自死锁）。
 *
 * 返回值语义：
 *   - CTS_OK   已受理。若没有调用 cts_responder_reply，视为稍后应答（长轮询）——
 *              中间件不会替应用应答，请求一直挂到应答、超时或停机。
 *   - 其他     拒收。中间件立即把该 responder 置为失效（等价于放弃，调用方收到
 *              CTS_REJECTED）。
 *
 * 所有权：responder 是值，随便存；request 指向的缓冲只在本次调用期间有效，
 * 需要保留必须复制。user 是 cts_node_register_handler 传入的原样指针。
 */
typedef cts_status (*cts_request_handler)(void* user,
                                          const cts_request_context* context,
                                          cts_bytes request,
                                          cts_responder responder);

/* 异步调用的应答回调。
 *
 * 线程：**在中间件线程上执行**，不得阻塞、不得调用任何同步接口、不得重入中间件。
 * 所有权：response 指向的缓冲只在本次调用期间有效。
 * 次数：恰好一次（除非 cts_node_call 同步返回了错误——见下表，那种情况不会调用）。
 */
typedef void (*cts_response_cb)(void* user, cts_status status, cts_bytes response);

/* ===========================================================================
 * 应答凭据
 * =========================================================================== */

/* 完成应答。**载荷在返回前被复制**，调用方不必保留自己的缓冲。
 *
 * 线程：可从任意线程调用。
 * 错误：
 *   - CTS_OK               已受理，调用方最终会收到这条应答（或链路失败）。
 *   - CTS_INVALID_ARGUMENT 重复应答（该 token 已经应答过），或 node 为 NULL。
 *   - CTS_NOT_RUNNING      token 无效或已失效：请求已超时、实例已停机、或 token 不属于
 *                          这个实例。
 *   - CTS_NO_MEMORY        复制载荷时内存不足。
 * 注意：应答的超时窗口以**收到请求时**为准，`cts_node_call` 的超时由发起方决定；
 * 应用在自己这边慢一步不算错，但慢到发起方放弃之后就只会拿到 CTS_NOT_RUNNING。
 */
CTS_API cts_status cts_responder_reply(cts_node* node, cts_responder responder,
                                       cts_bytes payload);

/* 放弃这次请求，调用方会收到 CTS_REJECTED。与 reply 相同的线程/错误语义。
 * reason 必须非 CTS_OK（传 CTS_OK 按 CTS_INVALID_ARGUMENT 处理）。
 * 业务层的错误码放载荷里，不要在这里传——线上的 REJECTED 状态只有一个字节。 */
CTS_API cts_status cts_responder_abandon(cts_node* node, cts_responder responder,
                                         cts_status reason);

/* 这个凭据是否仍可应答（已 reply/abandon、请求超时、实例停机后返回 0）。
 *
 * 线程：任意线程。
 * 注意：**只能当提示用**。它和真正调用 reply 之间存在时间窗，判据永远是 reply
 * 的返回值，不是这里的 0/1。提供它只是为了少写一次无效应答。
 */
CTS_API int cts_responder_valid(cts_node* node, cts_responder responder);

/* ===========================================================================
 * 实例生命周期
 * =========================================================================== */

/* 校验配置、按名字绑定适配器、组装实例。**不启动任何链路**。
 *
 * 参数：
 * - config_path  本实例的二进制配置文件路径（如 /etc/cts/cts-1-1.bin）
 * - adapters     **指向适配器结构体的指针数组**，长度为 adapter_count；
 *                数组与结构体都归调用方，中间件只保存指针，不复制、不释放。
 * - out_node     成功时写入新实例，失败时置 NULL。
 * - err_buf/err_cap  失败原因（UTF-8），NUL 结尾、必要时截断；可为 NULL/0。
 *                启动校验失败必须有这个出口，否则现场只看到一个冷冰冰的失败码。
 *
 * 绑定规则：适配器与配置里的链路按名字绑定（`cts_adapter.name` 与配置的 `links[].name`），
 * 两边名字集合必须**双向相等**。少一个、多一个、重名都拒绝启动。
 *
 * 主配置文件损坏时会尝试同目录下的 .bak，两份都坏才失败。
 *
 * 生命周期：适配器结构体及其 self 必须存活到 cts_node_destroy 返回之后。
 *
 * 错误：CTS_CONFIG_ERROR（配置/绑定/校验失败，详情在 err_buf）、
 *       CTS_INVALID_ARGUMENT（参数非法）、CTS_NO_MEMORY。
 */
CTS_API cts_status cts_node_create(const char* config_path,
                                   const cts_adapter* const* adapters,
                                   size_t adapter_count,
                                   cts_node** out_node,
                                   char* err_buf, size_t err_cap);

/* 启动全部链路与事件循环。
 *
 * 调用顺序必须是 create → register_handler/set_log_sink → start。
 * 这样能保证第一个帧到达时 handler 与日志出口都已经在了；反过来先 start 再注册，
 * 中间会有一个「帧到了但没人接」的窗口。
 *
 * 线程：应用线程调用；阻塞到事件循环起来即返回（不等链路对端上线）。
 * 错误：CTS_CONFIG_ERROR、CTS_INVALID_ARGUMENT（重复 start）、CTS_NO_MEMORY。
 * 已启动时再次调用返回 CTS_INVALID_ARGUMENT（不是幂等成功）。
 */
CTS_API cts_status cts_node_start(cts_node* node);

/* 停止事件循环与全部链路。
 *
 * **阻塞直到事件循环线程退出**。返回后不会再有任何回调被调用：挂起的入站请求
 * 凭据全部失效（cts_responder_reply 返回 CTS_NOT_RUNNING），出站的
 * cts_node_call / cts_node_receive_file 回调以 CTS_NOT_RUNNING 收尾。
 * 应用可以在此之后安全销毁 cts_file_reader / cts_file_writer。
 *
 * 重复调用无害（幂等）；可从未启动的实例上调用（空操作）。
 * 注意：不在中间件回调内调用它（那是停止自己所在的线程——规范上禁止，实现上会自死锁）。
 */
CTS_API void cts_node_shutdown(cts_node* node);

/* 销毁实例。内部会先 shutdown。返回后 node 指针不可再用。
 *
 * **不释放适配器、reader、writer**——它们归调用方。NULL 是合法的（空操作）。
 */
CTS_API void cts_node_destroy(cts_node* node);

/* 本节点号（设备身份），来自配置。任意线程。 */
CTS_API uint8_t cts_node_id(const cts_node* node);

/* 本实例的应用号（设备内应用身份），来自配置。任意线程。 */
CTS_API uint8_t cts_node_app_id(const cts_node* node);

/* ===========================================================================
 * 请求/应答
 * =========================================================================== */

/* 注册应用类型处理函数。
 *
 * 参数 app_type 取 1–15（线格式里是 4 位）。内部类型（RPC_REQUEST /
 * RPC_RESPONSE / RPC_CANCEL / FILE_*）由中间件自己填写与消费，应用不参与，
 * 也无法注册。同一个 app_type 重复注册返回 CTS_INVALID_ARGUMENT。
 *
 * 必须在 cts_node_start 之前调用；start 之后调用返回 CTS_INVALID_ARGUMENT。
 * user 原样传给 handler，中间件不解释、不释放。
 */
CTS_API cts_status cts_node_register_handler(cts_node* node, uint8_t app_type,
                                             cts_request_handler handler,
                                             void* user);

/* 异步请求。回调在中间件线程执行，response 在回调返回后失效。
 *
 * 参数：
 * - target        目标：对端节点号/应用号/应用类型（见 cts_target）
 * - payload       请求载荷，**返回前被复制**，调用方不必保留
 * - timeout_ms    本端等待上限（毫秒）；0 表示用配置里的默认值
 * - callback      结果回调，**可为 NULL**（表示「发出即可，不要结果」，此时
 *                 超时后中间件会向对端发 RPC_CANCEL）
 * - user          原样回传给 callback
 * - out_request_id  **可为 NULL**；非 NULL 时由本函数在返回前同步回填，
 *                 返回值是 CTS_OK 时它一定有效；用于 cts_node_cancel
 *
 * **同步返回 vs 回调状态的分界（写死，不留解释空间）**：
 *
 *   | 情况                                          | 返回方式        | 是否调用 cb |
 *   |-----------------------------------------------|-----------------|-------------|
 *   | 参数非法（节点/应用号为 0、载荷超本链路上限、超路径消息上限）| CTS_INVALID_ARGUMENT | 不会 |
 *   | 实例未启动或已关闭                            | CTS_NOT_RUNNING | 不会        |
 *   | 转发表里没有目的节点                          | CTS_NO_ROUTE    | 不会        |
 *   | 请求表 / 号空间已满                           | CTS_NO_MEMORY   | 不会        |
 *   | 其余一切（超时、对端拒收、对端无此应用、链路失败…）| 经 cb 上报      | **会，且恰好一次** |
 *
 * 超时后中间件会向对端发 RPC_CANCEL，并要求接收侧丢弃无匹配请求号的迟到应答。
 * **但中间件不自动重试**——只有调用方知道重复执行是否有害。
 *
 * 线程：应用线程调用。**不得在中间件回调内调用**（含 call_sync / receive_file）。
 *
 * 请求号的线程归属（实现约束，影响「不许加锁」这条规矩）：请求号由调用线程上的
 * 无锁号池分配——每号一个原子状态（空闲/在途/静默），本函数用 CAS 取号，
 * 中间件在库线程上把号转为静默并在静默期结束后归还。这样既不需要跨线程投递，
 * 也不违反「除事件循环投递原语外不加锁」。
 */
CTS_API cts_status cts_node_call(cts_node* node, cts_target target,
                                 cts_bytes payload, uint32_t timeout_ms,
                                 cts_response_cb callback, void* user,
                                 uint16_t* out_request_id);

/* 同步请求。**只能在应用线程调用**；在中间件回调内调用会自死锁。
 *
 * 应答写入 response_out.data，实际长度写入 *out_response_len。
 * 若应答长度超过 response_out.size，返回 CTS_INVALID_ARGUMENT 且
 * ***out_response_len 被填成所需长度**——调用方据此扩容后重试即可，不必盲猜。
 *
 * 其余错误语义与 cts_node_call 的同步部分一致（CTS_NOT_RUNNING / CTS_NO_ROUTE /
 * CTS_NO_MEMORY / CTS_INVALID_ARGUMENT）；超时、对端拒收等以**返回值本身**上报，
 * 不经过回调。
 *
 * 注意：重试会重放同一次请求。非幂等消息的重放风险由应用负责。
 * out_response_len 为 NULL 时按「不需要长度」处理，但只要发生截断就返回
 * CTS_INVALID_ARGUMENT（这时调用方拿不到所需长度，只能换更大的缓冲）。
 */
CTS_API cts_status cts_node_call_sync(cts_node* node, cts_target target,
                                      cts_bytes payload, uint32_t timeout_ms,
                                      cts_mut_bytes response_out,
                                      size_t* out_response_len);

/* 撤销一个在途请求。request_id 来自 cts_node_call 的出参。
 *
 * 请求号按 (源应用, 目的应用) 对独立编号（见 02-线格式），两个不同目的应用可以
 * 同时持有同一个号，所以**必须连目的端一起给**才能唯一定位。
 *
 * 线程：任意线程（内部转投事件循环）。
 * 错误：CTS_INVALID_ARGUMENT（编号不对应任何在途请求——可能已经完成或超时）、
 *       CTS_NOT_RUNNING。
 * 幂等性：撤销已完成的请求返回 CTS_INVALID_ARGUMENT，不是成功。
 */
CTS_API cts_status cts_node_cancel(cts_node* node, cts_peer peer,
                                   uint16_t request_id);

/* 当前挂起的入站请求数（长轮询用），只读计数。
 *
 * **应用仍必须自己持有 responders 容器**——这个函数只让应用能观测「现在积压了多少」，
 * 不能代替容器（中间件不会把没应答的请求留存给应用再取）。
 *
 * 线程：任意线程。
 */
CTS_API size_t cts_node_pending_request_count(const cts_node* node);

/* ===========================================================================
 * 文件拉取（只有拉模型：发送方登记，接收方主动拉）
 * =========================================================================== */

/* **登记一个可被对端拉取的资源**。
 *
 * 发送方不主动推文件，只声明「我这儿有 resource_id 这个资源」。对端发 FILE_OPEN
 * 时中间件用这个 reader 供数。
 *
 * 生命周期：reader 结构体及其 self 必须存活到 cts_node_withdraw_resource 返回
 * 或实例停机之后（取两者中更晚的）。
 *
 * 同一 resource_id 重复登记返回 CTS_INVALID_ARGUMENT；resource_id 为 0 非法。
 * 线程：任意线程。
 */
CTS_API cts_status cts_node_provide_resource(cts_node* node,
                                             cts_resource_id resource_id,
                                             const cts_file_reader* reader);

/* 撤销登记。
 *
 * **对在途会话的处理已定义**：若该资源上仍有活跃的拉取会话，中间件立即向对端发
 * FILE_ABORT(CTS_CANCELLED)，并在**本函数返回前**停止调用该 reader 的任何成员。
 * 因此本函数返回后，调用方可以立即释放 reader 及其 self。
 *
 * 线程：任意线程。
 * 错误：CTS_RESOURCE_NOT_FOUND（该 resource_id 没登记过）、CTS_NOT_RUNNING。
 */
CTS_API cts_status cts_node_withdraw_resource(cts_node* node,
                                              cts_resource_id resource_id);

/* 从对端**拉取**一个文件。
 *
 * expected_version 用于校验续传边界是否为同一版本（0 表示不做版本化）。
 * **版本不符是异步发现的**（要等对端回 FILE_OPEN_ACK），因此不会体现在本函数的
 * 返回值里——它通过 callback 以 (CTS_TRANSFER_FAILED, CTS_VERSION_MISMATCH) 报回，
 * 调用方此时必须从 start_offset = 0 重来。
 *
 * 本函数同步返回的只有参数错误与容量不足两类。
 *
 * 生命周期：writer 结构体及其 self 必须存活到 callback 收到终态**且该回调返回之后**。
 * 中间件在**事件循环线程**上调用 writer->write_at，实现必须保证单次调用 200 µs
 * 内返回（见 06-资源预算「文件 I/O 时间约束」）；finalize 有独立的 30 s 额度。
 *
 * 线程：应用线程调用。**不得在中间件回调内调用**。
 * 错误：CTS_INVALID_ARGUMENT / CTS_NOT_RUNNING / CTS_NO_ROUTE / CTS_NO_MEMORY。
 *
 * 传 target 是因为对端是 (节点号, 应用号)；app_type 在这里不参与路由，填 0 即可。
 */
CTS_API cts_status cts_node_receive_file(cts_node* node, cts_target target,
                                         cts_resource_id resource_id,
                                         uint32_t expected_version,
                                         const cts_file_writer* writer,
                                         cts_file_offset start_offset,
                                         cts_transfer_cb callback, void* user,
                                         cts_transfer_id* out_transfer_id);

/* 取消一次拉取会话。终态以 callback 的 CTS_TRANSFER_CANCELLED 上报（恰好一次）。
 *
 * 线程：任意线程。
 * 错误：CTS_INVALID_ARGUMENT（没有这个会话）、CTS_NOT_RUNNING。
 */
CTS_API cts_status cts_node_cancel_transfer(cts_node* node,
                                            cts_transfer_id transfer_id);

/* ===========================================================================
 * 诊断与日志
 * =========================================================================== */

/* 取一份诊断快照。可从任意线程调用。
 * 用法与截断语义见 cts_diag_snapshot 的注释。node 为 NULL 时不做任何事。 */
CTS_API void cts_node_snapshot(const cts_node* node, cts_diag_snapshot* snapshot);

/* 接管日志。sink 为 NULL 表示关闭日志。可在 start 之前调用。
 *
 * 中间件只产出结构化字段，**不负责时间戳与文件滚动**——宿主已有自己的日志体系，
 * 两边格式不同会让一次故障要在两份日志里对时间。
 *
 * 线程：任意线程（内部原子替换函数表，不需要跟事件循环同步）。
 * user 原样传给 sink，中间件不解释、不释放。
 */
CTS_API void cts_node_set_log_sink(cts_node* node, cts_log_sink_fn sink,
                                   void* user, cts_log_level level);

CTS_END_DECLS
