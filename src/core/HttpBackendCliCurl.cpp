#ifndef WTREAD_HTTP_BACKEND_CLI_CURL
#error "HttpBackendCliCurl.cpp requires WTREAD_HTTP_BACKEND_CLI_CURL"
#endif

#include "HttpBackend.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <limits>
#include <spawn.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <utility>
#include <vector>

extern char** environ;

namespace core {
namespace http_backend {
namespace {

constexpr std::size_t kMaxMetaBytes = 16 * 1024;
constexpr std::size_t kMaxErrBytes = 64 * 1024;
constexpr std::size_t kMaxHeadBytes = 64 * 1024;

struct HeaderProgressInfo {
  bool hasContentLength = false;
  std::size_t contentLength = 0;
  bool encoded = false;
  bool chunked = false;
};

struct TempFiles {
  std::string out;
  std::string meta;
  std::string err;
  std::string head;
  bool active = true;

  TempFiles() = default;
  TempFiles(const TempFiles&) = delete;
  TempFiles& operator=(const TempFiles&) = delete;

  ~TempFiles() { cleanup(); }

  void cleanup() noexcept {
    if (!active) {
      return;
    }
    active = false;
    removeNoError(out);
    removeNoError(meta);
    removeNoError(err);
    removeNoError(head);
  }

