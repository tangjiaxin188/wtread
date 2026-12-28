#include "ui/ReaderUi.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <optional>
#include <string_view>
#include <utility>

#include <ftxui/component/component_options.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/mouse.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/color.hpp>
#include <ftxui/screen/string.hpp>
#include <ftxui/screen/terminal.hpp>

#include <nlohmann/json.hpp>

#include "core/ArticleFile.hpp"
#include "core/Version.hpp"

using namespace ftxui;

namespace wtread::ui {
namespace {

constexpr const char* kSpinnerFrames[] = {
    "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏",
};
constexpr std::size_t kSpinnerCount =
    sizeof(kSpinnerFrames) / sizeof(kSpinnerFrames[0]);

// 终端字符单元格通常是“高约为宽的 2 倍”，判断横竖屏时需要把
// 列数/行数换算成近似视觉宽高，而不能直接用列数 > 行数。
constexpr double kCellHeightToWidthRatio = 2.0;

std::string Trim(std::string s) {
  std::size_t begin = 0;
  while (begin < s.size() &&
         std::isspace(static_cast<unsigned char>(s[begin]))) {
    ++begin;
  }
  std::size_t end = s.size();
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(s[end - 1]))) {
    --end;
  }
  return s.substr(begin, end - begin);
}

std::string ToLowerAscii(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return s;
}

bool StartsWith(const std::string& s, std::string_view prefix) {
  return s.size() >= prefix.size() &&
         s.compare(0, prefix.size(), prefix.data(), prefix.size()) == 0;
}

std::string NormalizeInputUrl(std::string raw) {
  std::string s = Trim(std::move(raw));
  if (s.empty()) {
    return {};
  }
  if (s.find("://") == std::string::npos) {
    const std::string lower = ToLowerAscii(s);
    if (StartsWith(lower, "localhost") || StartsWith(lower, "127.") ||
        StartsWith(lower, "[::1]")) {
      s = "http://" + s;
    } else {
      s = "https://" + s;
    }
  }
  return s;
}

std::string ExpandTilde(std::string path) {
  if (path == "~" || StartsWith(path, "~/")) {
    const char* home = std::getenv("HOME");
    if (home != nullptr && *home != '\0') {
      return std::string(home) + path.substr(1);
    }
  }
  return path;
}

bool LooksLikeSuggestionPath(const std::string& s) {
  return StartsWith(s, "/") || StartsWith(s, "./") ||
         StartsWith(s, "../") || StartsWith(s, "~/");
}

bool EndsWith(const std::string& s, std::string_view suffix) {
  return s.size() >= suffix.size() &&
         s.compare(s.size() - suffix.size(), suffix.size(), suffix.data(),
                   suffix.size()) == 0;
}

bool LooksLikeLocalPath(const std::string& raw) {
  if (raw.empty()) {
    return false;
  }
  if (raw[0] == '/' || raw[0] == '.') {
    return true;
  }
  if (raw == "~" || StartsWith(raw, "~/")) {
    return true;
  }
  if (raw.size() >= 3 &&
      std::isalpha(static_cast<unsigned char>(raw[0])) && raw[1] == ':' &&
      (raw[2] == '\\' || raw[2] == '/')) {
    return true;
  }
  return EndsWith(ToLowerAscii(raw), ".wtrd");
}

// 返回本地路径时表示应按 ArticleFile 读取；返回空表示按 URL 处理。
std::optional<std::filesystem::path> ResolveLocalFilePath(
    const std::string& raw) {
  std::string s = raw;
  bool explicit_local = false;
  if (StartsWith(s, "file://")) {
    s = s.substr(7);
    explicit_local = true;
  } else if (s.find("://") != std::string::npos) {
    return std::nullopt;
  }
  if (s.empty()) {
    return std::nullopt;
  }

  const std::string expanded = ExpandTilde(s);
  const std::filesystem::path path(expanded);
  std::error_code error;
  if (std::filesystem::is_regular_file(path, error)) {
    return path;
  }
  if (explicit_local || LooksLikeLocalPath(s)) {
    return path;
  }
  return std::nullopt;
}

std::string ArticleFileNameFromUrl(const std::string& url) {
  std::string path = url;
  const std::size_t scheme = path.find("://");
  if (scheme != std::string::npos) {
    const std::size_t slash = path.find('/', scheme + 3);
    path = (slash == std::string::npos) ? std::string()
                                        : path.substr(slash + 1);
  }
  const std::size_t query = path.find_first_of("?#");
  if (query != std::string::npos) {
    path.resize(query);
  }
  while (!path.empty() && path.back() == '/') {
    path.pop_back();
  }
  const std::size_t slash = path.rfind('/');
  std::string name =
      (slash == std::string::npos) ? path : path.substr(slash + 1);

  if (EndsWith(ToLowerAscii(name), ".html")) {
    name.resize(name.size() - 5);
  }

  std::string safe;
  safe.reserve(name.size());
  for (unsigned char ch : name) {
    const bool invalid =
        ch == '/' || ch == '\\' || ch == ':' || ch == '*' || ch == '?' ||
        ch == '"' || ch == '<' || ch == '>' || ch == '|' || ch < 0x20;
    safe.push_back(invalid ? '_' : static_cast<char>(ch));
  }
  while (!safe.empty() && (safe.back() == ' ' || safe.back() == '.')) {
    safe.pop_back();
  }
  if (safe.empty() || safe == "." || safe == "..") {
    safe = "article";
  }
  return safe + ".wtrd";
}

std::filesystem::path ArticleSavePath(const std::string& url) {
  const std::string name = ArticleFileNameFromUrl(url);
  std::error_code error;
  const std::filesystem::path current = std::filesystem::current_path(error);
  if (!error) {
    return current / name;
  }
  return std::filesystem::path(name);
}

std::filesystem::path HistoryFilePath() {
  std::error_code error;
  const std::filesystem::path current = std::filesystem::current_path(error);
  if (!error) {
    return current / "history.wtrh";
  }
  return std::filesystem::path("history.wtrh");
}

std::filesystem::path BlocksSidecarPath(
    const std::filesystem::path& article_path) {
  std::filesystem::path path = article_path;
  if (path.extension() == ".wtrd") {
    path.replace_extension(".blocks.json");
  } else {
    path += ".blocks.json";
  }
  return path;
}

std::string BlockTypeName(core::BlockType type) {
  switch (type) {
    case core::BlockType::Paragraph:
      return "paragraph";
    case core::BlockType::Heading:
      return "heading";
    case core::BlockType::ListItem:
      return "listItem";
    case core::BlockType::Quote:
      return "quote";
    case core::BlockType::Code:
      return "code";
    case core::BlockType::Image:
      return "image";
    case core::BlockType::Separator:
      return "separator";
  }
  return "paragraph";
}

bool BlockTypeFromName(const std::string& name, core::BlockType& type) {
  if (name == "paragraph") {
    type = core::BlockType::Paragraph;
  } else if (name == "heading") {
    type = core::BlockType::Heading;
  } else if (name == "listItem") {
    type = core::BlockType::ListItem;
  } else if (name == "quote") {
    type = core::BlockType::Quote;
  } else if (name == "code") {
    type = core::BlockType::Code;
  } else if (name == "image") {
    type = core::BlockType::Image;
  } else if (name == "separator") {
    type = core::BlockType::Separator;
  } else {
    return false;
  }
  return true;
}

void SaveBlocksSidecar(const std::filesystem::path& article_path,
                       const core::Article& article) {
  nlohmann::json root;
  root["version"] = 1;
  root["url"] = article.url;
  nlohmann::json blocks = nlohmann::json::array();
  for (const core::ContentBlock& block : article.blocks) {
    nlohmann::json item;
    item["type"] = BlockTypeName(block.type);
    item["level"] = block.level;
    item["ordered"] = block.ordered;
    item["text"] = block.text;
    item["src"] = block.src;
    item["alt"] = block.alt;
    blocks.push_back(std::move(item));
  }
  root["blocks"] = std::move(blocks);
  const std::filesystem::path sidecar = BlocksSidecarPath(article_path);
  const std::filesystem::path temp = sidecar.string() + ".tmp";
  std::ofstream out(temp, std::ios::binary | std::ios::trunc);
  if (!out) {
    return;
  }
  out << root.dump(2, ' ', false,
                       nlohmann::json::error_handler_t::replace)
        << "\n";
  out.close();
  std::error_code error;
  std::filesystem::rename(temp, sidecar, error);
  if (error) {
    std::filesystem::remove(sidecar, error);
    error.clear();
    std::filesystem::rename(temp, sidecar, error);
  }
  if (error) {
    std::filesystem::remove(temp, error);
  }
}

bool LoadBlocksSidecar(const std::filesystem::path& article_path,
                       const std::string& expected_url,
                       std::vector<core::ContentBlock>& blocks) {
  const std::filesystem::path sidecar = BlocksSidecarPath(article_path);
  std::error_code error;
  if (!std::filesystem::is_regular_file(sidecar, error)) {
    return false;
  }
  std::ifstream in(sidecar);
  if (!in) {
    return false;
  }
  nlohmann::json root;
  try {
    in >> root;
  } catch (...) {
    return false;
  }
  if (!root.is_object() || root.value("version", 0) != 1) {
    return false;
  }
  const std::string sidecar_url = root.value("url", std::string());
  if (!expected_url.empty() && !sidecar_url.empty() &&
      sidecar_url != expected_url) {
    return false;
  }
  auto blocks_it = root.find("blocks");
  if (blocks_it == root.end() || !blocks_it->is_array()) {
    return false;
  }
  std::vector<core::ContentBlock> parsed;
  parsed.reserve(blocks_it->size());
  for (const nlohmann::json& item : *blocks_it) {
    if (!item.is_object()) {
      continue;
    }
    core::ContentBlock block;
    if (!BlockTypeFromName(item.value("type", std::string()), block.type)) {
      continue;
    }
    block.level = item.value("level", 0);
    block.ordered = item.value("ordered", false);
    block.text = item.value("text", std::string());
    block.src = item.value("src", std::string());
    block.alt = item.value("alt", std::string());
    parsed.push_back(std::move(block));
  }
  blocks = std::move(parsed);
  return true;
}

// 旧版 .wtrd 没有 sidecar 时，尽量从格式化正文中恢复常用块样式。
std::vector<core::ContentBlock> ParseFormattedTextBlocks(
    const std::string& text) {
  std::vector<core::ContentBlock> blocks;
  std::size_t start = 0;
  while (start < text.size()) {
    std::size_t end = text.find("\n\n", start);
    std::string chunk = (end == std::string::npos)
                            ? text.substr(start)
                            : text.substr(start, end - start);
    start = (end == std::string::npos) ? text.size() : end + 2;
    while (!chunk.empty() && chunk.front() == '\n') {
      chunk.erase(chunk.begin());
    }
    while (!chunk.empty() && chunk.back() == '\n') {
      chunk.pop_back();
    }
    if (chunk.empty()) {
      continue;
    }

    std::vector<std::string> lines;
    std::size_t line_start = 0;
    while (line_start <= chunk.size()) {
      const std::size_t pos = chunk.find('\n', line_start);
      lines.push_back(pos == std::string::npos
                          ? chunk.substr(line_start)
                          : chunk.substr(line_start, pos - line_start));
      if (pos == std::string::npos) {
        break;
      }
      line_start = pos + 1;
    }

    if (chunk == "────────────────") {
      core::ContentBlock block;
      block.type = core::BlockType::Separator;
      blocks.push_back(std::move(block));
      continue;
    }

    if (StartsWith(chunk, "[图片")) {
      core::ContentBlock block;
      block.type = core::BlockType::Image;
      std::string rest = chunk;
      const std::size_t close = rest.find(']');
      if (close != std::string::npos) {
        const std::string inner = rest.substr(0, close + 1);
        if (StartsWith(inner, "[图片:")) {
          block.alt = Trim(inner.substr(std::string("[图片:").size(),
                                       inner.size() - std::string("[图片:").size() - 1));
        }
        rest = rest.substr(close + 1);
      }
      const std::size_t lparen = rest.find('(');
      const std::size_t rparen = rest.rfind(')');
      if (lparen != std::string::npos && rparen != std::string::npos &&
          rparen > lparen) {
        block.src = rest.substr(lparen + 1, rparen - lparen - 1);
      }
      block.text = chunk;
      blocks.push_back(std::move(block));
      continue;
    }

    if (!lines.empty() && StartsWith(lines.front(), "│ ")) {
      core::ContentBlock block;
      block.type = core::BlockType::Quote;
      std::string quote;
      for (const std::string& line : lines) {
        if (!quote.empty()) {
          quote += "\n";
        }
        quote += StartsWith(line, "│ ") ? line.substr(std::string("│ ").size()) : line;
      }
      block.text = std::move(quote);
      blocks.push_back(std::move(block));
      continue;
    }

    // ListItem：读取前导空格、bullet 或编号。
    int indent = 0;
    while (indent < static_cast<int>(chunk.size()) && chunk[indent] == ' ') {
      ++indent;
    }
    std::string rest = chunk.substr(static_cast<std::size_t>(indent));
    bool is_list = false;
    bool ordered = false;
    std::size_t marker_len = 0;
    if (StartsWith(rest, "• ") || StartsWith(rest, "◦ ")) {
      is_list = true;
      marker_len = std::string("• ").size();
    } else {
      std::size_t digits = 0;
      while (digits < rest.size() &&
             rest[digits] >= '0' && rest[digits] <= '9') {
        ++digits;
      }
      if (digits > 0 && digits + 2 <= rest.size() && rest[digits] == '.' &&
          rest[digits + 1] == ' ') {
        is_list = true;
        ordered = true;
        marker_len = digits + 2;
      }
    }
    if (is_list) {
      core::ContentBlock block;
      block.type = core::BlockType::ListItem;
      block.level = indent / 2;
      block.ordered = ordered;
      std::string item = rest.substr(marker_len);
      for (std::size_t i = 1; i < lines.size(); ++i) {
        item += "\n" + Trim(lines[i]);
      }
      block.text = Trim(std::move(item));
      blocks.push_back(std::move(block));
      continue;
    }

    bool code_like = false;
    if (lines.size() > 1) {
      for (const std::string& line : lines) {
        if (!line.empty() && (line[0] == ' ' || line[0] == '\t')) {
          code_like = true;
          break;
        }
      }
      const char* const code_markers[] = {"{", "}", ";", "=", "</",
                                          "#include", "def ", "function ",
                                          "class ", "=>", "/*", "//"};
      for (const char* marker : code_markers) {
        if (chunk.find(marker) != std::string::npos) {
          code_like = true;
          break;
        }
      }
    }
    if (code_like) {
      core::ContentBlock block;
      block.type = core::BlockType::Code;
      block.text = chunk;
      blocks.push_back(std::move(block));
      continue;
    }

    bool heading_like = lines.size() == 1 && string_width(chunk) <= 50;
    if (heading_like) {
      static const char* const punctuation[] = {
          ".", "!", "?", "。", "！", "？", ":", "：", ";", "；",
          ",", "，", ")", "）"};
      for (const char* mark : punctuation) {
        if (EndsWith(chunk, mark)) {
          heading_like = false;
          break;
        }
      }
    }
    core::ContentBlock block;
    block.type = lines.size() == 1 && heading_like
                     ? core::BlockType::Heading
                     : core::BlockType::Paragraph;
    block.level = block.type == core::BlockType::Heading ? 2 : 0;
    block.text = chunk;
    blocks.push_back(std::move(block));
  }
  return blocks;
}

