#include <nlohmann/json.hpp>

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>

#include "core/Article.hpp"
#include "core/Error.hpp"
#include "core/HttpFetcher.hpp"
#include "core/ReadabilityExtractor.hpp"
#include "core/TextDecode.hpp"

namespace fs = std::filesystem;
using Json = nlohmann::ordered_json;

namespace {

#ifndef WTREAD_TEST_JS_DIR
#define WTREAD_TEST_JS_DIR "readability_embed"
#endif

constexpr const char* kLocalTestUrl = "http://fakehost/test/page.html";

bool readFile(const fs::path& path, std::string& out) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    std::cerr << "无法打开文件: " << path.string() << "\n";
    return false;
  }
  out.assign((std::istreambuf_iterator<char>(input)),
             std::istreambuf_iterator<char>());
  if (input.bad()) {
    std::cerr << "读取文件失败: " << path.string() << "\n";
    return false;
  }
  return true;
}

bool writeFile(const fs::path& path, std::string_view text) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!output) {
    std::cerr << "无法写入文件: " << path.string() << "\n";
    return false;
  }
  output.write(text.data(), static_cast<std::streamsize>(text.size()));
  if (text.empty() || text.back() != '\n') {
    output.put('\n');
  }
  if (!output) {
    std::cerr << "写入文件失败: " << path.string() << "\n";
    return false;
  }
  return true;
}

bool fileExists(const fs::path& path) {
  if (path.empty()) {
    return false;
  }
  std::error_code ec;
  const bool exists = fs::is_regular_file(path, ec);
  return !ec && exists;
}

bool isHttpUrl(std::string_view value) {
  return value.rfind("http://", 0) == 0 ||
         value.rfind("https://", 0) == 0;
}

Json nullableString(const std::string& value) {
  if (value.empty()) {
    return nullptr;
  }
  return value;
}

std::string jsonValueForDisplay(const Json& object, const char* key) {
  const auto it = object.find(key);
  if (it == object.end()) {
    return "(missing)";
  }
  if (it->is_null()) {
    return "null";
  }
  if (it->is_boolean()) {
    return it->get<bool>() ? "true" : "false";
  }
  if (it->is_string()) {
    return it->get<std::string>();
  }
  return it->dump();
}

void printMetadataComparison(const Json& expected, const Json& generated) {
  static constexpr const char* kFields[] = {
      "title", "byline", "dir", "lang", "excerpt",
      "siteName", "publishedTime", "readerable",
  };
  std::cout << "\n================ 元数据对比 ================\n";
  for (const char* field : kFields) {
    const auto expectedIt = expected.find(field);
    if (expectedIt == expected.end()) {
      continue;
    }
    std::cout << "[" << field << "]\n";
    std::cout << "  expected : " << jsonValueForDisplay(expected, field) << "\n";
    std::cout << "  generated: " << jsonValueForDisplay(generated, field) << "\n";
  }
}

void printGeneratedMetadata(const Json& generated) {
  static constexpr const char* kFields[] = {
      "title", "byline", "dir", "lang", "excerpt",
      "siteName", "publishedTime", "readerable",
  };
  std::cout << "\n================ 生成的元数据 ================\n";
  for (const char* field : kFields) {
    std::cout << "[" << field << "]: "
              << jsonValueForDisplay(generated, field) << "\n";
  }
}

struct InputData {
  std::string html;
  std::string pageUrl;
  fs::path expectedDir;
  fs::path sourcePath;   // 仅本地文件模式使用
  bool fromUrl = false;
};

bool loadFromUrl(const std::string& url, InputData& out) {
  core::FetchOptions options;
  options.url = url;
  core::HttpFetcher fetcher;
  std::atomic_bool cancel{false};
  auto fetched = fetcher.fetch(options, &cancel);
  if (!fetched) {
    std::cerr << "抓取 URL 失败: code="
              << static_cast<int>(fetched.error->code)
              << " message=" << fetched.error->message << "\n";
    return false;
  }

  out.fromUrl = true;
  out.pageUrl = fetched.value->finalUrl.empty() ? url : fetched.value->finalUrl;
  std::string charset = fetched.value->charset;
  std::string rawBody = std::move(fetched.value->body);
  auto decoded = core::decodeHtmlToUtf8(std::move(rawBody), charset);
  if (!decoded) {
    std::cerr << "TextDecode 失败: " << decoded.error->message << "\n";
    return false;
  }
  out.html = std::move(*decoded.value);
  return true;
}

