#include "TextDecode.hpp"

#include <cerrno>
#include <cstring>
#include <iconv.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace core {
namespace {

constexpr std::size_t kMetaSniffBytes = 4096;

bool isAsciiAlpha(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

char lowerAscii(char c) {
  if (c >= 'A' && c <= 'Z') {
    return static_cast<char>(c - 'A' + 'a');
  }
  return c;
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

std::string toLowerAscii(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (char c : value) {
    out.push_back(lowerAscii(c));
  }
  return out;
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

std::string normalizeCharsetName(std::string_view raw) {
  std::string name = toLowerAscii(trimView(raw));
  if (name.size() >= 2 &&
      ((name.front() == '"' && name.back() == '"') ||
       (name.front() == '\'' && name.back() == '\''))) {
    name = name.substr(1, name.size() - 2);
  }
  name = toLowerAscii(trimView(name));
  if (name.empty()) {
    return name;
  }

  if (name == "utf8" || name == "utf-8" || name == "unicode-1-1-utf-8") {
    return "utf-8";
  }
  if (name == "utf-16" || name == "utf16" || name == "utf-16le" ||
      name == "utf16le" || name == "utf-16-le") {
    return "utf-16le";
  }
  if (name == "utf-16be" || name == "utf16be" || name == "utf-16-be") {
    return "utf-16be";
  }
  if (name == "gbk" || name == "gb2312" || name == "gb_2312-80" ||
      name == "x-gbk" || name == "cp936" || name == "ms936" ||
      name == "windows-936") {
    return "gbk";
  }
  if (name == "gb18030") {
    return "gb18030";
  }
  if (name == "big5" || name == "big5-hkscs" || name == "cn-big5" ||
      name == "x-x-big5") {
    return "big5";
  }
  if (name == "shift_jis" || name == "shift-jis" || name == "sjis" ||
      name == "x-sjis" || name == "ms_kanji" || name == "csshiftjis" ||
      name == "windows-31j" || name == "cp932") {
    return "shift_jis";
  }
  if (name == "euc-jp" || name == "x-euc-jp") {
    return "euc-jp";
  }
  if (name == "euc-kr" || name == "ks_c_5601-1987" || name == "korean" ||
      name == "windows-949" || name == "cp949") {
    return "euc-kr";
  }
  if (name == "iso-8859-1" || name == "iso8859-1" || name == "latin1" ||
      name == "latin-1" || name == "iso_8859-1" || name == "l1") {
    return "iso-8859-1";
  }
  if (name == "windows-1252" || name == "cp1252" || name == "x-cp1252") {
    return "windows-1252";
  }
  if (name == "us-ascii" || name == "ascii") {
    return "us-ascii";
  }
  return name;
}

std::string toIconvName(const std::string& normalized) {
  if (normalized == "utf-8") return "UTF-8";
  if (normalized == "utf-16le") return "UTF-16LE";
  if (normalized == "utf-16be") return "UTF-16BE";
  if (normalized == "gbk") return "GBK";
  if (normalized == "gb18030") return "GB18030";
  if (normalized == "big5") return "BIG5";
  if (normalized == "shift_jis") return "SHIFT_JIS";
  if (normalized == "euc-jp") return "EUC-JP";
  if (normalized == "euc-kr") return "EUC-KR";
  if (normalized == "iso-8859-1") return "ISO-8859-1";
  if (normalized == "windows-1252") return "WINDOWS-1252";
  if (normalized == "us-ascii") return "US-ASCII";
  return normalized;
}

// 从 Content-Type 风格的字符串里解析 charset 参数。
std::string parseCharsetParameter(std::string_view value) {
  std::size_t pos = 0;
  while (pos < value.size()) {
    const std::size_t next = value.find(';', pos);
    const std::string_view part =
        trimView(value.substr(pos, next == std::string_view::npos
                                      ? std::string_view::npos
                                      : next - pos));
    const std::size_t eq = part.find('=');
    if (eq != std::string_view::npos) {
      const std::string_view key = trimView(part.substr(0, eq));
      if (equalsIgnoreCase(key, "charset")) {
        std::string_view val = trimView(part.substr(eq + 1));
        if (val.size() >= 2 &&
            ((val.front() == '"' && val.back() == '"') ||
             (val.front() == '\'' && val.back() == '\''))) {
          val = val.substr(1, val.size() - 2);
        }
        return normalizeCharsetName(val);
      }
    }
    if (next == std::string_view::npos) {
      break;
    }
    pos = next + 1;
  }
  return {};
}

std::string charsetFromContentType(std::string_view contentType) {
  const std::string_view trimmed = trimView(contentType);
  if (trimmed.empty()) {
    return {};
  }
  const std::string param = parseCharsetParameter(trimmed);
  if (!param.empty()) {
    return param;
  }
  // 允许直接把裸字符集名传进来，例如 FetchResult::charset。
  if (trimmed.find('/') == std::string_view::npos &&
      trimmed.find(';') == std::string_view::npos &&
      trimmed.find('=') == std::string_view::npos &&
      trimmed.find(' ') == std::string_view::npos &&
      trimmed.find('\t') == std::string_view::npos) {
    return normalizeCharsetName(trimmed);
  }
  return {};
}

struct MetaAttribute {
  std::string name;
  std::string value;
};

// 解析一个标签内的属性（输入为标签名之后、'>' 之前的内容）。
std::vector<MetaAttribute> parseAttributes(std::string_view tag) {
  std::vector<MetaAttribute> attrs;
  std::size_t i = 0;
  while (i < tag.size()) {
    while (i < tag.size() &&
           (tag[i] == ' ' || tag[i] == '\t' || tag[i] == '\r' ||
            tag[i] == '\n' || tag[i] == '/' || tag[i] == '>')) {
      ++i;
    }
    if (i >= tag.size()) {
      break;
    }
    const std::size_t nameStart = i;
    while (i < tag.size() && tag[i] != '=' && tag[i] != ' ' &&
           tag[i] != '\t' && tag[i] != '\r' && tag[i] != '\n' &&
           tag[i] != '/' && tag[i] != '>') {
      ++i;
    }
    const std::string name = toLowerAscii(
        trimView(tag.substr(nameStart, i - nameStart)));
    while (i < tag.size() && (tag[i] == ' ' || tag[i] == '\t' ||
                              tag[i] == '\r' || tag[i] == '\n')) {
      ++i;
    }
    std::string value;
    if (i < tag.size() && tag[i] == '=') {
      ++i;
      while (i < tag.size() && (tag[i] == ' ' || tag[i] == '\t' ||
                                tag[i] == '\r' || tag[i] == '\n')) {
        ++i;
      }
      if (i < tag.size() && (tag[i] == '"' || tag[i] == '\'')) {
        const char quote = tag[i++];
        const std::size_t valueStart = i;
        while (i < tag.size() && tag[i] != quote) {
          ++i;
        }
        value.assign(tag.substr(valueStart, i - valueStart));
        if (i < tag.size()) {
          ++i;
        }
      } else {
        const std::size_t valueStart = i;
        while (i < tag.size() && tag[i] != ' ' && tag[i] != '\t' &&
               tag[i] != '\r' && tag[i] != '\n' && tag[i] != '>') {
          ++i;
        }
        value.assign(tag.substr(valueStart, i - valueStart));
      }
    }
    if (!name.empty()) {
      attrs.push_back(MetaAttribute{name, value});
    }
  }
  return attrs;
}

std::string charsetFromMeta(std::string_view bytes) {
  const std::size_t sniffSize =
      bytes.size() < kMetaSniffBytes ? bytes.size() : kMetaSniffBytes;
  std::string prefix(bytes.substr(0, sniffSize));
  for (char& c : prefix) {
    c = lowerAscii(c);
  }

  // 扫描 <meta ...> 标签。
  std::size_t pos = 0;
  while (pos < prefix.size()) {
    const std::size_t metaPos = prefix.find("<meta", pos);
    if (metaPos == std::string::npos) {
      break;
    }
    const std::size_t afterName = metaPos + 5;
    if (afterName < prefix.size() && isAsciiAlpha(prefix[afterName])) {
      pos = afterName;
      continue;
    }
    const std::size_t tagEnd = prefix.find('>', afterName);
    if (tagEnd == std::string::npos) {
      break;
    }
    const std::vector<MetaAttribute> attrs =
        parseAttributes(std::string_view(prefix).substr(
            afterName, tagEnd - afterName));

    std::string httpEquiv;
    std::string charset;
    std::string content;
    for (const auto& attr : attrs) {
      if (attr.name == "charset") {
        charset = attr.value;
      } else if (attr.name == "http-equiv") {
        httpEquiv = toLowerAscii(trimView(attr.value));
      } else if (attr.name == "content") {
        content = attr.value;
      }
    }
    if (!charset.empty()) {
      return normalizeCharsetName(charset);
    }
    if (!content.empty() &&
        (httpEquiv.empty() || httpEquiv == "content-type")) {
      const std::string parsed = parseCharsetParameter(content);
      if (!parsed.empty()) {
        return parsed;
      }
    }
    pos = tagEnd + 1;
  }

  // XHTML/XML 声明：<?xml ... encoding="gbk"?>
  if (prefix.rfind("<?xml", 0) == 0) {
    const std::size_t declEnd = prefix.find("?>");
    if (declEnd != std::string::npos) {
      const std::size_t start = prefix.find_first_of(" \t\r\n", 5);
      if (start != std::string::npos && start < declEnd) {
        const std::vector<MetaAttribute> attrs = parseAttributes(
            std::string_view(prefix).substr(start, declEnd - start));
        for (const auto& attr : attrs) {
          if (attr.name == "encoding" && !attr.value.empty()) {
            return normalizeCharsetName(attr.value);
          }
        }
      }
    }
  }
  return {};
}

bool hasUtf8Bom(std::string_view bytes) {
  return bytes.size() >= 3 &&
         static_cast<unsigned char>(bytes[0]) == 0xEF &&
         static_cast<unsigned char>(bytes[1]) == 0xBB &&
         static_cast<unsigned char>(bytes[2]) == 0xBF;
}

bool hasUtf16LeBom(std::string_view bytes) {
  return bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFF &&
         static_cast<unsigned char>(bytes[1]) == 0xFE;
}

bool hasUtf16BeBom(std::string_view bytes) {
  return bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFE &&
         static_cast<unsigned char>(bytes[1]) == 0xFF;
}

std::string_view stripBomForCharset(std::string_view bytes,
                                    const std::string& charset) {
  if (charset == "utf-8" && hasUtf8Bom(bytes)) {
    return bytes.substr(3);
  }
  if (charset == "utf-16le" && hasUtf16LeBom(bytes)) {
    return bytes.substr(2);
  }
  if (charset == "utf-16be" && hasUtf16BeBom(bytes)) {
    return bytes.substr(2);
  }
  return bytes;
}

class IconvHandle {
 public:
  explicit IconvHandle(iconv_t handle) noexcept : handle_(handle) {}
  ~IconvHandle() {
    if (handle_ != (iconv_t)-1) {
      iconv_close(handle_);
    }
  }
  IconvHandle(const IconvHandle&) = delete;
  IconvHandle& operator=(const IconvHandle&) = delete;

  iconv_t get() const noexcept { return handle_; }

 private:
  iconv_t handle_;
};

Result<std::string> convertToUtf8(std::string_view bytes,
                                  const std::string& charset) {
  const std::string iconvName = toIconvName(charset);
  const iconv_t cd = iconv_open("UTF-8", iconvName.c_str());
  if (cd == (iconv_t)-1) {
    return Fail<std::string>(makeError(
        ErrorCode::CharsetError,
        "unsupported charset: " + charset + " (" + std::strerror(errno) + ")"));
  }
  IconvHandle handle(cd);

  const std::string_view input = stripBomForCharset(bytes, charset);
  char* inPtr = const_cast<char*>(input.data());
  std::size_t inLeft = input.size();

  std::string output;
  output.reserve(input.size());

  char buffer[16384];
  while (inLeft > 0) {
    char* outPtr = buffer;
    std::size_t outLeft = sizeof(buffer);
    errno = 0;
    const std::size_t result =
        iconv(handle.get(), &inPtr, &inLeft, &outPtr, &outLeft);
    const std::size_t produced = sizeof(buffer) - outLeft;
    if (produced > 0) {
      output.append(buffer, produced);
    }
    if (result == (std::size_t)-1) {
      if (errno == E2BIG) {
        continue;
      }
      const int error = errno;
      const std::size_t offset = input.size() - inLeft;
      return Fail<std::string>(makeError(
          ErrorCode::CharsetError,
          "failed to convert charset " + charset + " to UTF-8 at byte " +
              std::to_string(offset) + ": " + std::strerror(error)));
    }
  }

  // 刷新有状态编码的尾部 shift 序列。
  while (true) {
    char* outPtr = buffer;
    std::size_t outLeft = sizeof(buffer);
    errno = 0;
    const std::size_t result =
        iconv(handle.get(), nullptr, nullptr, &outPtr, &outLeft);
    const std::size_t produced = sizeof(buffer) - outLeft;
    if (produced > 0) {
      output.append(buffer, produced);
    }
    if (result != (std::size_t)-1) {
      break;
    }
    if (errno == E2BIG) {
      continue;
    }
    const int error = errno;
    return Fail<std::string>(makeError(
        ErrorCode::CharsetError,
        "failed to finish charset conversion for " + charset + ": " +
            std::strerror(error)));
  }

  return Ok(std::move(output));
}

}  // namespace

std::string stripUtf8Bom(std::string_view bytes) {
  if (hasUtf8Bom(bytes)) {
    bytes.remove_prefix(3);
  }
  return std::string(bytes);
}

std::string detectCharset(std::string_view bytes, std::string_view contentType) {
  if (hasUtf8Bom(bytes)) {
    return "utf-8";
  }
  if (hasUtf16LeBom(bytes)) {
    return "utf-16le";
  }
  if (hasUtf16BeBom(bytes)) {
    return "utf-16be";
  }

  const std::string headerCharset = charsetFromContentType(contentType);
  if (!headerCharset.empty()) {
    return headerCharset;
  }

  const std::string metaCharset = charsetFromMeta(bytes);
  if (!metaCharset.empty()) {
    return metaCharset;
  }
  return "utf-8";
}

Result<std::string> decodeHtmlToUtf8(std::string bytes,
                                     std::string_view contentType) {
  if (bytes.empty()) {
    return Ok(std::move(bytes));
  }

  const std::string charset = detectCharset(bytes, contentType);
  if (charset == "utf-8") {
    if (hasUtf8Bom(bytes)) {
      bytes.erase(0, 3);
    }
    return Ok(std::move(bytes));
  }

  Result<std::string> result = convertToUtf8(bytes, charset);
  std::string().swap(bytes);
  return result;
}

}  // namespace core
