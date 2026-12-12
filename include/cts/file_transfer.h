#pragma once

#include <cstdint>
#include <functional>

#include "cts/bytes.h"
#include "cts/export.h"
#include "cts/status.h"

namespace cts {

/// 资源的稳定标识。协议里的续传、定位、并发都靠它，与文件名无关。
using ResourceId = std::uint32_t;
using FileOffset = std::uint64_t;
using TransferId = std::uint32_t;

/// 文件传输的发送侧数据源。中间件不碰文件系统（ADR-0002 的连带决定），
/// 读写全部经由这两个抽象。
class CTS_API FileReader {
 public:
  virtual ~FileReader() = default;

  virtual FileOffset Size() const = 0;

  /// 资源版本，可选，默认 0 表示"不做版本化"。
  ///
  /// 用于续传时校验对端文件是否为同一版本：版本不符时接收方必须从 0 重来，
  /// 不得在旧偏移上续传（否则会把两个版本的内容拼在一起）。
  virtual std::uint32_t Version() const { return 0; }

  /// 从 offset 读最多 out.size 字节，实际读到的字节数写入 read_len。
  /// 返回 kOk 且 read_len == 0 表示已到末尾。
  virtual Status Read(FileOffset offset, MutableByteSpan out,
                      std::size_t* read_len) = 0;
};

/// 文件传输的接收侧目的地。
class CTS_API FileWriter {
 public:
  virtual ~FileWriter() = default;

  virtual Status Write(FileOffset offset, ByteSpan data) = 0;

  /// 整份校验通过后调用一次。实现应在此处把临时数据落定。
  virtual Status Finalize() = 0;

  /// 传输失败或取消时调用。实现应丢弃已写入的临时数据。
  virtual void Abort() = 0;
};

struct TransferProgress {
  FileOffset offset = 0;
  FileOffset total = 0;
};

enum class TransferState : std::uint8_t {
  kRunning = 0,
  kDone = 1,
  kFailed = 2,
  kCancelled = 3,
};

/// 传输进度与终态回调。**在中间件线程上执行**，不得阻塞、不得重入。
///
/// 次数契约：**终态（`kDone` / `kFailed` / `kCancelled`）恰好一次；进度（`kRunning`）
/// 0..N 次**。应用只能在终态回调返回后释放 `FileWriter` / `FileReader`。
///
/// `Finalize` 的语义是「把数据落定」，会被在终态之前调用一次；它允许毫秒到秒级，
/// 不受 `Write` 的 200 µs 约束。若它返回失败，终态为 `(kFailed, kIo)`。
using TransferCallback = std::function<void(TransferId id, TransferState state,
                                            Status status,
                                            const TransferProgress& progress)>;

}  // namespace cts
