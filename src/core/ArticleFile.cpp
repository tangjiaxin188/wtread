#include "ArticleFile.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace core {
namespace {

constexpr std::uint32_t kFormatVersion = 1;
constexpr std::uint32_t kHeaderSize = 256;
constexpr std::uint32_t kMinChunkSize = 256;
constexpr std::uint32_t kMaxChunkSize = 1024u * 1024u;
constexpr std::uint64_t kDataAlignment = 4096;
constexpr std::uint64_t kMetadataOffset = kHeaderSize;
constexpr std::uint64_t kProgressOffset = 64;  // progressChunk u64 + progressOffset u32
constexpr char kMagic[4] = {'W', 'T', 'R', 'D'};

constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

void putU32LE(char* p, std::uint32_t value) {
  p[0] = static_cast<char>(value & 0xFFu);
  p[1] = static_cast<char>((value >> 8) & 0xFFu);
  p[2] = static_cast<char>((value >> 16) & 0xFFu);
  p[3] = static_cast<char>((value >> 24) & 0xFFu);
}

void putU64LE(char* p, std::uint64_t value) {
  putU32LE(p, static_cast<std::uint32_t>(value & 0xFFFFFFFFULL));
  putU32LE(p + 4, static_cast<std::uint32_t>((value >> 32) & 0xFFFFFFFFULL));
}

std::uint32_t getU32LE(const char* p) {
  return static_cast<std::uint32_t>(static_cast<unsigned char>(p[0])) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(p[1])) << 8) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(p[2])) << 16) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(p[3])) << 24);
}

std::uint64_t getU64LE(const char* p) {
  return static_cast<std::uint64_t>(getU32LE(p)) |
         (static_cast<std::uint64_t>(getU32LE(p + 4)) << 32);
}

Error fileError(const char* what, const std::filesystem::path& path) {
  return makeError(ErrorCode::Internal,
                   std::string(what) + " " + path.string() + ": " +
                       std::strerror(errno));
}

Status fileStatus(const char* what, const std::filesystem::path& path) {
  return Status{fileError(what, path)};
}

bool writeAll(int fd, const void* data, std::size_t size) {
  const char* p = static_cast<const char*>(data);
  std::size_t done = 0;
  while (done < size) {
    const ssize_t n = ::write(fd, p + done, size - done);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (n == 0) {
      errno = EIO;
      return false;
    }
    done += static_cast<std::size_t>(n);
  }
  return true;
}

bool pwriteAll(int fd, const void* data, std::size_t size, std::uint64_t offset) {
  if (size == 0) {
    return true;
  }
  if (offset > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
    errno = EOVERFLOW;
    return false;
  }
  const char* p = static_cast<const char*>(data);
  std::size_t done = 0;
  while (done < size) {
    const ssize_t n = ::pwrite(
        fd, p + done, size - done,
        static_cast<off_t>(offset + static_cast<std::uint64_t>(done)));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (n == 0) {
      errno = EIO;
      return false;
    }
    done += static_cast<std::size_t>(n);
  }
  return true;
}

bool preadAll(int fd, void* data, std::size_t size, std::uint64_t offset) {
  if (size == 0) {
    return true;
  }
  if (offset > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
    errno = EOVERFLOW;
    return false;
  }
  char* p = static_cast<char*>(data);
  std::size_t done = 0;
  while (done < size) {
    const ssize_t n = ::pread(
        fd, p + done, size - done,
        static_cast<off_t>(offset + static_cast<std::uint64_t>(done)));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (n == 0) {
      errno = EIO;
      return false;
    }
    done += static_cast<std::size_t>(n);
  }
  return true;
}

class FdGuard {
 public:
  explicit FdGuard(int fd = -1) noexcept : fd_(fd) {}
  ~FdGuard() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }
  FdGuard(const FdGuard&) = delete;
  FdGuard& operator=(const FdGuard&) = delete;

  int get() const noexcept { return fd_; }

  int release() noexcept {
    const int fd = fd_;
    fd_ = -1;
    return fd;
  }

  void reset(int fd = -1) noexcept {
    if (fd_ >= 0) {
      ::close(fd_);
    }
    fd_ = fd;
  }

 private:
  int fd_ = -1;
};

class TempFileGuard {
 public:
  explicit TempFileGuard(std::filesystem::path path) : path_(std::move(path)) {}
  ~TempFileGuard() {
    if (active_) {
      std::error_code ec;
      std::filesystem::remove(path_, ec);
    }
  }
  TempFileGuard(const TempFileGuard&) = delete;
  TempFileGuard& operator=(const TempFileGuard&) = delete;

