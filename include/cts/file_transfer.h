#pragma once

#include <stddef.h>
#include <stdint.h>

#include "cts/bytes.h"
#include "cts/export.h"
#include "cts/status.h"

CTS_BEGIN_DECLS

/* 这三个 typedef 不提供类型保护（C 的 typedef 不产生新类型），只提供可读性：
 * 看到 cts_resource_id 就知道这是资源标识而不是随便一个 uint32_t。 */
typedef uint32_t cts_resource_id;   /* 资源的稳定标识，协议里的续传/定位/并发都靠它，与文件名无关；0 非法 */
typedef uint64_t cts_file_offset;   /* 文件偏移（字节） */
typedef uint32_t cts_transfer_id;   /* 一次拉取会话的本地标识 */

/* ---------------------------------------------------------------------------
 * 发送侧数据源（拉模型的「源」）
 *
 * 中间件**不碰文件系统**（ADR-0002 的连带决定），供数全部经由这张函数表。
 *
 * 生命周期：结构体与其 self 必须存活到 cts_node_withdraw_resource 返回或实例停机之后
 * （取两者中更晚的）。中间件只保存指针，不复制（复制毫无意义——数据在 self 里）。
 *
 * 线程：所有成员**在中间件线程上执行**，不得阻塞、不得重入中间件、
 * 不得调用任何公共 cts_* 接口（含同步接口，会自死锁）。
 * 错误语义：返回非 CTS_OK 会让该次传输以 (CTS_TRANSFER_FAILED, 该状态) 收尾。
 *
 * 缺失处理：`cts_node_provide_resource` 会检查必需成员是否为空，缺失返回
 * CTS_INVALID_ARGUMENT（不会等到传输中途才崩）。
 * ------------------------------------------------------------------------- */
typedef struct cts_file_reader {
    /* 实现方自己的上下文，原样回传给下面每个成员。**可为 NULL**（不需要上下文时）。 */
    void* self;

    /* 【必需】资源总长度（字节）。返回后不会再变——中途变长变短是调用方违约。
     * 线程：中间件线程；不得阻塞。 */
    uint64_t (*resource_size)(void* self);

    /* 【可为 NULL，等价于恒返回 0（表示「不做版本化」）】
     * 资源版本，用于续传时校验对端是否为同一版本。 */
    uint32_t (*version)(void* self);

    /* 【必需】从 offset 读最多 out.size 字节，实际读到的字节数写入 *read_len。
     * 返回 CTS_OK 且 *read_len == 0 表示已到末尾。
     *
     * 线程：中间件线程。**单次调用必须在 200 µs 内返回**（见 06-资源预算
     * 「文件 I/O 时间约束」）——慢速存储必须先入队，由实现自己的线程落盘。
     * 中间件不保证按顺序调用；实现应能承受 offset 任意跳跃（块重传）。 */
    cts_status (*read_at)(void* self, uint64_t offset, cts_mut_bytes out,
                          size_t* read_len);
} cts_file_reader;

/* 落定完成的回调（配合 cts_file_writer.finalize）。
 *
 * 线程：**可从任意线程调用**；中间件负责把它转投到自己的事件循环，因此
 * cts_transfer_cb 仍然只会在中间件线程上被回调。
 * 次数：每个 finalize 只认第一次调用；之后再调用被忽略。
 * 所有权：不传任何指针，无需复制。
 * 错误语义：status 就是 finalize 的结果，非 CTS_OK 会让传输以
 * (CTS_TRANSFER_FAILED, 该状态) 收尾。 */
typedef void (*cts_finalize_done)(void* user, cts_status status);

/* ---------------------------------------------------------------------------
 * 接收侧目的地
 *
 * 生命周期：结构体与其 self 必须存活到 cts_transfer_cb 收到终态**且该回调返回之后**。
 *
 * 线程：所有成员在中间件线程上执行，不得阻塞、不得重入中间件、
 * 不得调用任何公共 cts_* 接口（唯一例外是 finalize 的完成回调规定可从任意线程调，
 * 见下）。
 *
 * 缺失处理：`cts_node_receive_file` 会检查必需成员是否为空，缺失返回
 * CTS_INVALID_ARGUMENT。
 * ------------------------------------------------------------------------- */
