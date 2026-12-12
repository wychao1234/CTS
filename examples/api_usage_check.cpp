// 用途：验证公共 API 的形状是否真能写出来。只做语法与类型检查，不链接。
//
// 注意：**这是形状验证，不是使用示范**。它故意省略了线程同步与错误处理，
// 真实集成请参考 08-交付与 ABI 的集成文档。

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cts/node.h"

namespace {

// ---------- 最简适配器：本机回环 ----------
class LoopbackAdapter final : public cts::Adapter {
 public:
  const char* name() const override { return "loop-1"; }

  cts::LinkCapabilities capabilities() const override {
    cts::LinkCapabilities c;
    c.max_payload = 1400;
    c.max_frag_index = 65536;
    return c;
  }

  cts::Status Configure(cts::LinkId link, std::uint8_t node_id,
                        std::uint8_t app_id, const cts::LinkAddress& local,
                        cts::ByteSpan params) override {
    (void)link;
    (void)node_id;
    (void)app_id;
    local_ = local;
    (void)params;
    return cts::Status::kOk;
  }

  int wake_fd() const override { return -1; }

  cts::Status Start(cts::LinkId link, cts::ReceiveSink& sink) override {
    link_ = link;
    sink_ = &sink;
    return cts::Status::kOk;
  }

  void Stop() override { sink_ = nullptr; }

  std::size_t Drain(std::size_t max_frames) override {
    (void)max_frames;
    return 0;
  }

  cts::Status Send(const cts::LinkAddress& dst,
                   const cts::LinkFrame& frame) override {
    (void)dst;
    (void)frame;
    return cts::Status::kOk;
  }

  cts::LinkStats stats() const override { return {}; }

 private:
  cts::LinkId link_ = 0;
  cts::ReceiveSink* sink_ = nullptr;
  cts::LinkAddress local_{};
};

// ---------- 文件读取者：内存缓冲 ----------
class MemoryReader final : public cts::FileReader {
 public:
  explicit MemoryReader(std::vector<std::uint8_t> data) : data_(std::move(data)) {}

  cts::FileOffset Size() const override { return data_.size(); }
  std::uint32_t Version() const override { return 1; }

  cts::Status Read(cts::FileOffset offset, cts::MutableByteSpan out,
                   std::size_t* read_len) override {
    if (offset >= data_.size()) {
      *read_len = 0;
      return cts::Status::kOk;
    }
    const auto remain = data_.size() - static_cast<std::size_t>(offset);
    const auto n = remain < out.size ? remain : out.size;
    std::memcpy(out.data, data_.data() + offset, n);
    *read_len = n;
    return cts::Status::kOk;
  }

 private:
  std::vector<std::uint8_t> data_;
};

// ---------- 文件写入者：内存缓冲 ----------
class MemoryWriter final : public cts::FileWriter {
 public:
  cts::Status Write(cts::FileOffset offset, cts::ByteSpan data) override {
    buf_.resize(static_cast<std::size_t>(offset) + data.size);
    if (data.size != 0) {
      std::memcpy(buf_.data() + offset, data.data, data.size);
    }
    return cts::Status::kOk;
  }
  cts::Status Finalize() override { return cts::Status::kOk; }
  void Abort() override { buf_.clear(); }

 private:
  std::vector<std::uint8_t> buf_;
};

// ---------- 长轮询的应答凭据 ----------
//
// 真实代码必须自己加锁：handler 在中间件线程 push，业务线程遍历并 Reply。
// 这里省略同步是为了让形状清楚。
std::vector<cts::Responder> g_pending;

cts::Status OnQueryTask(const cts::RequestContext& ctx, cts::ByteSpan request,
                        cts::Responder& responder) {
  (void)request;
  std::printf("来自节点 %u 应用 %u 的请求\n", ctx.src_node, ctx.src_app);
  g_pending.push_back(std::move(responder));  // 暂不应答，等有任务
  return cts::Status::kOk;
}

std::vector<std::uint8_t> PatternPayload(std::size_t n) {
  std::vector<std::uint8_t> v(n);
  for (std::size_t i = 0; i < n; ++i) {
    v[i] = static_cast<std::uint8_t>((i * 31 + 7) & 0xFF);
  }
  return v;
}

}  // namespace

int main() {
  std::vector<std::unique_ptr<cts::Adapter>> adapters;
  adapters.push_back(std::make_unique<LoopbackAdapter>());

  std::unique_ptr<cts::Node> node;
  std::string error;
  auto st = cts::Node::Create("/etc/cts/cts-1-1.bin", std::move(adapters), &node, &error);
  if (st != cts::Status::kOk) {
    std::printf("创建实例失败: %s (%s)\n", cts::ToString(st), error.c_str());
    return 1;
  }

  // 先注册，再启动——这样第一个帧到达时 handler 一定已经在了。
  st = node->RegisterHandler(/*app_type=*/1, OnQueryTask);
  if (st != cts::Status::kOk) {
    std::printf("注册 handler 失败: %s\n", cts::ToString(st));
    return 1;
  }
  st = node->Start();
  if (st != cts::Status::kOk) {
    std::printf("启动失败: %s\n", cts::ToString(st));
    return 1;
  }

  // 供别人来拉取的一个资源（拉模型：发送方只登记，不主动推）
  MemoryReader package(PatternPayload(4096));
  st = node->ProvideResource(/*resource_id=*/1u, package);
  if (st != cts::Status::kOk) {
    std::printf("登记资源失败: %s\n", cts::ToString(st));
  }

  // 同步调用
  std::uint8_t buffer[4096];
  std::size_t received = 0;
  const char* query = R"({"node":1,"ver":"1.0"})";
  st = node->CallSync(
      /*dst_node=*/1, /*dst_app=*/2, /*app_type=*/1,
      cts::ByteSpan(reinterpret_cast<const std::uint8_t*>(query), std::strlen(query)),
      /*timeout_ms=*/30'000, cts::MutableByteSpan(buffer, sizeof(buffer)), &received);
  if (st == cts::Status::kInvalidArgument && received > sizeof(buffer)) {
    std::printf("应答需要 %zu 字节，扩容后重试\n", received);
  } else if (st != cts::Status::kOk) {
    std::printf("query_task 失败: %s\n", cts::ToString(st));
  }

  // 拉取一个文件
  MemoryWriter sink;
  cts::TransferId transfer_id = 0;
  st = node->ReceiveFile(
      /*dst_node=*/1, /*dst_app=*/2, /*resource_id=*/1u, /*expected_version=*/1,
      sink, /*start_offset=*/0,
      [](cts::TransferId id, cts::TransferState state, cts::Status status,
         const cts::TransferProgress& progress) {
        std::printf("传输 %u: state=%d status=%s %llu/%llu\n", id,
                    static_cast<int>(state), cts::ToString(status),
                    static_cast<unsigned long long>(progress.offset),
                    static_cast<unsigned long long>(progress.total));
      },
      &transfer_id);
  if (st != cts::Status::kOk) {
    std::printf("ReceiveFile 失败: %s\n", cts::ToString(st));
  }

  // 诊断
  cts::DiagSnapshot snap;
  node->Snapshot(&snap);
  std::printf("节点 %u 应用 %u：在途请求 %llu，挂起 %llu，内存上界 %llu 字节\n",
              snap.node_id, snap.app_id,
              static_cast<unsigned long long>(snap.requests_in_flight),
              static_cast<unsigned long long>(snap.pending_requests),
              static_cast<unsigned long long>(snap.memory_bound_bytes));

  node->Shutdown();
  return 0;
}
