#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include "Error.hpp"

namespace core {

struct JsAssets {
  std::string jsdomParserSource;
  std::string readabilitySource;
  std::string adapterSource;
};

struct ExtractOptions {
  int charThreshold = 500;
  int maxElemsToParse = 100'000;
  bool keepClasses = false;
  bool disableJsonLd = false;
  bool debug = false;
};

// 查找 JS 资源目录：explicitDir 非空时必须有效；否则 WTREAD_JS_DIR
// （若设置）优先，然后依次查找：
//   ./ -> <exe>/../share/wtread/js -> /usr/share/wtread/js
//   -> ~/.local/share/wtread/js
Result<std::filesystem::path> locateJsDir(const std::string& explicitDir = {});

// 读取 JSDOMParser.js / Readability.js / wtread_adapter.js。
Result<JsAssets> loadJsAssets(const std::filesystem::path& jsDir);

// 一个实例内部持有一套 QuickJS runtime/context，不是线程安全的；
// 每个线程请使用各自的实例。
class ReadabilityExtractor {
 public:
  static Result<std::unique_ptr<ReadabilityExtractor>> create(
      const JsAssets& assets,
      std::size_t memoryLimitBytes = 256u * 1024 * 1024);

  ~ReadabilityExtractor();
  ReadabilityExtractor(ReadabilityExtractor&&) noexcept;
  ReadabilityExtractor& operator=(ReadabilityExtractor&&) noexcept;
  ReadabilityExtractor(const ReadabilityExtractor&) = delete;
  ReadabilityExtractor& operator=(const ReadabilityExtractor&) = delete;

  // 成功时返回 JSON 字符串；页面不适合阅读模式返回 ReadabilityFailed。
  // html 按值传入，推荐使用 std::move；创建 JS 字符串后会尽快释放 C++ 缓冲区。
  Result<std::string> extractJson(
      std::string html,
      std::string_view url,
      const ExtractOptions& options = {},
      const std::atomic_bool* cancel = nullptr,
      std::chrono::milliseconds timeout = std::chrono::milliseconds(15'000));

  // 快速检测页面是否可能适合阅读模式（对应 Readability 的
  // isProbablyReaderable 思路，在 JS adapter 中实现）。
  Result<bool> isProbablyReaderable(
      std::string html,
      std::string_view url,
      const std::atomic_bool* cancel = nullptr,
      std::chrono::milliseconds timeout = std::chrono::milliseconds(15'000));

 private:
  struct Impl;
  explicit ReadabilityExtractor(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace core