std::string FormatBytes(std::size_t bytes) {
  char buf[64];
  if (bytes < 1024) {
    std::snprintf(buf, sizeof(buf), "%zu B", bytes);
  } else if (bytes < 1024u * 1024u) {
    std::snprintf(buf, sizeof(buf), "%.1f KiB",
                  static_cast<double>(bytes) / 1024.0);
  } else if (bytes < 1024u * 1024u * 1024u) {
    std::snprintf(buf, sizeof(buf), "%.1f MiB",
                  static_cast<double>(bytes) / (1024.0 * 1024.0));
  } else {
    std::snprintf(buf, sizeof(buf), "%.2f GiB",
                  static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
  }
  return buf;
}

int WrappedLines(const std::string& text, int width) {
  width = std::max(1, width);
  if (text.empty()) {
    return 1;
  }
  int lines = 0;
  std::size_t start = 0;
  while (true) {
    const std::size_t pos = text.find('\n', start);
    const std::size_t end =
        (pos == std::string::npos) ? text.size() : pos;
    const std::string_view part(text.data() + start, end - start);
    const int w = string_width(part);
    lines += std::max(1, (w + width - 1) / width);
    if (pos == std::string::npos) {
      break;
    }
    start = pos + 1;
    if (start == text.size()) {
      ++lines;
      break;
    }
  }
  return std::max(1, lines);
}

std::string TruncateToWidth(const std::string& text, int width) {
  if (width <= 0) {
    return {};
  }
  if (string_width(text) <= width) {
    return text;
  }
  std::string out;
  int used = 0;
  for (const std::string& glyph : Utf8ToGlyphs(text)) {
    const int glyph_width = std::max(1, string_width(glyph));
    if (used + glyph_width > width - 1) {
      break;
    }
    out += glyph;
    used += glyph_width;
  }
  out += "…";
  return out;
}

std::vector<std::string> WrapCodeLines(const std::string& code, int width) {
  width = std::max(1, width);
  std::vector<std::string> out;
  std::size_t start = 0;
  while (true) {
    const std::size_t pos = code.find('\n', start);
    std::string line = (pos == std::string::npos)
                           ? code.substr(start)
                           : code.substr(start, pos - start);
    if (line.empty()) {
      out.push_back({});
    } else {
      while (!line.empty()) {
        if (string_width(line) <= width) {
          out.push_back(line);
          break;
        }
        const std::vector<std::string> glyphs = Utf8ToGlyphs(line);
        std::string chunk;
        std::string rest;
        int used = 0;
        bool cut = false;
        for (const std::string& glyph : glyphs) {
          const int glyph_width = std::max(1, string_width(glyph));
          if (!cut && used + glyph_width <= width) {
            chunk += glyph;
            used += glyph_width;
          } else {
            cut = true;
            rest += glyph;
          }
        }
        if (chunk.empty() && !glyphs.empty()) {
          chunk = glyphs.front();
          rest.clear();
          for (std::size_t i = 1; i < glyphs.size(); ++i) {
            rest += glyphs[i];
          }
        }
        out.push_back(std::move(chunk));
        line = std::move(rest);
      }
    }
    if (pos == std::string::npos) {
      break;
    }
    start = pos + 1;
    if (start == code.size()) {
      out.push_back({});
      break;
    }
  }
  if (out.empty()) {
    out.push_back({});
  }
  return out;
}

std::string JoinParts(const std::vector<std::string>& parts,
                      const std::string& sep) {
  std::string out;
  for (std::size_t i = 0; i < parts.size(); ++i) {
    if (parts[i].empty()) {
      continue;
    }
    if (!out.empty()) {
      out += sep;
    }
    out += parts[i];
  }
  return out;
}

ButtonOption CompactButtonOption() {
  ButtonOption option;
  option.transform = [](const EntryState& state) {
    Element element = text(" " + state.label + " ");
    if (state.focused) {
      element |= bold | color(Color::Black) | bgcolor(Color::CyanLight);
    } else {
      element |= color(Color::CyanLight) | bgcolor(Color::GrayDark);
    }
    return element;
  };
  return option;
}

Element RenderButtonBar(const std::vector<Component>& buttons,
                        const std::string& right = {}) {
  Elements items;
  for (const Component& button : buttons) {
    items.push_back(button->Render());
    items.push_back(text(" "));
  }
  items.push_back(filler());
  if (!right.empty()) {
    items.push_back(text(right + " ") | bold | color(Color::CyanLight));
  }
  return hbox(std::move(items));
}

bool IsChar(const Event& event, char c) {
  if (!event.is_character()) {
    return false;
  }
  const std::string character = event.character();
  return character.size() == 1 && character[0] == c;
}

std::pair<int, int> TermSize() {
  const Dimensions dimensions = Terminal::Size();
  return {dimensions.dimx > 0 ? dimensions.dimx : 80,
          dimensions.dimy > 0 ? dimensions.dimy : 24};
}
}  // namespace

ReaderUi::ReaderUi(std::unique_ptr<core::ReaderService> service,
                   std::string startup_error,
                   ftxui::App* screen,
                   double auto_scroll_seconds,
                   std::string initial_url)
    : service_(std::move(service)),
      startup_error_(std::move(startup_error)),
      screen_(screen),
      initial_url_(std::move(initial_url)) {
  if (screen_ != nullptr) {
    // 默认 FTXUI 会强制将 Ctrl+C 转为 SIGINT；关闭该行为，
    // 让 Ctrl+C 留给终端复制操作。
    screen_->ForceHandleCtrlC(false);
  }
  if (auto_scroll_seconds > 0.0) {
    auto_scroll_seconds_ = auto_scroll_seconds;
  }
  InputOption option;
  option.placeholder =
      "https://example.com/article 或 /path/to/article.wtrd";
  option.multiline = false;
  option.on_enter = [this] { OnUrlEnter(); };
  option.on_change = [this] { UpdatePathSuggestions(); };
  input_component_ = Input(&url_, option);

  // 每个模式独立一页按钮，避免隐藏按钮残留的 box 参与鼠标命中。
  // 保留鼠标 hover/click 效果；键盘操作仍然由外层快捷键处理。
  auto make_button = [this](Mode owner, const std::string& label,
                            std::function<void()> action,
                            bool require_no_service = false) {
    ButtonOption button_option = CompactButtonOption();
    return Button(
        label,
        [this, owner, action = std::move(action), require_no_service] {
          if (help_visible_ || mode_ != owner) {
            return;
          }
          if (require_no_service && service_) {
            return;
          }
          action();
        },
        button_option);
  };

  home_load_button_ =
      make_button(Mode::Home, "加载 Enter", [this] { StartLoad(url_); });
  home_retry_service_button_ = make_button(
      Mode::Home, "重试服务 Ctrl+R", [this] { RetryCreateService(); }, true);
  home_help_button_ =
      make_button(Mode::Home, "帮助 F1", [this] { help_visible_ = true; });
  home_quit_button_ = make_button(
      Mode::Home, "退出 Ctrl+Q", [this] { Quit(); });

  loading_cancel_button_ = make_button(
      Mode::Loading, "取消加载 Esc/c", [this] { CancelLoad(); });
  loading_help_button_ =
      make_button(Mode::Loading, "帮助 F1", [this] { help_visible_ = true; });
  loading_quit_button_ =
      make_button(Mode::Loading, "退出 q", [this] { Quit(); });

  article_scroll_up_button_ = make_button(
      Mode::Article, "上滚 ↑/k", [this] { ScrollLines(-1.0); });
  article_scroll_down_button_ = make_button(
      Mode::Article, "下滚 ↓/j", [this] { ScrollLines(1.0); });
  article_page_up_button_ = make_button(
      Mode::Article, "上页 PgUp", [this] { PageScroll(-1); });
  article_page_down_button_ = make_button(
      Mode::Article, "下页 PgDn", [this] { PageScroll(1); });
  article_top_button_ =
      make_button(Mode::Article, "顶部 g", [this] { ScrollTo(false); });
  article_bottom_button_ =
      make_button(Mode::Article, "底部 G", [this] { ScrollTo(true); });
  article_prev_heading_button_ = make_button(
      Mode::Article, "上标题 p", [this] { JumpToNextHeading(-1); });
  article_next_heading_button_ = make_button(
      Mode::Article, "下标题 n", [this] { JumpToNextHeading(1); });
  article_reload_button_ = make_button(
      Mode::Article, "刷新 r", [this] { ReloadCurrentArticle(); });
  article_help_button_ = make_button(
      Mode::Article, "帮助 ?/F1", [this] { help_visible_ = true; });
  article_quit_button_ =
      make_button(Mode::Article, "退出 q", [this] { Quit(); });

  UpdateAutoButtonLabel();
  UpdateSpeedButtonLabel();
  ButtonOption auto_option = CompactButtonOption();
  article_auto_button_ = Button(
      &auto_button_label_,
      [this] {
        if (help_visible_ || mode_ != Mode::Article ||
            auto_speed_editing_) {
          return;
        }
        if (auto_scroll_enabled_) {
          StopAutoScroll();
        } else {
          OpenAutoSpeedDialog(true);
        }
      },
      auto_option);
  article_speed_button_ = Button(
      &speed_button_label_,
      [this] {
        if (help_visible_ || mode_ != Mode::Article ||
            auto_speed_editing_) {
          return;
        }
        OpenAutoSpeedDialog(false);
      },
      CompactButtonOption());
  article_toc_button_ = make_button(
      Mode::Article, "目录 t", [this] {
        if (!IsLandscape()) {
          toc_visible_ = !toc_visible_;
        }
      });

  error_retry_button_ = make_button(Mode::Error, "重试 r", [this] {
    if (service_) {
      StartLoad(url_);
    }
  });
  error_edit_button_ = make_button(
      Mode::Error, "修改 URL e", [this] { ShowErrorUrlEditor(); });
  error_home_button_ = make_button(
      Mode::Error, "返回首页 Esc", [this] { ShowErrorHome(); });
  error_help_button_ =
      make_button(Mode::Error, "帮助 F1", [this] { help_visible_ = true; });
  error_quit_button_ =
      make_button(Mode::Error, "退出 q", [this] { Quit(); });

  help_close_button_ = Button(
      "关闭", [this] {
        if (help_visible_) {
          help_visible_ = false;
        }
      },
      CompactButtonOption());

  Component home_page = Container::Horizontal({
      input_component_,
      home_load_button_,
      home_help_button_,
      home_quit_button_,
      home_retry_service_button_,
  });
  Component loading_page = Container::Horizontal({
      loading_cancel_button_,
      loading_help_button_,
      loading_quit_button_,
  });
  Component article_page = Container::Horizontal({
      article_scroll_up_button_,
      article_scroll_down_button_,
      article_page_up_button_,
      article_page_down_button_,
      article_top_button_,
      article_bottom_button_,
      article_prev_heading_button_,
      article_next_heading_button_,
      article_reload_button_,
      article_help_button_,
      article_quit_button_,
      article_auto_button_,
      article_speed_button_,
      article_toc_button_,
  });
  Component error_page = Container::Horizontal({
      error_retry_button_,
      error_edit_button_,
      error_home_button_,
      error_help_button_,
      error_quit_button_,
  });
  Component help_page = Container::Horizontal({help_close_button_});
  Component pages = Container::Tab(
      {home_page, loading_page, article_page, error_page, help_page},
      &page_selector_);

  const Component renderer =
      Renderer(pages, [this] { return RenderApp(); });
  component_ = CatchEvent(renderer, [this](Event event) {
    return HandleEvent(std::move(event));
  });

  next_tab_id_ = 1;
  active_tab_id_ = next_tab_id_++;
  tabs_.push_back(CaptureActiveTab());
  active_tab_ = 0;
}

ReaderUi::~ReaderUi() {
  OnLoopExit();
}

ftxui::Component ReaderUi::GetComponent() {
  return component_;
}

