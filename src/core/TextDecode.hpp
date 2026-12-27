#pragma once

#include <string>
#include <string_view>

#include "Error.hpp"

namespace core {

// 去掉开头的 UTF-8 BOM（EF BB BF）。
std::string stripUtf8Bom(std::string_view bytes);

// 检测编码，优先级：BOM > contentType 中的 charset > HTML <meta> > utf-8。
// contentType 可以是完整的 Content-Type 头（text/html; charset=GBK），
// 也可以直接传裸字符集名（GBK，例如 FetchResult::charset）。
std::string detectCharset(std::string_view bytes, std::string_view contentType);

// 把 HTML 字节转换为 UTF-8。bytes 按值传入，推荐使用 std::move；
// UTF-8 时原地去 BOM 并 move 返回，其他编码转换完成后释放输入缓冲区。
// 转换失败返回 CharsetError。
Result<std::string> decodeHtmlToUtf8(std::string bytes,
                                     std::string_view contentType);

}  // namespace core
