#include "HttpFetcher.hpp"

#include <array>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "curl_impl.hpp"

namespace core {
namespace {

constexpr std::size_t kMaxHeaderBytes = 64 * 1024;

bool isAsciiAlpha(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool isAsciiDigit(char c) {
  return c >= '0' && c <= '9';
}

char lowerAscii(char c) {
  if (c >= 'A' && c <= 'Z') {
    return static_cast<char>(c - 'A' + 'a');
  }
  return c;
}

std::string toLowerAscii(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (char c : value) {
    out.push_back(lowerAscii(c));
  }
  return out;
}

bool equalsIgnoreCase(std::string_view lhs, std::string_view rhs) {
  if (lhs.size() != rhs.size()) {
    return false;
  }
  for (std::size_t i = 0; i < lhs.size(); ++i) {
    if (lowerAscii(lhs[i]) != lowerAscii(rhs[i])) {
      return false;
    }
  }
  return true;
}

std::string_view trimView(std::string_view value) {
  auto isSpace = [](char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' ||
           c == '\v';
  };
  while (!value.empty() && isSpace(value.front())) {
    value.remove_prefix(1);
  }
  while (!value.empty() && isSpace(value.back())) {
    value.remove_suffix(1);
  }
  return value;
}

// 判断输入是否已经带有 scheme:// 前缀（例如 http://、ftp://）。
bool hasSchemePrefix(std::string_view value) {
  if (value.empty() || !isAsciiAlpha(value.front())) {
    return false;
  }
  for (std::size_t i = 1; i < value.size(); ++i) {
    const char c = value[i];
    if (c == ':') {
      return i + 2 < value.size() && value[i + 1] == '/' && value[i + 2] == '/';
    }
    if (!isAsciiAlpha(c) && !isAsciiDigit(c) && c != '+' && c != '-' &&
        c != '.') {
      return false;
    }
  }
  return false;
}

void parseContentTypeValue(std::string_view value,
                           std::string* contentType,
                           std::string* charset) {
  const std::size_t semicolon = value.find(';');
  const std::string_view mime = trimView(value.substr(0, semicolon));
  if (contentType != nullptr) {
    *contentType = toLowerAscii(mime);
  }
  if (charset == nullptr) {
    return;
  }
  charset->clear();
  if (semicolon == std::string_view::npos) {
    return;
  }

  std::size_t pos = semicolon + 1;
  while (pos < value.size()) {
    const std::size_t next = value.find(';', pos);
    const std::string_view param =
        trimView(value.substr(pos, next == std::string_view::npos
                                      ? std::string_view::npos
                                      : next - pos));
    const std::size_t eq = param.find('=');
    if (eq != std::string_view::npos) {
      const std::string_view key = trimView(param.substr(0, eq));
      std::string_view val = trimView(param.substr(eq + 1));
      if (equalsIgnoreCase(key, "charset")) {
        if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
          val = val.substr(1, val.size() - 2);
        }
        *charset = std::string(val);
        return;
      }
    }
    if (next == std::string_view::npos) {
      break;
    }
    pos = next + 1;
  }
}

struct TransferContext {
  std::size_t maxBytes = 0;
  const std::atomic_bool* cancel = nullptr;
  const FetchProgress* onProgress = nullptr;

  std::string body;
  std::string contentType;
  std::string charset;
  std::string headerBuffer;