void ReaderUi::OnLoopStart() {
  {
    std::lock_guard<std::mutex> lock(notify_mutex_);
    ui_alive_ = true;
  }

  const bool restored = LoadHistory();
  if (!restored) {
    tabs_.clear();
    active_tab_ = 0;
    next_tab_id_ = 1;
    ApplyTabSnapshot(TabSnapshot{});
    active_tab_id_ = next_tab_id_++;
    tabs_.push_back(CaptureActiveTab());
  }

  if (!initial_url_.empty()) {
    if (restored) {
      AddNewTab();
    }
    std::string url = std::move(initial_url_);
    initial_url_.clear();
    StartLoad(std::move(url));
  }
  SaveHistory();

  if (screen_ != nullptr) {
    // 强制首帧绘制（FTXUI 在没有任何任务时不会主动重绘）。
    screen_->PostEvent(Event::Custom);
  }
}

void ReaderUi::OnLoopExit() {
  {
    std::lock_guard<std::mutex> lock(notify_mutex_);
    ui_alive_ = false;
  }
  SaveHistory();
  if (service_) {
    service_->shutdown();
  }
}

bool ReaderUi::NeedsAnimation() const {
  if (mode_ == Mode::Loading) {
    return true;
  }
  return mode_ == Mode::Article && auto_scroll_enabled_;
}

void ReaderUi::AdvanceAnimation() {
  spinner_index_ = (spinner_index_ + 1) % kSpinnerCount;
  if (mode_ != Mode::Article || !auto_scroll_enabled_) {
    auto_tick_initialized_ = false;
    auto_accumulated_ = 0.0;
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  if (!auto_tick_initialized_) {
    auto_last_tick_ = now;
    auto_tick_initialized_ = true;
    return;
  }
  const double elapsed =
      std::chrono::duration<double>(now - auto_last_tick_).count();
  auto_last_tick_ = now;
  if (elapsed > 0.0 && auto_scroll_seconds_ > 0.0) {
    auto_accumulated_ += elapsed;
  }
  while (auto_scroll_enabled_ &&
         auto_accumulated_ >= auto_scroll_seconds_) {
    auto_accumulated_ -= auto_scroll_seconds_;
    if (scroll_ >= 1.0 - 1e-9) {
      StopAutoScroll();
      break;
    }
    ScrollLines(1.0);
    if (scroll_ >= 1.0 - 1e-9) {
      StopAutoScroll();
      break;
    }
  }
}

void ReaderUi::NotifyUi() {
  std::lock_guard<std::mutex> lock(notify_mutex_);
  if (ui_alive_ && screen_ != nullptr) {
    screen_->PostEvent(Event::Custom);
  }
}

void ReaderUi::EnqueueProgress(std::uint64_t tab_id,
                               std::uint64_t serial,
                               core::LoadId id,
                               const core::LoadProgress& progress) {
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    ProgressEvent event;
    event.tab_id = tab_id;
    event.serial = serial;
    event.id = id;
    event.progress = progress;
    progress_events_.push_back(std::move(event));
  }
  NotifyUi();
}

void ReaderUi::EnqueueDone(std::uint64_t tab_id,
                           std::uint64_t serial,
                           core::LoadId id,
                           core::Result<core::Article> result) {
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    DoneEvent event;
    event.tab_id = tab_id;
    event.serial = serial;
    event.id = id;
    event.result = std::move(result);
    done_events_.push_back(std::move(event));
  }
  NotifyUi();
}

void ReaderUi::ProcessAsyncEvents() {
  std::vector<ProgressEvent> progress_events;
  std::vector<DoneEvent> done_events;
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    progress_events.swap(progress_events_);
    done_events.swap(done_events_);
  }

  auto find_tab_by_id = [this](std::uint64_t tab_id) -> int {
    if (tab_id == active_tab_id_) {
      return active_tab_;
    }
    for (std::size_t i = 0; i < tabs_.size(); ++i) {
      if (tabs_[i].id == tab_id) {
        return static_cast<int>(i);
      }
    }
    return -1;
  };

  for (ProgressEvent& event : progress_events) {
    const int index = find_tab_by_id(event.tab_id);
    if (index < 0) {
      continue;
    }
    if (index == active_tab_ && event.tab_id == active_tab_id_) {
      if (event.serial != serial_ || mode_ != Mode::Loading) {
        continue;
      }
      progress_ = std::move(event.progress);
    } else {
      TabSnapshot& tab = tabs_[static_cast<std::size_t>(index)];
      if (event.serial != tab.serial || tab.mode != Mode::Loading) {
        continue;
      }
      tab.progress = std::move(event.progress);
    }
  }

  bool history_dirty = false;
  for (DoneEvent& event : done_events) {
    const int index = find_tab_by_id(event.tab_id);
    if (index < 0) {
      continue;
    }
    if (index == active_tab_ && event.tab_id == active_tab_id_) {
      if (event.serial != serial_ || mode_ != Mode::Loading) {
        continue;
      }
      current_load_id_ = 0;
      if (event.result.value) {
        article_ = std::move(*event.result.value);
        has_article_ = true;
        local_file_opened_ = false;
        formatted_text_.clear();
        local_file_path_.clear();
        save_error_.clear();
        if (!article_.url.empty()) {
          url_ = article_.url;
        }

        const std::string cache_url =
            article_.url.empty() ? url_ : article_.url;
        const std::filesystem::path cache_path = ArticleSavePath(cache_url);
        const core::Status write_status =
            core::ArticleFile::write(cache_path, article_);
        if (write_status) {
          local_file_path_ = cache_path.string();
          SaveBlocksSidecar(cache_path, article_);
        } else if (write_status.error) {
          save_error_ = ErrorLabel(*write_status.error);
          if (!write_status.error->message.empty()) {
            save_error_ += "：" + write_status.error->message;
          }
        } else {
          save_error_ = "未知错误";
        }

        StopAutoScroll();
        mode_ = Mode::Article;
        scroll_ = 0.0;
        total_lines_ = 1;
        view_lines_ = 1;
        heading_scrolls_.clear();
        toc_entries_.clear();
        toc_item_boxes_.clear();
        toc_hover_index_ = -1;
        toc_visible_ = IsLandscape();
        last_error_ = core::Error{};
        has_error_ = false;
        status_message_.clear();
      } else {
        core::Error error;
        if (event.result.error) {
          error = *event.result.error;
        }
        last_error_ = error;
        has_error_ = true;
        if (error.code == core::ErrorCode::Cancelled) {
          mode_ = Mode::Home;
          input_return_ = InputReturn::Home;
          status_message_ = "已取消加载";
        } else {
          mode_ = Mode::Error;
        }
      }
      history_dirty = true;
      continue;
    }

    TabSnapshot& tab = tabs_[static_cast<std::size_t>(index)];
    if (event.serial != tab.serial || tab.mode != Mode::Loading) {
      continue;
    }
    tab.current_load_id = 0;
    if (event.result.value) {
      tab.article = std::move(*event.result.value);
      tab.has_article = true;
      tab.local_file_opened = false;
      tab.formatted_text.clear();
      tab.local_file_path.clear();
      tab.save_error.clear();
      if (!tab.article.url.empty()) {
        tab.url = tab.article.url;
      }
      const std::string cache_url =
          tab.article.url.empty() ? tab.url : tab.article.url;
      const std::filesystem::path cache_path = ArticleSavePath(cache_url);
      const core::Status write_status =
          core::ArticleFile::write(cache_path, tab.article);
      if (write_status) {
        tab.local_file_path = cache_path.string();
        SaveBlocksSidecar(cache_path, tab.article);
      } else if (write_status.error) {
        tab.save_error = ErrorLabel(*write_status.error);
        if (!write_status.error->message.empty()) {
          tab.save_error += "：" + write_status.error->message;
        }
      } else {
        tab.save_error = "未知错误";
      }
      tab.auto_scroll_enabled = false;
      tab.mode = Mode::Article;
      tab.scroll = 0.0;
      tab.total_lines = 1;
      tab.view_lines = 1;
      tab.heading_scrolls.clear();
      tab.toc_visible = IsLandscape();
      tab.last_landscape = tab.toc_visible;
      tab.last_error = core::Error{};
      tab.has_error = false;
      tab.status_message.clear();
    } else {
      core::Error error;
      if (event.result.error) {
        error = *event.result.error;
      }
      tab.last_error = error;
      tab.has_error = true;
      if (error.code == core::ErrorCode::Cancelled) {
        tab.mode = Mode::Home;
        tab.input_return = InputReturn::Home;
        tab.status_message = "已取消加载";
      } else {
        tab.mode = Mode::Error;
      }
    }
    history_dirty = true;
  }

  if (history_dirty) {
    SaveHistory();
  }
}

bool ReaderUi::HandleEvent(Event event) {
  if (event == Event::Custom) {
    ProcessAsyncEvents();
    return true;
  }

  if (event == Event::CtrlQ) {
    Quit();
    return true;
  }
  if (event == Event::CtrlC) {
    // 不把 Ctrl+C 作为退出快捷键，也不做复制；
    // 仅消费该事件，避免 FTXUI 将其转换为 SIGINT 退出程序。
    return true;
  }

  if (help_visible_) {
    if (event.is_mouse()) {
      // 交给帮助页的“关闭”按钮处理点击/悬停。
      return false;
    }
    help_visible_ = false;
    return true;
  }

  if (auto_speed_editing_) {
    HandleAutoSpeedInputKey(event);
    return true;
  }

  if (event == Event::F1) {
    help_visible_ = true;
    return true;
  }

  if (event.is_mouse() && HandleTabBarMouse(event)) {
    return true;
  }

  if (mode_ == Mode::Home) {
    UpdatePathSuggestions();
    if (event == Event::Tab || event == Event::TabReverse) {
      if (path_suggestions_visible_ && !path_suggestions_.empty()) {
        CompletePathSuggestion(path_suggestion_selected_);
      }
      // 首页保持焦点在输入框；按钮只通过鼠标点击触发。
      return true;
    }
    if (event == Event::ArrowUp || event == Event::ArrowDown) {
      if (path_suggestions_visible_ && !path_suggestions_.empty()) {
        const int count = static_cast<int>(path_suggestions_.size());
        if (event == Event::ArrowDown) {
          path_suggestion_selected_ =
              (path_suggestion_selected_ + 1) % count;
        } else {
          path_suggestion_selected_ =
              (path_suggestion_selected_ + count - 1) % count;
        }
        path_suggestion_hover_ = -1;
        return true;
      }
      return false;
    }
    if (event.is_mouse()) {
      if (HandlePathSuggestionMouse(event)) {
        return true;
      }
      return false;
    }
    if (!service_ && event == Event::CtrlR) {
      RetryCreateService();
      return true;
    }
    if (event == Event::Escape) {
      if (input_return_ == InputReturn::Article && has_article_) {
        mode_ = Mode::Article;
        return true;
      }
      if (input_return_ == InputReturn::Error && has_error_) {
        mode_ = Mode::Error;
        return true;
      }
      Quit();
      return true;
    }
    // URL / 本地路径输入框需要处理字符、退格、Enter 等事件。
    return false;
  }

  // 非输入模式下，键盘事件由界面自己消费；鼠标左键/移动交给按钮组件，
  // 只有滚轮由界面处理。
  if (event.is_mouse()) {
    const Mouse::Button button = event.mouse().button;
    if (button == Mouse::WheelUp || button == Mouse::WheelDown) {
      ScrollMouse(std::move(event));
      return true;
    }
    if (HandleTocMouse(event)) {
      return true;
    }
    return false;
  }
  if (IsChar(event, '?')) {
    help_visible_ = true;
    return true;
  }

  switch (mode_) {
    case Mode::Loading:
      HandleLoadingKey(event);
      break;
    case Mode::Article:
      HandleArticleKey(event);
      break;
    case Mode::Error:
      HandleErrorKey(event);
      break;
    case Mode::Home:
      break;
  }
  return true;
}

void ReaderUi::HandleLoadingKey(const Event& event) {
  if (event == Event::Escape || event == Event::Backspace ||
      IsChar(event, 'c') || IsChar(event, 'C')) {
    CancelLoad();
    return;
  }
  if (IsChar(event, 'q') || IsChar(event, 'Q')) {
    Quit();
  }
}

void ReaderUi::HandleArticleKey(const Event& event) {
  if (event == Event::ArrowDown || IsChar(event, 'j')) {
    ScrollLines(1.0);
  } else if (event == Event::ArrowUp || IsChar(event, 'k')) {
    ScrollLines(-1.0);
  } else if (event == Event::PageDown || IsChar(event, ' ') ||
             IsChar(event, 'd')) {
    PageScroll(1);
  } else if (event == Event::PageUp || IsChar(event, 'b') ||
             IsChar(event, 'u')) {
    PageScroll(-1);
  } else if (event == Event::Home || IsChar(event, 'g')) {
    ScrollTo(false);
  } else if (event == Event::End || IsChar(event, 'G')) {
    ScrollTo(true);
  } else if (IsChar(event, 'n')) {
    JumpToNextHeading(1);
  } else if (IsChar(event, 'p')) {
    JumpToNextHeading(-1);
  } else if (IsChar(event, 'a') || IsChar(event, 'A')) {
    ToggleAutoScroll();
  } else if (IsChar(event, 's') || IsChar(event, 'S')) {
    OpenAutoSpeedDialog(false);
  } else if (IsChar(event, 't') || IsChar(event, 'T')) {
    toc_visible_ = !toc_visible_;
    toc_hover_index_ = -1;
  } else if (event == Event::Escape) {
    if (!IsLandscape() && toc_visible_) {
      toc_visible_ = false;
      toc_hover_index_ = -1;
    }
  } else if (IsChar(event, 'r') || IsChar(event, 'R')) {
    ReloadCurrentArticle();
  } else if (IsChar(event, 'q') || IsChar(event, 'Q')) {
    Quit();
  }
}