  static void removeNoError(const std::string& path) noexcept {
    if (path.empty()) {
      return;
    }
    // 找不到时视为已被用户或外部删除，不报告错误。
    (void)::unlink(path.c_str());
  }
};

std::string trimCopy(std::string_view value) {
  auto is_space = [](char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' ||
           c == '\v';
  };
  while (!value.empty() && is_space(value.front())) {
    value.remove_prefix(1);
  }
  while (!value.empty() && is_space(value.back())) {
    value.remove_suffix(1);
  }
  return std::string(value);
}

std::string_view trimView(std::string_view value) {
  auto is_space = [](char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' ||
           c == '\v';
  };
  while (!value.empty() && is_space(value.front())) {
    value.remove_prefix(1);
  }
  while (!value.empty() && is_space(value.back())) {
    value.remove_suffix(1);
  }
  return value;
}

bool equalsIgnoreCase(std::string_view lhs, std::string_view rhs) {
  if (lhs.size() != rhs.size()) {
    return false;
  }
  for (std::size_t i = 0; i < lhs.size(); ++i) {
    char a = lhs[i];
    char b = rhs[i];
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
    if (a != b) return false;
  }
  return true;
}

bool containsIgnoreCase(std::string_view value, std::string_view needle) {
  if (needle.empty()) return true;
  if (value.size() < needle.size()) return false;
  for (std::size_t i = 0; i + needle.size() <= value.size(); ++i) {
    if (equalsIgnoreCase(value.substr(i, needle.size()), needle)) {
      return true;
    }
  }
  return false;
}

bool parseUnsignedSize(std::string_view value, std::size_t& out) {
  value = trimView(value);
  if (value.empty()) {
    return false;
  }
  std::uintmax_t result = 0;
  for (char c : value) {
    if (c < '0' || c > '9') {
      return false;
    }
    const unsigned digit = static_cast<unsigned>(c - '0');
    if (result > (static_cast<std::uintmax_t>(
                      std::numeric_limits<std::size_t>::max()) -
                  digit) /
                     10) {
      return false;
    }
    result = result * 10 + digit;
  }
  out = static_cast<std::size_t>(result);
  return true;
}

HeaderProgressInfo parseFinalHeaderProgress(std::string_view text) {
  HeaderProgressInfo info;
  // 忽略最后一行未写完的数据，只解析完整行。
  const std::size_t last_newline = text.rfind('\n');
  if (last_newline == std::string_view::npos) {
    return info;
  }
  const std::string_view complete = text.substr(0, last_newline + 1);
  std::size_t last_status = std::string_view::npos;
  std::size_t pos = 0;
  while (pos < complete.size()) {
    const std::size_t nl = complete.find('\n', pos);
    if (nl == std::string_view::npos) {
      break;
    }
    const std::string_view line = complete.substr(pos, nl - pos);
    if (line.rfind("HTTP/", 0) == 0) {
      last_status = pos;
    }
    pos = nl + 1;
  }
  if (last_status == std::string_view::npos) {
    return info;
  }
  pos = last_status;
  const std::size_t status_nl = complete.find('\n', pos);
  if (status_nl == std::string_view::npos) {
    return info;
  }
  pos = status_nl + 1;
  while (pos < complete.size()) {
    const std::size_t nl = complete.find('\n', pos);
    if (nl == std::string_view::npos) {
      break;
    }
    std::string_view line = complete.substr(pos, nl - pos);
    pos = nl + 1;
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    if (line.empty()) {
      break;
    }
    const std::size_t colon = line.find(':');
    if (colon == std::string_view::npos) {
      continue;
    }
    const std::string_view name = trimView(line.substr(0, colon));
    const std::string_view value = trimView(line.substr(colon + 1));
    if (equalsIgnoreCase(name, "Content-Length")) {
      std::size_t parsed = 0;
      if (parseUnsignedSize(value, parsed)) {
        info.hasContentLength = true;
        info.contentLength = parsed;
      }
    } else if (equalsIgnoreCase(name, "Content-Encoding")) {
      if (!value.empty() && !equalsIgnoreCase(value, "identity")) {
        info.encoded = true;
      }
    } else if (equalsIgnoreCase(name, "Transfer-Encoding")) {
      if (containsIgnoreCase(value, "chunked")) {
        info.chunked = true;
      }
    }
  }
  return info;
}

std::string formatSeconds(long milliseconds) {
  char buffer[64];
  std::snprintf(buffer, sizeof(buffer), "%.3f",
                static_cast<double>(milliseconds) / 1000.0);
  return std::string(buffer);
}

std::string formatSizeLimit(std::size_t maxBytes) {
  return "response body exceeds limit of " + std::to_string(maxBytes) +
         " bytes";
}

std::uint64_t fnv1a64(std::string_view value) {
  std::uint64_t hash = 14695981039346656037ULL;
  for (unsigned char c : value) {
    hash ^= c;
    hash *= 1099511628211ULL;
  }
  return hash;
}

std::string shortHash(const std::string& url, std::uint64_t sequence) {
  const std::string input = url + "|" + std::to_string(::getpid()) + "|" +
                            std::to_string(sequence);
  const std::uint64_t hash = fnv1a64(input);
  char buffer[16];
  std::snprintf(buffer, sizeof(buffer), "%08llx",
                static_cast<unsigned long long>(hash & 0xFFFFFFFFULL));
  return std::string(buffer);
}

bool fileExists(const std::string& path) {
  struct stat st {};
  if (::stat(path.c_str(), &st) == 0) {
    return true;
  }
  return errno != ENOENT;
}

std::string resolveCurlProgram() {
  if (const char* override_path = std::getenv("WTREAD_CURL");
      override_path != nullptr && override_path[0] != '\0') {
    return std::string(override_path);
  }
  if (const char* prefix = std::getenv("PREFIX");
      prefix != nullptr && prefix[0] != '\0') {
    const std::string candidate = std::string(prefix) + "/bin/curl";
    if (::access(candidate.c_str(), X_OK) == 0) {
      return candidate;
    }
  }
  return std::string("curl");
}

bool validHeaderValue(std::string_view value) {
  for (unsigned char c : value) {
    if (c == '\r' || c == '\n' || c == '\0') {
      return false;
    }
  }
  return true;
}

int createTempFile(const std::string& path) {
  return ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
}

bool readFileLimited(const std::string& path,
                     std::size_t maxBytes,
                     std::string& out) {
  out.clear();
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return false;
  }
  out.reserve(std::min<std::size_t>(maxBytes, 4096));
  char buffer[4096];
  while (input) {
    input.read(buffer, sizeof(buffer));
    const std::streamsize got = input.gcount();
    if (got <= 0) {
      break;
    }
    const std::size_t add = std::min<std::size_t>(
        static_cast<std::size_t>(got), maxBytes - out.size());
    out.append(buffer, add);
    if (out.size() >= maxBytes) {
      break;
    }
  }
  return true;
}

bool readBodyFile(const std::string& path, std::string& out) {
  out.clear();
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input) {
    return false;
  }
  const std::streamoff size = input.tellg();
  if (size < 0) {
    return false;
  }
  if (static_cast<std::uintmax_t>(size) >
      static_cast<std::uintmax_t>(std::numeric_limits<std::size_t>::max())) {
    return false;
  }
  out.reserve(static_cast<std::size_t>(size));
  input.seekg(0, std::ios::beg);
  if (size > 0) {
    out.resize(static_cast<std::size_t>(size));
    input.read(&out[0], size);
    if (input.gcount() != size) {
      out.clear();
      return false;
    }
  }
  return true;
}

void sleepBriefly() {
  struct timespec ts {};
  ts.tv_sec = 0;
  ts.tv_nsec = 20L * 1000L * 1000L;
  (void)::nanosleep(&ts, nullptr);
}

void terminateChild(pid_t pid, int& status) {
  if (::kill(pid, SIGTERM) != 0 && errno != ESRCH) {
    // 即使 SIGTERM 失败也继续尝试 SIGKILL。
  }
  for (int i = 0; i < 5; ++i) {
    const pid_t waited = ::waitpid(pid, &status, WNOHANG);
    if (waited == pid) {
      return;
    }
    if (waited < 0 && errno != EINTR) {
      break;
    }
    sleepBriefly();
  }
  (void)::kill(pid, SIGKILL);
  while (true) {
    const pid_t waited = ::waitpid(pid, &status, 0);
    if (waited == pid) {
      return;
    }
    if (waited < 0 && errno == EINTR) {
      continue;
    }
    return;
  }
}

Result<FetchResult> fail(ErrorCode code, std::string message) {
  return Fail<FetchResult>(makeError(code, std::move(message)));
}

}  // namespace