  void commit() noexcept { active_ = false; }

 private:
  std::filesystem::path path_;
  bool active_ = true;
};

bool alignUp(std::uint64_t value, std::uint64_t alignment, std::uint64_t& out) {
  if (alignment == 0) {
    return false;
  }
  const std::uint64_t remainder = value % alignment;
  if (remainder == 0) {
    out = value;
    return true;
  }
  const std::uint64_t add = alignment - remainder;
  if (value > std::numeric_limits<std::uint64_t>::max() - add) {
    return false;
  }
  out = value + add;
  return true;
}

std::string normalizeNewlines(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '\r') {
      if (i + 1 < text.size() && text[i + 1] == '\n') {
        ++i;
      }
      out.push_back('\n');
    } else {
      out.push_back(c);
    }
  }
  return out;
}

bool hasVisibleText(std::string_view text) {
  for (char c : text) {
    if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
      return true;
    }
  }
  return false;
}

class ChunkWriter {
 public:
  ChunkWriter(int fd,
              std::uint32_t chunkSize,
              const std::filesystem::path& path)
      : fd_(fd),
        chunkSize_(chunkSize),
        slotSize_(chunkSize + 4),
        path_(path) {
    buffer_.reserve(chunkSize_);
    slot_.resize(slotSize_);
  }

  Status append(std::string_view text) {
    std::size_t i = 0;
    while (i < text.size()) {
      const unsigned char c = static_cast<unsigned char>(text[i]);
      std::size_t charLen = 1;
      if ((c & 0x80u) == 0) {
        charLen = 1;
      } else if ((c & 0xE0u) == 0xC0u) {
        charLen = 2;
      } else if ((c & 0xF0u) == 0xE0u) {
        charLen = 3;
      } else if ((c & 0xF8u) == 0xF0u) {
        charLen = 4;
      } else {
        charLen = 1;
      }
      if (i + charLen > text.size()) {
        charLen = 1;
      }

      if (buffer_.size() + charLen > chunkSize_) {
        Status status = flush();
        if (!status) {
          return status;
        }
      }

      for (std::size_t j = 0; j < charLen; ++j) {
        const unsigned char byte =
            static_cast<unsigned char>(text[i + j]);
        hash_ ^= byte;
        hash_ *= kFnvPrime;
      }
      buffer_.append(text.data() + i, charLen);
      i += charLen;
    }
    return Status{};
  }

  Status flush() {
    if (buffer_.empty()) {
      return Status{};
    }
    std::fill(slot_.begin(), slot_.end(), '\0');
    putU32LE(slot_.data(), static_cast<std::uint32_t>(buffer_.size()));
    std::memcpy(slot_.data() + 4, buffer_.data(), buffer_.size());
    if (!writeAll(fd_, slot_.data(), slot_.size())) {
      return fileStatus("failed to write chunk to", path_);
    }
    ++chunkCount_;
    buffer_.clear();
    return Status{};
  }

  std::uint64_t chunkCount() const noexcept { return chunkCount_; }
  std::uint64_t contentHash() const noexcept { return hash_; }

 private:
  int fd_ = -1;
  std::uint32_t chunkSize_ = 0;
  std::uint32_t slotSize_ = 0;
  std::filesystem::path path_;
  std::string buffer_;
  std::vector<char> slot_;
  std::uint64_t chunkCount_ = 0;
  std::uint64_t hash_ = kFnvOffsetBasis;
};

Status appendLinesWithPrefixes(ChunkWriter& writer,
                               const std::string& text,
                               std::string_view firstPrefix,
                               std::string_view continuationPrefix) {
  std::size_t start = 0;
  bool first = true;
  while (true) {
    const std::size_t end = text.find('\n', start);
    const std::size_t length =
        (end == std::string::npos ? text.size() : end) - start;
    const std::string_view line(text.data() + start, length);
    if (!first) {
      Status status = writer.append("\n");
      if (!status) {
        return status;
      }
    }
    Status status = writer.append(first ? firstPrefix : continuationPrefix);
    if (!status) {
      return status;
    }
    status = writer.append(line);
    if (!status) {
      return status;
    }
    first = false;
    if (end == std::string::npos) {
      break;
    }
    start = end + 1;
  }
  return Status{};
}

bool startsWithText(std::string_view text, std::string_view prefix) {
  return text.size() >= prefix.size() &&
         text.substr(0, prefix.size()) == prefix;
}

