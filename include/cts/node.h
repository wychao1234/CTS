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

/* ---------------------------------------------------------------------------
 * 空指针约定（对本头里所有函数成立，例外逐条注明）
 *
 * - `node` 为 NULL：
 *      - 返回 `cts_status` 的函数返回 `CTS_INVALID_ARGUMENT`；
 *      - 返回 void 的函数里，`cts_node_destroy` / `cts_node_shutdown` /
 *        `cts_node_snapshot` / `cts_node_set_log_sink` **是空操作**；
 *      - 返回查表值的函数返回安全值：`cts_node_id` / `cts_node_app_id` /
 *        `cts_node_pending_request_count` 返回 0，`cts_responder_valid` 返回 0。
 * - 其它入参指针为 NULL：返回 `CTS_INVALID_ARGUMENT`，除非该函数的注释写明
 *   「可为 NULL」。
 * - 出参指针为 NULL：返回 `CTS_INVALID_ARGUMENT`，除非写明「可为 NULL」。
 * - `cts_bytes` 的 `data == NULL`：合法，等价于空载荷（`size` 必须为 0，
 *   否则返回 `CTS_INVALID_ARGUMENT`）。
 *
 * 为什么写死：C 没有引用与异常，NULL 是唯一没被类型系统挡住的参数错误；不写死
 * 就会在一种实现里返回错误码，在另一种实现里直接段错误。
 * ------------------------------------------------------------------------- */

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
    uint8_t app_type;   /* 应用类型（**目的侧**注册 handler 时用的那个编号，1–15）。
                         * 注意它不是「源应用类型」——线上头里只有一个 app_type 字段，
                         * 语义就是「对端要调用哪个 handler」。 */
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
 * 而是返回 `CTS_NOT_RUNNING`。「永不复用」靠下面的位宽约定保证（实现必须照此）：
 *
 *     | 实例标识 12 位 | 槽位 16 位 | 序列 36 位 |
 *
 * - **实例标识**：进程内**单调递增**的计数器（最多 4096 个实例），**禁止**由
 *   `cts_node` 的地址或小序号派生（地址会被复用，旧 token 就会在新建实例上
 *   「撞上」一个无关请求）；
 * - **槽位**：pending 表的下标，数量 = 配置 `0x0009` 的 `pending_requests`（≤ 65535）；
 * - **序列**：每个槽位独立的 36 位计数器，**回绕时该槽位永久退役**（不再分配）。
 *
 * 为什么是 36 位而不是 32：总签发量 = 槽位数 × 2^序列位。按 256 个挂起槽位算，
 * 32 位只有 1.1×10^12 次（10k req/s 下 3.5 年就耗尽，耗尽后长轮询彻底失效）；
 * 36 位是 1.8×10^13 次（同速率下 57 年），在设备寿命内不必再考虑耗尽。
 *
 * **耗尽时的行为（写死，不留未定义）**：
 * - 实例标识 12 位用尽（同一进程第 4097 次成功 create）→ `cts_node_create` 返回
 *   `CTS_NO_MEMORY`，err_buffer 写明原因；
 * - 某槽位序列回绕 → 该槽位永久退役；所有槽位都退役后**视同满表**处理：新入站请求
 *   直接回 `RPC_RESPONSE(CTS_NO_MEMORY)` 并计 `cts_diag_snapshot.pending_full`；
 * - 挂起表满（`0x0009.pending_requests` 个槽位全占）→ 新入站请求直接回
 *   `RPC_RESPONSE(CTS_NO_MEMORY)`，并计 `cts_diag_snapshot.pending_full`。
 */
typedef uint64_t cts_responder;

/* 一次入站请求的来源信息与类型。
 *
 * 中间件已经从端到端头解析出这些字段，**应用不必再把身份写进载荷**——
 * 写在载荷里的身份谁都能伪造。 */
