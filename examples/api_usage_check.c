/* 用途：验证公共 API 的形状是否真能写出来。只做语法与类型检查，不链接。
 *
 * 注意：**这是形状验证，不是使用示范**。它故意省略了线程同步（g_pending 真实
 * 代码必须加锁）与绝大部分错误处理，真实集成请参考 08-交付与 ABI 的集成文档。
 *
 * 编译：gcc -std=c11 -Wall -Wextra -Wpedantic -fsyntax-only -Iinclude \
 *          examples/api_usage_check.c
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cts/node.h"

/* ---------------------------------------------------------------------------
 * 最简适配器：本机回环
 * ------------------------------------------------------------------------- */

typedef struct loopback_adapter {
    cts_link_caps caps;
    cts_link_id link;
    const cts_receive_sink* sink;
} loopback_adapter;

static loopback_adapter g_loopback = {
    {1400, 65536}, 0, NULL,
};

static const char* loopback_name(void* self) {
    (void)self;
    return "loop-a"; /* 必须等于配置里 links[].name（示例配置的那条回环链路） */
}

static const cts_link_caps* loopback_capabilities(void* self) {
    loopback_adapter* adapter = (loopback_adapter*)self;
    return &adapter->caps;
}

static cts_status loopback_configure(void* self, cts_link_id link,
                                     uint8_t node_id, uint8_t app_id,
                                     cts_bytes params) {
    loopback_adapter* adapter = (loopback_adapter*)self;
    (void)node_id; /* 真实实现用它派生 bind 的 unix:///run/cts/<node>-<app>.sock */
    (void)app_id;
    (void)params; /* 回环链路 params 为 0 字节 */
    adapter->link = link;
    return CTS_OK;
}

static int loopback_wake_fd(void* self) {
    (void)self;
    return -1; /* 没有可轮询的描述符：退化为定时器 drain */
}

static cts_status loopback_start(void* self, cts_link_id link,
                                 const cts_receive_sink* sink) {
    loopback_adapter* adapter = (loopback_adapter*)self;
    adapter->link = link;
    adapter->sink = sink;
    return CTS_OK;
}

static void loopback_stop(void* self) {
    loopback_adapter* adapter = (loopback_adapter*)self;
    adapter->sink = NULL;
}

static size_t loopback_drain(void* self, size_t max_frames) {
    (void)self;
    (void)max_frames;
    return 0; /* 本形状验证不真收帧 */
}

static cts_status loopback_send(void* self, const cts_link_addr* dst,
                                const cts_link_frame* frame) {
    (void)self;
    (void)dst;
    (void)frame;
    return CTS_OK;
}

static void loopback_stats(void* self, cts_link_stats* out) {
    (void)self;
    /* 必须填满全部字段（含 up），中间件不预填默认值。 */
    memset(out, 0, sizeof(*out));
    out->up = 1;
}

static const cts_adapter g_loopback_vtable = {
    .self = &g_loopback,
    .type = CTS_LINK_TYPE_LOOPBACK, /* 必填：中间件用它和配置的 type 比对 */
    .name = loopback_name,
    .capabilities = loopback_capabilities,
    .configure = loopback_configure,
    .wake_fd = loopback_wake_fd,
    .start = loopback_start,
    .stop = loopback_stop,
    .drain = loopback_drain,
    .send = loopback_send,
    .stats = loopback_stats,
};

/* ---------------------------------------------------------------------------
 * 文件读取者：内存缓冲
 * ------------------------------------------------------------------------- */

typedef struct memory_reader {
    const uint8_t* data;
    size_t size;
} memory_reader;

static memory_reader g_reader_data = {NULL, 0};

static uint64_t reader_size(void* self) {
    const memory_reader* reader = (const memory_reader*)self;
    return reader->size;
}

static uint32_t reader_version(void* self) {
    (void)self;
    return 1;
}

static cts_status reader_read_at(void* self, uint64_t offset,
                                 cts_mut_bytes out, size_t* read_len) {
    const memory_reader* reader = (const memory_reader*)self;
    size_t remain;
    size_t n;

    if (offset >= reader->size) {
        *read_len = 0;
        return CTS_OK;
    }
    remain = reader->size - (size_t)offset;
    n = remain < out.size ? remain : out.size;
    memcpy(out.data, reader->data + offset, n);
    *read_len = n;
    return CTS_OK;
}

static const cts_file_reader g_reader_vtable = {
    .self = &g_reader_data,
    .resource_size = reader_size,
    .version = reader_version,
    .read_at = reader_read_at,
};