void ReaderUi::HandleErrorKey(const Event& event) {
  if (IsChar(event, 'r') || IsChar(event, 'R')) {
    if (service_) {
      StartLoad(url_);
    }
  } else if (IsChar(event, 'e') || IsChar(event, 'E')) {
    ShowErrorUrlEditor();
  } else if (event == Event::Escape || IsChar(event, 'b') ||
             IsChar(event, 'B')) {
    ShowErrorHome();
  } else if (IsChar(event, 'q') || IsChar(event, 'Q')) {
    Quit();
  }
}

void ReaderUi::ScrollMouse(Event event) {
  if (!event.is_mouse() || mode_ != Mode::Article) {
    return;
  }
  const Mouse& mouse = event.mouse();
  if (mouse.button == Mouse::WheelDown) {
    ScrollLines(3.0);
  } else if (mouse.button == Mouse::WheelUp) {
    ScrollLines(-3.0);
  }
}

void ReaderUi::OnUrlEnter() {
  StartLoad(url_);
}

void ReaderUi::StartLoad(std::string raw_url) {
  const std::string trimmed = Trim(std::move(raw_url));
  if (trimmed.empty()) {
    status_message_ = "请输入 URL 或本地 .wtrd 文件路径";
    mode_ = Mode::Home;
    return;
  }

  // 本地 ArticleFile 优先：即使在线服务不可用也可以读取本地文件。
  const std::optional<std::filesystem::path> local_path =
      ResolveLocalFilePath(trimmed);
  if (local_path) {
    std::error_code local_error;
    if (!std::filesystem::is_regular_file(*local_path, local_error)) {
      mode_ = Mode::Home;
      status_message_ =
          "本地文件不存在或不可读：" + local_path->string();
      return;
    }
    OpenLocalFile(*local_path);
    return;
  }

  if (!service_) {
    status_message_ =
        "在线阅读服务不可用（可按 Ctrl+R 重试）；仍可输入本地 .wtrd 文件路径";
    mode_ = Mode::Home;
    return;
  }

  std::string target = NormalizeInputUrl(trimmed);
  if (target.empty()) {
    status_message_ = "请输入有效的 URL（例如 https://example.com/article）";
    mode_ = Mode::Home;
    return;
  }

  if (current_load_id_ != 0) {
    service_->cancel(current_load_id_);
    current_load_id_ = 0;
  }

  const std::uint64_t tab_id = active_tab_id_;
  const std::uint64_t serial = ++serial_;
  StopAutoScroll();
  url_ = target;
  mode_ = Mode::Loading;
  input_return_ = InputReturn::Home;
  progress_ = core::LoadProgress{};
  spinner_index_ = 0;
  status_message_.clear();
  last_error_ = core::Error{};
  has_error_ = false;
  scroll_ = 0.0;

  const core::LoadId id = service_->loadAsync(
      target,
      [this, tab_id, serial](core::LoadId job_id,
                             core::Result<core::Article> result) {
        EnqueueDone(tab_id, serial, job_id, std::move(result));
      },
      [this, tab_id, serial](core::LoadId job_id,
                             const core::LoadProgress& progress) {
        EnqueueProgress(tab_id, serial, job_id, progress);
      });

  if (id == 0) {
    core::Error error;
    error.code = core::ErrorCode::Internal;
    error.message = "阅读服务已停止，无法接受新任务";
    last_error_ = error;
    has_error_ = true;
    mode_ = Mode::Error;
  } else if (serial == serial_) {
    current_load_id_ = id;
  }
  SyncActiveTabSnapshot();
  SaveHistory();
}

void ReaderUi::OpenLocalFile(const std::filesystem::path& path) {
  if (service_ && current_load_id_ != 0) {
    service_->cancel(current_load_id_);
  }
  current_load_id_ = 0;
  ++serial_;
  progress_ = core::LoadProgress{};

  core::Result<std::unique_ptr<core::ArticleFile>> opened =
      core::ArticleFile::open(path, /*writable=*/true);
  if (!opened) {
    core::Error error;
    if (opened.error) {
      error = *opened.error;
    }
    last_error_ = error;
    has_error_ = true;
    url_ = path.string();
    local_file_opened_ = false;
    formatted_text_.clear();
    local_file_path_.clear();
    save_error_.clear();
    status_message_.clear();
    input_return_ = InputReturn::Home;
    mode_ = Mode::Error;
    SyncActiveTabSnapshot();
    SaveHistory();
    return;
  }

  const core::ArticleFile& file = **opened.value;
  std::string text;
  const std::uint64_t chunk_count = file.chunkCount();
  for (std::uint64_t index = 0; index < chunk_count; ++index) {
    core::Result<core::Chunk> chunk = file.readChunk(index);
    if (!chunk) {
      core::Error error;
      if (chunk.error) {
        error = *chunk.error;
      }
      last_error_ = error;
      has_error_ = true;
      url_ = path.string();
      local_file_opened_ = false;
      formatted_text_.clear();
      local_file_path_.clear();
      save_error_.clear();
      status_message_.clear();
      input_return_ = InputReturn::Home;
      mode_ = Mode::Error;
      SyncActiveTabSnapshot();
      SaveHistory();
      return;
    }
    text += chunk.value->text;
  }

  const core::ArticleMetadata& metadata = file.metadata();
  core::Article loaded;
  loaded.url = metadata.url;
  loaded.title = metadata.title;
  loaded.byline = metadata.byline;
  loaded.dir = metadata.dir;
  loaded.lang = metadata.lang;
  loaded.siteName = metadata.siteName;
  loaded.publishedTime = metadata.publishedTime;
  loaded.excerpt = metadata.excerpt;
  loaded.length = metadata.length;
  std::vector<core::ContentBlock> saved_blocks;
  if (!LoadBlocksSidecar(path, metadata.url, saved_blocks)) {
    saved_blocks = ParseFormattedTextBlocks(text);
  }
  loaded.blocks = std::move(saved_blocks);
  article_ = std::move(loaded);
  has_article_ = true;
  local_file_opened_ = true;
  formatted_text_ = std::move(text);
  local_file_path_ = path.string();
  save_error_.clear();
  StopAutoScroll();
  url_ = path.string();
  mode_ = Mode::Article;
  scroll_ = 0.0;
  total_lines_ = 1;
  view_lines_ = 1;
  heading_scrolls_.clear();
  toc_entries_.clear();
  toc_item_boxes_.clear();
  toc_hover_index_ = -1;
  toc_visible_ = IsLandscape();
  last_error_ = core::Error{};
  has_error_ = false;
  status_message_.clear();
  input_return_ = InputReturn::Home;
  SyncActiveTabSnapshot();
  SaveHistory();
}

void ReaderUi::CancelLoad() {
  if (mode_ != Mode::Loading) {
    return;
  }
  if (service_ && current_load_id_ != 0) {
    service_->cancel(current_load_id_);
  }
  current_load_id_ = 0;
  // 使后续旧任务的回调失效。
  ++serial_;
  progress_ = core::LoadProgress{};
  mode_ = Mode::Home;
  input_return_ = InputReturn::Home;
  status_message_ = "已取消加载";
  SyncActiveTabSnapshot();
  SaveHistory();
}

void ReaderUi::ReloadCurrentArticle() {
  if (mode_ != Mode::Article) {
    return;
  }
  if (local_file_opened_) {
    StartLoad(local_file_path_);
    return;
  }
  if (!service_) {
    return;
  }
  const std::string target = article_.url.empty() ? url_ : article_.url;
  StartLoad(target);
}

void ReaderUi::ShowErrorUrlEditor() {
  input_return_ = InputReturn::Error;
  status_message_ = "修改 URL 后回车重试，Esc 返回错误页";
  mode_ = Mode::Home;
  SyncActiveTabSnapshot();
  SaveHistory();
}

void ReaderUi::ShowErrorHome() {
  input_return_ = InputReturn::Home;
  status_message_.clear();
  mode_ = Mode::Home;
  SyncActiveTabSnapshot();
  SaveHistory();
}

bool ReaderUi::RetryCreateService() {
  if (service_) {
    return true;
  }
  core::Result<std::unique_ptr<core::ReaderService>> result =
      core::ReaderService::create();
  if (!result) {
    std::string message = "未知错误";
    if (result.error) {
      message = ErrorLabel(*result.error);
      if (!result.error->message.empty()) {
        message += "：" + result.error->message;
      }
    }
    startup_error_ = std::move(message);
    return false;
  }
  service_ = std::move(*result.value);
  startup_error_.clear();
  status_message_ = "服务已就绪，输入 URL 开始阅读";
  return true;
}

void ReaderUi::Quit() {
  if (screen_ != nullptr) {
    screen_->Exit();
  }
}

void ReaderUi::UpdatePathSuggestions() {
  if (url_ == path_suggestion_input_) {
    return;
  }
  path_suggestion_input_ = url_;
  path_suggestions_.clear();
  path_suggestion_boxes_.clear();
  path_suggestion_hover_ = -1;
  path_suggestion_selected_ = 0;
  path_suggestions_visible_ = false;
  path_suggestion_dir_.clear();

  if (url_.empty() || !LooksLikeSuggestionPath(url_)) {
    return;
  }

  path_suggestions_visible_ = true;

  // 保留用户输入写法（/、./、../、~/），只把目录部分展开后用于扫描。
  const std::size_t slash = url_.rfind('/');
  std::string raw_dir;
  std::string prefix;
  if (slash == std::string::npos) {
    raw_dir = "./";
    prefix = url_;
  } else if (slash + 1 == url_.size()) {
    raw_dir = url_;
  } else {
    raw_dir = url_.substr(0, slash + 1);
    prefix = url_.substr(slash + 1);
  }
  path_suggestion_dir_ = raw_dir;

  std::string scan_dir = ExpandTilde(raw_dir);
  if (scan_dir.empty()) {
    scan_dir = "./";
  }
  std::filesystem::path dir(scan_dir);

  std::error_code error;
  std::filesystem::directory_iterator it(dir, error);
  if (error) {
    return;
  }
  const bool include_hidden = !prefix.empty() && prefix[0] == '.';
  for (const std::filesystem::directory_entry& entry : it) {
    const std::string name = entry.path().filename().string();
    if (name.empty()) {
      continue;
    }
    if (!include_hidden && name[0] == '.') {
      continue;
    }
    if (!prefix.empty() && name.compare(0, prefix.size(), prefix) != 0) {
      continue;
    }
    std::error_code type_error;
    const bool is_dir = entry.is_directory(type_error);
    if (type_error) {
      continue;
    }
    PathSuggestion suggestion;
    suggestion.display = name + (is_dir ? "/" : "");
    suggestion.value = raw_dir + name;
    if (is_dir) {
      suggestion.value += "/";
    }
    suggestion.is_dir = is_dir;
    path_suggestions_.push_back(std::move(suggestion));
    if (path_suggestions_.size() >= 200) {
      break;
    }
  }

  std::sort(path_suggestions_.begin(), path_suggestions_.end(),
            [](const PathSuggestion& a, const PathSuggestion& b) {
              if (a.is_dir != b.is_dir) {
                return a.is_dir > b.is_dir;
              }
              const bool aw =
                  EndsWith(ToLowerAscii(a.display), ".wtrd");
              const bool bw =
                  EndsWith(ToLowerAscii(b.display), ".wtrd");
              if (aw != bw) {
                return aw > bw;
              }
              return a.display < b.display;
            });
  path_suggestion_selected_ = 0;
}

void ReaderUi::CompletePathSuggestion(int index) {
  if (index < 0 ||
      static_cast<std::size_t>(index) >= path_suggestions_.size()) {
    return;
  }
  url_ = path_suggestions_[static_cast<std::size_t>(index)].value;
  path_suggestion_input_.clear();
  UpdatePathSuggestions();
}

bool ReaderUi::HandlePathSuggestionMouse(Event& event) {
  if (!path_suggestions_visible_ || !event.is_mouse()) {
    return false;
  }
  const Mouse& mouse = event.mouse();
  int hover = -1;
  for (std::size_t i = 0; i < path_suggestion_boxes_.size(); ++i) {
    if (path_suggestion_boxes_[i].Contain(mouse.x, mouse.y)) {
      hover = static_cast<int>(i);
      break;
    }
  }
  if (mouse.button == Mouse::Left && mouse.motion == Mouse::Pressed &&
      hover >= 0) {
    CompletePathSuggestion(hover);
    return true;
  }
  if (hover != path_suggestion_hover_) {
    path_suggestion_hover_ = hover;
    return true;
  }
  return false;
}

ReaderUi::TabSnapshot ReaderUi::CaptureActiveTab() const {
  TabSnapshot snapshot;
  snapshot.id = active_tab_id_;
  snapshot.mode = mode_;
  snapshot.input_return = input_return_;
  snapshot.url = url_;
  snapshot.status_message = status_message_;
  snapshot.article = article_;
  snapshot.has_article = has_article_;
  snapshot.local_file_opened = local_file_opened_;
  snapshot.formatted_text = formatted_text_;
  snapshot.local_file_path = local_file_path_;
  snapshot.save_error = save_error_;
  snapshot.last_error = last_error_;
  snapshot.has_error = has_error_;
  snapshot.progress = progress_;
  snapshot.serial = serial_;
  snapshot.current_load_id = current_load_id_;
  snapshot.scroll = scroll_;
  snapshot.total_lines = total_lines_;
  snapshot.view_lines = view_lines_;
  snapshot.heading_scrolls = heading_scrolls_;
  snapshot.toc_visible = toc_visible_;
  snapshot.last_landscape = last_landscape_;
  snapshot.auto_scroll_enabled = auto_scroll_enabled_;
  return snapshot;
}

