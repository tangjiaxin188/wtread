#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>

#include "Article.hpp"
#include "Error.hpp"

namespace core {

// ArticleFile 文件里保存的轻量元数据（不含正文 blocks）。
struct ArticleMetadata {
  std::string url;
  std::string title;
  std::string byline;
  std::string dir;
  std::string lang;
  std::string siteName;
  std::string publishedTime;
  std::string excerpt;
  std::size_t length = 0;
};

// 从 ArticleFile 读取到的一个固定大小 chunk。
struct Chunk {
  std::uint64_t index = 0;
  std::string text;  // usedLength 字节，合法 UTF-8
};

// 阅读进度：
//   chunkIndex  - 所在 chunk 编号
//   offsetInChunk - chunk 内 UTF-8 字节偏移，保证落在字符边界
struct ReadingProgress {
  std::uint64_t chunkIndex = 0;
  std::uint32_t offsetInChunk = 0;
};

// 格式化 Article 的磁盘格式与按块读取。
// 文件格式详见 core_format.md。
class ArticleFile {
 public:
  // 把 Article 格式化为连续文本并写入固定 chunk 文件。
  // 使用临时文件 + 原子 rename，失败时不留下半成品。
  // chunkSize 必须在 [256, 1 MiB] 范围内，默认 8192。
  static Status write(const std::filesystem::path& path,
                      const Article& article,
                      std::uint32_t chunkSize = 8192);

  // 打开已有文件并校验 Header / Metadata。
  // writable=true 时允许 updateProgress()；false 时只读。
  static Result<std::unique_ptr<ArticleFile>> open(
      const std::filesystem::path& path,
      bool writable = false);

  ~ArticleFile();

  ArticleFile(const ArticleFile&) = delete;
  ArticleFile& operator=(const ArticleFile&) = delete;

  const ArticleMetadata& metadata() const noexcept { return metadata_; }
  std::uint64_t contentHash() const noexcept { return contentHash_; }
  std::uint32_t chunkSize() const noexcept { return chunkSize_; }
  std::uint64_t chunkCount() const noexcept { return chunkCount_; }
  const std::filesystem::path& path() const noexcept { return path_; }

  // 读取第 index 个 chunk，只返回 usedLength 字节正文。
  // 使用 pread，不改变文件读写位置，可并发调用。
  Result<Chunk> readChunk(std::uint64_t index) const;

  // 读取 Header 中保存的阅读进度。
  // 越界或损坏时回退为 {0, 0}。
  Result<ReadingProgress> readProgress() const;

  // 更新 Header 中的阅读进度（只 pwrite 固定小区域）。
  // 要求 open 时 writable=true；offsetInChunk 必须位于 UTF-8 字符边界。
  Status updateProgress(std::uint64_t chunkIndex,
                        std::uint32_t offsetInChunk);

 private:
  ArticleFile() = default;

  int fd_ = -1;
  std::filesystem::path path_;
  bool writable_ = false;

  ArticleMetadata metadata_;
  std::uint32_t chunkSize_ = 0;
  std::uint32_t slotSize_ = 0;
  std::uint64_t chunkCount_ = 0;
  std::uint64_t dataOffset_ = 0;
  std::uint64_t contentHash_ = 0;
  mutable std::mutex progressMutex_;
};

}  // namespace core
