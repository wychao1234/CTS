#pragma once

#include <stdint.h>

#include "cts/export.h"

CTS_BEGIN_DECLS

/* 所有对外接口都返回它。库不走异常，也不返回 -1 或布尔值表示失败——
 * 因为「失败」不是一个状态，而是一组需要不同处置的状态。
 *
 * **为什么不写 `typedef enum {...} cts_status`**：C 里 enum 的兼容整型由实现决定
 * （GCC 加 `-fshort-enums` 就变成 1 字节），而库与应用的编译选项不由同一个人掌握。
 * 固化成 `uint8_t` 后，这个 ABI 问题不存在。取值仍是匿名 enum 提供的编译期常量，
 * `switch` 与常量折叠都不受影响。
 *
 * **取值已冻结**：这些数字要进线格式的状态码字段、诊断日志与测试断言，隐式递增
 * 意味着以后插入一个值就会改变在役设备的解释。
 *
 * 每个值都注明「谁产生、调用方该怎么做」，因为重试策略由它决定。
 */
typedef uint8_t cts_status;

enum {
    /* 成功。生产者：任何接口；调用方：继续。 */
    CTS_OK = 0,

    /* 等应答超时。对端可能没收到，也可能收到但没应答——两者本端分不清。
     * 调用方：**不要自动重试非幂等请求**，先确认对端存活（看对端诊断快照）。 */
    CTS_TIMEOUT = 1,

    /* 本端转发表里没有目的节点的路径。
     * 调用方：重试无用，这是配置问题。 */
    CTS_NO_ROUTE = 2,

    /* 目的节点存在，但它上面没有该应用号的实例。
     * 调用方：重试无用，检查对方是否启动了对应应用。 */
    CTS_NO_SUCH_APP = 3,

    /* 本端无法发出：链路未就绪、适配器报告不可用。
     * 调用方：链路恢复后可重试。 */
    CTS_UNREACHABLE = 4,

    /* 目的端明确拒绝（对端 handler 返回非 CTS_OK，或应用层业务拒绝）。
     * 调用方：按业务语义处理，中间件不判断可重试性。 */
    CTS_REJECTED = 5,

    /* 参数非法：节点号/应用号为 0、载荷超过本链路上限或路径上限、长度字段越界、
     * 必需的 NULL 参数、reader/writer 必需成员为空。
     * 调用方：这是调用方违约，重试无用。
     *
     * **唯一的例外**：`cts_node_call_sync` 用这个码表示「输出缓冲不够」，并把所需
     * 长度回填进 `*out_response_len`，调用方扩容后重试。判别式是
     * `*out_response_len > response_out.size`。这是全套接口里唯一一处「同码不同
     * 处置」的地方，刻意保留而不新增状态值——新增一个值就要改线格式无关的测试矩阵。 */
    CTS_INVALID_ARGUMENT = 6,

    /* 本端容量不足：重组缓冲满、请求表满、文件会话满。
     * 调用方：稍后重试可能成功。 */
    CTS_NO_MEMORY = 7,

    /* 实例未启动或已关闭。
     * 调用方：检查自己的 Start/Shutdown 调用顺序；这之后不应再发请求。
     * 阻塞中的同步调用在 shutdown 时也以它收尾。 */
    CTS_NOT_RUNNING = 8,

    /* 被本端主动取消（cts_node_cancel / cts_node_cancel_transfer）。
     * 调用方：请求已确定不会完成，可安全丢弃本地状态。 */
    CTS_CANCELLED = 9,

    /* 文件整份校验失败（整份 CRC 与对端声明的不符）。
     * 调用方：从 start_offset = 0 重来。 */
    CTS_CHECKSUM = 10,

    /* 文件读写失败，由应用实现的 cts_file_reader / cts_file_writer 报告。
     * 调用方：按自己的存储错误处理，中间件不重试。 */
    CTS_IO = 11,

    /* 发送队列暂时满（适配器返回 EAGAIN）。
     * **与 CTS_UNREACHABLE 区分**：这里链路是好的，只是这一刻发不出去。
     * 调用方：中间件内部会重试；这个码只在「重试用尽」时才对外可见，此时稍后重发。 */
    CTS_WOULD_BLOCK = 12,

    /* 配置加载或启动校验失败（运行期的 C1/C2/C4–C8/C10/C11/C13/C14，见 05-配置格式；
     * C3/C9/C12 在生成器侧做，不是运行期错误）。
     * 调用方：具体原因在 cts_node_create 的 err_buffer 里，不要只看这个码。 */
    CTS_CONFIG_ERROR = 13,

    /* 版本不符：**文件资源版本与断点不匹配**（对端在 FILE_OPEN_ACK 里回的就是这个码）。
     * 注意线格式版本未知不走这里——那条路径对端版本未知、回什么格式都可能解不了，
     * 只能计 `bad_version` 并丢弃（见 02-线格式）。
     * 调用方：必须从 `start_offset = 0` 重来。 */
    CTS_VERSION_MISMATCH = 14,

    /* 对端没有登记该 resource_id（FILE_OPEN 指向不存在或已撤销的资源）。
     * 调用方：重试无用，先确认对方调用过 cts_node_provide_resource。 */
    CTS_RESOURCE_NOT_FOUND = 15,
};

/* 状态的稳定短名（英文，给日志与错误信息用），如 "timeout"。
 *
 * 线程：任意线程。
 * 所有权：返回指向静态字符串的指针，永不释放，调用方不得修改。
 * 错误：任何 uint8_t 输入都有返回值（未知值返回 "unknown"），不会返回 NULL。
 */
CTS_API const char* cts_status_str(cts_status status);

CTS_END_DECLS
