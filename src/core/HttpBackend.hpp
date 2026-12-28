#pragma once

#include <atomic>
#include <string>
#include <string_view>

#include "Error.hpp"
#include "HttpFetcher.hpp"

namespace core::http_backend {

// 进程级后端初始化；libcurl 后端执行 curl_global_init，cli 后端为空操作。
Status init();

// 执行一次 HTTP(S) GET。实现由编译时选择的 backend 源文件提供。
Result<FetchResult> fetch(const FetchOptions& options,
                          const std::atomic_bool* cancel,
                          const FetchProgress& onProgress);

// 共享的 Content-Type 解析，供各后端复用。
void parseContentTypeValue(std::string_view value,
                           std::string* contentType,
                           std::string* charset);

}  // namespace core::http_backend