  bool tooLarge = false;
  bool writeFailed = false;
  bool headerFailed = false;
  bool progressFailed = false;
  bool cancelled = false;
};

std::size_t toSize(curl_off_t value) noexcept {
  if (value <= 0) {
    return 0;
  }
  if (static_cast<std::uintmax_t>(value) >
      static_cast<std::uintmax_t>(std::numeric_limits<std::size_t>::max())) {
    return std::numeric_limits<std::size_t>::max();
  }
  return static_cast<std::size_t>(value);
}

std::size_t writeCallback(char* data,
                          std::size_t size,
                          std::size_t nmemb,
                          void* userdata) noexcept {
  auto* ctx = static_cast<TransferContext*>(userdata);
  if (ctx == nullptr) {
    return 0;
  }
  try {
    if (size != 0 && nmemb > std::numeric_limits<std::size_t>::max() / size) {
      ctx->tooLarge = true;
      return 0;
    }
    const std::size_t bytes = size * nmemb;
    if (bytes == 0) {
      return 0;
    }
    if (data == nullptr) {
      ctx->writeFailed = true;
      return 0;
    }
    if (ctx->maxBytes != 0 &&
        (bytes > ctx->maxBytes || ctx->body.size() > ctx->maxBytes - bytes)) {
      ctx->tooLarge = true;
      return 0;
    }
    ctx->body.append(data, bytes);
    return bytes;
  } catch (...) {
    ctx->writeFailed = true;
    return 0;
  }
}

void processHeaderLine(TransferContext& ctx, std::string_view line) {
  if (!line.empty() && line.back() == '\r') {
    line.remove_suffix(1);
  }
  if (line.empty()) {
    return;
  }

  // 新的状态行（例如重定向或 100 Continue）意味着新的响应头。
  if (line.size() >= 5 && equalsIgnoreCase(line.substr(0, 5), "HTTP/")) {
    ctx.contentType.clear();
    ctx.charset.clear();
    return;
  }

  const std::size_t colon = line.find(':');
  if (colon == std::string_view::npos) {
    return;
  }
  const std::string_view name = trimView(line.substr(0, colon));
  if (equalsIgnoreCase(name, "content-type")) {
    parseContentTypeValue(trimView(line.substr(colon + 1)), &ctx.contentType,
                          &ctx.charset);
  }
}

std::size_t headerCallback(char* data,
                           std::size_t size,
                           std::size_t nmemb,
                           void* userdata) noexcept {
  auto* ctx = static_cast<TransferContext*>(userdata);
  if (ctx == nullptr) {
    return 0;
  }
  try {
    if (size != 0 && nmemb > std::numeric_limits<std::size_t>::max() / size) {
      ctx->headerFailed = true;
      return 0;
    }
    const std::size_t bytes = size * nmemb;
    if (bytes == 0) {
      return 0;
    }
    if (data == nullptr) {
      ctx->headerFailed = true;
      return 0;
    }
    ctx->headerBuffer.append(data, bytes);
    if (ctx->headerBuffer.size() > kMaxHeaderBytes) {
      ctx->headerFailed = true;
      return 0;
    }

    std::size_t newline = 0;
    while ((newline = ctx->headerBuffer.find('\n')) != std::string::npos) {
      const std::string_view line(ctx->headerBuffer.data(), newline);
      processHeaderLine(*ctx, line);
      ctx->headerBuffer.erase(0, newline + 1);
    }
    return bytes;
  } catch (...) {
    ctx->headerFailed = true;
    return 0;
  }
}

int progressCallback(void* userdata,
                     curl_off_t dltotal,
                     curl_off_t dlnow,
                     curl_off_t /*ultotal*/,
                     curl_off_t /*ulnow*/) noexcept {
  auto* ctx = static_cast<TransferContext*>(userdata);
  if (ctx == nullptr) {
    return 0;
  }
  if (ctx->cancel != nullptr &&
      ctx->cancel->load(std::memory_order_relaxed)) {
    ctx->cancelled = true;
    return 1;
  }
  if (ctx->onProgress != nullptr && *ctx->onProgress) {
    try {
      (*ctx->onProgress)(toSize(dlnow), toSize(dltotal));
    } catch (...) {
      ctx->progressFailed = true;
      return 1;
    }
  }
  return 0;
}

struct CurlUrlDeleter {
  void operator()(CURLU* url) const noexcept { curl_url_cleanup(url); }
};

struct CurlFreeDeleter {
  void operator()(char* ptr) const noexcept { curl_free(ptr); }
};

Result<FetchResult> fetchImpl(const FetchOptions& options,
                              const std::atomic_bool* cancel,
                              const FetchProgress& onProgress) {
  if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
    return Fail<FetchResult>(makeError(ErrorCode::Cancelled, "request cancelled"));
  }