bool paragraphLineNeedsEscape(std::string_view line) {
  if (line.empty()) {
    return false;
  }
  const char first = line[0];
  if (first == '\\' || first == '#' || first == '`') {
    return true;
  }
  if (startsWithText(line, "│ ") || startsWithText(line, "[图片") ||
      startsWithText(line, "• ") || startsWithText(line, "◦ ")) {
    return true;
  }
  if (static_cast<unsigned char>(line[0]) == 0xE2 &&
      line.size() >= 3 &&
      static_cast<unsigned char>(line[1]) == 0x94 &&
      static_cast<unsigned char>(line[2]) == 0x80) {
    // 以 ─ 开头，可能被识别成分隔线
    return true;
  }
  std::size_t spaces = 0;
  while (spaces < line.size() && line[spaces] == ' ') {
    ++spaces;
  }
  if (spaces < line.size()) {
    const std::string_view rest = line.substr(spaces);
    if (startsWithText(rest, "• ") || startsWithText(rest, "◦ ")) {
      return true;
    }
    std::size_t digits = 0;
    while (digits < rest.size() && rest[digits] >= '0' &&
           rest[digits] <= '9') {
      ++digits;
    }
    if (digits > 0 && digits + 2 <= rest.size() && rest[digits] == '.' &&
        rest[digits + 1] == ' ') {
      return true;
    }
  }
  return false;
}

Status appendEscapedParagraph(ChunkWriter& writer, std::string_view text) {
  std::size_t start = 0;
  bool first = true;
  while (true) {
    const std::size_t end = text.find('\n', start);
    const std::size_t length =
        (end == std::string_view::npos ? text.size() : end) - start;
    const std::string_view line = text.substr(start, length);
    if (!first) {
      Status status = writer.append("\n");
      if (!status) {
        return status;
      }
    }
    if (paragraphLineNeedsEscape(line)) {
      Status status = writer.append("\\");
      if (!status) {
        return status;
      }
    }
    if (!line.empty()) {
      Status status = writer.append(line);
      if (!status) {
        return status;
      }
    }
    first = false;
    if (end == std::string_view::npos) {
      break;
    }
    start = end + 1;
  }
  return Status{};
}