void ReaderUi::ApplyTabSnapshot(const TabSnapshot& snapshot) {
  active_tab_id_ = snapshot.id;
  mode_ = snapshot.mode;
  input_return_ = snapshot.input_return;
  url_ = snapshot.url;
  status_message_ = snapshot.status_message;
  article_ = snapshot.article;
  has_article_ = snapshot.has_article;
  local_file_opened_ = snapshot.local_file_opened;
  formatted_text_ = snapshot.formatted_text;
  local_file_path_ = snapshot.local_file_path;
  save_error_ = snapshot.save_error;
  last_error_ = snapshot.last_error;
  has_error_ = snapshot.has_error;
  progress_ = snapshot.progress;
  serial_ = snapshot.serial;
  current_load_id_ = snapshot.current_load_id;
  scroll_ = snapshot.scroll;
  total_lines_ = snapshot.total_lines;
  view_lines_ = snapshot.view_lines;
  heading_scrolls_ = snapshot.heading_scrolls;
  toc_entries_.clear();
  toc_item_boxes_.clear();
  toc_hover_index_ = -1;
  toc_visible_ = snapshot.toc_visible;
  last_landscape_ = snapshot.last_landscape;
  auto_scroll_enabled_ = snapshot.auto_scroll_enabled;
  auto_tick_initialized_ = false;
  auto_accumulated_ = 0.0;
  auto_speed_editing_ = false;
  auto_speed_error_.clear();
  UpdateAutoButtonLabel();
  UpdateSpeedButtonLabel();
  path_suggestions_.clear();
  path_suggestion_boxes_.clear();
  path_suggestion_selected_ = 0;
  path_suggestion_hover_ = -1;
  path_suggestions_visible_ = false;
  path_suggestion_input_.clear();
  path_suggestion_dir_.clear();
  tab_hover_index_ = -1;
  tab_close_hover_index_ = -1;
  spinner_index_ = 0;
}

void ReaderUi::SyncActiveTabSnapshot() {
  if (active_tab_ < 0 ||
      static_cast<std::size_t>(active_tab_) >= tabs_.size()) {
    return;
  }
  tabs_[static_cast<std::size_t>(active_tab_)] = CaptureActiveTab();
}

void ReaderUi::SwitchTab(int index) {
  if (index < 0 || static_cast<std::size_t>(index) >= tabs_.size() ||
      index == active_tab_) {
    return;
  }
  SyncActiveTabSnapshot();
  active_tab_ = index;
  ApplyTabSnapshot(tabs_[static_cast<std::size_t>(active_tab_)]);
  tab_hover_index_ = -1;
  tab_close_hover_index_ = -1;
  SaveHistory();
}

void ReaderUi::AddNewTab() {
  SyncActiveTabSnapshot();
  TabSnapshot fresh;
  fresh.id = next_tab_id_++;
  fresh.mode = Mode::Home;
  fresh.input_return = InputReturn::Home;
  tabs_.push_back(std::move(fresh));
  active_tab_ = static_cast<int>(tabs_.size()) - 1;
  ApplyTabSnapshot(tabs_[static_cast<std::size_t>(active_tab_)]);
  SaveHistory();
}

void ReaderUi::CloseTab(int index) {
  if (index < 0 || static_cast<std::size_t>(index) >= tabs_.size()) {
    return;
  }
  if (index == active_tab_) {
    SyncActiveTabSnapshot();
  }
  const core::LoadId load_id = tabs_[static_cast<std::size_t>(index)].current_load_id;
  if (service_ && load_id != 0) {
    service_->cancel(load_id);
  }
  tabs_.erase(tabs_.begin() + index);
  tab_hover_index_ = -1;
  tab_close_hover_index_ = -1;

  if (tabs_.empty()) {
    ApplyTabSnapshot(TabSnapshot{});
    active_tab_id_ = next_tab_id_++;
    TabSnapshot fresh = CaptureActiveTab();
    tabs_.push_back(std::move(fresh));
    active_tab_ = 0;
  } else if (index < active_tab_) {
    --active_tab_;
  } else if (index == active_tab_) {
    active_tab_ = std::min(index, static_cast<int>(tabs_.size()) - 1);
    ApplyTabSnapshot(tabs_[static_cast<std::size_t>(active_tab_)]);
  }
  SaveHistory();
}

std::string ReaderUi::TabTitleFor(const TabSnapshot& snapshot) const {
  if (!snapshot.article.title.empty()) {
    return snapshot.article.title;
  }
  if (!snapshot.url.empty()) {
    return snapshot.url;
  }
  return "新标签页";
}

std::string ReaderUi::ActiveTabTitle() const {
  if (!article_.title.empty()) {
    return article_.title;
  }
  if (!url_.empty()) {
    return url_;
  }
  return "新标签页";
}

bool ReaderUi::LoadSnapshotFromFile(TabSnapshot& snapshot,
                                    const std::filesystem::path& path) const {
  core::Result<std::unique_ptr<core::ArticleFile>> opened =
      core::ArticleFile::open(path, /*writable=*/true);
  if (!opened) {
    return false;
  }
  const core::ArticleFile& file = **opened.value;
  std::string text;
  const std::uint64_t chunk_count = file.chunkCount();
  for (std::uint64_t index = 0; index < chunk_count; ++index) {
    core::Result<core::Chunk> chunk = file.readChunk(index);
    if (!chunk) {
      return false;
    }
    text += chunk.value->text;
  }
  const core::ArticleMetadata& metadata = file.metadata();
  snapshot.article = core::Article{};
  snapshot.article.url = metadata.url;
  snapshot.article.title = metadata.title;
  snapshot.article.byline = metadata.byline;
  snapshot.article.dir = metadata.dir;
  snapshot.article.lang = metadata.lang;
  snapshot.article.siteName = metadata.siteName;
  snapshot.article.publishedTime = metadata.publishedTime;
  snapshot.article.excerpt = metadata.excerpt;
  snapshot.article.length = metadata.length;
  std::vector<core::ContentBlock> saved_blocks;
  if (!LoadBlocksSidecar(path, metadata.url, saved_blocks)) {
    saved_blocks = ParseFormattedTextBlocks(text);
  }
  snapshot.article.blocks = std::move(saved_blocks);
  snapshot.has_article = true;
  snapshot.local_file_opened = true;
  snapshot.formatted_text = std::move(text);
  snapshot.local_file_path = path.string();
  snapshot.save_error.clear();
  snapshot.url = path.string();
  snapshot.mode = Mode::Article;
  snapshot.scroll = 0.0;
  snapshot.total_lines = 1;
  snapshot.view_lines = 1;
  snapshot.heading_scrolls.clear();
  snapshot.toc_visible = IsLandscape();
  snapshot.last_landscape = snapshot.toc_visible;
  snapshot.last_error = core::Error{};
  snapshot.has_error = false;
  snapshot.status_message.clear();
  snapshot.auto_scroll_enabled = false;
  return true;
}

void ReaderUi::SaveHistory() {
  SyncActiveTabSnapshot();
  nlohmann::json root;
  root["version"] = 1;
  root["active"] = active_tab_;
  nlohmann::json tabs = nlohmann::json::array();
  for (const TabSnapshot& tab : tabs_) {
    nlohmann::json item;
    item["title"] = TabTitleFor(tab);
    const std::string url =
        !tab.article.url.empty() ? tab.article.url : tab.url;
    item["url"] = url;
    if (!tab.local_file_path.empty()) {
      std::error_code error;
      const std::filesystem::path absolute =
          std::filesystem::absolute(tab.local_file_path, error);
      item["file"] = error ? tab.local_file_path : absolute.string();
    } else {
      item["file"] = "";
    }
    tabs.push_back(std::move(item));
  }
  root["tabs"] = std::move(tabs);

  const std::filesystem::path path = HistoryFilePath();
  const std::filesystem::path temp = path.string() + ".tmp";
  std::ofstream out(temp, std::ios::binary | std::ios::trunc);
  if (!out) {
    return;
  }
  out << root.dump(2, ' ', false,
                       nlohmann::json::error_handler_t::replace)
        << "\n";
  out.close();
  std::error_code error;
  std::filesystem::rename(temp, path, error);
  if (error) {
    std::filesystem::remove(path, error);
    error.clear();
    std::filesystem::rename(temp, path, error);
  }
  if (error) {
    std::filesystem::remove(temp, error);
  }
}

bool ReaderUi::LoadHistory() {
  const std::filesystem::path path = HistoryFilePath();
  std::error_code error;
  if (!std::filesystem::is_regular_file(path, error)) {
    return false;
  }
  std::ifstream in(path);
  if (!in) {
    return false;
  }
  nlohmann::json root;
  try {
    in >> root;
  } catch (...) {
    return false;
  }
  if (!root.is_object()) {
    return false;
  }
  auto tabs_it = root.find("tabs");
  if (tabs_it == root.end() || !tabs_it->is_array()) {
    return false;
  }
  std::vector<TabSnapshot> loaded;
  for (const nlohmann::json& item : *tabs_it) {
    if (!item.is_object()) {
      continue;
    }
    std::string file = item.value("file", std::string());
    std::string url = item.value("url", std::string());
    TabSnapshot snapshot;
    bool ok = false;
    if (!file.empty()) {
      ok = LoadSnapshotFromFile(snapshot, std::filesystem::path(file));
    }
    if (!ok) {
      snapshot.mode = Mode::Home;
      snapshot.url = !url.empty() ? url : file;
      if (!file.empty()) {
        snapshot.status_message = "无法恢复历史文件：" + file;
      }
    }
    loaded.push_back(std::move(snapshot));
  }
  if (loaded.empty()) {
    return false;
  }
  next_tab_id_ = 1;
  for (TabSnapshot& snapshot : loaded) {
    snapshot.id = next_tab_id_++;
  }
  tabs_ = std::move(loaded);
  int saved_active = root.value("active", 0);
  saved_active = std::clamp(saved_active, 0,
                            static_cast<int>(tabs_.size()) - 1);
  active_tab_ = saved_active;
  ApplyTabSnapshot(tabs_[static_cast<std::size_t>(active_tab_)]);
  return true;
}

bool ReaderUi::HandleTabBarMouse(Event& event) {
  if (!event.is_mouse() || tabs_.empty()) {
    return false;
  }
  const Mouse& mouse = event.mouse();
  int hit_tab = -1;
  int hit_close = -1;
  for (std::size_t i = 0;
       i < tab_bar_boxes_.size() && i < tabs_.size(); ++i) {
    if (i < tab_close_boxes_.size() &&
        tab_close_boxes_[i].Contain(mouse.x, mouse.y)) {
      hit_close = static_cast<int>(i);
      break;
    }
    if (tab_bar_boxes_[i].Contain(mouse.x, mouse.y)) {
      hit_tab = static_cast<int>(i);
      break;
    }
  }
  int hit_plus = -1;
  if (hit_tab < 0 && hit_close < 0 &&
      plus_tab_box_.Contain(mouse.x, mouse.y)) {
    hit_plus = static_cast<int>(tabs_.size());
  }
  if (mouse.button == Mouse::Left && mouse.motion == Mouse::Pressed) {
    if (hit_close >= 0) {
      CloseTab(hit_close);
      return true;
    }
    if (hit_tab >= 0) {
      SwitchTab(hit_tab);
      return true;
    }
    if (hit_plus >= 0) {
      AddNewTab();
      return true;
    }
  }
  const int label_hover = hit_tab >= 0 ? hit_tab : hit_plus;
  if (label_hover != tab_hover_index_ ||
      hit_close != tab_close_hover_index_) {
    tab_hover_index_ = label_hover;
    tab_close_hover_index_ = hit_close;
    return true;
  }
  return false;
}

void ReaderUi::JumpToTocEntry(int index) {
  if (index < 0 ||
      static_cast<std::size_t>(index) >= toc_entries_.size()) {
    return;
  }
  const double target =
      toc_entries_[static_cast<std::size_t>(index)].scroll -
      2.0 * ScrollStep();
  scroll_ = std::clamp(target, 0.0, 1.0);
  toc_hover_index_ = -1;
  if (!IsLandscape()) {
    toc_visible_ = false;
  }
}

bool ReaderUi::HandleTocMouse(Event& event) {
  if (mode_ != Mode::Article || !toc_visible_ || !event.is_mouse()) {
    return false;
  }
  const Mouse& mouse = event.mouse();
  int hover = -1;
  for (std::size_t i = 0; i < toc_item_boxes_.size(); ++i) {
    if (toc_item_boxes_[i].Contain(mouse.x, mouse.y)) {
      hover = static_cast<int>(i);
      break;
    }
  }
  if (mouse.button == Mouse::Left && mouse.motion == Mouse::Pressed &&
      hover >= 0) {
    JumpToTocEntry(hover);
    return true;
  }
  if (hover != toc_hover_index_) {
    toc_hover_index_ = hover;
    return true;
  }
  return false;
}

bool ReaderUi::IsLandscape() const {
  const auto [term_w, term_h] = TermSize();
  return static_cast<double>(term_w) >
         static_cast<double>(term_h) * kCellHeightToWidthRatio;
}

std::string ReaderUi::AutoSpeedNumber() const {
  char buffer[64];
  std::snprintf(buffer, sizeof(buffer), "%.3g", auto_scroll_seconds_);
  return buffer;
}

std::string ReaderUi::AutoSpeedText() const {
  return AutoSpeedNumber() + "s/行";
}

void ReaderUi::UpdateAutoButtonLabel() {
  auto_button_label_ =
      std::string("自动翻页 ") + (auto_scroll_enabled_ ? "开" : "关") + " a";
}

void ReaderUi::UpdateSpeedButtonLabel() {
  speed_button_label_ = "速度" + AutoSpeedText();
}