  Result<std::string> normalized = normalizeUrl(options.url);
  if (!normalized) {
    return Fail<FetchResult>(std::move(*normalized.error));
  }
  const std::string& url = *normalized.value;

  TransferContext ctx;
  ctx.maxBytes = options.maxBytes;
  ctx.cancel = cancel;
  ctx.onProgress = &onProgress;

  auto slistDeleter = [](curl_slist* list) noexcept {
    if (list != nullptr) {
      curl_slist_free_all(list);
    }
  };
  std::unique_ptr<curl_slist, decltype(slistDeleter)> headers(nullptr,
                                                              slistDeleter);
  if (!options.accept.empty()) {
    const std::string acceptHeader = "Accept: " + options.accept;
    curl_slist* list = curl_slist_append(nullptr, acceptHeader.c_str());
    if (list == nullptr) {
      return Fail<FetchResult>(makeError(
          ErrorCode::Internal, "failed to allocate HTTP header list"));
    }
    headers.reset(list);
  }
  std::array<char, CURL_ERROR_SIZE> errorBuffer{};

  // 注意声明顺序：easy 声明在最后，因此最先析构；它引用的 header 列表、
  // 错误缓冲区和回调上下文都会活到 curl_easy_cleanup 之后。
  std::optional<curl::Easy> easy;
  try {
    easy.emplace();
  } catch (const std::exception& e) {
    return Fail<FetchResult>(makeError(ErrorCode::CurlInitFailed, e.what()));
  }
  CURL* handle = easy->get();
  if (handle == nullptr) {
    return Fail<FetchResult>(
        makeError(ErrorCode::CurlInitFailed, "curl easy handle is null"));
  }

  const long maxRedirects = options.maxRedirects > 0 ? options.maxRedirects : 0;
  const long connectTimeoutMs =
      options.connectTimeoutMs > 0 ? options.connectTimeoutMs : 0;
  const long timeoutMs = options.timeoutMs > 0 ? options.timeoutMs : 0;

  auto configure = [&]() -> std::optional<Error> {
    auto set = [&](const char* name, CURLoption option,
                   auto value) -> std::optional<Error> {
      const CURLcode rc = curl_easy_setopt(handle, option, value);
      if (rc != CURLE_OK) {
        return makeError(ErrorCode::Internal,
                         std::string("curl_easy_setopt(") + name +
                             ") failed: " + curl_easy_strerror(rc));
      }
      return std::nullopt;
    };

    if (auto err = set("ERRORBUFFER", CURLOPT_ERRORBUFFER, errorBuffer.data())) {
      return err;
    }
    if (auto err = set("URL", CURLOPT_URL, url.c_str())) {
      return err;
    }
    if (auto err = set("NOSIGNAL", CURLOPT_NOSIGNAL, 1L)) {
      return err;
    }
    if (auto err = set("FOLLOWLOCATION", CURLOPT_FOLLOWLOCATION, 1L)) {
      return err;
    }
    if (auto err = set("MAXREDIRS", CURLOPT_MAXREDIRS, maxRedirects)) {
      return err;
    }
    if (connectTimeoutMs > 0) {
      if (auto err = set("CONNECTTIMEOUT_MS", CURLOPT_CONNECTTIMEOUT_MS,
                         connectTimeoutMs)) {
        return err;
      }
    }
    if (timeoutMs > 0) {
      if (auto err = set("TIMEOUT_MS", CURLOPT_TIMEOUT_MS, timeoutMs)) {
        return err;
      }
    }
    if (auto err = set("USERAGENT", CURLOPT_USERAGENT,
                       options.userAgent.c_str())) {
      return err;
    }
    if (auto err = set("ACCEPT_ENCODING", CURLOPT_ACCEPT_ENCODING, "")) {
      return err;
    }
    if (headers != nullptr) {
      if (auto err =
              set("HTTPHEADER", CURLOPT_HTTPHEADER, headers.get())) {
        return err;
      }
    }
    if (auto err =
            set("WRITEFUNCTION", CURLOPT_WRITEFUNCTION, &writeCallback)) {
      return err;
    }
    if (auto err = set("WRITEDATA", CURLOPT_WRITEDATA, &ctx)) {
      return err;
    }
    if (auto err =
            set("HEADERFUNCTION", CURLOPT_HEADERFUNCTION, &headerCallback)) {
      return err;
    }
    if (auto err = set("HEADERDATA", CURLOPT_HEADERDATA, &ctx)) {
      return err;
    }
    if (auto err = set("NOPROGRESS", CURLOPT_NOPROGRESS, 0L)) {
      return err;
    }
    if (auto err = set("XFERINFOFUNCTION", CURLOPT_XFERINFOFUNCTION,
                       &progressCallback)) {
      return err;
    }
    if (auto err = set("XFERINFODATA", CURLOPT_XFERINFODATA, &ctx)) {
      return err;
    }
    return std::nullopt;
  };