/* ---------------------------------------------------------------------------
 * 文件写入者：内存缓冲
 * ------------------------------------------------------------------------- */

typedef struct memory_writer {
    uint8_t buffer[8192];
} memory_writer;

static memory_writer g_writer_data;

static cts_status writer_write_at(void* self, uint64_t offset, cts_bytes data) {
    memory_writer* writer = (memory_writer*)self;

    if (offset > sizeof(writer->buffer) ||
        data.size > sizeof(writer->buffer) - (size_t)offset) {
        return CTS_INVALID_ARGUMENT;
    }
    if (data.size != 0) {
        memcpy(writer->buffer + offset, data.data, data.size);
    }
    return CTS_OK;
}

static cts_status writer_finalize(void* self, cts_finalize_done done,
                                  void* user) {
    (void)self;
    /* 异步完成式：这里没活可干，直接回调成功。
     * 真实实现应把落盘任务丢给自己的线程，落定后再 done(user, status)——
     * 绝不能在事件循环线程上等 fsync。 */
    done(user, CTS_OK);
    return CTS_OK;
}

static void writer_abort(void* self) {
    (void)self; /* 真实实现应丢弃临时数据 */
}

static const cts_file_writer g_writer_vtable = {
    .self = &g_writer_data,
    .write_at = writer_write_at,
    .finalize = writer_finalize,
    .abort = writer_abort,
};

/* ---------------------------------------------------------------------------
 * 长轮询：把凭据存起来，稍后再应答
 * ------------------------------------------------------------------------- */

#define kPendingMax 8

static cts_responder g_pending[kPendingMax];
static size_t g_pending_count = 0;

static cts_status on_query_task(void* user, const cts_request_context* context,
                                cts_bytes request, cts_responder responder) {
    (void)user;
    (void)request;
    printf("来自节点 %u 应用 %u 的请求（req=%u，类型=%u）\n", context->source.node,
           context->source.app, context->request_id, context->app_type);

    if (g_pending_count >= kPendingMax) {
        return CTS_REJECTED; /* 中间件会把 responder 置为失效 */
    }
    /* 暂不应答，等真有任务时再 reply。responder 是值，随便存。 */
    g_pending[g_pending_count++] = responder;
    return CTS_OK;
}

static void on_response(void* user, cts_status status, cts_bytes response) {
    (void)user;
    printf("应答: %s，%zu 字节\n", cts_status_str(status), response.size);
}

static void on_transfer(void* user, cts_transfer_id transfer_id,
                        cts_transfer_state state, cts_status status,
                        const cts_transfer_progress* progress) {
    (void)user; /* progress 永不为 NULL，可无条件解引用 */
    printf("传输 %u: state=%u status=%s %llu/%llu\n", transfer_id,
           (unsigned)state, cts_status_str(status),
           (unsigned long long)progress->offset,
           (unsigned long long)progress->total);
}

static void on_log(void* user, const cts_log_record* record) {
    (void)user;
    /* message 不是 NUL 结尾，必须用 message_len。 */
    printf("日志[%u] %s: %.*s\n", (unsigned)record->level, record->module,
           (int)record->message_len, record->message);
}

/* ------------------------------------------------------------------------- */

