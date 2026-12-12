#pragma once

#include <stddef.h>
#include <stdint.h>

#include "cts/bytes.h"
#include "cts/export.h"
#include "cts/status.h"

CTS_BEGIN_DECLS

/* 这三个 typedef 不提供类型保护（C 的 typedef 不产生新类型），只提供可读性：
 * 看到 cts_resource_id 就知道这是资源标识而不是随便一个 uint32_t。 */
typedef uint32_t cts_resource_id;   /* 资源的稳定标识，协议里的续传/定位/并发都靠它，与文件名无关 */
typedef uint64_t cts_file_offset;   /* 文件偏移（字节） */
typedef uint32_t cts_transfer_id;   /* 一次拉取会话的本地标识 */

/* ---------------------------------------------------------------------------
 * 发送侧数据源（拉模型的「源」）
 *
 * 中间件**不碰文件系统**（ADR-0002 的连带决定），供数全部经由这张函数表。
 *
 * 生命周期：结构体与其 self 必须存活到 cts_node_withdraw_resource 返回或实例停机之后。
 * 中间件只保存指针，不复制（复制毫无意义——数据在 self 里）。
 *
 * 线程：除特别说明外，所有成员**在中间件线程上执行**，不得阻塞、不得重入中间件。
 * 错误语义：返回非 CTS_OK 会让该次传输以 (CTS_TRANSFER_FAILED, 该状态) 收尾。
 */
typedef struct cts_file_reader {
    /* 实现方自己的上下文，原样回传给下面每个成员。可为 NULL。 */
    void* self;

    /* 资源总长度（字节）。返回后不会再变——中途变长变短是调用方违约。 */
    uint64_t (*resource_size)(void* self);

    /* 资源版本，用于续传时校验对端是否为同一版本。
     * **可为 NULL**，等价于恒返回 0（表示「不做版本化」）。 */
    uint32_t (*version)(void* self);

    /* 从 offset 读最多 out.size 字节，实际读到的字节数写入 *read_len。
     * 返回 CTS_OK 且 *read_len == 0 表示已到末尾。
     * 中间件不保证在中间件线程以外调用它；实现应能承受 offset 任意跳跃（重传块）。 */
    cts_status (*read_at)(void* self, uint64_t offset, cts_mut_bytes out,
                          size_t* read_len);
} cts_file_reader;

/* ---------------------------------------------------------------------------
 * 接收侧目的地
 *
 * 生命周期：结构体与其 self 必须存活到 cts_transfer_cb 收到终态**且该回调返回之后**。
 *
 * 线程：所有成员在中间件线程上执行。**write_at 必须保证单次调用 200 µs 内返回**
 * （见 06-资源预算「文件 I/O 时间约束」）；需要慢速落盘的实现在这里只做入队。
 *
 * 错误语义：write_at 返回非 CTS_OK 会让传输以 (CTS_TRANSFER_FAILED, 该状态) 收尾；
 * finalize 失败则终态为 (CTS_TRANSFER_FAILED, CTS_IO)。
 */
typedef struct cts_file_writer {
    void* self;

    cts_status (*write_at)(void* self, uint64_t offset, cts_bytes data);

    /* 整份校验通过后调用一次。实现应在此处把临时数据落定（rename/fsync 之类）。
     * **允许毫秒到秒级**，不受 write_at 的 200 µs 约束；有独立超时（默认 30 s）。 */
    cts_status (*finalize)(void* self);

    /* 传输失败或取消时调用。实现应丢弃已写入的临时数据。
     * **恰好调用一次**的规则与 finalize 相同：两者互斥，各自最多一次。 */
    void (*abort)(void* self);
} cts_file_writer;

/* 传输状态。**取值已冻结**（进日志与测试断言）。用 uint8_t 的理由同 cts_status。 */
typedef uint8_t cts_transfer_state;

enum {
    CTS_TRANSFER_RUNNING = 0,
    CTS_TRANSFER_DONE = 1,
    CTS_TRANSFER_FAILED = 2,
    CTS_TRANSFER_CANCELLED = 3,
};

typedef struct cts_transfer_progress {
    uint64_t offset;   /* 已确认落定的字节数 */
    uint64_t total;    /* 目标总字节数（对端在 FILE_OPEN_ACK 里给的） */
} cts_transfer_progress;

/* 传输进度与终态回调。
 *
 * 线程：**在中间件线程上执行**，不得阻塞、不得重入中间件。
 * 次数契约：**终态（DONE / FAILED / CANCELLED）恰好一次；进度（RUNNING）0..N 次**。
 * 应用只能在终态回调**返回之后**释放 cts_file_writer。
 * 所有权：progress 指向中间件内部存储，只在本次调用期间有效。
 */
typedef void (*cts_transfer_cb)(void* user, cts_transfer_id transfer_id,
                                cts_transfer_state state, cts_status status,
                                const cts_transfer_progress* progress);

CTS_END_DECLS
