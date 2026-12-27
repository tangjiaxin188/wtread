#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "Error.hpp"

namespace core {

enum class BlockType {
  Paragraph,
  Heading,
  ListItem,
  Quote,
  Code,
  Image,
  Separator,
};

struct ContentBlock {
  BlockType type = BlockType::Paragraph;
  int level = 0;       // 标题级别；列表嵌套层级
  bool ordered = false;  // 有序列表
  std::string text;
  std::string src;     // 图片地址
  std::string alt;     // 图片描述
};

struct Article {
  std::string url;             // 抓取后的最终 URL
  std::string title;
  std::string byline;
  std::string dir;
  std::string lang;
  std::string siteName;
  std::string publishedTime;
  std::string excerpt;
  std::string contentHtml;     // Readability 的 content（HTML）
  std::string textContent;     // 纯文本
  std::size_t length = 0;
  std::vector<ContentBlock> blocks;
};

// 解析 adapter 返回的 JSON：
//   - Readability 标准字段（title / byline / dir / lang / content /
//     textContent / length / excerpt / siteName / publishedTime）
//   - blocks 数组：type 为 paragraph、heading、listItem、quote、code、
//     image、separator。
// 字段缺失或为 null 时使用空字符串默认值；格式错误返回 JsonError。
// jsonText 按值传入，推荐使用 std::move；解析出 JSON DOM 后立即释放。
Result<Article> parseArticleJson(std::string jsonText,
                                 std::string_view sourceUrl);

}  // namespace core