int main(void) {
    static const char kConfigPath[] = "/etc/cts/cts-1-1.bin";
    static const char kQuery[] = "{\"node\":1,\"ver\":\"1.0\"}";
    const cts_adapter* adapters[1];

    cts_node* node = NULL;
    cts_status status;
    char error[256];

    adapters[0] = &g_loopback_vtable;
    /* 一条链路一个适配器实例（adapter.h 的 1:1 规则）。真实配置里有 N 条链路就要
     * 注册 N 个；这里只演示一条回环链路。 */

    status = cts_node_create(kConfigPath, adapters, 1, &node, error, sizeof(error));
    if (status != CTS_OK) {
        printf("创建实例失败: %s (%s)\n", cts_status_str(status), error);
        return 1;
    }

    /* 先注册，再启动——这样第一个帧到达时 handler 一定已经在了。 */
    status = cts_node_register_handler(node, /*app_type=*/1, on_query_task,
                                       /*user=*/NULL);
    if (status != CTS_OK) {
        printf("注册 handler 失败: %s\n", cts_status_str(status));
        cts_node_destroy(node);
        return 1;
    }
    cts_node_set_log_sink(node, on_log, /*user=*/NULL, CTS_LOG_INFO);
    status = cts_node_start(node);
    if (status != CTS_OK) {
        printf("启动失败: %s\n", cts_status_str(status));
        cts_node_destroy(node);
        return 1;
    }

    /* 供别人来拉取的一个资源（拉模型：发送方只登记，不主动推） */
    status = cts_node_provide_resource(node, /*resource_id=*/1u, &g_reader_vtable);
    if (status != CTS_OK) {
        printf("登记资源失败: %s\n", cts_status_str(status));
    }
    printf("本实例：节点 %u 应用 %u\n", cts_node_id(node), cts_node_app_id(node));

    /* 对端：节点 1 上的应用 2，应用类型 1 */
    {
        const cts_target target = {{1, 2}, 1};

        /* 同步调用 */
        {
            uint8_t buffer[4096];
            size_t received = 0;
            const cts_mut_bytes response_out = {buffer, sizeof(buffer)};
            const cts_bytes request = {(const uint8_t*)kQuery, sizeof(kQuery) - 1};

            status = cts_node_call_sync(node, target, request,
                                        /*timeout_ms=*/30000, response_out,
                                        &received);
            if (status == CTS_INVALID_ARGUMENT && received > sizeof(buffer)) {
                printf("应答需要 %zu 字节，扩容后重试\n", received);
            } else if (status != CTS_OK) {
                printf("query_task 失败: %s\n", cts_status_str(status));
            }
        }

        /* 异步调用：正常流程是等 callback，不是发完就撤 */
        {
            uint16_t request_id = 0;
            const cts_bytes request = {(const uint8_t*)kQuery, sizeof(kQuery) - 1};

            status = cts_node_call(node, target, request, /*timeout_ms=*/0,
                                   on_response, /*user=*/NULL, &request_id);
            if (status != CTS_OK) {
                printf("异步请求失败: %s\n", cts_status_str(status));
            } else {
                printf("请求 %u 已发出（timeout_ms=0 表示用配置默认值）\n",
                       request_id);
                /* 撤销接口的形状验证：只有在应用主动放弃时才用。
                 * 真实流程不会紧跟着撤 —— 这里演示签名，不管返回值。 */
                (void)cts_node_cancel(node, target.peer, request_id);
            }
        }

        /* 拉取一个文件 */
        {
            cts_transfer_id transfer_id = 0;

            status = cts_node_receive_file(
                node, target, /*resource_id=*/1u, /*expected_version=*/1,
                &g_writer_vtable,
                /*start_offset=*/0, /* 任意字节偏移；实际起点由对端向下对齐后
                                     * 在 FILE_OPEN_ACK 回填，见 node.h */
                on_transfer, /*user=*/NULL, &transfer_id);
            if (status != CTS_OK) {
                printf("拉取失败: %s\n", cts_status_str(status));
            } else {
                /* 取消接口的形状验证；真实流程等 on_transfer 的终态。 */
                (void)cts_node_cancel_transfer(node, transfer_id);
            }
        }
    }

    /* 长轮询：真有任务时再应答 */
    if (g_pending_count > 0) {
        static const char kReply[] = "{\"task\":\"none\"}";
        const cts_bytes payload = {(const uint8_t*)kReply, sizeof(kReply) - 1};

        /* valid 只是提示；判据永远是 reply 的返回值 */
        if (cts_responder_valid(node, g_pending[0])) {
            (void)cts_responder_reply(node, g_pending[0], payload);
        }
    }
    if (g_pending_count > 1) {
        /* 放弃接口的形状：应用自己决定不应答时用 */
        (void)cts_responder_abandon(node, g_pending[1], CTS_REJECTED);
    }

    printf("挂起请求数 %zu\n", cts_node_pending_request_count(node));

    /* 撤销资源登记：返回后 reader 及其 self 可以立即释放 */
    (void)cts_node_withdraw_resource(node, /*resource_id=*/1u);

    /* 诊断 */
    {
        cts_link_diag links[16];
        cts_peer_diag peers[32];
        cts_diag_snapshot snapshot;

        cts_snapshot_init(&snapshot, links, 16, peers, 32);
        cts_node_snapshot(node, &snapshot);
        printf("节点 %u 应用 %u：在途请求 %llu，挂起 %llu，内存上界 %llu 字节；"
               "链路 %zu/%zu，对端 %zu/%zu\n",
               snapshot.node_id, snapshot.app_id,
               (unsigned long long)snapshot.requests_in_flight,
               (unsigned long long)snapshot.pending_requests,
               (unsigned long long)snapshot.memory_bound_bytes,
               snapshot.links_written, snapshot.links_total,
               snapshot.peers_written, snapshot.peers_total);
    }

    cts_node_shutdown(node);
    cts_node_destroy(node);
    return 0;
}
