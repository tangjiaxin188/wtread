#include "HttpFetcher.hpp"

#include <cctype>
#include <exception>
#include <string>
#include <string_view>
#include <utility>

#include "HttpBackend.hpp"

namespace core {
namespace {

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

bool hasInvalidUrlChar(std::string_view value) {
  for (unsigned char c : value) {
    if (c <= 0x20u || c == 0x7Fu) {
      return true;
    }
  }
  return false;
}

}  // namespace

namespace http_backend {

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
    const std::string_view param = trimView(value.substr(
        pos, next == std::string_view::npos ? std::string_view::npos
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

}  // namespace http_backend

Result<std::string> normalizeUrl(std::string_view input) {
  const std::string_view trimmed = trimView(input);
  if (trimmed.empty()) {
    return Fail<std::string>(makeError(ErrorCode::InvalidUrl, "URL is empty"));
  }
  if (hasInvalidUrlChar(trimmed)) {
    return Fail<std::string>(
        makeError(ErrorCode::InvalidUrl, "invalid URL: contains whitespace or control characters"));
  }

  std::string candidate;
  const std::size_t provided_scheme = trimmed.find("://");
  if (provided_scheme != std::string_view::npos) {
    candidate.assign(trimmed.data(), trimmed.size());
  } else {
    candidate.reserve(trimmed.size() + 8);
    candidate = "https://";
    candidate.append(trimmed.data(), trimmed.size());
  }

  const std::size_t scheme_sep = candidate.find("://");
  if (scheme_sep == std::string::npos) {
    return Fail<std::string>(
        makeError(ErrorCode::InvalidUrl, "invalid URL: missing scheme separator"));
  }
  std::string scheme = toLowerAscii(
      std::string_view(candidate).substr(0, scheme_sep));
  if (scheme != "http" && scheme != "https") {
    return Fail<std::string>(makeError(
        ErrorCode::InvalidUrl, "unsupported URL scheme: " + scheme));
  }
  candidate.replace(0, scheme_sep, scheme);

  const std::size_t host_start = scheme_sep + 3;
  if (host_start >= candidate.size()) {
    return Fail<std::string>(
        makeError(ErrorCode::InvalidUrl, "URL has no host"));
  }

  std::size_t host_end = candidate.find_first_of("/?#", host_start);
  if (host_end == std::string::npos) {
    host_end = candidate.size();
  }
  if (host_end == host_start) {
    return Fail<std::string>(
        makeError(ErrorCode::InvalidUrl, "URL has no host"));
  }

  const std::string_view authority(candidate.data() + host_start,
                                   host_end - host_start);
  std::string_view host_port = authority;
  const std::size_t at = authority.rfind('@');
  if (at != std::string_view::npos) {
    host_port = authority.substr(at + 1);
  }
  if (host_port.empty()) {
    return Fail<std::string>(
        makeError(ErrorCode::InvalidUrl, "URL has no host"));
  }
  if (host_port.front() == '[') {
    const std::size_t close = host_port.find(']');
    if (close == std::string_view::npos || close == 1) {
      return Fail<std::string>(
          makeError(ErrorCode::InvalidUrl, "invalid IPv6 host"));
    }
    if (close + 1 < host_port.size()) {
      if (host_port[close + 1] != ':') {
        return Fail<std::string>(
            makeError(ErrorCode::InvalidUrl, "invalid URL host"));
      }
      const std::string_view port = host_port.substr(close + 2);
      if (port.empty()) {
        return Fail<std::string>(
            makeError(ErrorCode::InvalidUrl, "invalid URL port"));
      }
      for (char ch : port) {
        if (ch < '0' || ch > '9') {
          return Fail<std::string>(
              makeError(ErrorCode::InvalidUrl, "invalid URL port"));
        }
      }
    }
  } else {
    const std::size_t colon = host_port.find(':');
    if (colon == 0) {
      return Fail<std::string>(
          makeError(ErrorCode::InvalidUrl, "URL has no host"));
    }
    if (colon != std::string_view::npos) {
      const std::string_view port = host_port.substr(colon + 1);
      if (port.empty()) {
        return Fail<std::string>(
            makeError(ErrorCode::InvalidUrl, "invalid URL port"));
      }
      for (char ch : port) {
        if (ch < '0' || ch > '9') {
          return Fail<std::string>(
              makeError(ErrorCode::InvalidUrl, "invalid URL port"));
        }
      }
    }
  }
  return Ok(std::move(candidate));
}

HttpFetcher::HttpFetcher() = default;
HttpFetcher::~HttpFetcher() = default;

Result<FetchResult> HttpFetcher::fetch(const FetchOptions& options,
                                       const std::atomic_bool* cancel,
                                       const FetchProgress& onProgress) {
  try {
    return http_backend::fetch(options, cancel, onProgress);
  } catch (const std::exception& e) {
    return Fail<FetchResult>(makeError(
        ErrorCode::Internal, std::string("unexpected exception: ") + e.what()));
  } catch (...) {
    return Fail<FetchResult>(
        makeError(ErrorCode::Internal, "unexpected unknown exception"));
  }
}

}  // namespace core