Status formatArticle(const Article& article, ChunkWriter& writer) {
  bool hasOutput = false;
  std::vector<std::uint32_t> orderedCounters;

  Status headerStatus = writer.append("!wtread-fmt 2\n");
  if (!headerStatus) {
    return headerStatus;
  }

  auto beginBlock = [&]() -> Status {
    if (hasOutput) {
      return writer.append("\n\n");
    }
    return Status{};
  };

  for (const ContentBlock& block : article.blocks) {
    if (block.type != BlockType::ListItem) {
      orderedCounters.clear();
    }

    switch (block.type) {
      case BlockType::Paragraph: {
        const std::string text = normalizeNewlines(block.text);
        if (!hasVisibleText(text)) {
          break;
        }
        Status status = beginBlock();
        if (!status) {
          return status;
        }
        status = appendEscapedParagraph(writer, text);
        if (!status) {
          return status;
        }
        hasOutput = true;
        break;
      }

      case BlockType::Heading: {
        const std::string text = normalizeNewlines(block.text);
        if (!hasVisibleText(text)) {
          break;
        }
        int level = block.level;
        if (level < 1) {
          level = 1;
        } else if (level > 6) {
          level = 6;
        }
        Status status = beginBlock();
        if (!status) {
          return status;
        }
        std::string marker(static_cast<std::size_t>(level), '#');
        marker.push_back(' ');
        status = writer.append(marker);
        if (!status) {
          return status;
        }
        // 标题内的换行会破坏标记结构，压成空格。
        std::string oneLine = text;
        std::replace(oneLine.begin(), oneLine.end(), '\n', ' ');
        status = writer.append(oneLine);
        if (!status) {
          return status;
        }
        hasOutput = true;
        break;
      }

      case BlockType::ListItem: {
        const std::string text = normalizeNewlines(block.text);
        if (!hasVisibleText(text)) {
          break;
        }
        int level = block.level < 0 ? 0 : block.level;
        if (level > 32) {
          level = 32;
        }
        const std::size_t levelIndex = static_cast<std::size_t>(level);
        if (orderedCounters.size() <= levelIndex) {
          orderedCounters.resize(levelIndex + 1, 0);
        }
        for (std::size_t deeper = levelIndex + 1;
             deeper < orderedCounters.size(); ++deeper) {
          orderedCounters[deeper] = 0;
        }

        std::string marker;
        if (block.ordered) {
          orderedCounters[levelIndex] += 1;
          marker = std::to_string(orderedCounters[levelIndex]) + ". ";
        } else {
          orderedCounters[levelIndex] = 0;
          marker = "• ";
        }

        const std::string indent(levelIndex * 2, ' ');
        const std::string firstPrefix = indent + marker;
        // 续行显式加反斜杠，避免正文本身以列表标记开头时被误判。
        const std::string continuationPrefix = indent + "  \\";

        Status status = beginBlock();
        if (!status) {
          return status;
        }
        status = appendLinesWithPrefixes(writer, text, firstPrefix,
                                         continuationPrefix);
        if (!status) {
          return status;
        }
        hasOutput = true;
        break;
      }

      case BlockType::Quote: {
        const std::string text = normalizeNewlines(block.text);
        if (!hasVisibleText(text)) {
          break;
        }
        Status status = beginBlock();
        if (!status) {
          return status;
        }
        status = appendLinesWithPrefixes(writer, text, "│ ", "│ ");
        if (!status) {
          return status;
        }
        hasOutput = true;
        break;
      }

      case BlockType::Code: {
        const std::string text = normalizeNewlines(block.text);
        if (!hasVisibleText(text)) {
          break;
        }
        std::size_t max_run = 0;
        std::size_t run = 0;
        for (char c : text) {
          if (c == '`') {
            ++run;
            max_run = std::max(max_run, run);
          } else {
            run = 0;
          }
        }
        const std::size_t fence_length = std::max<std::size_t>(3, max_run + 1);
        const std::string fence(fence_length, '`');
        Status status = beginBlock();
        if (!status) {
          return status;
        }
        status = writer.append(fence);
        if (!status) {
          return status;
        }
        status = writer.append("\n");
        if (!status) {
          return status;
        }
        status = writer.append(text);
        if (!status) {
          return status;
        }
        status = writer.append("\n");
        if (!status) {
          return status;
        }
        status = writer.append(fence);
        if (!status) {
          return status;
        }
        hasOutput = true;
        break;
      }

      case BlockType::Image: {
        auto singleLine = [](std::string value) {
          for (char& c : value) {
            if (c == '\r' || c == '\n') {
              c = ' ';
            }
          }
          return value;
        };
        std::string placeholder = "[图片";
        if (!block.alt.empty()) {
          placeholder += ": " + singleLine(block.alt);
        }
        placeholder += "]";
        if (!block.src.empty()) {
          placeholder += " (" + singleLine(block.src) + ")";
        }
        Status status = beginBlock();
        if (!status) {
          return status;
        }
        status = writer.append(placeholder);
        if (!status) {
          return status;
        }
        hasOutput = true;
        break;
      }

      case BlockType::Separator: {
        Status status = beginBlock();
        if (!status) {
          return status;
        }
        status = writer.append("────────────────");
        if (!status) {
          return status;
        }
        hasOutput = true;
        break;
      }
    }
  }

  if (hasOutput) {
    return writer.append("\n");
  }
  return Status{};
}

std::string serializeMetadata(const Article& article) {
  nlohmann::ordered_json json = nlohmann::ordered_json::object();
  json["url"] = article.url;
  json["title"] = article.title;
  json["byline"] = article.byline;
  json["dir"] = article.dir;
  json["lang"] = article.lang;
  json["siteName"] = article.siteName;
  json["publishedTime"] = article.publishedTime;
  json["excerpt"] = article.excerpt;
  json["length"] = article.length;
  return json.dump(-1, ' ', false,
                   nlohmann::json::error_handler_t::replace);
}

