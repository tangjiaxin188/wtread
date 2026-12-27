#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

#include "Error.hpp"
#include "Version.hpp"

namespace core {

struct FetchOptions {
  std::string url;
  long connectTimeoutMs = 10'000;
  long timeoutMs = 30'000;
  long maxRedirects = 5;
  // 0 表示不限制响应体大小。
  std::size_t maxBytes = 8u * 1024 * 1024;
  std::string userAgent = kUserAgentDefault;
  std::string accept = "text/html,application/xhtml+xml;q=0.9,*/*;q=0.1";
};

struct FetchResult {
  std::string finalUrl;
  std::string body;         // 原始字节，未做字符集转换
  std::string contentType;  // 小写 mime，不含参数
  std::string charset;      // 从 Content-Type 提取，可能为空
  long httpStatus = 0;
};

using FetchProgress =
    std::function<void(std::size_t received, std::size_t total)>;

// 去掉首尾空白；没有 scheme 时补 https://；只允许 http/https。
Result<std::string> normalizeUrl(std::string_view input);

class HttpFetcher {
 public:
  HttpFetcher();
  ~HttpFetcher();
  HttpFetcher(const HttpFetcher&) = delete;
  HttpFetcher& operator=(const HttpFetcher&) = delete;

  // 同步抓取。错误通过 Result 返回，不向外抛异常。
  // onProgress 在调用 fetch 的线程中同步回调。
  Result<FetchResult> fetch(const FetchOptions& options,
                            const std::atomic_bool* cancel = nullptr,
                            const FetchProgress& onProgress = {});
};

}  // namespace core
