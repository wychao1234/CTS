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

/* ---------------------------------------------------------------------------
 * 接收侧目的地
 *
 * 生命周期：结构体与其 self 必须存活到 cts_transfer_cb 收到终态**且该回调返回之后**。
 *
 * 线程：所有成员在中间件线程上执行，不得阻塞、不得重入中间件、
 * 不得调用任何公共 cts_* 接口。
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

    /* 【必需】整份校验通过后调用一次。实现应在此处把临时数据落定（rename/fsync 之类）。
     * **允许毫秒到秒级**，不受 write_at 的 200 µs 约束；有独立超时
     * （配置 0x0009 的 finalize_timeout_ms，默认 30 s）。
     * 返回失败则终态为 (CTS_TRANSFER_FAILED, CTS_IO)。 */
    cts_status (*finalize)(void* self);

    /* 【可为 NULL，等价于「什么都不做」】传输失败或取消时调用。实现应丢弃已写入的
     * 临时数据。
     * 与 finalize 互斥：**各自最多调用一次**，且不会在一次传输里都出现。 */
    void (*abort)(void* self);
} cts_file_writer;

/* 传输状态。**取值已冻结**（进日志与测试断言）。用 uint8_t 的理由同 cts_status。 */
typedef uint8_t cts_transfer_state;

enum {
    CTS_TRANSFER_RUNNING = 0,   /* 进度：已落定字节数推进了。0..N 次 */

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
    uint64_t offset;   /* 已确认落定的字节数 */
    uint64_t total;    /* 目标总字节数（对端在 FILE_OPEN_ACK 里给的） */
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
