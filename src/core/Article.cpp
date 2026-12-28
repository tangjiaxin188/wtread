#include "Article.hpp"

#include <nlohmann/json.hpp>

#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace core {
namespace {

using Json = nlohmann::json;

Error jsonError(std::string message) {
  return makeError(ErrorCode::JsonError, std::move(message));
}

Result<std::string> getOptionalString(const Json& object,
                                      std::string_view key,
                                      std::string_view path) {
  const auto it = object.find(key);
  if (it == object.end() || it->is_null()) {
    return Ok(std::string());
  }
  if (!it->is_string()) {
    return Fail<std::string>(
        jsonError(std::string(path) + ": expected string or null"));
  }
  return Ok(it->get<std::string>());
}

Result<ContentBlock> parseBlock(const Json& value, std::size_t index) {
  const std::string prefix = "blocks[" + std::to_string(index) + "]";
  if (!value.is_object()) {
    return Fail<ContentBlock>(jsonError(prefix + ": expected object"));
  }

  const auto typeIt = value.find("type");
  if (typeIt == value.end() || typeIt->is_null() || !typeIt->is_string()) {
    return Fail<ContentBlock>(
        jsonError(prefix + ".type: expected string"));
  }
  const std::string type = typeIt->get<std::string>();

  ContentBlock block;
  if (type == "paragraph") {
    block.type = BlockType::Paragraph;
  } else if (type == "heading") {
    block.type = BlockType::Heading;
  } else if (type == "listItem") {
    block.type = BlockType::ListItem;
  } else if (type == "quote") {
    block.type = BlockType::Quote;
  } else if (type == "code") {
    block.type = BlockType::Code;
  } else if (type == "image") {
    block.type = BlockType::Image;
  } else if (type == "separator") {
    block.type = BlockType::Separator;
  } else {
    return Fail<ContentBlock>(
        jsonError(prefix + ".type: unknown block type '" + type + "'"));
  }

  auto text = getOptionalString(value, "text", prefix + ".text");
  if (!text) {
    return Fail<ContentBlock>(std::move(*text.error));
  }
  block.text = std::move(*text.value);

  const auto levelIt = value.find("level");
  if (levelIt != value.end() && !levelIt->is_null()) {
    if (!levelIt->is_number_integer()) {
      return Fail<ContentBlock>(
          jsonError(prefix + ".level: expected integer or null"));
    }
    const long long rawLevel = levelIt->get<long long>();
    if (rawLevel < 0) {
      block.level = 0;
    } else if (rawLevel > std::numeric_limits<int>::max()) {
      block.level = std::numeric_limits<int>::max();
    } else {
      block.level = static_cast<int>(rawLevel);
    }
  }

  if (block.type == BlockType::ListItem) {
    const auto orderedIt = value.find("ordered");
    if (orderedIt != value.end() && !orderedIt->is_null()) {
      if (!orderedIt->is_boolean()) {
        return Fail<ContentBlock>(
            jsonError(prefix + ".ordered: expected boolean or null"));
      }
      block.ordered = orderedIt->get<bool>();
    }
  }

  if (block.type == BlockType::Image) {
    auto src = getOptionalString(value, "src", prefix + ".src");
    if (!src) {
      return Fail<ContentBlock>(std::move(*src.error));
    }
    block.src = std::move(*src.value);

    auto alt = getOptionalString(value, "alt", prefix + ".alt");
    if (!alt) {
      return Fail<ContentBlock>(std::move(*alt.error));
    }
    block.alt = std::move(*alt.value);
  }

  return Ok(std::move(block));
}

Result<Article> buildArticle(const Json& root, std::string_view sourceUrl) {
  if (root.is_discarded()) {
    return Fail<Article>(jsonError("invalid JSON text"));
  }
  if (!root.is_object()) {
    return Fail<Article>(jsonError("top-level JSON value must be an object"));
  }

    Article article;
    article.url.assign(sourceUrl.data(), sourceUrl.size());

    struct StringField {
      const char* key;
      std::string* target;
    };
    const StringField stringFields[] = {
        {"title", &article.title},
        {"byline", &article.byline},
        {"dir", &article.dir},
        {"lang", &article.lang},
        {"siteName", &article.siteName},
        {"publishedTime", &article.publishedTime},
        {"excerpt", &article.excerpt},
        {"content", &article.contentHtml},
        {"textContent", &article.textContent},
    };
    for (const auto& field : stringFields) {
      auto value = getOptionalString(root, field.key, field.key);
      if (!value) {
        return Fail<Article>(std::move(*value.error));
      }
      *field.target = std::move(*value.value);
    }

    bool hasLength = false;
    const auto lengthIt = root.find("length");
    if (lengthIt != root.end() && !lengthIt->is_null() &&
        lengthIt->is_number_integer()) {
      const long long rawLength = lengthIt->get<long long>();
      if (rawLength >= 0) {
        article.length = static_cast<std::size_t>(rawLength);
        hasLength = true;
      }
    }
    if (!hasLength) {
      article.length = article.textContent.size();
    }

    bool parsedBlocks = false;
    const auto blocksIt = root.find("blocks");
    if (blocksIt != root.end() && !blocksIt->is_null() &&
        blocksIt->is_array()) {
      article.blocks.reserve(blocksIt->size());
      for (std::size_t i = 0; i < blocksIt->size(); ++i) {
        auto block = parseBlock((*blocksIt)[i], i);
        if (!block) {
          return Fail<Article>(std::move(*block.error));
        }
        article.blocks.push_back(std::move(*block.value));
      }
      parsedBlocks = !article.blocks.empty();
    }

    if (!parsedBlocks && !article.textContent.empty()) {
      ContentBlock fallback;
      fallback.type = BlockType::Paragraph;
      fallback.text = article.textContent;
      article.blocks.push_back(std::move(fallback));
    }

    return Ok(std::move(article));
}

}  // namespace

Result<Article> parseArticleJson(std::string jsonText,
                                 std::string_view sourceUrl) {
  try {
    const Json root = Json::parse(jsonText.begin(), jsonText.end(), nullptr,
                                  /*allow_exceptions=*/false);
    std::string().swap(jsonText);
    return buildArticle(root, sourceUrl);
  } catch (const nlohmann::json::exception& e) {
    return Fail<Article>(
        makeError(ErrorCode::JsonError, std::string("JSON error: ") + e.what()));
  } catch (const std::exception& e) {
    return Fail<Article>(makeError(
        ErrorCode::Internal, std::string("unexpected JSON parse exception: ") +
                                 e.what()));
  } catch (...) {
    return Fail<Article>(makeError(
        ErrorCode::Internal, "unexpected unknown JSON parse exception"));
  }
}

}  // namespace core