void ReaderUi::OpenAutoSpeedDialog(bool start_after_confirm) {
  if (mode_ != Mode::Article || help_visible_) {
    return;
  }
  auto_speed_editing_ = true;
  auto_speed_start_after_confirm_ = start_after_confirm;
  auto_speed_input_ = AutoSpeedNumber();
  auto_speed_error_.clear();
  auto_speed_replace_on_type_ = true;
}

void ReaderUi::HandleAutoSpeedInputKey(const Event& event) {
  if (event.is_mouse()) {
    return;
  }
  if (event == Event::Escape) {
    auto_speed_editing_ = false;
    auto_speed_error_.clear();
    auto_speed_replace_on_type_ = true;
    return;
  }
  if (event == Event::CtrlU) {
    auto_speed_input_.clear();
    auto_speed_error_.clear();
    auto_speed_replace_on_type_ = false;
    return;
  }
  if (event == Event::Backspace || event == Event::Delete) {
    if (auto_speed_replace_on_type_) {
      auto_speed_input_.clear();
      auto_speed_replace_on_type_ = false;
    } else if (!auto_speed_input_.empty()) {
      auto_speed_input_.pop_back();
    }
    auto_speed_error_.clear();
    return;
  }
  if (event == Event::Return) {
    if (auto_speed_input_.empty()) {
      auto_speed_error_ = "请输入大于 0 的浮点数";
      return;
    }
    char* end = nullptr;
    errno = 0;
    const double value = std::strtod(auto_speed_input_.c_str(), &end);
    if (errno != 0 || end == auto_speed_input_.c_str() || *end != '\0' ||
        !std::isfinite(value) || value <= 0.0) {
      auto_speed_error_ = "无效数值：需要大于 0 的浮点数";
      return;
    }
    auto_scroll_seconds_ = value;
    auto_speed_editing_ = false;
    auto_speed_error_.clear();
    auto_speed_replace_on_type_ = true;
    const bool should_enable =
        auto_speed_start_after_confirm_ || auto_scroll_enabled_;
    UpdateAutoButtonLabel();
    UpdateSpeedButtonLabel();
    if (should_enable) {
      if (!auto_scroll_enabled_ && scroll_ >= 1.0 - 1e-9) {
        scroll_ = 0.0;
      }
      auto_scroll_enabled_ = true;
      auto_tick_initialized_ = false;
      auto_accumulated_ = 0.0;
      UpdateAutoButtonLabel();
    }
    return;
  }
  if (event.is_character()) {
    const std::string characters = event.character();
    if (characters.empty()) {
      return;
    }
    for (char ch : characters) {
      if (!((ch >= '0' && ch <= '9') || ch == '.')) {
        return;
      }
    }
    if (auto_speed_replace_on_type_) {
      auto_speed_input_.clear();
      auto_speed_replace_on_type_ = false;
    }
    if (auto_speed_input_.size() + characters.size() <= 24) {
      auto_speed_input_ += characters;
      auto_speed_error_.clear();
    }
  }
}

void ReaderUi::StopAutoScroll() {
  auto_scroll_enabled_ = false;
  auto_tick_initialized_ = false;
  auto_accumulated_ = 0.0;
  UpdateAutoButtonLabel();
}

void ReaderUi::ToggleAutoScroll() {
  if (auto_scroll_enabled_) {
    StopAutoScroll();
    return;
  }
  if (scroll_ >= 1.0 - 1e-9) {
    scroll_ = 0.0;
  }
  auto_scroll_enabled_ = true;
  auto_tick_initialized_ = false;
  auto_accumulated_ = 0.0;
  UpdateAutoButtonLabel();
}

double ReaderUi::ScrollStep() const {
  const int range = std::max(1, total_lines_ - view_lines_);
  return 1.0 / static_cast<double>(range);
}

double ReaderUi::PageStep() const {
  return ScrollStep() *
         static_cast<double>(std::max(1, view_lines_ - 2));
}

void ReaderUi::ScrollLines(double lines) {
  scroll_ = std::clamp(scroll_ + lines * ScrollStep(), 0.0, 1.0);
}

void ReaderUi::PageScroll(int direction) {
  scroll_ = std::clamp(scroll_ + (direction >= 0 ? PageStep() : -PageStep()),
                       0.0, 1.0);
}

void ReaderUi::ScrollTo(bool bottom) {
  scroll_ = bottom ? 1.0 : 0.0;
}

void ReaderUi::JumpToNextHeading(int direction) {
  if (heading_scrolls_.empty()) {
    return;
  }
  constexpr double kEpsilon = 1e-4;
  const double offset = 2.0 * ScrollStep();
  const double threshold = scroll_ + offset;
  if (direction > 0) {
    for (double position : heading_scrolls_) {
      if (position > threshold + kEpsilon) {
        scroll_ = std::clamp(position - offset, 0.0, 1.0);
        return;
      }
    }
    scroll_ = 1.0;
  } else {
    for (auto it = heading_scrolls_.rbegin(); it != heading_scrolls_.rend();
         ++it) {
      if (*it < threshold - kEpsilon) {
        scroll_ = std::clamp(*it - offset, 0.0, 1.0);
        return;
      }
    }
    scroll_ = 0.0;
  }
}

std::string ReaderUi::StageLabel(core::LoadStage stage) const {
  switch (stage) {
    case core::LoadStage::Idle:
      return "准备中";
    case core::LoadStage::Fetching:
      return "获取网页";
    case core::LoadStage::Decoding:
      return "解码字符集";
    case core::LoadStage::Checking:
      return "检测页面可读性";
    case core::LoadStage::Extracting:
      return "提取正文";
    case core::LoadStage::Parsing:
      return "解析文章结构";
    case core::LoadStage::Done:
      return "完成";
    case core::LoadStage::Failed:
      return "失败";
  }
  return "处理中";
}

std::string ReaderUi::ErrorLabel(const core::Error& error) const {
  switch (error.code) {
    case core::ErrorCode::Ok:
      return "成功";
    case core::ErrorCode::InvalidUrl:
      return "无效的 URL";
    case core::ErrorCode::CurlInitFailed:
      return "libcurl 初始化失败";
    case core::ErrorCode::NetworkError:
      return "网络错误";
    case core::ErrorCode::HttpError:
      return "HTTP 错误";
    case core::ErrorCode::UnsupportedContent:
      return "不支持的内容类型";
    case core::ErrorCode::TooLarge:
      return "响应内容过大";
    case core::ErrorCode::CharsetError:
      return "字符编码错误";
    case core::ErrorCode::JsRuntimeError:
      return "JS 运行时错误";
    case core::ErrorCode::JsException:
      return "JS 执行异常";
    case core::ErrorCode::ReadabilityFailed:
      return "页面不适合阅读模式";
    case core::ErrorCode::JsonError:
      return "JSON / 配置解析错误";
    case core::ErrorCode::Cancelled:
      return "已取消";
    case core::ErrorCode::Internal:
      return "内部错误";
  }
  return "未知错误";
}

std::string ReaderUi::ErrorHint(const core::Error& error) const {
  switch (error.code) {
    case core::ErrorCode::InvalidUrl:
      return "URL 需要包含 http:// 或 https:// 前缀以及有效的主机名。";
    case core::ErrorCode::CurlInitFailed:
      return "请检查系统的 libcurl 是否可用。";
    case core::ErrorCode::NetworkError:
      return "请检查网络连接、域名解析和代理设置，或稍后重试。";
    case core::ErrorCode::HttpError:
      return "服务器返回非 2xx 状态码，页面可能不存在、被移除或需要登录。";
    case core::ErrorCode::UnsupportedContent:
      return "该地址返回的不是 HTML / XHTML 内容。";
    case core::ErrorCode::TooLarge:
      return "响应体超过 maxHtmlBytes 限制，可在配置文件中调大该值。";
    case core::ErrorCode::CharsetError:
      return "页面字符编码无法识别或转码失败。";
    case core::ErrorCode::JsRuntimeError:
    case core::ErrorCode::JsException:
      return "内置 JS 引擎执行失败，请检查 jsDir 与 JS 资源是否完整。";
    case core::ErrorCode::ReadabilityFailed:
      return "页面可能不是文章页，或正文过短；可尝试调低 readability.charThreshold。";
    case core::ErrorCode::JsonError:
      return "adapter 或配置文件解析失败，请检查 JSON 格式与字段类型。";
    case core::ErrorCode::Cancelled:
      return "任务已取消。";
    case core::ErrorCode::Internal:
      return "发生内部错误，请稍后重试。";
    case core::ErrorCode::Ok:
      break;
  }
  return {};
}

ftxui::Element ReaderUi::RenderApp() {
  // 帮助打开时切到第 4 页，使鼠标事件只落在帮助页的关闭按钮上。
  page_selector_ = help_visible_ ? 4 : static_cast<int>(mode_);

  Element base;
  switch (mode_) {
    case Mode::Home:
      base = RenderHome();
      break;
    case Mode::Loading:
      base = RenderLoading();
      break;
    case Mode::Article:
      base = RenderArticle();
      break;
    case Mode::Error:
      base = RenderError();
      break;
  }
  if (help_visible_) {
    base = dbox({std::move(base), RenderHelpModal()});
  }
  return base;
}

ftxui::Element ReaderUi::TopBar(const std::string& subtitle) const {
  const auto [term_w, term_h] = TermSize();
  (void)term_h;
  const std::string sub =
      TruncateToWidth(subtitle, std::max(0, term_w - 14));
  Elements row;
  row.push_back(text(" wtread ") | bold | color(Color::Black) |
                bgcolor(Color::Cyan));
  if (!sub.empty()) {
    row.push_back(text(" " + sub) | color(Color::GrayLight) | flex);
  } else {
    row.push_back(filler());
  }
  return hbox(std::move(row));
}

ftxui::Element ReaderUi::RenderTabBar() {
  if (tabs_.empty()) {
    next_tab_id_ = std::max(next_tab_id_, static_cast<std::uint64_t>(1));
    active_tab_id_ = next_tab_id_++;
    tabs_.push_back(CaptureActiveTab());
    active_tab_ = 0;
  }
  tab_bar_boxes_.assign(tabs_.size(), Box{});
  tab_close_boxes_.assign(tabs_.size(), Box{});
  Elements items;
  for (std::size_t i = 0; i < tabs_.size(); ++i) {
    const int index = static_cast<int>(i);
    const std::string title = (index == active_tab_)
                                  ? ActiveTabTitle()
                                  : TabTitleFor(tabs_[i]);
    const std::string label =
        TruncateToWidth(title.empty() ? std::string("新标签页") : title, 18);
    const bool active = index == active_tab_;
    const bool label_hover = index == tab_hover_index_;
    const bool close_hover = index == tab_close_hover_index_;

    Element label_element = text(" " + label);
    if (active) {
      label_element |= bold | color(Color::Black) | bgcolor(Color::CyanLight);
    } else if (label_hover) {
      label_element |= bold | color(Color::Black) | bgcolor(Color::GrayLight);
    } else {
      label_element |= color(Color::CyanLight) | bgcolor(Color::GrayDark);
    }
    label_element |= reflect(tab_bar_boxes_[i]);

    Element close_element = text(" × ");
    if (close_hover) {
      close_element |= bold | color(Color::Black) | bgcolor(Color::RedLight);
    } else if (active) {
      close_element |= bold | color(Color::Black) | bgcolor(Color::CyanLight);
    } else if (label_hover) {
      close_element |= bold | color(Color::Black) | bgcolor(Color::GrayLight);
    } else {
      close_element |= color(Color::CyanLight) | bgcolor(Color::GrayDark);
    }
    close_element |= reflect(tab_close_boxes_[i]);

    items.push_back(hbox({std::move(label_element),
                          std::move(close_element)}));
    items.push_back(text(" "));
  }
  Element plus = text(" + ");
  if (tab_hover_index_ == static_cast<int>(tabs_.size())) {
    plus |= bold | color(Color::Black) | bgcolor(Color::CyanLight);
  } else {
    plus |= bold | color(Color::GreenLight) | bgcolor(Color::GrayDark);
  }
  plus |= reflect(plus_tab_box_);
  items.push_back(std::move(plus));
  items.push_back(filler());
  return hbox(std::move(items));
}

ftxui::Element ReaderUi::RenderScaffold(const std::string& subtitle,
                                        ftxui::Element body,
                                        ftxui::Element hints) {
  return vbox({
      RenderTabBar(),
      TopBar(subtitle),
      std::move(body) | flex,
      separator() | color(Color::GrayDark),
      std::move(hints),
  });
}