Result<ArticleMetadata> parseMetadata(std::string_view text,
                                      const std::filesystem::path& path) {
  const nlohmann::json root =
      nlohmann::json::parse(text.begin(), text.end(), nullptr,
                            /*allow_exceptions=*/false);
  if (root.is_discarded()) {
    return Fail<ArticleMetadata>(makeError(
        ErrorCode::JsonError, path.string() + ": metadata JSON is invalid"));
  }
  if (!root.is_object()) {
    return Fail<ArticleMetadata>(makeError(
        ErrorCode::JsonError,
        path.string() + ": metadata JSON top-level must be an object"));
  }

  ArticleMetadata metadata;
  struct Field {
    const char* key;
    std::string* target;
  };
  const Field fields[] = {
      {"url", &metadata.url},
      {"title", &metadata.title},
      {"byline", &metadata.byline},
      {"dir", &metadata.dir},
      {"lang", &metadata.lang},
      {"siteName", &metadata.siteName},
      {"publishedTime", &metadata.publishedTime},
      {"excerpt", &metadata.excerpt},
  };
  for (const Field& field : fields) {
    const auto it = root.find(field.key);
    if (it == root.end() || it->is_null()) {
      continue;
    }
    if (!it->is_string()) {
      return Fail<ArticleMetadata>(makeError(
          ErrorCode::JsonError,
          path.string() + ": metadata." + field.key +
              " must be a string"));
    }
    *field.target = it->get<std::string>();
  }

  const auto lengthIt = root.find("length");
  if (lengthIt != root.end() && !lengthIt->is_null()) {
    if (lengthIt->is_number_unsigned()) {
      const auto value = lengthIt->get<std::uint64_t>();
      if (value > std::numeric_limits<std::size_t>::max()) {
        return Fail<ArticleMetadata>(makeError(
            ErrorCode::JsonError,
            path.string() + ": metadata.length is too large"));
      }
      metadata.length = static_cast<std::size_t>(value);
    } else if (lengthIt->is_number_integer()) {
      const auto value = lengthIt->get<std::int64_t>();
      if (value < 0) {
        return Fail<ArticleMetadata>(makeError(
            ErrorCode::JsonError,
            path.string() + ": metadata.length must be non-negative"));
      }
      metadata.length = static_cast<std::size_t>(value);
    } else {
      return Fail<ArticleMetadata>(makeError(
          ErrorCode::JsonError,
          path.string() + ": metadata.length must be an integer"));
    }
  }
  return Ok(std::move(metadata));
}

std::array<char, kHeaderSize> buildHeader(std::uint32_t chunkSize,
                                         std::uint64_t chunkCount,
                                         std::uint64_t metadataLength,
                                         std::uint64_t dataOffset,
                                         std::uint64_t contentHash) {
  std::array<char, kHeaderSize> header{};
  std::memcpy(header.data(), kMagic, 4);
  putU32LE(header.data() + 4, kFormatVersion);
  putU32LE(header.data() + 8, kHeaderSize);
  putU32LE(header.data() + 12, chunkSize);
  putU32LE(header.data() + 16, chunkSize + 4);
  putU32LE(header.data() + 20, 0);  // flags
  putU64LE(header.data() + 24, chunkCount);
  putU64LE(header.data() + 32, kMetadataOffset);
  putU64LE(header.data() + 40, metadataLength);
  putU64LE(header.data() + 48, dataOffset);
  putU64LE(header.data() + 56, contentHash);
  putU64LE(header.data() + 64, 0);  // progressChunk
  putU32LE(header.data() + 72, 0);  // progressOffset
  return header;
}

Status writeFileImpl(const std::filesystem::path& path,
                     const Article& article,
                     std::uint32_t chunkSize) {
  if (chunkSize < kMinChunkSize || chunkSize > kMaxChunkSize) {
    return Status{makeError(
        ErrorCode::Internal,
        "invalid chunkSize, expected range [" + std::to_string(kMinChunkSize) +
            ", " + std::to_string(kMaxChunkSize) + "]")};
  }
  if (path.empty()) {
    return Status{
        makeError(ErrorCode::Internal, "ArticleFile path is empty")};
  }

  const std::filesystem::path parent = path.parent_path();
  if (!parent.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      return Status{makeError(ErrorCode::Internal,
                              "failed to create directory " +
                                  parent.string() + ": " + ec.message())};
    }
  }

  const std::string metadataText = serializeMetadata(article);
  const std::uint64_t metadataLength =
      static_cast<std::uint64_t>(metadataText.size());
  const std::uint64_t metadataEnd = kMetadataOffset + metadataLength;
  if (metadataEnd < kMetadataOffset) {
    return Status{makeError(ErrorCode::Internal, "metadata size overflow")};
  }
  std::uint64_t dataOffset = 0;
  if (!alignUp(metadataEnd, kDataAlignment, dataOffset)) {
    return Status{makeError(ErrorCode::Internal, "data offset overflow")};
  }

  const std::filesystem::path tempPath(path.string() + ".tmp");
  TempFileGuard tempGuard(tempPath);

  const int fd =
      ::open(tempPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) {
    return fileStatus("failed to create temporary ArticleFile", tempPath);
  }
  FdGuard fdGuard(fd);

  const std::array<char, kHeaderSize> placeholder{};
  if (!writeAll(fd, placeholder.data(), placeholder.size())) {
    return fileStatus("failed to write ArticleFile header to", tempPath);
  }
  if (!metadataText.empty() &&
      !writeAll(fd, metadataText.data(), metadataText.size())) {
    return fileStatus("failed to write ArticleFile metadata to", tempPath);
  }

  const std::uint64_t padding = dataOffset - metadataEnd;
  if (padding > 0) {
    const std::vector<char> zeros(static_cast<std::size_t>(padding), '\0');
    if (!writeAll(fd, zeros.data(), zeros.size())) {
      return fileStatus("failed to write ArticleFile padding to", tempPath);
    }
  }

  ChunkWriter writer(fd, chunkSize, tempPath);
  Status formatStatus = formatArticle(article, writer);
  if (!formatStatus) {
    return formatStatus;
  }
  formatStatus = writer.flush();
  if (!formatStatus) {
    return formatStatus;
  }

  const std::array<char, kHeaderSize> header =
      buildHeader(chunkSize, writer.chunkCount(), metadataLength, dataOffset,
                  writer.contentHash());
  if (!pwriteAll(fd, header.data(), header.size(), 0)) {
    return fileStatus("failed to finalize ArticleFile header of", tempPath);
  }

  fdGuard.reset();
  if (::rename(tempPath.c_str(), path.c_str()) != 0) {
    return fileStatus("failed to rename temporary ArticleFile to", path);
  }
  tempGuard.commit();
  return Status{};
}

}  // namespace