  if (auto err = configure()) {
    return Fail<FetchResult>(std::move(*err));
  }

  const CURLcode rc = curl_easy_perform(handle);

  if (ctx.cancelled ||
      (cancel != nullptr && cancel->load(std::memory_order_relaxed))) {
    return Fail<FetchResult>(makeError(ErrorCode::Cancelled, "request cancelled"));
  }
  if (ctx.tooLarge) {
    return Fail<FetchResult>(makeError(
        ErrorCode::TooLarge,
        options.maxBytes == 0
            ? std::string("response body too large")
            : "response body exceeds limit of " +
                  std::to_string(options.maxBytes) + " bytes"));
  }
  if (ctx.writeFailed) {
    return Fail<FetchResult>(
        makeError(ErrorCode::Internal, "failed to store response body"));
  }
  if (ctx.headerFailed) {
    return Fail<FetchResult>(
        makeError(ErrorCode::Internal, "failed to parse response headers"));
  }
  if (ctx.progressFailed) {
    return Fail<FetchResult>(makeError(
        ErrorCode::Internal, "progress callback threw an exception"));
  }
  if (rc != CURLE_OK) {
    const std::string detail = errorBuffer[0] != '\0'
                                   ? std::string(errorBuffer.data())
                                   : std::string(curl_easy_strerror(rc));
    const std::string message =
        rc == CURLE_OPERATION_TIMEDOUT
            ? "request timed out: " + detail
            : "curl request failed: " + detail;
    return Fail<FetchResult>(makeError(ErrorCode::NetworkError, message));
  }

  long httpStatus = 0;
  CURLcode infoRc =
      curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &httpStatus);
  if (infoRc != CURLE_OK) {
    return Fail<FetchResult>(makeError(
        ErrorCode::Internal,
        std::string("curl_easy_getinfo(RESPONSE_CODE) failed: ") +
            curl_easy_strerror(infoRc)));
  }
  if (httpStatus < 200 || httpStatus >= 300) {
    return Fail<FetchResult>(makeError(
        ErrorCode::HttpError, "HTTP status " + std::to_string(httpStatus),
        httpStatus));
  }

  if (ctx.contentType.empty()) {
    char* infoType = nullptr;
    if (curl_easy_getinfo(handle, CURLINFO_CONTENT_TYPE, &infoType) ==
            CURLE_OK &&
        infoType != nullptr) {
      parseContentTypeValue(infoType, &ctx.contentType, &ctx.charset);
    }
  }
  if (ctx.contentType.empty()) {
    return Fail<FetchResult>(makeError(
        ErrorCode::UnsupportedContent,
        "missing Content-Type; expected text/html or application/xhtml+xml"));
  }
  if (ctx.contentType != "text/html" &&
      ctx.contentType != "application/xhtml+xml") {
    return Fail<FetchResult>(makeError(
        ErrorCode::UnsupportedContent,
        "unsupported Content-Type: " + ctx.contentType));
  }

  FetchResult result;
  result.body = std::move(ctx.body);
  result.contentType = std::move(ctx.contentType);
  result.charset = std::move(ctx.charset);
  result.httpStatus = httpStatus;

