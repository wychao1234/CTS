// 用途：验证公共 API 的形状是否真能写出来。只做语法与类型检查，不链接。
//
//   g++ -std=c++17 -Wall -Wextra -Wpedantic -fsyntax-only -Iinclude
//       examples/api_usage_check.cpp

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

#include "cts/node.h"

namespace {

// ---------- 最简适配器：本机回环 ----------
class LoopbackAdapter final : public cts::Adapter {
 public:
  const char* name() const override { return "ip-ab"; }

  cts::LinkCapabilities capabilities() const override {
    cts::LinkCapabilities c;
    c.max_payload = 1400;
    c.frame_arq = false;
    c.has_return_path = true;
    return c;
  }

  int wake_fd() const override { return -1; }

  cts::Status Start(cts::LinkId link, cts::ReceiveSink& sink) override {
    link_ = link;
    sink_ = &sink;
    return cts::Status::kOk;
  }

  void Stop() override { sink_ = nullptr; }

  std::size_t Drain() override { return 0; }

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
};

// ---------- 文件写入者：写进内存 ----------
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

// ---------- 主控侧：长轮询 ----------
class Master {
 public:
  explicit Master(cts::Node* node) : instance_(node) {}

  cts::Status Start() {
    return instance_->RegisterHandler(
         /*app_type=*/1, [this](const cts::RequestContext& ctx,
                                cts::ByteSpan request,
                                cts::Responder& responder) {
          (void)request;
          std::printf("来自节点 %u 应用 %u 的请求\n", ctx.src_node, ctx.src_app);
          pending_.push_back(std::move(responder));  // 暂不应答，等有任务
          return cts::Status::kOk;
        });
  }

  void PublishTask(const char* json) {
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(json);
    const auto len = std::strlen(json);
    for (auto& responder : pending_) {
      (void)responder.Reply(cts::ByteSpan(bytes, len));
    }
    pending_.clear();
  }

 private:
  cts::Node* instance_;
  std::vector<cts::Responder> pending_;
};

// ---------- 代理侧 ----------
void RunAgent(cts::Node* node) {
  std::uint8_t buffer[4096];
  std::size_t received = 0;
  const char* query = R"({"node":"C","ver":"1.0"})";
  const auto status = node->CallSync(
      /*dst_node=*/1, /*dst_app=*/1, /*app_type=*/1,
      cts::ByteSpan(reinterpret_cast<const std::uint8_t*>(query), std::strlen(query)),
      /*timeout_ms=*/30'000, cts::MutableByteSpan(buffer, sizeof(buffer)),
      &received);
  if (status != cts::Status::kOk) {
    std::printf("query_task 失败: %s\n", cts::ToString(status));
    return;
  }

  MemoryWriter writer;
  cts::TransferId transfer_id = 0;
  const auto file_status = node->ReceiveFile(
      /*dst_node=*/1, /*dst_app=*/1, /*resource_id=*/1u, /*expected_version=*/0,
      writer,
      /*start_offset=*/0,
      [](cts::TransferId id, cts::TransferState, cts::Status,
         const cts::TransferProgress& progress) {
        std::printf("传输 %u 进度 %llu/%llu\n", id,
                    static_cast<unsigned long long>(progress.offset),
                    static_cast<unsigned long long>(progress.total));
      },
      &transfer_id);
  if (file_status != cts::Status::kOk) {
    std::printf("ReceiveFile 失败: %s\n", cts::ToString(file_status));
  }
}

}  // namespace

int main() {
  std::vector<std::unique_ptr<cts::Adapter>> adapters;
  adapters.push_back(std::make_unique<LoopbackAdapter>());

  std::unique_ptr<cts::Node> node;
  const auto status =
      cts::Node::Create("/etc/mw.conf", std::move(adapters), &node);
  if (status != cts::Status::kOk) {
    std::printf("创建实例失败: %s\n", cts::ToString(status));
    return 1;
  }

  Master master(node.get());
  (void)master.Start();
  RunAgent(node.get());
  master.PublishTask(R"({"path":"/pkg/a.zip","target_nodes":["C"]})");
  node->Shutdown();
  return 0;
}