typedef struct cts_file_writer {
    /* 实现方自己的上下文。**可为 NULL**。 */
    void* self;

    /* 【必需】写一块数据。
     *
     * 线程：中间件线程。**单次调用必须在 200 µs 内返回**（见 06-资源预算）；
     * 需要慢速落盘的实现在这里只做入队。
     * 错误：返回非 CTS_OK 会让传输以 (CTS_TRANSFER_FAILED, 该状态) 收尾。 */
    cts_status (*write_at)(void* self, uint64_t offset, cts_bytes data);

    /* 【必需】请求把已写入的临时数据落定（rename / fsync / 刷缓存）。
     *
     * **异步完成式**：本函数必须立即返回（不得等落盘完成），落定完成后调用
     * `done(user, status)`——可从实现自己的线程调。这是刻意的：一块慢盘的 fsync
     * 可以有秒级，而它发生在事件循环线程上；同步等就把整条事件循环（所有链路的
     * 收发、所有定时器）一起卡住。中间件在收到完成通知前不回 FILE_COMPLETE_ACK，
     * 对端按 COMPLETE 阶段预算重发（见 04-文件传输协议）。
     *
     * 超时：超过配置 0x0009 的 `finalize_timeout_ms`（默认 30000）仍未调用 done，
     * 中间件按失败处理：终态 (CTS_TRANSFER_FAILED, CTS_IO)，并调用 abort。
     *
     * 返回非 CTS_OK 表示「已经失败，别再等完成回调」——终态同样是
     * (CTS_TRANSFER_FAILED, 该状态)。
     * user 原样回传给 done，中间件不解释、不释放。 */
    cts_status (*finalize)(void* self, cts_finalize_done done, void* user);

    /* 【可为 NULL，等价于「什么都不做」】传输失败或取消时调用，用于丢弃已写入的
     * 临时数据（也可能用于关闭文件句柄）。
     *
     * **调用时机**（写死，避免重复释放与悬空）：
     *   - 成功路径：write_at×N → finalize → done(CTS_OK) → 终态 DONE；
     *     **不会再调用 abort**（finalize 已接管落定与清理）。
     *   - 失败路径：write_at 失败 / finalize 立即返回失败 / done 报错 / finalize 超时
     *     → **调用 abort 一次** → 终态 FAILED。也就是说 **abort 可能在 finalize 之后
     *     被调用**——实现必须容忍「finalize 已调用过之后再收到一次 abort」
     *     （例如把清理做成幂等：指针判空、关闭后置空）。
     *   - 取消路径：abort 一次。
     * abort 本身不返回状态：清理失败没有补救动作，只能打日志。 */
    void (*abort)(void* self);
} cts_file_writer;

/* 传输状态。**取值已冻结**（进日志与测试断言）。用 uint8_t 的理由同 cts_status。 */
typedef uint8_t cts_transfer_state;

enum {
    CTS_TRANSFER_RUNNING = 0,   /* 进度：已写入 writer 的字节数推进了（不代表已落盘）。0..N 次 */

    /* 终态：全部数据已写入且 finalize 成功。**必须等价于「已落定」**——
     * 若 finalize 之前就报 DONE，续传会静默跳过未落盘区间。 */
    CTS_TRANSFER_DONE = 1,

    /* 终态：失败。具体原因看 status（IO / CHECKSUM / VERSION_MISMATCH /
     * INVALID_ARGUMENT / TIMEOUT / REJECTED / NOT_RUNNING）。应用据此决定重来还是放弃。 */
    CTS_TRANSFER_FAILED = 2,

    /* 终态：被本端取消（cts_node_cancel_transfer）。应用应丢弃已写数据。 */
    CTS_TRANSFER_CANCELLED = 3,
};

typedef struct cts_transfer_progress {
    /* 已写入 writer 的**绝对文件偏移**。
     * **不代表已落盘**：数据可能还在 writer 的内存缓冲里，要等 finalize 完成才算落定。
     * 因此应用**不要把 RUNNING 的 offset 当断点持久化**——断电后会续传到一个没落盘的
     * 位置，整份 CRC 也救不回来。断点在收到 DONE 之后持久化，或由应用自己保证
     * write_at 数据已持久化（见 04-文件传输协议）。 */
    uint64_t offset;

    /* 目标总字节数（对端在 FILE_OPEN_ACK 里给的）。 */
    uint64_t total;

    /* 对端的资源版本（FILE_OPEN_ACK 里给的 `resource_version`；对端不做版本化时为 0）。
     *
     * **这是应用唯一能拿到版本号的途径**：`cts_node_receive_file` 的 `expected_version`
     * 是入参，`cts_file_reader.version` 是发送侧的实现细节，都不经过接收侧应用。
     * 应用要把「本文件已到哪一版」持久化，就得在终态或首个 RUNNING 回调里把它存下来，
     * 下次续传原样传给 `expected_version`——否则每次都要从 0 开始。 */
    uint32_t resource_version;
} cts_transfer_progress;

/* 传输进度与终态回调。
 *
 * 线程：**在中间件线程上执行**，不得阻塞、不得重入中间件、
 * **不得调用任何同步接口**（会自死锁）。
 * 次数契约：**终态（DONE / FAILED / CANCELLED）恰好一次；进度（RUNNING）0..N 次**。
 * 应用只能在终态回调**返回之后**释放 cts_file_writer。
 * 所有权：progress 指向中间件内部存储，只在本次调用期间有效。
 * **progress 永不为 NULL**：即使在 FILE_OPEN_ACK 之前就失败，也会给
 * `{offset=0, total=0}`，应用可以无条件解引用。
 */
typedef void (*cts_transfer_cb)(void* user, cts_transfer_id transfer_id,
                                cts_transfer_state state, cts_status status,
                                const cts_transfer_progress* progress);

CTS_END_DECLS
