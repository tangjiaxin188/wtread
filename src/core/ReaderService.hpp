#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "Article.hpp"
#include "Error.hpp"
#include "ReadabilityExtractor.hpp"
#include "Version.hpp"

namespace core {

struct CoreConfig {
  std::string jsDir;
  std::string userAgent = kUserAgentDefault;
  long connectTimeoutMs = 10'000;
  long requestTimeoutMs = 30'000;
  long extractionTimeoutMs = 15'000;
  std::size_t maxHtmlBytes = 8u * 1024 * 1024;
  std::size_t quickjsMemoryLimitBytes = 256u * 1024 * 1024;
  ExtractOptions readability;
};

enum class LoadStage {
  Idle,
  Fetching,
  Decoding,
  Checking,
  Extracting,
  Parsing,
  Done,
  Failed,
};

struct LoadProgress {
  LoadStage stage = LoadStage::Idle;
  std::size_t bytesReceived = 0;
  std::size_t bytesTotal = 0;
  std::string message;
};

using LoadId = std::uint64_t;

using ProgressCallback = std::function<void(const LoadProgress&)>;
using AsyncProgressCallback = std::function<void(LoadId, const LoadProgress&)>;
using LoadCallback = std::function<void(LoadId, Result<Article>)>;

// 从默认配置开始，依次读取 /etc/wtread/config.json 和
// ~/.config/wtread/config.json（后者覆盖前者）；文件不存在时忽略。
Result<CoreConfig> loadCoreConfig();

class ReaderService {
 public:
  // 使用 loadCoreConfig() 读取配置文件并创建服务。
  static Result<std::unique_ptr<ReaderService>> create();
  // 使用调用方提供的配置创建服务。
  static Result<std::unique_ptr<ReaderService>> create(CoreConfig config);

  ~ReaderService();
  ReaderService(const ReaderService&) = delete;
  ReaderService& operator=(const ReaderService&) = delete;

  // 同步加载；progress 在调用线程中回调。
  // 返回的 Article 会清理 contentHtml/textContent，只保留 UI 需要的 blocks。
  Result<Article> loadSync(std::string_view url,
                           const ProgressCallback& progress = {},
                           const std::atomic_bool* cancel = nullptr);

  // 同步快速检测：抓取并解码后运行 JS 的 isProbablyReaderable，
  // 不执行完整正文提取。progress 在调用线程中回调。
  Result<bool> isProbablyReaderable(std::string_view url,
                                    const ProgressCallback& progress = {},
                                    const std::atomic_bool* cancel = nullptr);

  // 异步加载；onDone/onProgress 在内部 worker 线程回调。
  // 返回 0 表示服务已停止，未接受任务。
  LoadId loadAsync(std::string url,
                   LoadCallback onDone,
                   AsyncProgressCallback onProgress = {});

  void cancel(LoadId id);
  void cancelAll();
  void waitIdle();
  void shutdown();

 private:
  struct Impl;
  explicit ReaderService(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace core