typedef struct cts_request_context {
    cts_peer source;    /* 发起方：source.node / source.app。注意这里**没有**应用类型，
                         * 线上头里只有一个 app_type，且它是目的侧的。 */
    uint8_t app_type;   /* 本次请求要调用的应用类型 = 本 handler 注册时的编号 */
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
 *   - CTS_NOT_RUNNING      token 曾有效但已失效：**已经应答过、已经放弃、请求超时、
 *                          实例已停机**，或 token 不属于这个实例。
 *   - CTS_INVALID_ARGUMENT node 为 NULL，或 `10 + 载荷` 超过到发起方的路径上限（见 02-线格式）。
 *   - CTS_NO_MEMORY        复制载荷时内存不足。
 * 注意：「重复应答」返回的是 CTS_NOT_RUNNING 而不是参数错误——凭据一旦用掉就作废，
 * 与「超时后迟到应答」是同一种局面，应用只需要一种处理分支。
 *
 * **凭据的寿命**是两个定时器里**先到的那个**：
 *   - 接收侧自己的入站超时：该链路 `0x0004 kind=3 request_timeout_ms`，缺省用
 *     `0x0009 inbound_request_timeout_ms`；到点中间件自行回 `RPC_RESPONSE(CTS_TIMEOUT)`
 *     并作废凭据；
 *   - 发起侧放弃：发起方 `timeout_ms` 到点后发 `RPC_CANCEL`，本端收到即作废凭据。
 *   线上头里没有超时字段，所以「以发起方为准」在协议上做不到——上面这条才是可实现的。
 * 应用慢到两者之一发生之后就只会拿到 CTS_NOT_RUNNING。
 */
CTS_API cts_status cts_responder_reply(cts_node* node, cts_responder responder,
                                       cts_bytes payload);

/* 放弃这次请求，调用方会收到 CTS_REJECTED。与 reply 相同的线程/错误语义。
 * reason 必须是**非 CTS_OK 的错误码**（传 CTS_OK 返回 CTS_INVALID_ARGUMENT）。
 * 业务层的错误码放载荷里，不要在这里传——线上的 REJECTED 状态只有一个字节。 */
CTS_API cts_status cts_responder_abandon(cts_node* node, cts_responder responder,
                                         cts_status reason);

/* 这个凭据是否仍可应答：仍可应答返回 1，否则返回 0。
 *
 * 线程：任意线程（不阻塞、不 Post）。
 * 注意：**只能当提示用**。它和真正调用 reply 之间存在时间窗，判据永远是 reply
 * 的返回值，不是这里的 0/1。提供它只是为了少写一次无效应答。
 * node 为 NULL 时返回 0（不返回错误码——本函数只有两种结果）。
 */
CTS_API uint8_t cts_responder_valid(const cts_node* node,
                                    cts_responder responder);

/* ===========================================================================
 * 实例生命周期
 * =========================================================================== */

/* 校验配置、按名字绑定适配器、组装实例。**不启动任何链路**。
 *
 * 线程：应用线程调用。不阻塞在链路上，但要读配置文件。
 *
 * 参数：
 * - config_path  本实例的二进制配置文件路径（如 /etc/cts/cts-1-1.bin）。非 NULL。
 * - adapters     **指向适配器结构体的指针数组**，长度为 adapter_count。
 *                数组本身只在本函数调用期间被读；中间件会**复制其中的指针**，
 *                所以数组可以在返回后立即释放。适配器结构体与其 self 则必须存活到
 *                cts_node_destroy 返回之后。
 *                `adapters == NULL` 只有在 `adapter_count == 0` 时合法（此时配置里
 *                也不能有链路，否则 C6 名字集合校验失败）。
 * - out_node     非 NULL；成功时写入新实例，失败时置 NULL。
 * - err_buffer / err_capacity  失败原因（UTF-8，NUL 结尾、必要时截断）。
 *                **可为 NULL / 0**——但启动失败时强烈建议给，否则现场只看到一个
 *                冷冰冰的失败码。
 *
 * 绑定规则：适配器与配置里的链路按名字绑定（`cts_adapter.name` 与配置的 `links[].name`），
 * 两边名字集合必须**双向相等**。少一个、多一个、重名、或缺必需成员，都返回
 * `CTS_CONFIG_ERROR` 并在 err_buffer 里说明是哪个名字/哪个成员。
 *
 * 主配置文件损坏时会尝试同目录下的 .bak，两份都坏才失败。
 *
 * 错误：CTS_CONFIG_ERROR（配置/绑定/适配器成员/校验失败）、
 *       CTS_INVALID_ARGUMENT（入参为 NULL）、CTS_NO_MEMORY。
 */
CTS_API cts_status cts_node_create(const char* config_path,
                                   const cts_adapter* const* adapters,
                                   size_t adapter_count,
                                   cts_node** out_node,
                                   char* err_buffer, size_t err_capacity);

/* 启动全部链路与事件循环。
 *
 * 调用顺序必须是 create → register_handler/set_log_sink → start。
 * 这样能保证第一个帧到达时 handler 与日志出口都已经在了；反过来先 start 再注册，
 * 中间会有一个「帧到了但没人接」的窗口。
 *
 * 线程：应用线程调用；阻塞到事件循环起来即返回（不等链路对端上线）。
 * 启动失败的语义：**要么全部链路启动成功，要么一个都没启动**——失败时中间件会对
 * 已 start 的适配器依次 stop 再返回，实例回到「未启动」状态（可修配置后重试 start，
 * 但配置是 create 时读的，实际做法是 destroy 后重建）。
 * 错误：CTS_CONFIG_ERROR（配置/链路启动失败）、CTS_INVALID_ARGUMENT（重复 start）、
 *       CTS_NO_MEMORY、CTS_NOT_RUNNING（实例已 shutdown）。
 */
CTS_API cts_status cts_node_start(cts_node* node);

/* 停止事件循环与全部链路。
 *
 * **阻塞直到事件循环线程退出**。返回后不会再有任何回调被调用：挂起的入站请求
 * 凭据全部失效（cts_responder_reply 返回 CTS_NOT_RUNNING），出站的
 * cts_node_call / cts_node_receive_file 回调以 CTS_NOT_RUNNING 收尾。
 *
 * **同时唤醒并终结所有阻塞在库内的同步调用**（call_sync / receive_file /
 * provide_resource / withdraw_resource / cancel / cancel_transfer）：它们立即返回
 * `CTS_NOT_RUNNING`。应用可以在此之后安全释放 cts_file_reader / cts_file_writer。
 *
 * 线程：应用线程调用。**不得在中间件回调内调用**（那是停自己所在的线程，会自死锁）。
 * 重复调用无害（幂等）；可对未启动的实例调用（空操作）。NULL 为空操作。
 */
CTS_API void cts_node_shutdown(cts_node* node);

/* 销毁实例。内部会先 shutdown。返回后 node 指针不可再用。
 *
 * 线程：应用线程调用。返回后**不得再有别的线程在库内**——应用负责 join 自己那些
 * 可能正在调用本实例接口的线程（shutdown 会让它们返回，但线程本身要由应用收掉）。
 *
 * **不释放适配器、reader、writer、日志 user**——它们归调用方。NULL 是空操作。
 */
CTS_API void cts_node_destroy(cts_node* node);

/* 本节点号（设备身份），来自配置。线程：任意线程（只读不可变）。 */
CTS_API uint8_t cts_node_id(const cts_node* node);

/* 本实例的应用号（设备内应用身份），来自配置。线程：任意线程（只读不可变）。 */
CTS_API uint8_t cts_node_app_id(const cts_node* node);

/* ===========================================================================
 * 请求/应答
 * =========================================================================== */

/* 注册应用类型处理函数。
 *
 * 线程：应用线程调用；必须在 cts_node_start 之前（start 之后返回 CTS_INVALID_ARGUMENT）。
 *
 * 参数 app_type 取 1–15（线格式里是 4 位）。内部类型（RPC_REQUEST /
 * RPC_RESPONSE / RPC_CANCEL / FILE_*）由中间件自己填写与消费，应用不参与，
 * 也无法注册。handler 为 NULL、同一 app_type 重复注册都返回 CTS_INVALID_ARGUMENT。
 * user 原样传给 handler，中间件不解释、不释放；它必须存活到该 handler 最后一次
 * 被调用之后（即 shutdown 返回或 destroy 返回之后）。
 */
CTS_API cts_status cts_node_register_handler(cts_node* node, uint8_t app_type,
                                             cts_request_handler handler,
                                             void* user);

/* 异步请求。回调在中间件线程执行，response 在回调返回后失效。
 *
 * 线程：应用线程调用。**不得在中间件回调内调用**（含 call_sync / receive_file）。
 *
 * 参数：
 * - target        目标：对端节点号/应用号/应用类型（见 cts_target）。peer.node 与
 *                 peer.app 为 0 非法。
 * - payload       请求载荷，**返回前被复制**，调用方不必保留。
 * - timeout_ms    本端等待上限（毫秒）。**0 表示用配置里的默认值**
 *                 （0x0009 的 `outbound_request_timeout_ms`）。
 * - callback      结果回调，**可为 NULL**（表示「发出即可，不要结果」，此时超时后
 *                 中间件会向对端发 RPC_CANCEL，应答被丢弃并计 stale_responses）。
 * - user          原样回传给 callback；可为 NULL。必须存活到 callback 返回。
 * - out_request_id  **可为 NULL**；非 NULL 时由本函数在返回前同步回填，
 *                 返回值是 CTS_OK 时它一定有效；用于 cts_node_cancel。
 *
 * **同步返回 vs 回调状态的分界（写死，不留解释空间）**：
 *
 *   | 情况                                          | 返回方式        | 是否调用 cb |
 *   |-----------------------------------------------|-----------------|-------------|
 *   | 参数非法（节点/应用号为 0、`10 + 载荷` 超本链路上限或路径消息上限）| CTS_INVALID_ARGUMENT | 不会 |
 *   | 实例未启动或已关闭                            | CTS_NOT_RUNNING | 不会        |
 *   | 转发表里没有目的节点                          | CTS_NO_ROUTE    | 不会        |
 *   | 请求表 / 号空间已满                           | CTS_NO_MEMORY   | 不会        |
 *   | 其余一切（超时、对端拒收、对端无此应用、链路失败…）| 经 cb 上报      | **会，且恰好一次** |
 *
 * 超时后中间件会向对端发 RPC_CANCEL，并要求接收侧丢弃无匹配请求号的迟到应答。
 * **但中间件不自动重试**——只有调用方知道重复执行是否有害。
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
 * 应答写入 response_out.data，实际长度写入 *out_response_len（可为 NULL）。
 * 若应答长度超过 response_out.size，返回 CTS_INVALID_ARGUMENT 且
 * ***out_response_len 被填成所需长度**——调用方据此扩容后重试即可，不必盲猜。
 * 注意 `out_response_len` 为 NULL 时拿不到所需长度，只能换更大的缓冲重试。
 *
 * **这是 `CTS_INVALID_ARGUMENT` 唯一一个「可重试」的用法**（见 status.h 的说明）：
 * 它是「缓冲不够」而非「调用方违约」。判据是 `*out_response_len > response_out.size`。
 *
 * 其余错误语义与 cts_node_call 的同步部分一致（CTS_NOT_RUNNING / CTS_NO_ROUTE /
 * CTS_NO_MEMORY / CTS_INVALID_ARGUMENT）；超时、对端拒收等以**返回值本身**上报，
 * 不经过回调。timeout_ms 的 0 语义同 cts_node_call。
 *
 * 注意：重试会重放同一次请求。非幂等消息的重放风险由应用负责。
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
 * 线程：任意线程。**不得在中间件回调内调用**（会阻塞等事件循环，自死锁）。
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
 * 线程：任意线程（读一个原子计数，不阻塞、不 Post）。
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
 * 线程：任意线程。**不得在中间件回调内调用**（会阻塞等事件循环，自死锁）。
 * 参数：reader 非 NULL，且 `cts_file_reader` 的必需成员必须提供（见 file_transfer.h）。
 *
 * 生命周期：reader 结构体及其 self 必须存活到 cts_node_withdraw_resource 返回
 * 或实例停机之后（取两者中更晚的）。
 *
 * 错误：CTS_INVALID_ARGUMENT（resource_id 为 0、reader 成员缺失、重复登记）、
 *       CTS_NOT_RUNNING。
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
 * 线程：任意线程。**不得在中间件回调内调用**（会阻塞等事件循环，自死锁）。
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
 * start_offset 是「应用自己持久化的断点」，**可以是任意字节偏移**：块大小由对端
 * 决定、只在 FILE_OPEN_ACK 里回来（而且可能每次不同），所以要求应用先对齐是做不到的。
 * 对端的处理方式是**把起点向下取整到本次 block_size 的整数倍**，并把这个实际起点
 * 放回 FILE_OPEN_ACK；写入与 CRC 都以实际起点为准。
 * **断点怎么更新**：RUNNING 期的 `progress.offset` 只是「已写入 writer 的偏移」，
 * **不代表已落盘**，不能拿它当断点；断点只在终态 `CTS_TRANSFER_DONE` 之后用当时的
 * `progress.offset` 持久化，除非应用自己保证 `write_at` 的数据已落盘。
 * **对端的资源版本**通过 `progress.resource_version` 交给应用——那是接收侧拿到版本号
 * 的唯一途径，续传时原样回传给下次调用的 `expected_version`。
 *
 * 本函数同步返回的只有参数错误与容量不足两类。
 *
 * 生命周期：writer 结构体及其 self 必须存活到 callback 收到终态**且该回调返回之后**。
 * 中间件在**事件循环线程**上调用 writer->write_at，实现必须保证单次调用 200 µs
 * 内返回（见 06-资源预算「文件 I/O 时间约束」）；`writer->finalize` 是**异步完成式**
 * （立即返回，完成后调 done），因此慢盘不会卡住事件循环，中间件按
 * `0x0009 finalize_timeout_ms`（默认 30 s）兜底。
 *
 * 线程：应用线程调用。**不得在中间件回调内调用**。
 * 参数：writer 非 NULL，且 `cts_file_writer` 的必需成员必须提供；callback 非 NULL
 *       （一次拉取必须有终态出口）；out_transfer_id **可为 NULL**。
 * 错误：CTS_INVALID_ARGUMENT / CTS_NOT_RUNNING / CTS_NO_ROUTE / CTS_NO_MEMORY。
 *
 * 传 target 是因为对端是 (节点号, 应用号)；`target.app_type` 在这里**不使用**
 * （FILE_* 是内部类型，线上 app_type 恒填 0），填 0 即可。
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
 * 线程：任意线程。**不得在中间件回调内调用**（会阻塞等事件循环，自死锁）。
 * 错误：CTS_INVALID_ARGUMENT（没有这个会话）、CTS_NOT_RUNNING。
 */
CTS_API cts_status cts_node_cancel_transfer(cts_node* node,
                                            cts_transfer_id transfer_id);

/* ===========================================================================
 * 诊断与日志
 * =========================================================================== */

/* 取一份诊断快照。可从任意线程调用（读原子计数器 + 双缓冲快照，不阻塞、不 Post）。
 *
 * node 为 NULL 或 snapshot 为 NULL 时**什么都不做**（本函数返回 void，不失败）。
 * 用法与截断语义见 cts_diag_snapshot 的注释。 */
CTS_API void cts_node_snapshot(const cts_node* node, cts_diag_snapshot* snapshot);

/* 接管日志。sink 为 NULL 表示关闭日志。可在 start 之前调用。
 *
 * 中间件只产出结构化字段，**不负责时间戳与文件滚动**——宿主已有自己的日志体系，
 * 两边格式不同会让一次故障要在两份日志里对时间。
 *
 * 线程：任意线程（内部原子替换函数表，不需要跟事件循环同步）。
 * 所有权与存活期（**最容易踩的一条**）：
 *   - sink 与 user 归调用方，中间件不释放；
 *   - 它们必须存活到**下一次 cts_node_set_log_sink 返回**或 cts_node_destroy 返回
 *     （取更早的那个界限）；
 *   - 替换是原子的：本函数返回后，中间件不会再**开始**一次旧 sink 的调用；
 *     已经在途的那一次调用最多再执行完当前这条记录；
 *   - 因此若要释放旧 user：先 set 新 sink（或 NULL），再释放旧的。
 */
CTS_API void cts_node_set_log_sink(cts_node* node, cts_log_sink_fn sink,
                                   void* user, cts_log_level level);

CTS_END_DECLS