  char* effectiveUrl = nullptr;
  if (curl_easy_getinfo(handle, CURLINFO_EFFECTIVE_URL, &effectiveUrl) ==
          CURLE_OK &&
      effectiveUrl != nullptr) {
    result.finalUrl.assign(effectiveUrl);
  }
  if (result.finalUrl.empty()) {
    result.finalUrl = url;
  }
  return Ok(std::move(result));
}

}  // namespace

Result<std::string> normalizeUrl(std::string_view input) {
  const std::string_view trimmed = trimView(input);
  if (trimmed.empty()) {
    return Fail<std::string>(makeError(ErrorCode::InvalidUrl, "URL is empty"));
  }

  std::string candidate;
  if (hasSchemePrefix(trimmed)) {
    candidate.assign(trimmed.data(), trimmed.size());
  } else {
    candidate.reserve(trimmed.size() + 8);
    candidate = "https://";
    candidate.append(trimmed.data(), trimmed.size());
  }

  const std::size_t schemeSep = candidate.find("://");
  if (schemeSep != std::string::npos) {
    const std::size_t hostStart = schemeSep + 3;
    if (hostStart >= candidate.size() || candidate[hostStart] == '/' ||
        candidate[hostStart] == '?' || candidate[hostStart] == '#') {
      return Fail<std::string>(
          makeError(ErrorCode::InvalidUrl, "URL has no host"));
    }
  }

  std::unique_ptr<CURLU, CurlUrlDeleter> url(curl_url());
  if (!url) {
    return Fail<std::string>(
        makeError(ErrorCode::InvalidUrl, "curl_url() failed"));
  }

  CURLUcode rc = curl_url_set(url.get(), CURLUPART_URL, candidate.c_str(), 0);
  if (rc != CURLUE_OK) {
    return Fail<std::string>(makeError(
        ErrorCode::InvalidUrl,
        std::string("invalid URL: ") + curl_url_strerror(rc)));
  }

  char* schemeRaw = nullptr;
  rc = curl_url_get(url.get(), CURLUPART_SCHEME, &schemeRaw, 0);
  std::unique_ptr<char, CurlFreeDeleter> schemeGuard(schemeRaw);
  if (rc != CURLUE_OK || schemeRaw == nullptr) {
    return Fail<std::string>(makeError(
        ErrorCode::InvalidUrl,
        std::string("invalid URL scheme: ") + curl_url_strerror(rc)));
  }
  const std::string scheme = toLowerAscii(schemeRaw);
  if (scheme != "http" && scheme != "https") {
    return Fail<std::string>(makeError(
        ErrorCode::InvalidUrl, "unsupported URL scheme: " + scheme));
  }

  char* hostRaw = nullptr;
  rc = curl_url_get(url.get(), CURLUPART_HOST, &hostRaw, 0);
  std::unique_ptr<char, CurlFreeDeleter> hostGuard(hostRaw);
  if (rc != CURLUE_OK || hostRaw == nullptr || hostRaw[0] == '\0') {
    return Fail<std::string>(
        makeError(ErrorCode::InvalidUrl, "URL has no host"));
  }

  char* normalizedRaw = nullptr;
  rc = curl_url_get(url.get(), CURLUPART_URL, &normalizedRaw, 0);
  std::unique_ptr<char, CurlFreeDeleter> normalizedGuard(normalizedRaw);
  if (rc != CURLUE_OK || normalizedRaw == nullptr) {
    return Fail<std::string>(makeError(
        ErrorCode::InvalidUrl,
        std::string("invalid URL: ") + curl_url_strerror(rc)));
  }
  return Ok(std::string(normalizedRaw));
}

HttpFetcher::HttpFetcher() = default;
HttpFetcher::~HttpFetcher() = default;

Result<FetchResult> HttpFetcher::fetch(const FetchOptions& options,
                                       const std::atomic_bool* cancel,
                                       const FetchProgress& onProgress) {
  try {
    return fetchImpl(options, cancel, onProgress);
  } catch (const std::exception& e) {
    return Fail<FetchResult>(makeError(
        ErrorCode::Internal, std::string("unexpected exception: ") + e.what()));
  } catch (...) {
    return Fail<FetchResult>(
        makeError(ErrorCode::Internal, "unexpected unknown exception"));
  }
}

}  // namespace core