bool loadFromLocal(const fs::path& inputPath, InputData& out) {
  fs::path sourcePath = inputPath;
  std::error_code ec;
  if (fs::is_directory(inputPath, ec) && !ec) {
    out.expectedDir = inputPath;
    sourcePath = inputPath / "source.html";
  } else {
    out.expectedDir = inputPath.parent_path();
  }
  out.sourcePath = sourcePath;
  out.fromUrl = false;
  out.pageUrl = kLocalTestUrl;

  std::string rawBytes;
  if (!readFile(sourcePath, rawBytes)) {
    return false;
  }
  auto decoded = core::decodeHtmlToUtf8(std::move(rawBytes), "");
  if (!decoded) {
    std::cerr << "TextDecode 失败: " << decoded.error->message << "\n";
    return false;
  }
  out.html = std::move(*decoded.value);
  return true;
}

std::string defaultPrefixFor(const std::string& input, bool fromUrl) {
  if (fromUrl) {
    return "generated";
  }
  fs::path path(input);
  std::error_code ec;
  if (fs::is_directory(path, ec) && !ec) {
    return path.filename().string();
  }
  if (path.filename() == "source.html") {
    return path.parent_path().filename().string();
  }
  return path.stem().string();
}

}  // namespace

int main(int argc, char** argv) {
  const std::string inputArg =
      argc > 1 ? std::string(argv[1]) : std::string("test/fixtures/daringfireball-1");
  const std::string prefixArg = argc > 2 ? std::string(argv[2]) : std::string();

  InputData input;
  bool loaded = false;
  if (isHttpUrl(inputArg)) {
    loaded = loadFromUrl(inputArg, input);
  } else {
    loaded = loadFromLocal(fs::path(inputArg), input);
  }
  if (!loaded) {
    return 1;
  }

  std::string prefix = prefixArg.empty() ? defaultPrefixFor(inputArg, input.fromUrl)
                                         : prefixArg;
  if (prefix.empty()) {
    prefix = "generated";
  }

  // 1. 加载 JS 资源（构建测试时指定为 embed 的 readability_embed 目录）
  auto jsDir = core::locateJsDir(WTREAD_TEST_JS_DIR);
  if (!jsDir) {
    std::cerr << "定位 JS 目录失败: " << jsDir.error->message << "\n";
    return 1;
  }
  auto assets = core::loadJsAssets(*jsDir.value);
  if (!assets) {
    std::cerr << "加载 JS 资源失败: " << assets.error->message << "\n";
    return 1;
  }

  // 2. 创建提取器
  auto extractorResult = core::ReadabilityExtractor::create(*assets.value);
  if (!extractorResult) {
    std::cerr << "创建 ReadabilityExtractor 失败: "
              << extractorResult.error->message << "\n";
    return 1;
  }
  auto& extractor = **extractorResult.value;

  // 3. 快速检测
  bool readerable = false;
  auto readerableResult =
      extractor.isProbablyReaderable(input.html, input.pageUrl);
  if (readerableResult) {
    readerable = *readerableResult.value;
  } else {
    std::cerr << "isProbablyReaderable 失败: "
              << readerableResult.error->message << "\n";
  }

  // 4. 调用 JS adapter 提取 JSON
  core::ExtractOptions options;
  auto jsonResult =
      extractor.extractJson(std::move(input.html), input.pageUrl, options);
  if (!jsonResult) {
    std::cerr << "Readability 提取失败: code="
              << static_cast<int>(jsonResult.error->code)
              << " message=" << jsonResult.error->message << "\n";
    return 1;
  }

  // 5. JSON -> Article
  auto articleResult =
      core::parseArticleJson(std::move(*jsonResult.value), input.pageUrl);
  if (!articleResult) {
    std::cerr << "parseArticleJson 失败: "
              << articleResult.error->message << "\n";
    return 1;
  }
  core::Article article = std::move(*articleResult.value);

  // 6. 生成自己的元数据
  Json generatedMetadata = Json::object();
  generatedMetadata["title"] = nullableString(article.title);
  generatedMetadata["byline"] = nullableString(article.byline);
  generatedMetadata["dir"] = nullableString(article.dir);
  generatedMetadata["lang"] = nullableString(article.lang);
  generatedMetadata["excerpt"] = nullableString(article.excerpt);
  generatedMetadata["siteName"] = nullableString(article.siteName);
  generatedMetadata["publishedTime"] = nullableString(article.publishedTime);
  generatedMetadata["readerable"] = readerable;

  // 7. 写输出文件（test/output/<prefix>-metadata.json / <prefix>.html）
  const fs::path outputBase = fs::path("test/output") / prefix;
  const fs::path generatedMetadataPath =
      fs::path(outputBase.string() + "-metadata.json");
  const fs::path generatedHtmlPath =
      fs::path(outputBase.string() + ".html");

  std::error_code ec;
  if (!generatedMetadataPath.parent_path().empty()) {
    fs::create_directories(generatedMetadataPath.parent_path(), ec);
    if (ec) {
      std::cerr << "创建输出目录失败: "
                << generatedMetadataPath.parent_path().string() << ": "
                << ec.message() << "\n";
      return 1;
    }
  }
  if (!writeFile(generatedMetadataPath, generatedMetadata.dump(2))) {
    return 1;
  }
  if (!writeFile(generatedHtmlPath, article.contentHtml)) {
    return 1;
  }

  // 8. 如果存在 expected 文件则对比，否则只打印生成的元数据
  const fs::path expectedMetadataPath =
      input.expectedDir.empty() ? fs::path()
                                : input.expectedDir / "expected-metadata.json";
  const fs::path expectedHtmlPath =
      input.expectedDir.empty() ? fs::path()
                                : input.expectedDir / "expected.html";
  const bool hasExpectedMetadata = fileExists(expectedMetadataPath);
  const bool hasExpectedHtml = fileExists(expectedHtmlPath);

  if (hasExpectedMetadata) {
    std::string expectedMetadataText;
    if (readFile(expectedMetadataPath, expectedMetadataText)) {
      Json expectedMetadata = Json::parse(
          expectedMetadataText, nullptr, /*allow_exceptions=*/false);
      if (expectedMetadata.is_discarded()) {
        std::cerr << "expected-metadata.json 不是合法 JSON\n";
      } else {
        printMetadataComparison(expectedMetadata, generatedMetadata);
      }
    }
  } else {
    printGeneratedMetadata(generatedMetadata);
  }

  std::string expectedHtml;
  if (hasExpectedHtml) {
    readFile(expectedHtmlPath, expectedHtml);
  }

  std::cout << "\n================ 文件输出 ================\n";
  if (input.fromUrl) {
    std::cout << "输入地址         : " << inputArg << "\n";
    std::cout << "最终 URL         : " << input.pageUrl << "\n";
  } else {
    std::cout << "输入网页         : " << input.sourcePath.string() << "\n";
  }
  if (hasExpectedMetadata) {
    std::cout << "期望元数据       : " << expectedMetadataPath.string() << "\n";
  }
  std::cout << "生成的元数据     : " << generatedMetadataPath.string() << "\n";
  if (hasExpectedHtml) {
    std::cout << "期望处理文档     : " << expectedHtmlPath.string()
              << " (" << expectedHtml.size() << " bytes)\n";
  }
  std::cout << "生成的处理文档   : " << generatedHtmlPath.string()
            << " (" << article.contentHtml.size() << " bytes)\n";
  std::cout << "生成的 blocks 数 : " << article.blocks.size() << "\n";

  if (hasExpectedMetadata || hasExpectedHtml) {
    std::cout << "\n手动比对命令:\n";
    if (hasExpectedMetadata) {
      std::cout << "  diff -u " << expectedMetadataPath.string() << " "
                << generatedMetadataPath.string() << "\n";
    }
    if (hasExpectedHtml) {
      std::cout << "  diff -u " << expectedHtmlPath.string() << " "
                << generatedHtmlPath.string() << "\n";
    }
  }
  std::cout << "\n文件名中的 expected 来自 readability 测试夹具，"
               "generated 为当前程序生成。\n";
  return 0;
}