ftxui::Element ReaderUi::RenderHome() {
  UpdatePathSuggestions();
  const auto [term_w, term_h] = TermSize();
  if (!help_visible_) {
    // 保持输入框焦点，防止鼠标点击按钮后键盘输入落到按钮上。
    input_component_->TakeFocus();
  }
  const int card_width =
      std::min(80, std::max(34, term_w - 4));

  Elements items;
  items.push_back(hbox({
      text("wtread") | bold | color(Color::CyanLight),
      text(std::string("  终端网页阅读器 v") + std::string(core::kVersion)) |
          color(Color::GrayLight),
  }));
  items.push_back(separator() | color(Color::GrayDark));
  items.push_back(text("输入文章地址或本地文件") | bold);

  Element input_row = hbox({
      text(" URL › ") | bold | color(Color::CyanLight),
      input_component_->Render() | flex,
  });
  input_row = input_row | borderStyled(Color::GrayDark);
  items.push_back(std::move(input_row));

  if (path_suggestions_visible_) {
    Elements suggestion_rows;
    if (path_suggestions_.empty()) {
      path_suggestion_boxes_.clear();
      suggestion_rows.push_back(text(" （无匹配文件或目录）") | dim);
    } else {
      path_suggestion_boxes_.assign(path_suggestions_.size(), Box{});
      path_suggestion_selected_ = std::clamp(
          path_suggestion_selected_, 0,
          static_cast<int>(path_suggestions_.size()) - 1);
      path_suggestion_hover_ = std::clamp(
          path_suggestion_hover_, -1,
          static_cast<int>(path_suggestions_.size()) - 1);
      for (std::size_t i = 0; i < path_suggestions_.size(); ++i) {
        Element row = text(" " + path_suggestions_[i].display);
        if (static_cast<int>(i) == path_suggestion_selected_) {
          row |= bold | color(Color::CyanLight);
        } else {
          row |= color(Color::GrayLight);
        }
        if (static_cast<int>(i) == path_suggestion_hover_) {
          row |= bgcolor(Color::GrayDark);
        }
        row |= reflect(path_suggestion_boxes_[i]);
        suggestion_rows.push_back(std::move(row));
      }
    }
    const int max_rows = std::max(2, std::min(8, term_h - 18));
    double focus = 0.0;
    if (path_suggestions_.size() > 1) {
      focus = std::clamp(
          static_cast<double>(path_suggestion_selected_) /
              static_cast<double>(path_suggestions_.size() - 1),
          0.0, 1.0);
    }
    Element suggestion_list =
        vbox(std::move(suggestion_rows)) |
        focusPositionRelative(0.0f, static_cast<float>(focus)) | yframe |
        vscroll_indicator | flex;
    const std::string dir_label =
        TruncateToWidth(path_suggestion_dir_, std::max(4, card_width - 18));
    Element suggestion_box =
        window(text(" 可能文件 " + dir_label + " ") | bold |
                   color(Color::CyanLight),
               std::move(suggestion_list)) |
        size(HEIGHT, LESS_THAN, max_rows + 2);
    items.push_back(std::move(suggestion_box));
  } else {
    path_suggestion_boxes_.clear();
  }

  items.push_back(separator() | color(Color::GrayDark));
  if (!service_) {
    items.push_back(text("在线服务初始化失败（仍可读取本地 .wtrd 文件）") |
                    bold | color(Color::RedLight));
    if (!startup_error_.empty()) {
      items.push_back(paragraph(startup_error_) | color(Color::RedLight));
    }
    items.push_back(
        paragraph("输入本地 .wtrd 文件路径按 Enter 读取；Ctrl+R 重试在线服务") |
        color(Color::Yellow));
    if (!status_message_.empty()) {
      items.push_back(paragraph(status_message_) | color(Color::Yellow));
    }
  } else if (!status_message_.empty()) {
    items.push_back(paragraph(status_message_) | color(Color::Yellow));
  } else {
    items.push_back(paragraph(
                         "输入 http(s) 地址或本地 .wtrd 文件路径，按 Enter 开始") |
                    color(Color::GrayLight));
  }

  const Color border_color = service_ ? Color::Cyan : Color::Red;
  Element card = vbox(std::move(items)) | borderStyled(border_color) |
                 size(WIDTH, EQUAL, card_width);

  std::vector<Component> buttons;
  buttons.push_back(home_load_button_);
  if (!service_) {
    buttons.push_back(home_retry_service_button_);
  }
  buttons.push_back(home_help_button_);
  buttons.push_back(home_quit_button_);

  return RenderScaffold("", center(std::move(card)),
                        RenderButtonBar(buttons));
}

ftxui::Element ReaderUi::RenderLoading() {
  const auto [term_w, term_h] = TermSize();
  (void)term_h;
  const int card_width =
      std::min(72, std::max(36, term_w - 4));
  const std::string spinner =
      kSpinnerFrames[spinner_index_ % kSpinnerCount];

  Elements items;
  items.push_back(hbox({
      text(" " + spinner + " ") | bold | color(Color::CyanLight),
      text("正在加载文章") | bold,
  }));
  items.push_back(separator() | color(Color::GrayDark));
  items.push_back(paragraph(url_) | color(Color::BlueLight));
  items.push_back(text("阶段：" + StageLabel(progress_.stage)) | bold |
                  color(Color::CyanLight));

  if (progress_.bytesReceived > 0 || progress_.bytesTotal > 0) {
    std::string bytes = "已接收 " + FormatBytes(progress_.bytesReceived);
    if (progress_.bytesTotal > 0) {
      const double ratio =
          std::clamp(static_cast<double>(progress_.bytesReceived) /
                         static_cast<double>(progress_.bytesTotal),
                     0.0, 1.0);
      bytes += " / " + FormatBytes(progress_.bytesTotal);
      bytes += " (" +
               std::to_string(static_cast<int>(std::lround(ratio * 100.0))) +
               "%)";
      items.push_back(text(bytes) | color(Color::GrayLight));
      items.push_back(gauge(static_cast<float>(ratio)) |
                      color(Color::CyanLight));
    } else {
      items.push_back(text(bytes) | color(Color::GrayLight));
    }
  } else if (progress_.stage == core::LoadStage::Fetching) {
    items.push_back(text("等待服务器响应…") | color(Color::GrayLight));
  }

  if (!progress_.message.empty()) {
    items.push_back(paragraph(progress_.message) | dim);
  }
  items.push_back(separator() | color(Color::GrayDark));
  items.push_back(text("提示：按 Esc 或 c 可取消当前加载") |
                  color(Color::GrayLight));

  Element card = vbox(std::move(items)) | borderStyled(Color::Cyan) |
                 size(WIDTH, EQUAL, card_width);
  const std::vector<Component> buttons = {
      loading_cancel_button_, loading_help_button_, loading_quit_button_};
  return RenderScaffold("加载中", center(std::move(card)),
                        RenderButtonBar(buttons));
}

ftxui::Element ReaderUi::RenderError() {
  const auto [term_w, term_h] = TermSize();
  (void)term_h;
  const int card_width =
      std::min(80, std::max(36, term_w - 4));

  Elements items;
  items.push_back(hbox({
      text("✖ ") | bold | color(Color::RedLight),
      text("加载失败") | bold | color(Color::RedLight),
  }));
  items.push_back(separator() | color(Color::GrayDark));
  if (!url_.empty()) {
    items.push_back(paragraph(url_) | color(Color::BlueLight));
  }
  items.push_back(text(ErrorLabel(last_error_)) | bold |
                  color(Color::RedLight));
  if (last_error_.httpStatus > 0) {
    items.push_back(text("HTTP 状态码：" +
                         std::to_string(last_error_.httpStatus)) |
                    color(Color::GrayLight));
  }
  if (!last_error_.message.empty()) {
    items.push_back(paragraph(last_error_.message));
  }
  const std::string hint = ErrorHint(last_error_);
  if (!hint.empty()) {
    items.push_back(separator() | color(Color::GrayDark));
    items.push_back(paragraph(hint) | color(Color::Yellow));
  }

  Element card = vbox(std::move(items)) | borderStyled(Color::Red) |
                 size(WIDTH, EQUAL, card_width);
  const std::vector<Component> buttons = {
      error_retry_button_, error_edit_button_, error_home_button_,
      error_help_button_, error_quit_button_};
  return RenderScaffold("错误", center(std::move(card)),
                        RenderButtonBar(buttons));
}

ftxui::Element ReaderUi::RenderArticle() {
  const auto [term_w, term_h] = TermSize();
  const bool landscape = static_cast<double>(term_w) >
                         static_cast<double>(term_h) * kCellHeightToWidthRatio;
  if (landscape != last_landscape_) {
    last_landscape_ = landscape;
    toc_visible_ = landscape;
  }

  const bool wide_footer = term_w >= 74;
  const int footer_rows = wide_footer ? 3 : 5;
  int content_width = 0;
  int text_width = 0;
  if (landscape) {
    const int toc_width = std::clamp(term_w / 4, 18, 28);
    content_width = std::min(78, std::max(18, term_w - toc_width - 6));
    text_width = std::max(16, content_width - 2);
    // 标签栏 1 + 顶部栏 1 + 分隔线 1 + 页脚 + 正文窗口边框 2
    view_lines_ = std::max(1, term_h - footer_rows - 5);
  } else {
    content_width = std::min(100, std::max(10, term_w - 4));
    text_width = content_width;
    // 标签栏 1 + 顶部栏 1 + 分隔线 1 + 页脚
    view_lines_ = std::max(1, term_h - footer_rows - 3);
  }

  int line_count = 0;
  std::vector<int> heading_lines;
  std::vector<std::string> heading_texts;
  std::vector<int> heading_levels;
  Element body = BuildArticleBody(text_width, line_count, heading_lines,
                                  heading_texts, heading_levels);
  total_lines_ = std::max(1, line_count);

  const int scroll_range = std::max(1, total_lines_ - view_lines_);
  heading_scrolls_.clear();
  toc_entries_.clear();
  heading_scrolls_.reserve(heading_lines.size());
  toc_entries_.reserve(heading_lines.size());
  for (std::size_t i = 0; i < heading_lines.size(); ++i) {
    const double position = std::clamp(
        static_cast<double>(heading_lines[i]) /
            static_cast<double>(scroll_range),
        0.0, 1.0);
    heading_scrolls_.push_back(position);
    TocEntry entry;
    entry.title = i < heading_texts.size() ? heading_texts[i] : std::string();
    entry.level = i < heading_levels.size() ? heading_levels[i] : 1;
    entry.scroll = position;
    toc_entries_.push_back(std::move(entry));
  }

  // focusPositionRelative 会把焦点放在视口中央。这里抵消 view_lines_/2，
  // 使 scroll_=0 精确对应顶部、scroll_=1 精确对应底部。
  const double focus_line =
      scroll_ * static_cast<double>(scroll_range) +
      static_cast<double>(view_lines_) / 2.0;
  const float focus_y = static_cast<float>(
      std::clamp(focus_line / static_cast<double>(total_lines_), 0.0, 1.0));

  Element scroller =
      hbox({
          filler(),
          std::move(body) | size(WIDTH, EQUAL, text_width),
          filler(),
      }) |
      focusPositionRelative(0.0f, focus_y) | vscroll_indicator | yframe |
      flex;

  Element body_element;
  if (landscape) {
    Element content_window =
        window(text(" 正文 ") | bold | color(Color::CyanLight),
               std::move(scroller)) |
        size(WIDTH, EQUAL, content_width);
    if (toc_visible_) {
      const int toc_width = std::clamp(term_w / 4, 18, 28);
      Element toc_window =
          window(text(" 目录 ") | bold | color(Color::CyanLight),
                 RenderTocList(std::max(1, toc_width - 4))) |
          size(WIDTH, EQUAL, toc_width);
      body_element = hbox({
                         filler(),
                         std::move(content_window),
                         text(" "),
                         std::move(toc_window),
                         filler(),
                     }) |
                     flex;
    } else {
      body_element =
          hbox({filler(), std::move(content_window), filler()}) | flex;
    }
  } else {
    body_element = std::move(scroller);
    if (toc_visible_) {
      body_element = dbox({
          std::move(body_element),
          RenderPortraitTocOverlay(),
      });
    }
  }

  std::string subtitle = article_.title;
  if (!article_.siteName.empty()) {
    subtitle = article_.siteName +
               (subtitle.empty() ? std::string() : " · " + subtitle);
  }
  const int percent = static_cast<int>(
      std::lround(std::clamp(scroll_, 0.0, 1.0) * 100.0));

  const std::vector<Component> scroll_buttons = {
      article_scroll_up_button_, article_scroll_down_button_,
      article_page_up_button_,   article_page_down_button_,
      article_top_button_,       article_bottom_button_,
  };
  const std::vector<Component> action_buttons = {
      article_prev_heading_button_, article_next_heading_button_,
      article_reload_button_,       article_help_button_,
      article_quit_button_,
  };

  const std::string percent_text = std::to_string(percent) + "%";
  if (auto_speed_editing_) {
    const int dialog_width =
        std::min(52, std::max(24, term_w - 8));
    const int safe_width = dialog_width >= term_w
                               ? std::max(12, term_w - 2)
                               : dialog_width;
    Elements dialog_rows;
    dialog_rows.push_back(text(" 输入每行秒数（大于 0 的浮点数）") |
                          color(Color::GrayLight));
    dialog_rows.push_back(hbox({
        text(" 速度：") | bold | color(Color::CyanLight),
        text(auto_speed_input_) | bold,
        text("▌") | color(Color::CyanLight),
    }));
    if (!auto_speed_error_.empty()) {
      dialog_rows.push_back(text(" " + auto_speed_error_) |
                            color(Color::RedLight));
    }
    dialog_rows.push_back(separator() | color(Color::GrayDark));
    dialog_rows.push_back(text(" Enter 确认   Esc 取消") | dim);
    Element dialog =
        window(text(" 自动翻页速度 ") | bold | color(Color::CyanLight),
               vbox(std::move(dialog_rows))) |
        bgcolor(Color::Black) | size(WIDTH, EQUAL, safe_width);
    body_element = dbox({
        std::move(body_element),
        center(clear_under(std::move(dialog))),
    });
  }

  Element auto_row;
  if (landscape) {
    auto_row = hbox({
        text(" "),
        article_auto_button_->Render(),
        text(" "),
        article_speed_button_->Render(),
        filler(),
    });
  } else if (wide_footer) {
    auto_row = hbox({
        text(" "),
        article_auto_button_->Render(),
        text(" "),
        article_speed_button_->Render(),
        filler(),
        article_toc_button_->Render(),
        text(" "),
    });
  } else {
    auto_row = hbox({
        article_auto_button_->Render(),
        text(" "),
        article_speed_button_->Render(),
        filler(),
        article_toc_button_->Render(),
    });
  }

  Elements footer_rows_elements;
  if (wide_footer) {
    footer_rows_elements.push_back(RenderButtonBar(scroll_buttons));
    footer_rows_elements.push_back(
        RenderButtonBar(action_buttons, percent_text));
  } else {
    footer_rows_elements.push_back(RenderButtonBar(
        {article_scroll_up_button_, article_scroll_down_button_,
         article_page_up_button_}));
    footer_rows_elements.push_back(RenderButtonBar(
        {article_page_down_button_, article_top_button_,
         article_bottom_button_}));
    footer_rows_elements.push_back(RenderButtonBar(
        {article_prev_heading_button_, article_next_heading_button_,
         article_reload_button_}));
    footer_rows_elements.push_back(RenderButtonBar(
        {article_help_button_, article_quit_button_}, percent_text));
  }
  footer_rows_elements.push_back(std::move(auto_row));
  Element footer = vbox(std::move(footer_rows_elements));
  return RenderScaffold(subtitle, std::move(body_element), std::move(footer));
}