Status init() { return Status{}; }

Result<FetchResult> fetch(const FetchOptions& options,
                          const std::atomic_bool* cancel,
                          const FetchProgress& onProgress) {
  if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
    return fail(ErrorCode::Cancelled, "request cancelled");
  }

  Result<std::string> normalized = normalizeUrl(options.url);
  if (!normalized) {
    return Fail<FetchResult>(std::move(*normalized.error));
  }
  const std::string& url = *normalized.value;

  if (!validHeaderValue(options.userAgent) ||
      !validHeaderValue(options.accept)) {
    return fail(ErrorCode::Internal,
                "invalid HTTP header value: contains CR/LF/NUL");
  }

  TempFiles files;
  int meta_fd = -1;
  int err_fd = -1;
  static std::atomic<std::uint64_t> counter{0};

  std::string work_dir;
  {
    std::error_code cwd_error;
    const std::filesystem::path current =
        std::filesystem::current_path(cwd_error);
    work_dir = cwd_error ? std::string(".") : current.string();
  }

  bool created = false;
  for (int attempt = 0; attempt < 100 && !created; ++attempt) {
    const std::uint64_t sequence =
        counter.fetch_add(1, std::memory_order_relaxed);
    const std::string hash = shortHash(url, sequence);
    const std::filesystem::path out_path =
        std::filesystem::path(work_dir) /
        ("wtread_curl_" + hash + ".out.tmp");
    const std::filesystem::path meta_path =
        std::filesystem::path(work_dir) /
        ("wtread_curl_" + hash + ".meta.tmp");
    const std::filesystem::path err_path =
        std::filesystem::path(work_dir) /
        ("wtread_curl_" + hash + ".err.tmp");
    const std::filesystem::path head_path =
        std::filesystem::path(work_dir) /
        ("wtread_curl_" + hash + ".head.tmp");
    files.out = out_path.string();
    files.meta = meta_path.string();
    files.err = err_path.string();
    files.head = head_path.string();
    if (fileExists(files.out) || fileExists(files.meta) ||
        fileExists(files.err) || fileExists(files.head)) {
      continue;
    }

    int out_fd = createTempFile(files.out);
    if (out_fd < 0) {
      if (errno == EEXIST) {
        continue;
      }
      return fail(ErrorCode::Internal,
                  "failed to create temporary curl output file: " +
                      std::string(std::strerror(errno)));
    }
    ::close(out_fd);

    int head_fd = createTempFile(files.head);
    if (head_fd < 0) {
      if (errno == EEXIST) {
        files.cleanup();
        continue;
      }
      return fail(ErrorCode::Internal,
                  "failed to create temporary curl header file: " +
                      std::string(std::strerror(errno)));
    }
    ::close(head_fd);

    meta_fd = createTempFile(files.meta);
    if (meta_fd < 0) {
      if (errno == EEXIST) {
        files.cleanup();
        continue;
      }
      return fail(ErrorCode::Internal,
                  "failed to create temporary curl metadata file: " +
                      std::string(std::strerror(errno)));
    }
    err_fd = createTempFile(files.err);
    if (err_fd < 0) {
      ::close(meta_fd);
      meta_fd = -1;
      if (errno == EEXIST) {
        files.cleanup();
        continue;
      }
      return fail(ErrorCode::Internal,
                  "failed to create temporary curl error file: " +
                      std::string(std::strerror(errno)));
    }
    created = true;
  }

  if (!created) {
    return fail(ErrorCode::Internal,
                "failed to allocate unique temporary curl file names");
  }

  const std::string curl_program = resolveCurlProgram();
  std::vector<std::string> arg_storage;
  arg_storage.reserve(24);
  arg_storage.push_back(curl_program);
  arg_storage.emplace_back("-sS");
  arg_storage.emplace_back("-N");
  arg_storage.emplace_back("-g");
  arg_storage.emplace_back("--compressed");
  arg_storage.emplace_back("-L");
  arg_storage.emplace_back("--max-redirs");
  arg_storage.push_back(
      std::to_string(std::max<long>(0, options.maxRedirects)));
  if (options.connectTimeoutMs > 0) {
    arg_storage.emplace_back("--connect-timeout");
    arg_storage.push_back(formatSeconds(options.connectTimeoutMs));
  }
  if (options.timeoutMs > 0) {
    arg_storage.emplace_back("--max-time");
    arg_storage.push_back(formatSeconds(options.timeoutMs));
  }
  arg_storage.emplace_back("--proto");
  arg_storage.emplace_back("=http,https");
  arg_storage.emplace_back("--proto-redir");
  arg_storage.emplace_back("=http,https");
  arg_storage.emplace_back("-A");
  arg_storage.push_back(options.userAgent);
  if (!options.accept.empty()) {
    arg_storage.emplace_back("-H");
    arg_storage.push_back("Accept: " + options.accept);
  }
  arg_storage.emplace_back("--output");
  arg_storage.push_back(files.out);
  arg_storage.emplace_back("--dump-header");
  arg_storage.push_back(files.head);
  arg_storage.emplace_back("--write-out");
  arg_storage.emplace_back(
      "WTREAD_META\n%{http_code}\n%{content_type}\n%{url_effective}\n");
  arg_storage.emplace_back("--url");
  arg_storage.push_back(url);

  std::vector<char*> argv;
  argv.reserve(arg_storage.size() + 1);
  for (std::string& arg : arg_storage) {
    argv.push_back(arg.data());
  }
  argv.push_back(nullptr);

  posix_spawn_file_actions_t actions;
  if (posix_spawn_file_actions_init(&actions) != 0) {
    ::close(meta_fd);
    ::close(err_fd);
    return fail(ErrorCode::Internal,
                "failed to initialize curl process file actions");
  }
  const int add_close_rc =
      posix_spawn_file_actions_addclose(&actions, STDIN_FILENO);
  const int add_stdout_rc =
      posix_spawn_file_actions_adddup2(&actions, meta_fd, STDOUT_FILENO);
  const int add_stderr_rc =
      posix_spawn_file_actions_adddup2(&actions, err_fd, STDERR_FILENO);
  if (add_close_rc != 0 || add_stdout_rc != 0 || add_stderr_rc != 0) {
    posix_spawn_file_actions_destroy(&actions);
    ::close(meta_fd);
    ::close(err_fd);
    return fail(ErrorCode::Internal,
                "failed to configure curl process file actions");
  }

  pid_t pid = 0;
  const int spawn_rc = posix_spawnp(&pid, curl_program.c_str(), &actions,
                                    nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  ::close(meta_fd);
  ::close(err_fd);
  meta_fd = -1;
  err_fd = -1;

  if (spawn_rc != 0) {
    return fail(ErrorCode::Internal,
                "failed to execute curl: " + std::string(std::strerror(spawn_rc)));
  }

  bool exited = false;
  bool cancelled = false;
  bool oversize = false;
  bool progress_failed = false;
  bool wait_failed = false;
  int status = 0;
  std::uint64_t last_reported = std::numeric_limits<std::uint64_t>::max();
  std::size_t last_reported_total = std::numeric_limits<std::size_t>::max();

  while (!exited) {
    if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
      cancelled = true;
      break;
    }
    const pid_t waited = ::waitpid(pid, &status, WNOHANG);
    if (waited == pid) {
      exited = true;
      break;
    }
    if (waited < 0) {
      if (errno == EINTR) {
        continue;
      }
      wait_failed = true;
      break;
    }

    struct stat st {};
    std::uint64_t current_size = 0;
    if (::stat(files.out.c_str(), &st) == 0 && st.st_size > 0) {
      current_size = static_cast<std::uint64_t>(st.st_size);
    }
    if (options.maxBytes != 0 && current_size > options.maxBytes) {
      oversize = true;
      break;
    }

    std::size_t current_total = 0;
    std::string head_text;
    if (readFileLimited(files.head, kMaxHeadBytes, head_text)) {
      const HeaderProgressInfo header = parseFinalHeaderProgress(head_text);
      if (header.hasContentLength && !header.encoded && !header.chunked) {
        current_total = header.contentLength;
      }
    }
    if (onProgress &&
        (current_size != last_reported ||
         current_total != last_reported_total)) {
      last_reported = current_size;
      last_reported_total = current_total;
      try {
        onProgress(static_cast<std::size_t>(current_size), current_total);
      } catch (...) {
        progress_failed = true;
        break;
      }
    }
    sleepBriefly();
  }

  if (!exited) {
    terminateChild(pid, status);
  }

  if (wait_failed) {
    return fail(ErrorCode::Internal, "failed to wait for curl process");
  }
  if (cancelled ||
      (cancel != nullptr && cancel->load(std::memory_order_relaxed))) {
    return fail(ErrorCode::Cancelled, "request cancelled");
  }
  if (progress_failed) {
    return fail(ErrorCode::Internal,
                "progress callback threw an exception");
  }
  if (oversize) {
    return fail(ErrorCode::TooLarge, formatSizeLimit(options.maxBytes));
  }

  struct stat final_stat {};
  if (::stat(files.out.c_str(), &final_stat) == 0 && final_stat.st_size > 0 &&
      options.maxBytes != 0 &&
      static_cast<std::uint64_t>(final_stat.st_size) > options.maxBytes) {
    return fail(ErrorCode::TooLarge, formatSizeLimit(options.maxBytes));
  }

  std::string err_text;
  (void)readFileLimited(files.err, kMaxErrBytes, err_text);
  err_text = trimCopy(err_text);

  if (WIFSIGNALED(status)) {
    return fail(ErrorCode::NetworkError,
                "curl terminated by signal " +
                    std::to_string(WTERMSIG(status)));
  }
  if (!WIFEXITED(status)) {
    return fail(ErrorCode::Internal, "curl terminated unexpectedly");
  }
  const int exit_code = WEXITSTATUS(status);
  if (exit_code != 0) {
    const std::string detail =
        err_text.empty() ? ("curl exit code " + std::to_string(exit_code))
                         : err_text;
    if (exit_code == 28) {
      return fail(ErrorCode::NetworkError, "request timed out: " + detail);
    }
    return fail(ErrorCode::NetworkError, "curl request failed: " + detail);
  }

  if (onProgress) {
    // 子进程结束后可能还有少量大小变化，补发一次最终进度。
    struct stat st {};
    if (::stat(files.out.c_str(), &st) == 0 && st.st_size > 0) {
      const std::uint64_t final_size = static_cast<std::uint64_t>(st.st_size);
      std::size_t final_total = 0;
      std::string head_text;
      if (readFileLimited(files.head, kMaxHeadBytes, head_text)) {
        const HeaderProgressInfo header = parseFinalHeaderProgress(head_text);
        if (header.hasContentLength && !header.encoded && !header.chunked) {
          final_total = header.contentLength;
        }
      }
      if (final_size != last_reported ||
          final_total != last_reported_total) {
        try {
          onProgress(static_cast<std::size_t>(final_size), final_total);
        } catch (...) {
          return fail(ErrorCode::Internal,
                      "progress callback threw an exception");
        }
      }
    }
  }

  std::string meta_text;
  if (!readFileLimited(files.meta, kMaxMetaBytes, meta_text)) {
    return fail(ErrorCode::Internal,
                "failed to read curl metadata temporary file");
  }

  std::vector<std::string> meta_lines;
  {
    std::size_t start = 0;
    while (start <= meta_text.size()) {
      const std::size_t nl = meta_text.find('\n', start);
      if (nl == std::string::npos) {
        meta_lines.push_back(meta_text.substr(start));
        break;
      }
      meta_lines.push_back(meta_text.substr(start, nl - start));
      start = nl + 1;
    }
  }
  if (meta_lines.size() < 4 || meta_lines[0] != "WTREAD_META") {
    return fail(ErrorCode::Internal, "failed to parse curl metadata");
  }
  const std::string http_code_text = trimCopy(meta_lines[1]);
  const std::string content_type_text = trimCopy(meta_lines[2]);
  const std::string effective_url = trimCopy(meta_lines[3]);

  char* code_end = nullptr;
  errno = 0;
  const long http_status_long =
      std::strtol(http_code_text.c_str(), &code_end, 10);
  if (errno != 0 || code_end == http_code_text.c_str() || *code_end != '\0' ||
      http_status_long < 0 || http_status_long > 999) {
    return fail(ErrorCode::Internal, "invalid HTTP status from curl");
  }
  const long http_status = http_status_long;

  if (http_status < 200 || http_status >= 300) {
    return Fail<FetchResult>(makeError(
        ErrorCode::HttpError, "HTTP status " + std::to_string(http_status),
        http_status));
  }

  std::string contentType;
  std::string charset;
  parseContentTypeValue(content_type_text, &contentType, &charset);
  if (contentType.empty()) {
    return fail(ErrorCode::UnsupportedContent,
                "missing Content-Type; expected text/html or application/xhtml+xml");
  }
  if (contentType != "text/html" &&
      contentType != "application/xhtml+xml") {
    return fail(ErrorCode::UnsupportedContent,
                "unsupported Content-Type: " + contentType);
  }

  std::string body;
  if (!readBodyFile(files.out, body)) {
    return fail(ErrorCode::Internal,
                "failed to read curl output temporary file");
  }

  FetchResult result;
  result.body = std::move(body);
  result.contentType = std::move(contentType);
  result.charset = std::move(charset);
  result.httpStatus = http_status;
  result.finalUrl = effective_url.empty() ? url : effective_url;
  return Ok(std::move(result));
}

}  // namespace http_backend
}  // namespace core