Status ArticleFile::write(const std::filesystem::path& path,
                          const Article& article,
                          std::uint32_t chunkSize) {
  try {
    return writeFileImpl(path, article, chunkSize);
  } catch (const std::exception& e) {
    return Status{makeError(
        ErrorCode::Internal,
        std::string("failed to write ArticleFile: ") + e.what())};
  } catch (...) {
    return Status{makeError(
        ErrorCode::Internal, "failed to write ArticleFile: unknown error")};
  }
}

Result<std::unique_ptr<ArticleFile>> ArticleFile::open(
    const std::filesystem::path& path,
    bool writable) {
  try {
    const int flags = (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC;
    const int fd = ::open(path.c_str(), flags);
    if (fd < 0) {
      return Fail<std::unique_ptr<ArticleFile>>(
          fileError("failed to open ArticleFile", path));
    }
    FdGuard fdGuard(fd);

    struct stat statBuffer {};
    if (::fstat(fd, &statBuffer) != 0) {
      return Fail<std::unique_ptr<ArticleFile>>(
          fileError("failed to stat ArticleFile", path));
    }
    if (statBuffer.st_size < 0) {
      return Fail<std::unique_ptr<ArticleFile>>(makeError(
          ErrorCode::Internal, path.string() + ": invalid file size"));
    }
    const std::uint64_t fileSize =
        static_cast<std::uint64_t>(statBuffer.st_size);
    if (fileSize < kHeaderSize) {
      return Fail<std::unique_ptr<ArticleFile>>(makeError(
          ErrorCode::Internal, path.string() + ": truncated ArticleFile header"));
    }

    std::array<char, kHeaderSize> header{};
    if (!preadAll(fd, header.data(), header.size(), 0)) {
      return Fail<std::unique_ptr<ArticleFile>>(
          fileError("failed to read ArticleFile header", path));
    }

    if (std::memcmp(header.data(), kMagic, 4) != 0) {
      return Fail<std::unique_ptr<ArticleFile>>(makeError(
          ErrorCode::Internal, path.string() + ": invalid ArticleFile magic"));
    }
    const std::uint32_t version = getU32LE(header.data() + 4);
    if (version != kFormatVersion) {
      return Fail<std::unique_ptr<ArticleFile>>(makeError(
          ErrorCode::Internal,
          path.string() + ": unsupported ArticleFile version " +
              std::to_string(version)));
    }
    const std::uint32_t headerSize = getU32LE(header.data() + 8);
    if (headerSize != kHeaderSize) {
      return Fail<std::unique_ptr<ArticleFile>>(makeError(
          ErrorCode::Internal,
          path.string() + ": invalid ArticleFile header size"));
    }
    const std::uint32_t chunkSize = getU32LE(header.data() + 12);
    if (chunkSize < kMinChunkSize || chunkSize > kMaxChunkSize) {
      return Fail<std::unique_ptr<ArticleFile>>(makeError(
          ErrorCode::Internal,
          path.string() + ": invalid ArticleFile chunk size"));
    }
    const std::uint32_t slotSize = getU32LE(header.data() + 16);
    if (slotSize != chunkSize + 4) {
      return Fail<std::unique_ptr<ArticleFile>>(makeError(
          ErrorCode::Internal,
          path.string() + ": invalid ArticleFile slot size"));
    }
    const std::uint32_t flagsValue = getU32LE(header.data() + 20);
    if (flagsValue != 0) {
      return Fail<std::unique_ptr<ArticleFile>>(makeError(
          ErrorCode::Internal,
          path.string() + ": unsupported ArticleFile flags"));
    }

    const std::uint64_t chunkCount = getU64LE(header.data() + 24);
    const std::uint64_t metadataOffset = getU64LE(header.data() + 32);
    const std::uint64_t metadataLength = getU64LE(header.data() + 40);
    const std::uint64_t dataOffset = getU64LE(header.data() + 48);
    const std::uint64_t contentHash = getU64LE(header.data() + 56);

    if (metadataOffset != kMetadataOffset) {
      return Fail<std::unique_ptr<ArticleFile>>(makeError(
          ErrorCode::Internal,
          path.string() + ": invalid ArticleFile metadata offset"));
    }
    if (metadataOffset > fileSize || metadataLength > fileSize - metadataOffset) {
      return Fail<std::unique_ptr<ArticleFile>>(makeError(
          ErrorCode::Internal,
          path.string() + ": truncated ArticleFile metadata"));
    }
    if (metadataLength > std::numeric_limits<std::size_t>::max()) {
      return Fail<std::unique_ptr<ArticleFile>>(makeError(
          ErrorCode::Internal,
          path.string() + ": ArticleFile metadata too large"));
    }
    const std::uint64_t metadataEnd = metadataOffset + metadataLength;
    if (dataOffset < metadataEnd || dataOffset > fileSize ||
        dataOffset % kDataAlignment != 0) {
      return Fail<std::unique_ptr<ArticleFile>>(makeError(
          ErrorCode::Internal,
          path.string() + ": invalid ArticleFile data offset"));
    }
    if (slotSize == 0 ||
        chunkCount > (fileSize - dataOffset) / slotSize) {
      return Fail<std::unique_ptr<ArticleFile>>(makeError(
          ErrorCode::Internal,
          path.string() + ": truncated or corrupt ArticleFile chunks"));
    }

    std::string metadataText(static_cast<std::size_t>(metadataLength), '\0');
    if (!preadAll(fd, metadataText.data(), metadataText.size(),
                  metadataOffset)) {
      return Fail<std::unique_ptr<ArticleFile>>(
          fileError("failed to read ArticleFile metadata from", path));
    }
    auto metadataResult = parseMetadata(metadataText, path);
    if (!metadataResult) {
      return Fail<std::unique_ptr<ArticleFile>>(
          std::move(*metadataResult.error));
    }

    auto file = std::unique_ptr<ArticleFile>(new ArticleFile());
    file->fd_ = fdGuard.release();
    file->path_ = path;
    file->writable_ = writable;
    file->metadata_ = std::move(*metadataResult.value);
    file->chunkSize_ = chunkSize;
    file->slotSize_ = slotSize;
    file->chunkCount_ = chunkCount;
    file->dataOffset_ = dataOffset;
    file->contentHash_ = contentHash;
    return Ok(std::move(file));
  } catch (const std::exception& e) {
    return Fail<std::unique_ptr<ArticleFile>>(makeError(
        ErrorCode::Internal,
        std::string("failed to open ArticleFile: ") + e.what()));
  } catch (...) {
    return Fail<std::unique_ptr<ArticleFile>>(makeError(
        ErrorCode::Internal, "failed to open ArticleFile: unknown error"));
  }
}

ArticleFile::~ArticleFile() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

Result<Chunk> ArticleFile::readChunk(std::uint64_t index) const {
  try {
    if (fd_ < 0) {
      return Fail<Chunk>(
          makeError(ErrorCode::Internal, "ArticleFile is not open"));
    }
    if (index >= chunkCount_) {
      return Fail<Chunk>(makeError(
          ErrorCode::Internal,
          "chunk index out of range: " + std::to_string(index) +
              " (chunkCount=" + std::to_string(chunkCount_) + ")"));
    }
    const std::uint64_t slotOffset =
        dataOffset_ + index * static_cast<std::uint64_t>(slotSize_);
    std::vector<char> slot(slotSize_);
    if (!preadAll(fd_, slot.data(), slot.size(), slotOffset)) {
      return Fail<Chunk>(fileError("failed to read chunk from", path_));
    }
    const std::uint32_t usedLength = getU32LE(slot.data());
    if (usedLength > chunkSize_) {
      return Fail<Chunk>(makeError(
          ErrorCode::Internal,
          path_.string() + ": corrupt chunk usedLength"));
    }
    Chunk chunk;
    chunk.index = index;
    chunk.text.assign(slot.data() + 4, usedLength);
    return Ok(std::move(chunk));
  } catch (const std::exception& e) {
    return Fail<Chunk>(makeError(
        ErrorCode::Internal,
        std::string("failed to read chunk: ") + e.what()));
  } catch (...) {
    return Fail<Chunk>(
        makeError(ErrorCode::Internal, "failed to read chunk: unknown error"));
  }
}

Result<ReadingProgress> ArticleFile::readProgress() const {
  try {
    if (fd_ < 0) {
      return Fail<ReadingProgress>(
          makeError(ErrorCode::Internal, "ArticleFile is not open"));
    }
    std::lock_guard<std::mutex> lock(progressMutex_);
    std::array<char, 12> buffer{};
    if (!preadAll(fd_, buffer.data(), buffer.size(), kProgressOffset)) {
      return Fail<ReadingProgress>(
          fileError("failed to read progress from", path_));
    }
    ReadingProgress progress;
    progress.chunkIndex = getU64LE(buffer.data());
    progress.offsetInChunk = getU32LE(buffer.data() + 8);
    if (chunkCount_ == 0 || progress.chunkIndex >= chunkCount_ ||
        progress.offsetInChunk > chunkSize_) {
      return Ok(ReadingProgress{});
    }
    return Ok(progress);
  } catch (const std::exception& e) {
    return Fail<ReadingProgress>(makeError(
        ErrorCode::Internal,
        std::string("failed to read progress: ") + e.what()));
  } catch (...) {
    return Fail<ReadingProgress>(
        makeError(ErrorCode::Internal, "failed to read progress: unknown error"));
  }
}

Status ArticleFile::updateProgress(std::uint64_t chunkIndex,
                                   std::uint32_t offsetInChunk) {
  try {
    if (fd_ < 0) {
      return Status{
          makeError(ErrorCode::Internal, "ArticleFile is not open")};
    }
    if (!writable_) {
      return Status{makeError(
          ErrorCode::Internal,
          "ArticleFile was opened read-only; progress cannot be updated")};
    }
    if (chunkCount_ == 0) {
      if (chunkIndex != 0 || offsetInChunk != 0) {
        return Status{makeError(
            ErrorCode::Internal,
            "invalid progress for empty ArticleFile")};
      }
    } else {
      if (chunkIndex >= chunkCount_) {
        return Status{makeError(
            ErrorCode::Internal, "progress chunk index out of range")};
      }
      if (offsetInChunk > chunkSize_) {
        return Status{makeError(
            ErrorCode::Internal, "progress offset exceeds chunk size")};
      }

      const std::uint64_t slotOffset =
          dataOffset_ + chunkIndex * static_cast<std::uint64_t>(slotSize_);
      std::array<char, 4> lengthBuffer{};
      if (!preadAll(fd_, lengthBuffer.data(), lengthBuffer.size(),
                    slotOffset)) {
        return fileStatus("failed to read chunk length from", path_);
      }
      const std::uint32_t usedLength = getU32LE(lengthBuffer.data());
      if (usedLength > chunkSize_) {
        return Status{makeError(
            ErrorCode::Internal, "corrupt chunk usedLength")};
      }
      if (offsetInChunk > usedLength) {
        return Status{makeError(
            ErrorCode::Internal,
            "progress offset exceeds chunk used length")};
      }
      if (offsetInChunk < usedLength) {
        char byte = '\0';
        if (!preadAll(fd_, &byte, 1,
                      slotOffset + 4 + offsetInChunk)) {
          return fileStatus("failed to read chunk boundary byte from", path_);
        }
        if ((static_cast<unsigned char>(byte) & 0xC0u) == 0x80u) {
          return Status{makeError(
              ErrorCode::Internal,
              "progress offset is not on a UTF-8 character boundary")};
        }
      }
    }

    std::array<char, 12> buffer{};
    putU64LE(buffer.data(), chunkIndex);
    putU32LE(buffer.data() + 8, offsetInChunk);

    std::lock_guard<std::mutex> lock(progressMutex_);
    if (!pwriteAll(fd_, buffer.data(), buffer.size(), kProgressOffset)) {
      return fileStatus("failed to write progress to", path_);
    }
    return Status{};
  } catch (const std::exception& e) {
    return Status{makeError(
        ErrorCode::Internal,
        std::string("failed to update progress: ") + e.what())};
  } catch (...) {
    return Status{makeError(
        ErrorCode::Internal, "failed to update progress: unknown error")};
  }
}

}  // namespace core