ftxui::Element ReaderUi::RenderTocList(int width) {
  if (toc_entries_.empty()) {
    toc_item_boxes_.clear();
    toc_hover_index_ = -1;
    return vbox({text(" （无目录）") | dim}) | flex;
  }
  int current = 0;
  for (std::size_t i = 0; i < toc_entries_.size(); ++i) {
    if (toc_entries_[i].scroll <= scroll_ + 1e-4) {
      current = static_cast<int>(i);
    } else {
      break;
    }
  }
  toc_item_boxes_.assign(toc_entries_.size(), Box{});
  toc_hover_index_ = std::clamp(
      toc_hover_index_, -1,
      static_cast<int>(toc_entries_.size()) - 1);
  Elements rows;
  rows.reserve(toc_entries_.size());
  for (std::size_t i = 0; i < toc_entries_.size(); ++i) {
    const TocEntry& entry = toc_entries_[i];
    const int indent = std::max(0, entry.level - 1) * 2;
    const std::string title =
        entry.title.empty() ? std::string("（无标题）") : entry.title;
    const std::string line =
        std::string(static_cast<std::size_t>(indent), ' ') +
        TruncateToWidth(title, std::max(4, width - indent));
    Element row = text(line);
    if (static_cast<int>(i) == current) {
      row |= bold | color(Color::CyanLight);
    } else {
      row |= color(Color::GrayLight);
    }
    if (static_cast<int>(i) == toc_hover_index_) {
      row |= bgcolor(Color::GrayDark);
    }
    row |= reflect(toc_item_boxes_[i]);
    rows.push_back(std::move(row));
  }
  double focus = 0.0;
  if (toc_entries_.size() > 1) {
    focus = std::clamp(
        static_cast<double>(current) /
            static_cast<double>(toc_entries_.size() - 1),
        0.0, 1.0);
  }
  return vbox(std::move(rows)) |
         focusPositionRelative(0.0f, static_cast<float>(focus)) | yframe |
         vscroll_indicator | flex;
}

ftxui::Element ReaderUi::RenderPortraitTocOverlay() {
  const auto [term_w, term_h] = TermSize();
  int panel_w = std::min(56, std::max(20, term_w - 4));
  if (panel_w >= term_w) {
    panel_w = std::max(8, term_w - 2);
  }
  const int panel_h = std::max(3, term_h - 10);
  Element panel = window(
      text(" 目录 ") | bold | color(Color::CyanLight),
      vbox({
          RenderTocList(std::max(1, panel_w - 4)) | flex,
          separator() | color(Color::GrayDark),
          text(" 按 t 或点击底部“目录 t”关闭") | dim,
      })) |
      size(WIDTH, EQUAL, panel_w) | size(HEIGHT, EQUAL, panel_h);
  return center(clear_under(std::move(panel)));
}

ftxui::Element ReaderUi::BuildArticleBody(
    int width, int& line_count, std::vector<int>& heading_lines,
    std::vector<std::string>& heading_texts,
    std::vector<int>& heading_levels) const {
  Elements blocks;
  line_count = 0;

  auto add_gap = [&]() {
    blocks.push_back(text(""));
    ++line_count;
  };

  // 标题
  const std::string title =
      article_.title.empty() ? "（无标题）" : article_.title;
  blocks.push_back(hbox({
      text("▌ ") | bold | color(Color::CyanLight),
      paragraph(title) | bold | color(Color::CyanLight) | xflex,
  }));
  line_count += WrappedLines(title, std::max(1, width - 2));

  // 元信息
  std::vector<std::string> meta_parts;
  if (!article_.byline.empty()) {
    meta_parts.push_back(article_.byline);
  }
  if (!article_.siteName.empty()) {
    meta_parts.push_back(article_.siteName);
  }
  if (!article_.publishedTime.empty()) {
    meta_parts.push_back(article_.publishedTime);
  }
  const std::string meta = JoinParts(meta_parts, "  ·  ");

  const bool has_source_lines =
      !meta.empty() || !article_.url.empty() ||
      !local_file_path_.empty() || !save_error_.empty();
  if (has_source_lines) {
    add_gap();
    if (!meta.empty()) {
      blocks.push_back(paragraph(meta) | color(Color::GrayLight));
      line_count += WrappedLines(meta, width);
    }
    if (!article_.url.empty()) {
      blocks.push_back(paragraph(article_.url) | dim);
      line_count += WrappedLines(article_.url, width);
    }
    if (!local_file_path_.empty()) {
      const std::string line =
          (local_file_opened_ ? "本地文件：" : "已保存：") +
          local_file_path_;
      blocks.push_back(paragraph(line) | dim);
      line_count += WrappedLines(line, width);
    }
    if (!save_error_.empty()) {
      const std::string line = "保存本地失败：" + save_error_;
      blocks.push_back(paragraph(line) | color(Color::RedLight));
      line_count += WrappedLines(line, width);
    }
  }

  if (!article_.excerpt.empty()) {
    add_gap();
    blocks.push_back(hbox({
        text("▎ ") | color(Color::CyanLight),
        paragraph(article_.excerpt) | italic | color(Color::GrayLight) |
            xflex,
    }));
    line_count += WrappedLines(article_.excerpt, std::max(1, width - 2));
  }

  add_gap();
  blocks.push_back(separator() | color(Color::GrayDark));
  ++line_count;
  add_gap();

  if (local_file_opened_ && article_.blocks.empty()) {
    if (formatted_text_.empty()) {
      blocks.push_back(paragraph("（空文件）") | dim);
      line_count += 1;
    } else {
      // 第一阶段的本地文件读取：先用完整格式化文本渲染。
      // 后续接入分块滑动窗口时，这里会替换为窗口内的 chunk 拼接文本。
      blocks.push_back(paragraph(formatted_text_));
      line_count += WrappedLines(formatted_text_, width);
    }
    return vbox(std::move(blocks));
  }

  if (article_.blocks.empty()) {
    blocks.push_back(paragraph("（没有可显示的正文内容）") | dim);
    line_count += 1;
  }

  const core::ContentBlock* previous = nullptr;
  std::vector<int> ordered_counters(8, 0);

  for (const core::ContentBlock& block : article_.blocks) {
    const bool is_list = block.type == core::BlockType::ListItem;
    if (!is_list) {
      std::fill(ordered_counters.begin(), ordered_counters.end(), 0);
    }
    if (block.type != core::BlockType::Separator &&
        block.type != core::BlockType::Image && block.text.empty()) {
      continue;
    }

    const bool tight = is_list && previous != nullptr &&
                       previous->type == core::BlockType::ListItem;
    if (previous != nullptr && !tight) {
      add_gap();
    }

    switch (block.type) {
      case core::BlockType::Paragraph: {
        blocks.push_back(paragraph(block.text));
        line_count += WrappedLines(block.text, width);
        break;
      }
      case core::BlockType::Heading: {
        const int level = std::clamp(block.level <= 0 ? 1 : block.level, 1, 6);
        const Color heading_color =
            (level <= 1) ? Color::CyanLight
                         : (level == 2 ? Color::Yellow : Color::White);
        const std::string prefix = (level <= 2) ? "▌ " : "▪ ";
        heading_lines.push_back(line_count);
        heading_texts.push_back(block.text);
        heading_levels.push_back(level);
        blocks.push_back(hbox({
            text(prefix) | bold | color(heading_color),
            paragraph(block.text) | bold | color(heading_color) | xflex,
        }));
        line_count += WrappedLines(block.text, std::max(1, width - 2));
        break;
      }
      case core::BlockType::ListItem: {
        if (previous == nullptr ||
            previous->type != core::BlockType::ListItem) {
          std::fill(ordered_counters.begin(), ordered_counters.end(), 0);
        }
        const int max_level = std::min(6, std::max(0, (width - 6) / 2));
        const int level = std::clamp(block.level, 0, max_level);
        for (int i = level + 1; i < static_cast<int>(ordered_counters.size());
             ++i) {
          ordered_counters[static_cast<std::size_t>(i)] = 0;
        }
        std::string marker;
        if (block.ordered) {
          ++ordered_counters[static_cast<std::size_t>(level)];
          marker = std::to_string(
                       ordered_counters[static_cast<std::size_t>(level)]) +
                   ". ";
        } else {
          ordered_counters[static_cast<std::size_t>(level)] = 0;
          marker = (level == 0) ? "• " : "◦ ";
        }
        std::string prefix(static_cast<std::size_t>(level * 2), ' ');
        prefix += marker;
        const int prefix_width = std::max(1, string_width(prefix));
        blocks.push_back(hbox({
            text(prefix) | color(Color::CyanLight),
            paragraph(block.text) | xflex,
        }));
        line_count +=
            WrappedLines(block.text, std::max(1, width - prefix_width));
        break;
      }
      case core::BlockType::Quote: {
        blocks.push_back(hbox({
            text("▎ ") | color(Color::Yellow),
            paragraph(block.text) | italic | color(Color::GrayLight) | xflex,
        }));
        line_count += WrappedLines(block.text, std::max(1, width - 2));
        break;
      }
      case core::BlockType::Code: {
        const int code_width = std::max(1, width - 4);
        const std::vector<std::string> code_lines =
            WrapCodeLines(block.text, code_width);
        Elements code_elements;
        for (const std::string& line : code_lines) {
          code_elements.push_back(
              text(" " + (line.empty() ? std::string(" ") : line)) |
              color(Color::GrayLight));
        }
        blocks.push_back(window(
            text(" 代码 ") | bold | color(Color::CyanLight),
            vbox(std::move(code_elements))));
        line_count += static_cast<int>(code_lines.size()) + 2;
        break;
      }
      case core::BlockType::Image: {
        const int inner_width = std::max(1, width - 4);
        Elements image_items;
        image_items.push_back(text("▣ 图片") | bold | color(Color::CyanLight));
        int inner_lines = 1;
        if (!block.alt.empty()) {
          image_items.push_back(paragraph(block.alt) | italic |
                                color(Color::GrayLight));
          inner_lines += WrappedLines(block.alt, inner_width);
        }
        if (!block.src.empty()) {
          image_items.push_back(paragraph(block.src) | dim);
          inner_lines += WrappedLines(block.src, inner_width);
        }
        blocks.push_back(vbox(std::move(image_items)) |
                         borderStyled(Color::GrayDark));
        line_count += inner_lines + 2;
        break;
      }
      case core::BlockType::Separator: {
        blocks.push_back(separator() | color(Color::GrayDark));
        ++line_count;
        break;
      }
    }
    previous = &block;
  }

  return vbox(std::move(blocks));
}

ftxui::Element ReaderUi::RenderHelpModal() {
  const auto [term_w, term_h] = TermSize();
  int modal_width = std::min(76, std::max(24, term_w - 8));
  if (modal_width >= term_w) {
    modal_width = std::max(10, term_w - 2);
  }
  const int modal_height = std::max(4, term_h - 4);

  auto row = [](const std::string& key, const std::string& description) {
    return hbox({
        text(key) | bold | color(Color::CyanLight) |
            size(WIDTH, EQUAL, 16),
        paragraph(description) | xflex,
    });
  };

  Elements rows;
  rows.push_back(text("快捷键") | bold | color(Color::CyanLight));
  rows.push_back(separator() | color(Color::GrayDark));
  rows.push_back(row("j / k  ↑ / ↓", "向上 / 向下滚动一行"));
  rows.push_back(row("Space / b", "向下 / 向上翻页（PgDn / PgUp）"));
  rows.push_back(row("g / G", "跳到文章顶部 / 底部（Home / End）"));
  rows.push_back(row("n / p", "跳到下一个 / 上一个标题"));
  rows.push_back(row("标签页", "点击标签切换；× 关闭标签；+ 新建初始页面"));
  rows.push_back(row("r", "重新加载当前文章"));
  rows.push_back(row("Esc / c", "加载中取消加载"));
  rows.push_back(row("?  /  F1", "打开 / 关闭本帮助"));
  rows.push_back(row("q / Ctrl+Q", "退出 wtread（Ctrl+C 不退出）"));
  rows.push_back(row("a / s", "切换自动翻页 / 输入浮点数设置速度（秒/行）"));
  rows.push_back(row("t", "显示 / 隐藏目录"));
  rows.push_back(row("本地文件", "输入 /、./、~/ 路径会提示文件，Tab 补全"));
  rows.push_back(row("鼠标", "滚轮滚动，点击按钮执行操作"));
  rows.push_back(separator() | color(Color::GrayDark));
  rows.push_back(hbox({
      filler(),
      help_close_button_->Render(),
      filler(),
  }));
  rows.push_back(text("按任意键关闭") | dim);

  Element modal = vbox(std::move(rows)) | borderStyled(Color::Cyan) |
                  bgcolor(Color::Black) |
                  size(WIDTH, EQUAL, modal_width) |
                  size(HEIGHT, LESS_THAN, modal_height);
  // 只清空帮助弹窗所占区域的单元格，不覆盖全屏；
  // 关闭帮助后下一帧会重新绘制底层界面，从而恢复原内容。
  return center(clear_under(std::move(modal)));
}

}  // namespace wtread::ui
