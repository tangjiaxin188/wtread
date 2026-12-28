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

std::string ArticleFileNameFromTitle(const std::string& title) {
  std::string name = Trim(title);
  if (EndsWith(ToLowerAscii(name), ".wtrd")) {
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

std::filesystem::path HomeDirectory() {
  const char* home = std::getenv("HOME");
  if (home != nullptr && *home != '\0') {
    return std::filesystem::path(home);
  }
  return {};
}

std::filesystem::path ExecutableDirectory() {
  std::error_code error;
  const std::filesystem::path exe =
      std::filesystem::read_symlink("/proc/self/exe", error);
  if (!error && !exe.empty()) {
    return exe.parent_path();
  }
  return {};
}

std::filesystem::path HistorySavePath() {
  const std::filesystem::path home = HomeDirectory();
  if (!home.empty()) {
    return home / ".wtread" / "history.wtrh";
  }
  const std::filesystem::path exe_dir = ExecutableDirectory();
  if (!exe_dir.empty()) {
    return exe_dir / "history.wtrh";
  }
  std::error_code error;
  const std::filesystem::path current = std::filesystem::current_path(error);
  if (!error) {
    return current / "history.wtrh";
  }
  return std::filesystem::path("history.wtrh");
}

std::filesystem::path HistoryReadPath() {
  std::error_code error;
  const std::filesystem::path save_path = HistorySavePath();
  if (std::filesystem::is_regular_file(save_path, error)) {
    return save_path;
  }
  error.clear();
  const std::filesystem::path exe_dir = ExecutableDirectory();
  if (!exe_dir.empty()) {
    const std::filesystem::path exe_history = exe_dir / "history.wtrh";
    if (std::filesystem::is_regular_file(exe_history, error)) {
      return exe_history;
    }
  }
  error.clear();
  const std::filesystem::path cwd_history("history.wtrh");
  if (std::filesystem::is_regular_file(cwd_history, error)) {
    error.clear();
    const std::filesystem::path current = std::filesystem::current_path(error);
    if (!error) {
      return current / "history.wtrh";
    }
    return cwd_history;
  }
  return save_path;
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

struct ByteRange {
  std::uint32_t offset = 0;
  std::uint32_t length = 0;
};

std::size_t Utf8GlyphBytes(unsigned char lead) {
  if ((lead & 0x80u) == 0) {
    return 1;
  }
  if ((lead & 0xE0u) == 0xC0u) {
    return 2;
  }
  if ((lead & 0xF0u) == 0xE0u) {
    return 3;
  }
  if ((lead & 0xF8u) == 0xF0u) {
    return 4;
  }
  return 1;
}

std::uint32_t DecodeUtf8Glyph(std::string_view text,
                              std::size_t pos,
                              std::size_t& glyph_len) {
  const unsigned char lead = static_cast<unsigned char>(text[pos]);
  glyph_len = Utf8GlyphBytes(lead);
  if (pos + glyph_len > text.size()) {
    glyph_len = 1;
    return lead;
  }
  if (glyph_len == 1) {
    return lead;
  }
  std::uint32_t cp = 0;
  if (glyph_len == 2) {
    cp = lead & 0x1Fu;
  } else if (glyph_len == 3) {
    cp = lead & 0x0Fu;
  } else {
    cp = lead & 0x07u;
  }
  for (std::size_t i = 1; i < glyph_len; ++i) {
    cp = (cp << 6) | (static_cast<unsigned char>(text[pos + i]) & 0x3Fu);
  }
  return cp;
}

// WrapTextRanges 在打开大文件时要扫描大量正文；对常见 ASCII/CJK 字符
// 直接判断宽度，避免每个字符都构造 string_view 进入 FTXUI 的通用宽度表，
// 特殊字符仍回退到 string_width 保持显示一致。
int FastGlyphWidth(std::string_view glyph, std::uint32_t cp) {
  if (glyph.size() == 1) {
    const unsigned char c = static_cast<unsigned char>(glyph[0]);
    if (c >= 32 && c < 127) {
      return 1;
    }
    return std::max(1, string_width(glyph));
  }
  if (cp < 32 || (cp >= 0x7F && cp < 0xA0)) {
    return 1;
  }
  if ((cp >= 0x0300 && cp <= 0x036F) ||
      (cp >= 0x1AB0 && cp <= 0x1AFF) ||
      (cp >= 0x1DC0 && cp <= 0x1DFF) ||
      (cp >= 0x20D0 && cp <= 0x20FF) ||
      (cp >= 0xFE20 && cp <= 0xFE2F)) {
    return 1;
  }
  const bool wide =
      (cp >= 0x1100 && cp <= 0x115F) ||
      (cp >= 0x2E80 && cp <= 0xA4CF && cp != 0x303F) ||
      (cp >= 0xAC00 && cp <= 0xD7A3) ||
      (cp >= 0xF900 && cp <= 0xFAFF) ||
      (cp >= 0xFE10 && cp <= 0xFE19) ||
      (cp >= 0xFE30 && cp <= 0xFE6F) ||
      (cp >= 0xFF00 && cp <= 0xFF60) ||
      (cp >= 0xFFE0 && cp <= 0xFFE6) ||
      (cp >= 0x1F300 && cp <= 0x1FAFF) ||
      (cp >= 0x20000 && cp <= 0x3FFFD);
  if (wide) {
    return 2;
  }
  return std::max(1, string_width(glyph));
}

std::size_t CountWrappedRows(std::string_view text, int width) {
  width = std::max(1, width);
  if (text.empty()) {
    return 1;
  }
  const char* data = text.data();
  const std::size_t size = text.size();
  std::size_t rows = 0;
  std::size_t pos = 0;
  while (pos < size) {
    const std::size_t start = pos;
    int used = 0;
    std::size_t end = pos;
    while (end < size) {
      const unsigned char lead = static_cast<unsigned char>(data[end]);
      std::size_t glyph_len = 1;
      int glyph_width = 1;
      if (lead < 0x80u) {
        // ASCII 快速路径。
      } else if (lead >= 0xE4u && lead <= 0xE9u && end + 2 < size) {
        // 常见 CJK 统一表意文字区间（U+4E00..U+9FFF），宽度为 2。
        glyph_len = 3;
        glyph_width = 2;
      } else {
        std::size_t decoded_len = 0;
        const std::uint32_t cp = DecodeUtf8Glyph(text, end, decoded_len);
        const std::string_view glyph(data + end, decoded_len);
        glyph_len = decoded_len;
        glyph_width = FastGlyphWidth(glyph, cp);
      }
      if (end > start && used + glyph_width > width) {
        break;
      }
      used += glyph_width;
      end += glyph_len;
    }
    if (end == start) {
      end = std::min(size, start + 1);
    }
    ++rows;
    pos = end;
  }
  return rows;
}

std::vector<ByteRange> WrapTextRanges(std::string_view text, int width) {
  width = std::max(1, width);
  std::vector<ByteRange> out;
  if (text.empty()) {
    out.push_back(ByteRange{0, 0});
    return out;
  }
  const std::size_t estimated = (text.size() + 3u) / 4u;
  out.reserve(std::min<std::size_t>(estimated + 1, 4096));
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t start = pos;
    int used = 0;
    std::size_t end = pos;
    while (end < text.size()) {
      std::size_t glyph_len = 0;
      const std::uint32_t cp = DecodeUtf8Glyph(text, end, glyph_len);
      const std::string_view glyph(text.data() + end, glyph_len);
      const int glyph_width = FastGlyphWidth(glyph, cp);
      if (end > start && used + glyph_width > width) {
        break;
      }
      used += glyph_width;
      end += glyph_len;
    }
    if (end == start) {
      end = std::min(text.size(), start + 1);
    }
    out.push_back(ByteRange{static_cast<std::uint32_t>(start),
                            static_cast<std::uint32_t>(end - start)});
    pos = end;
  }
  return out;
}

bool StartsWithView(std::string_view text, std::string_view prefix) {
  return text.size() >= prefix.size() &&
         text.substr(0, prefix.size()) == prefix;
}

std::string FormatImageText(std::string_view content) {
  constexpr std::string_view kPrefix = "[图片";
  if (!StartsWithView(content, kPrefix)) {
    return std::string(content);
  }
  const std::size_t close = content.find(']');
  if (close == std::string_view::npos || close < kPrefix.size()) {
    return std::string(content);
  }
  std::string alt =
      Trim(std::string(content.substr(kPrefix.size(), close - kPrefix.size())));
  if (alt.rfind(": ", 0) == 0) {
    alt.erase(0, 2);
  }
  std::string rest = Trim(std::string(content.substr(close + 1)));
  std::string src;
  if (rest.size() >= 2 && rest.front() == '(' && rest.back() == ')') {
    src = rest.substr(1, rest.size() - 2);
  } else if (!rest.empty()) {
    return std::string(content);
  }
  std::string out = "▣ 图片";
  if (!alt.empty()) {
    out += "：" + alt;
  }
  if (!src.empty()) {
    out += " (" + src + ")";
  }
  return out;
}

bool IsSeparatorLine(std::string_view line) {
  if (line.empty() || line.size() % 3 != 0) {
    return false;
  }
  for (std::size_t i = 0; i < line.size(); i += 3) {
    if (static_cast<unsigned char>(line[i]) != 0xE2 ||
        static_cast<unsigned char>(line[i + 1]) != 0x94 ||
        static_cast<unsigned char>(line[i + 2]) != 0x80) {
      return false;
    }
  }
  return true;
}

bool HasSupportedFormattedBody(core::ArticleFile& file) {
  auto firstChunk = file.readChunk(0);
  if (!firstChunk) {
    return false;
  }
  constexpr std::string_view kMagic = "!wtread-fmt 2\n";
  const std::string& text = firstChunk.value->text;
  return text.size() >= kMagic.size() &&
         text.compare(0, kMagic.size(), kMagic) == 0;
}

core::Error UnsupportedFormattedBodyError() {
  return core::makeError(
      core::ErrorCode::Internal,
      "不支持的 .wtrd 正文格式：缺少 !wtread-fmt 2 标头，请重新生成文件");
}

int ListMarkerWidth(bool ordered, int ordinal) {
  if (!ordered) {
    return 2;
  }
  int digits = 1;
  int value = ordinal > 0 ? ordinal : 1;
  while (value >= 10) {
    ++digits;
    value /= 10;
  }
  return digits + 2;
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
  option.placeholder = "网址或 .wtrd 路径";
  option.multiline = false;
  option.cursor_position = &input_cursor_position_;
  option.on_enter = [this] { OnUrlEnter(); };
  option.on_change = [this] {
    history_visible_ = false;
    history_hover_index_ = -1;
    UpdatePathSuggestions();
  };
  input_component_ = Input(&url_, option);

  InputOption title_option;
  title_option.placeholder = "输入新标题，Enter 保存，Esc 取消";
  title_option.multiline = false;
  title_option.cursor_position = &title_edit_cursor_position_;
  title_option.on_enter = [this] { CommitTitleEdit(); };
  title_input_component_ = Input(&title_edit_text_, title_option);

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
  home_close_tab_button_ = make_button(
      Mode::Home, "关闭页 Ctrl+W", [this] { CloseTab(active_tab_); });
  home_quit_button_ = make_button(
      Mode::Home, "退出 Ctrl+Q", [this] { Quit(); });

  loading_cancel_button_ = make_button(
      Mode::Loading, "取消加载 Esc/c", [this] { CancelLoad(); });
  loading_help_button_ =
      make_button(Mode::Loading, "帮助 F1", [this] { help_visible_ = true; });
  loading_close_tab_button_ = make_button(
      Mode::Loading, "关闭页 Ctrl+W", [this] { CloseTab(active_tab_); });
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
  article_close_tab_button_ = make_button(
      Mode::Article, "关闭页 Ctrl+W", [this] { CloseTab(active_tab_); });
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
  error_close_tab_button_ = make_button(
      Mode::Error, "关闭页 Ctrl+W", [this] { CloseTab(active_tab_); });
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
      home_close_tab_button_,
      home_quit_button_,
      home_retry_service_button_,
  });
  Component loading_page = Container::Horizontal({
      loading_cancel_button_,
      loading_help_button_,
      loading_close_tab_button_,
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
      article_close_tab_button_,
      article_quit_button_,
      article_auto_button_,
      article_speed_button_,
      article_toc_button_,
      title_input_component_,
  });
  Component error_page = Container::Horizontal({
      error_retry_button_,
      error_edit_button_,
      error_home_button_,
      error_help_button_,
      error_close_tab_button_,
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
  SaveLocalProgress();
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
        local_file_.reset();
        chunk_cache_.clear();
        local_chunks_.clear();
        local_index_.reset();
        pending_progress_valid_ = false;
        pending_progress_line_ = -1;
        local_file_path_.clear();
        save_error_.clear();
        InvalidateViewLayout();
        if (!article_.url.empty()) {
          url_ = article_.url;
          input_cursor_position_ = static_cast<int>(url_.size());
        }

        const std::string cache_url =
            article_.url.empty() ? url_ : article_.url;
        const std::filesystem::path cache_path = ArticleSavePath(cache_url);
        const core::Status write_status =
            core::ArticleFile::write(cache_path, article_);
        if (write_status) {
          local_file_path_ = cache_path.string();
        } else if (write_status.error) {
          save_error_ = ErrorLabel(*write_status.error);
          if (!write_status.error->message.empty()) {
            save_error_ += "：" + write_status.error->message;
          }
        } else {
          save_error_ = "未知错误";
        }

        RecordHistoryEntry(article_.title,
                           article_.url.empty() ? url_ : article_.url);
        StopAutoScroll();
        mode_ = Mode::Article;
        scroll_ = 0.0;
        total_lines_ = 1;
        view_lines_ = 1;
        heading_scrolls_.clear();
        toc_entries_.clear();
        toc_item_boxes_.clear();
        toc_hover_index_ = -1;
        toc_scroll_top_ = 0;
        toc_follow_current_ = true;
        toc_area_box_ = Box{0, -1, 0, -1};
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
      } else if (write_status.error) {
        tab.save_error = ErrorLabel(*write_status.error);
        if (!write_status.error->message.empty()) {
          tab.save_error += "：" + write_status.error->message;
        }
      } else {
        tab.save_error = "未知错误";
      }
      RecordHistoryEntry(tab.article.title,
                         tab.article.url.empty() ? tab.url : tab.article.url);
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
  if (event == Event::CtrlW) {
    CloseTab(active_tab_);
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

  if (title_editing_) {
    if (event == Event::Escape) {
      CancelTitleEdit();
      return true;
    }
    if (event == Event::Return) {
      CommitTitleEdit();
      return true;
    }
    // 其余字符、退格、左右键交给标题输入框处理。
    return false;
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
    if (history_visible_ && !event.is_mouse()) {
      if (event == Event::ArrowDown || event == Event::ArrowUp) {
        if (!history_.empty()) {
          const int count = static_cast<int>(history_.size());
          if (event == Event::ArrowDown) {
            history_selected_ = (history_selected_ + 1) % count;
          } else {
            history_selected_ = (history_selected_ + count - 1) % count;
          }
          history_hover_index_ = -1;
        }
        return true;
      }
      if (event == Event::Return) {
        if (!history_.empty()) {
          SelectHistoryEntry(history_selected_);
        }
        return true;
      }
      if (event == Event::Escape) {
        history_visible_ = false;
        history_hover_index_ = -1;
        return true;
      }
    }
    if (event == Event::Tab || event == Event::TabReverse) {
      if (path_suggestions_visible_ && !path_suggestions_.empty()) {
        CompletePathSuggestion(path_suggestion_selected_);
      }
      input_cursor_position_ = static_cast<int>(url_.size());
      // 首页保持焦点在输入框；按钮只通过鼠标点击触发。
      return true;
    }
    if (event == Event::ArrowUp || event == Event::ArrowDown) {
      if (!history_visible_ &&
          path_suggestions_visible_ && !path_suggestions_.empty()) {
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
      if (HandleHistoryMouse(event)) {
        return true;
      }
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
    if (HandleTitleBarMouse(event)) {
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
  const bool ctrl_home =
      event == Event::Special("\x1b[1;5H") ||
      event == Event::Special("\x1b[7~");
  const bool ctrl_end =
      event == Event::Special("\x1b[1;5F") ||
      event == Event::Special("\x1b[8~");
  if (toc_visible_ && ctrl_home) {
    ScrollTocTo(false);
  } else if (toc_visible_ && ctrl_end) {
    ScrollTocTo(true);
  } else if (event == Event::ArrowDownCtrl) {
    if (toc_visible_) {
      ScrollTocBy(1);
    }
  } else if (event == Event::ArrowUpCtrl) {
    if (toc_visible_) {
      ScrollTocBy(-1);
    }
  } else if (event == Event::ArrowDown || IsChar(event, 'j')) {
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
    toc_follow_current_ = true;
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
  const bool over_toc =
      toc_visible_ && toc_area_box_.y_min <= toc_area_box_.y_max &&
      toc_area_box_.x_min <= toc_area_box_.x_max &&
      toc_area_box_.Contain(mouse.x, mouse.y);
  if (over_toc) {
    const int step = mouse.control ? 9 : 3;
    if (mouse.button == Mouse::WheelDown) {
      ScrollTocBy(step);
    } else if (mouse.button == Mouse::WheelUp) {
      ScrollTocBy(-step);
    }
    return;
  }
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
    input_cursor_position_ = static_cast<int>(url_.size());
    mode_ = Mode::Home;
    return;
  }
  SaveLocalProgress();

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
    if (local_file_opened_ && mode_ == Mode::Article &&
        !local_file_path_.empty()) {
      std::error_code active_error;
      std::error_code target_error;
      const std::filesystem::path active_path =
          std::filesystem::weakly_canonical(local_file_path_, active_error);
      const std::filesystem::path target_path =
          std::filesystem::weakly_canonical(*local_path, target_error);
      const bool same_file =
          (!active_error && !target_error)
              ? active_path == target_path
              : local_file_path_ == local_path->string();
      if (same_file) {
        // 已经是当前打开的本地文件：只刷新界面，不重新打开/扫描整个文件。
        status_message_.clear();
        if (screen_ != nullptr) {
          screen_->PostEvent(Event::Custom);
        }
        return;
      }
    }
    OpenLocalFile(*local_path);
    return;
  }

  if (!service_) {
    status_message_ =
        "在线阅读服务不可用（可按 Ctrl+R 重试）；仍可输入本地 .wtrd 文件路径";
    input_cursor_position_ = static_cast<int>(url_.size());
    mode_ = Mode::Home;
    return;
  }

  std::string target = NormalizeInputUrl(trimmed);
  if (target.empty()) {
    status_message_ = "请输入有效的 URL（例如 https://example.com/article）";
    input_cursor_position_ = static_cast<int>(url_.size());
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
  input_cursor_position_ = static_cast<int>(url_.size());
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
  SaveLocalProgress();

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
    input_cursor_position_ = static_cast<int>(url_.size());
    local_file_opened_ = false;
    local_file_.reset();
    local_file_path_.clear();
    save_error_.clear();
    status_message_.clear();
    input_return_ = InputReturn::Home;
    mode_ = Mode::Error;
    InvalidateViewLayout();
    SyncActiveTabSnapshot();
    SaveHistory();
    return;
  }

  if (!HasSupportedFormattedBody(**opened.value)) {
    last_error_ = UnsupportedFormattedBodyError();
    has_error_ = true;
    url_ = path.string();
    input_cursor_position_ = static_cast<int>(url_.size());
    local_file_opened_ = false;
    local_file_.reset();
    local_file_path_.clear();
    save_error_.clear();
    status_message_.clear();
    input_return_ = InputReturn::Home;
    mode_ = Mode::Error;
    InvalidateViewLayout();
    SyncActiveTabSnapshot();
    SaveHistory();
    return;
  }

  local_file_ = std::move(*opened.value);
  const core::ArticleMetadata& metadata = local_file_->metadata();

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

  article_ = std::move(loaded);
  has_article_ = true;
  local_file_opened_ = true;
  local_file_path_ = path.string();
  RecordHistoryEntry(article_.title, local_file_path_);
  save_error_.clear();
  chunk_cache_.clear();
  local_chunks_.clear();
  local_index_.reset();
  pending_progress_valid_ = false;
  pending_progress_line_ = -1;
  auto progress = local_file_->readProgress();
  if (progress &&
      (progress.value->chunkIndex != 0 || progress.value->offsetInChunk != 0)) {
    pending_progress_valid_ = true;
    pending_progress_chunk_ = progress.value->chunkIndex;
    pending_progress_offset_ = progress.value->offsetInChunk;
  }
  InvalidateViewLayout();

  StopAutoScroll();
  url_ = path.string();
  input_cursor_position_ = static_cast<int>(url_.size());
  mode_ = Mode::Article;
  scroll_ = 0.0;
  total_lines_ = 1;
  view_lines_ = 1;
  heading_scrolls_.clear();
  toc_entries_.clear();
  toc_item_boxes_.clear();
  toc_hover_index_ = -1;
  toc_scroll_top_ = 0;
  toc_follow_current_ = true;
  toc_area_box_ = Box{0, -1, 0, -1};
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
    // 本地文件已有内存索引/缓存：刷新界面即可，避免重新扫描整个 .wtrd。
    status_message_.clear();
    if (screen_ != nullptr) {
      screen_->PostEvent(Event::Custom);
    }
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
  input_cursor_position_ = static_cast<int>(url_.size());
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
  input_cursor_position_ = static_cast<int>(url_.size());
  path_suggestion_input_.clear();
  UpdatePathSuggestions();
}

void ReaderUi::RecordHistoryEntry(const std::string& title,
                                  const std::string& value) {
  const std::string trimmed = Trim(value);
  if (trimmed.empty()) {
    return;
  }
  const std::string display_title =
      title.empty() ? trimmed : Trim(title);
  history_.erase(
      std::remove_if(history_.begin(), history_.end(),
                     [&](const HistoryEntry& entry) {
                       return entry.value == trimmed;
                     }),
      history_.end());
  history_.insert(history_.begin(), HistoryEntry{display_title, trimmed});
  constexpr std::size_t kMaxHistoryEntries = 50;
  if (history_.size() > kMaxHistoryEntries) {
    history_.resize(kMaxHistoryEntries);
  }
}

void ReaderUi::SelectHistoryEntry(int index) {
  if (index < 0 ||
      static_cast<std::size_t>(index) >= history_.size()) {
    return;
  }
  url_ = history_[static_cast<std::size_t>(index)].value;
  input_cursor_position_ = static_cast<int>(url_.size());
  history_visible_ = false;
  history_hover_index_ = -1;
  history_icon_hover_ = false;
  path_suggestions_visible_ = false;
  path_suggestion_boxes_.clear();
  StartLoad(url_);
}

bool ReaderUi::HandleHistoryMouse(Event& event) {
  if (mode_ != Mode::Home || !event.is_mouse()) {
    return false;
  }
  const Mouse& mouse = event.mouse();
  const bool toggle_box_valid =
      history_toggle_box_.x_min <= history_toggle_box_.x_max &&
      history_toggle_box_.y_min <= history_toggle_box_.y_max;
  const bool over_toggle =
      toggle_box_valid &&
      history_toggle_box_.Contain(mouse.x, mouse.y);
  if (mouse.button == Mouse::Left && mouse.motion == Mouse::Pressed &&
      over_toggle) {
    history_icon_hover_ = true;
    history_visible_ = !history_visible_;
    history_hover_index_ = -1;
    history_selected_ = 0;
    if (history_visible_) {
      path_suggestions_visible_ = false;
      path_suggestion_boxes_.clear();
    }
    return true;
  }
  if (over_toggle != history_icon_hover_) {
    history_icon_hover_ = over_toggle;
    if (over_toggle) {
      return true;
    }
  }
  if (!history_visible_) {
    return over_toggle;
  }
  int hover = -1;
  for (std::size_t i = 0; i < history_boxes_.size(); ++i) {
    if (history_boxes_[i].x_min <= history_boxes_[i].x_max &&
        history_boxes_[i].y_min <= history_boxes_[i].y_max &&
        history_boxes_[i].Contain(mouse.x, mouse.y)) {
      hover = static_cast<int>(i);
      break;
    }
  }
  if (mouse.button == Mouse::Left && mouse.motion == Mouse::Pressed) {
    if (hover >= 0) {
      SelectHistoryEntry(hover);
      return true;
    }
    // 点击历史弹层外部时关闭弹层，把鼠标事件留给输入框/其它控件。
    bool inside_popup = false;
    for (const Box& box : history_boxes_) {
      if (box.x_min <= box.x_max && box.y_min <= box.y_max &&
          box.Contain(mouse.x, mouse.y)) {
        inside_popup = true;
        break;
      }
    }
    if (!inside_popup) {
      history_visible_ = false;
      history_hover_index_ = -1;
      return false;
    }
  }
  if (hover != history_hover_index_) {
    history_hover_index_ = hover;
    return true;
  }
  return over_toggle;
}


std::string ReaderUi::CurrentHistoryValue() const {
  if (local_file_opened_ && !local_file_path_.empty()) {
    return local_file_path_;
  }
  if (!article_.url.empty()) {
    return article_.url;
  }
  return url_;
}

bool ReaderUi::HandleTitleBarMouse(Event& event) {
  if (mode_ != Mode::Article || title_editing_ || !event.is_mouse()) {
    return false;
  }
  const Mouse& mouse = event.mouse();
  if (topbar_title_box_.x_min > topbar_title_box_.x_max ||
      topbar_title_box_.y_min > topbar_title_box_.y_max ||
      !topbar_title_box_.Contain(mouse.x, mouse.y)) {
    return false;
  }
  if (mouse.button != Mouse::Left || mouse.motion != Mouse::Pressed) {
    return false;
  }
  const auto now = std::chrono::steady_clock::now();
  if (title_click_valid_ &&
      now - last_title_click_time_ <= std::chrono::milliseconds(500) &&
      std::abs(mouse.x - last_title_click_x_) <= 2 &&
      std::abs(mouse.y - last_title_click_y_) <= 2) {
    title_click_valid_ = false;
    BeginTitleEdit();
    return true;
  }
  last_title_click_time_ = now;
  last_title_click_x_ = mouse.x;
  last_title_click_y_ = mouse.y;
  title_click_valid_ = true;
  return true;
}

void ReaderUi::BeginTitleEdit() {
  if (mode_ != Mode::Article) {
    return;
  }
  title_editing_ = true;
  title_edit_text_ = article_.title;
  title_edit_cursor_position_ = static_cast<int>(title_edit_text_.size());
  if (title_input_component_) {
    title_input_component_->TakeFocus();
  }
  if (screen_ != nullptr) {
    screen_->PostEvent(Event::Custom);
  }
}

void ReaderUi::CancelTitleEdit() {
  title_editing_ = false;
  title_edit_text_.clear();
  title_edit_cursor_position_ = 0;
  if (screen_ != nullptr) {
    screen_->PostEvent(Event::Custom);
  }
}

bool ReaderUi::RenameCurrentOutputFile(const std::string& new_title,
                                       std::string& new_path) {
  new_path = local_file_path_;
  if (local_file_path_.empty()) {
    return false;
  }
  const std::filesystem::path old_path(local_file_path_);
  std::error_code error;
  if (!std::filesystem::is_regular_file(old_path, error)) {
    return false;
  }
  const std::string filename = ArticleFileNameFromTitle(new_title);
  const std::filesystem::path parent = old_path.parent_path();
  std::filesystem::path target =
      parent.empty() ? std::filesystem::path(filename) : parent / filename;
  error.clear();
  if (target == old_path) {
    return false;
  }
  error.clear();
  if (std::filesystem::exists(target, error) && !error) {
    bool same_file = false;
    std::error_code eq_error;
    same_file = std::filesystem::equivalent(old_path, target, eq_error) &&
                !eq_error;
    if (same_file) {
      return false;
    }
    std::string base = filename;
    if (EndsWith(ToLowerAscii(base), ".wtrd")) {
      base.resize(base.size() - 5);
    }
    for (int suffix = 2; suffix < 10000; ++suffix) {
      const std::string candidate_name =
          base + "-" + std::to_string(suffix) + ".wtrd";
      const std::filesystem::path candidate =
          parent.empty() ? std::filesystem::path(candidate_name)
                         : parent / candidate_name;
      std::error_code candidate_error;
      if (!std::filesystem::exists(candidate, candidate_error) ||
          candidate_error) {
        target = candidate;
        break;
      }
    }
  }
  error.clear();
  std::filesystem::rename(old_path, target, error);
  if (error) {
    return false;
  }
  new_path = target.string();
  local_file_path_ = new_path;

  if (local_file_opened_ && local_file_) {
    const std::filesystem::path old_fd_path = local_file_->path();
    auto reopened = core::ArticleFile::open(target, /*writable=*/true);
    if (reopened) {
      local_file_ = std::move(*reopened.value);
      auto cache_key_for = [](const std::filesystem::path& path) {
        std::error_code abs_error;
        const std::filesystem::path absolute =
            std::filesystem::absolute(path, abs_error);
        return (abs_error ? path : absolute).lexically_normal().string();
      };
      const std::string old_key = cache_key_for(old_fd_path);
      const std::string new_key = cache_key_for(target);
      auto it = local_index_cache_.find(old_key);
      if (it != local_index_cache_.end()) {
        auto index = it->second;
        local_index_cache_.erase(it);
        if (index) {
          index->path = new_key;
        }
        local_index_cache_[new_key] = index;
      }
    }
  }
  return true;
}

void ReaderUi::CommitTitleEdit() {
  if (!title_editing_) {
    return;
  }
  const std::string new_title = Trim(title_edit_text_);
  title_editing_ = false;
  title_edit_text_.clear();
  title_edit_cursor_position_ = 0;
  if (new_title.empty() || new_title == article_.title) {
    if (screen_ != nullptr) {
      screen_->PostEvent(Event::Custom);
    }
    return;
  }

  const bool was_local = local_file_opened_;
  const std::string old_history_value = CurrentHistoryValue();
  const std::string old_path = local_file_path_;
  article_.title = new_title;

  std::string new_path = old_path;
  const bool renamed =
      !old_path.empty() && RenameCurrentOutputFile(new_title, new_path);

  bool history_updated = false;
  for (HistoryEntry& entry : history_) {
    bool matches = entry.value == old_history_value;
    if (!matches && was_local && !old_path.empty()) {
      std::error_code entry_error;
      std::error_code old_error;
      const std::filesystem::path entry_path =
          std::filesystem::absolute(entry.value, entry_error);
      const std::filesystem::path old_abs =
          std::filesystem::absolute(old_path, old_error);
      if (!entry_error && !old_error) {
        matches = entry_path.lexically_normal() ==
                  old_abs.lexically_normal();
      }
    }
    if (matches) {
      entry.title = new_title;
      if (was_local && renamed) {
        entry.value = new_path;
      }
      history_updated = true;
    }
  }
  if (!history_updated) {
    const std::string value =
        (was_local && !new_path.empty()) ? new_path : old_history_value;
    if (!value.empty()) {
      RecordHistoryEntry(new_title, value);
    }
  }

  InvalidateViewLayout();
  SyncActiveTabSnapshot();
  SaveHistory();
  if (screen_ != nullptr) {
    screen_->PostEvent(Event::Custom);
  }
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
  input_cursor_position_ = static_cast<int>(url_.size());
  status_message_ = snapshot.status_message;
  article_ = snapshot.article;
  has_article_ = snapshot.has_article;
  local_file_opened_ = snapshot.local_file_opened;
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
  toc_scroll_top_ = 0;
  toc_follow_current_ = true;
  toc_area_box_ = Box{0, -1, 0, -1};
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
  history_visible_ = false;
  history_hover_index_ = -1;
  history_icon_hover_ = false;
  history_boxes_.clear();
  tab_hover_index_ = -1;
  tab_close_hover_index_ = -1;
  spinner_index_ = 0;

  local_file_.reset();
  local_chunks_.clear();
  chunk_cache_.clear();
  local_index_.reset();
  pending_progress_valid_ = false;
  pending_progress_line_ = -1;
  if (local_file_opened_ && !local_file_path_.empty()) {
    auto opened = core::ArticleFile::open(local_file_path_, /*writable=*/true);
    if (opened && HasSupportedFormattedBody(**opened.value)) {
      local_file_ = std::move(*opened.value);
      auto progress = local_file_->readProgress();
      if (progress && (progress.value->chunkIndex != 0 ||
                       progress.value->offsetInChunk != 0)) {
        pending_progress_valid_ = true;
        pending_progress_chunk_ = progress.value->chunkIndex;
        pending_progress_offset_ = progress.value->offsetInChunk;
      }
    } else if (opened) {
      local_file_opened_ = false;
      local_file_.reset();
      mode_ = Mode::Error;
      last_error_ = UnsupportedFormattedBodyError();
      has_error_ = true;
      status_message_.clear();
      input_return_ = InputReturn::Home;
      url_ = local_file_path_;
      input_cursor_position_ = static_cast<int>(url_.size());
    }
  }
  InvalidateViewLayout();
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
  SaveLocalProgress();
  SyncActiveTabSnapshot();
  active_tab_ = index;
  ApplyTabSnapshot(tabs_[static_cast<std::size_t>(active_tab_)]);
  tab_hover_index_ = -1;
  tab_close_hover_index_ = -1;
  SaveHistory();
}

void ReaderUi::AddNewTab() {
  SaveLocalProgress();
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
    SaveLocalProgress();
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
  auto opened = core::ArticleFile::open(path, /*writable=*/false);
  if (!opened || !HasSupportedFormattedBody(**opened.value)) {
    return false;
  }
  const core::ArticleMetadata& metadata = (*opened.value)->metadata();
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
  snapshot.has_article = true;
  snapshot.local_file_opened = true;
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
  nlohmann::json history = nlohmann::json::array();
  for (const HistoryEntry& entry : history_) {
    nlohmann::json item;
    item["title"] = entry.title;
    item["url"] = entry.value;
    history.push_back(std::move(item));
  }
  root["history"] = std::move(history);

  const std::filesystem::path path = HistorySavePath();
  std::error_code dir_error;
  if (!path.parent_path().empty()) {
    std::filesystem::create_directories(path.parent_path(), dir_error);
  }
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
  const std::filesystem::path path = HistoryReadPath();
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

  std::vector<HistoryEntry> loaded_history;
  auto history_it = root.find("history");
  if (history_it != root.end() && history_it->is_array()) {
    for (const nlohmann::json& item : *history_it) {
      if (!item.is_object()) {
        continue;
      }
      std::string title = item.value("title", std::string());
      std::string value = item.value("url", std::string());
      if (value.empty()) {
        value = item.value("value", std::string());
      }
      if (!value.empty()) {
        loaded_history.push_back(HistoryEntry{std::move(title), std::move(value)});
      }
    }
  }
  if (loaded_history.empty()) {
    // 兼容旧版 history.wtrh：从 tabs 中提取历史条目。
    for (const nlohmann::json& item : *tabs_it) {
      if (!item.is_object()) {
        continue;
      }
      std::string title = item.value("title", std::string());
      std::string url = item.value("url", std::string());
      std::string file = item.value("file", std::string());
      std::string value;
      if (!file.empty()) {
        std::error_code file_error;
        if (std::filesystem::is_regular_file(file, file_error)) {
          value = file;
        }
      }
      if (value.empty()) {
        value = !url.empty() ? url : file;
      }
      if (!value.empty()) {
        loaded_history.push_back(HistoryEntry{std::move(title), std::move(value)});
      }
    }
  }
  history_ = std::move(loaded_history);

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
  toc_follow_current_ = true;
  SaveLocalProgress();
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
  const auto box_valid = [](const Box& box) {
    return box.x_min <= box.x_max && box.y_min <= box.y_max;
  };
  const bool over_top =
      box_valid(toc_top_box_) && toc_top_box_.Contain(mouse.x, mouse.y);
  const bool over_bottom =
      box_valid(toc_bottom_box_) && toc_bottom_box_.Contain(mouse.x, mouse.y);
  int hover = -1;
  if (!over_top && !over_bottom) {
    for (std::size_t i = 0; i < toc_item_boxes_.size(); ++i) {
      if (toc_item_boxes_[i].x_min <= toc_item_boxes_[i].x_max &&
          toc_item_boxes_[i].y_min <= toc_item_boxes_[i].y_max &&
          toc_item_boxes_[i].Contain(mouse.x, mouse.y)) {
        hover = static_cast<int>(i);
        break;
      }
    }
  }
  if (mouse.button == Mouse::Left && mouse.motion == Mouse::Pressed) {
    if (over_top) {
      ScrollTocTo(false);
      return true;
    }
    if (over_bottom) {
      ScrollTocTo(true);
      return true;
    }
    if (hover >= 0) {
      JumpToTocEntry(hover);
      return true;
    }
  }
  if (hover != toc_hover_index_ ||
      over_top != toc_top_hover_ ||
      over_bottom != toc_bottom_hover_) {
    toc_hover_index_ = hover;
    toc_top_hover_ = over_top;
    toc_bottom_hover_ = over_bottom;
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
  toc_follow_current_ = true;
  SaveLocalProgress();
}

void ReaderUi::PageScroll(int direction) {
  scroll_ = std::clamp(scroll_ + (direction >= 0 ? PageStep() : -PageStep()),
                       0.0, 1.0);
  toc_follow_current_ = true;
  SaveLocalProgress();
}

void ReaderUi::ScrollTo(bool bottom) {
  scroll_ = bottom ? 1.0 : 0.0;
  toc_follow_current_ = true;
  SaveLocalProgress();
}

void ReaderUi::JumpToNextHeading(int direction) {
  if (heading_scrolls_.empty()) {
    return;
  }
  toc_follow_current_ = true;
  constexpr double kEpsilon = 1e-4;
  const double offset = 2.0 * ScrollStep();
  const double threshold = scroll_ + offset;
  if (direction > 0) {
    for (double position : heading_scrolls_) {
      if (position > threshold + kEpsilon) {
        scroll_ = std::clamp(position - offset, 0.0, 1.0);
        SaveLocalProgress();
        return;
      }
    }
    scroll_ = 1.0;
    SaveLocalProgress();
  } else {
    for (auto it = heading_scrolls_.rbegin(); it != heading_scrolls_.rend();
         ++it) {
      if (*it < threshold - kEpsilon) {
        scroll_ = std::clamp(*it - offset, 0.0, 1.0);
        SaveLocalProgress();
        return;
      }
    }
    scroll_ = 0.0;
    SaveLocalProgress();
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

ftxui::Element ReaderUi::TopBar(const std::string& subtitle) {
  topbar_title_box_ = Box{0, -1, 0, -1};
  const auto [term_w, term_h] = TermSize();
  (void)term_h;
  Elements row;
  row.push_back(text(" wtread ") | bold | color(Color::Black) |
                bgcolor(Color::Cyan));
  if (title_editing_) {
    row.push_back(text(" 标题 ") | bold | color(Color::Yellow));
    row.push_back(title_input_component_->Render() | flex);
    return hbox(std::move(row));
  }
  const std::string sub =
      TruncateToWidth(subtitle, std::max(0, term_w - 14));
  if (!sub.empty()) {
    Element title_element =
        text(" " + sub) | color(Color::GrayLight) | flex;
    if (mode_ == Mode::Article) {
      title_element |= reflect(topbar_title_box_);
    }
    row.push_back(std::move(title_element));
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

  history_toggle_box_ = Box{0, -1, 0, -1};
  Element history_toggle =
      text(history_visible_ ? "▾" : "›") | bold |
      color((history_visible_ || history_icon_hover_) ? Color::Yellow
                                                      : Color::CyanLight);
  history_toggle |= reflect(history_toggle_box_);
  Element input_row = hbox({
      text(" URL ") | bold | color(Color::CyanLight),
      std::move(history_toggle),
      text(" "),
      input_component_->Render() | flex,
  });
  input_row = input_row | borderStyled(Color::GrayDark);
  items.push_back(std::move(input_row));

  if (history_visible_) {
    path_suggestion_boxes_.clear();
    Elements history_rows;
    if (history_.empty()) {
      history_boxes_.clear();
      history_rows.push_back(text(" （暂无历史记录）") | dim);
    } else {
      history_selected_ = std::clamp(
          history_selected_, 0,
          static_cast<int>(history_.size()) - 1);
      history_hover_index_ = std::clamp(
          history_hover_index_, -1,
          static_cast<int>(history_.size()) - 1);
      history_boxes_.assign(history_.size(), Box{0, -1, 0, -1});
      const int title_width = std::max(8, std::min(28, card_width / 3));
      for (std::size_t i = 0; i < history_.size(); ++i) {
        const HistoryEntry& entry = history_[i];
        const std::string title =
            entry.title.empty() ? entry.value : entry.title;
        const std::string value =
            entry.value == title
                ? std::string()
                : TruncateToWidth(
                      entry.value,
                      std::max(6, card_width - title_width - 8));
        Element row = hbox({
            text(" " + TruncateToWidth(title, title_width)),
            text(value.empty() ? std::string()
                               : std::string("  ") + value) |
                dim,
        });
        if (static_cast<int>(i) == history_selected_) {
          row |= bold | color(Color::CyanLight);
        } else {
          row |= color(Color::GrayLight);
        }
        if (static_cast<int>(i) == history_hover_index_) {
          row |= bgcolor(Color::GrayDark);
        }
        row |= reflect(history_boxes_[i]);
        history_rows.push_back(std::move(row));
      }
    }
    const int max_rows = std::max(2, std::min(8, term_h - 18));
    double focus = 0.0;
    if (history_.size() > 1) {
      focus = std::clamp(
          static_cast<double>(history_selected_) /
              static_cast<double>(history_.size() - 1),
          0.0, 1.0);
    }
    Element history_list =
        vbox(std::move(history_rows)) |
        focusPositionRelative(0.0f, static_cast<float>(focus)) | yframe |
        vscroll_indicator | flex;
    Element history_box =
        window(text(" 历史记录 ") | bold | color(Color::CyanLight),
               std::move(history_list)) |
        size(HEIGHT, LESS_THAN, max_rows + 2);
    items.push_back(std::move(history_box));
  } else if (path_suggestions_visible_) {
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
  buttons.push_back(home_close_tab_button_);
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

  if (progress_.bytesTotal > 0) {
    std::string bytes = "已接收 " + FormatBytes(progress_.bytesReceived);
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
  } else if (progress_.bytesReceived > 0 ||
             progress_.stage == core::LoadStage::Fetching) {
    if (progress_.bytesReceived > 0) {
      items.push_back(text("已接收 " + FormatBytes(progress_.bytesReceived) +
                           "（总大小未知）") |
                      color(Color::GrayLight));
    } else {
      items.push_back(text("等待服务器响应…") | color(Color::GrayLight));
    }
    // 总大小未知（例如响应经过压缩）时显示来回扫动的进度条。
    const int step = static_cast<int>(spinner_index_ % kSpinnerCount);
    const int period = static_cast<int>(kSpinnerCount) * 2;
    const int position = step * 2;
    const int triangular =
        position <= static_cast<int>(kSpinnerCount) ? position
                                                    : period - position;
    const double fill =
        0.1 + 0.8 * static_cast<double>(triangular) /
                  static_cast<double>(kSpinnerCount);
    items.push_back(gauge(static_cast<float>(std::clamp(fill, 0.0, 1.0))) |
                    color(Color::CyanLight));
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
      loading_cancel_button_, loading_help_button_,
      loading_close_tab_button_, loading_quit_button_};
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
      error_help_button_, error_close_tab_button_, error_quit_button_};
  return RenderScaffold("错误", center(std::move(card)),
                        RenderButtonBar(buttons));
}

void ReaderUi::InvalidateViewLayout() {
  view_layout_dirty_ = true;
  view_layout_width_ = -1;
  view_cache_lines_.clear();
  view_cache_headings_.clear();
  local_index_.reset();
  chunk_cache_.clear();
  pending_progress_line_ = -1;
}

std::string ReaderUi::ReadLocalRange(std::uint64_t offset,
                                     std::uint32_t length) {
  std::string out;
  if (length == 0 || !local_file_ || local_chunks_.empty()) {
    return out;
  }
  out.reserve(length);

  auto it = std::upper_bound(
      local_chunks_.begin(), local_chunks_.end(), offset,
      [](std::uint64_t value, const LocalChunkInfo& info) {
        return value < info.stream_start;
      });
  std::size_t index = 0;
  if (it != local_chunks_.begin()) {
    index = static_cast<std::size_t>(it - local_chunks_.begin() - 1);
  }

  std::uint64_t position = offset;
  std::size_t remaining = length;
  while (remaining > 0 && index < local_chunks_.size()) {
    const LocalChunkInfo& info = local_chunks_[index];
    if (position < info.stream_start) {
      position = info.stream_start;
    }
    const std::uint64_t local_offset = position - info.stream_start;
    if (local_offset >= info.used_length) {
      ++index;
      continue;
    }

    const std::string* chunk_text = nullptr;
    for (const auto& entry : chunk_cache_) {
      if (entry.first == index) {
        chunk_text = &entry.second;
        break;
      }
    }
    if (chunk_text == nullptr) {
      auto chunk = local_file_->readChunk(index);
      if (!chunk) {
        break;
      }
      chunk_cache_.push_back(
          {static_cast<std::uint64_t>(index), std::move(chunk.value->text)});
      if (chunk_cache_.size() > 8) {
        chunk_cache_.erase(chunk_cache_.begin());
      }
      chunk_text = &chunk_cache_.back().second;
    }

    if (local_offset >= chunk_text->size()) {
      ++index;
      continue;
    }
    const std::size_t take = std::min<std::size_t>(
        remaining, chunk_text->size() - static_cast<std::size_t>(local_offset));
    out.append(*chunk_text, static_cast<std::size_t>(local_offset), take);
    remaining -= take;
    position += take;
    if (take == 0) {
      ++index;
    } else if (position >= info.stream_start + info.used_length) {
      ++index;
    }
  }
  return out;
}

std::string ReaderUi::FetchViewLineText(const ViewLine& line) {
  if (line.block_index >= 0) {
    if (static_cast<std::size_t>(line.block_index) < article_.blocks.size()) {
      const std::string& text = article_.blocks[static_cast<std::size_t>(
                                                    line.block_index)]
                                    .text;
      if (line.block_offset <= text.size()) {
        return text.substr(line.block_offset,
                           std::min<std::size_t>(line.block_length,
                                                 text.size() - line.block_offset));
      }
    }
    return {};
  }
  if (line.from_file) {
    return ReadLocalRange(line.stream_offset, line.stream_length);
  }
  return line.inline_text;
}

ftxui::Element ReaderUi::RenderViewLine(const ViewLine& line) {
  if (line.kind == ViewKind::Gap) {
    return text("");
  }
  if (line.kind == ViewKind::Separator) {
    return separator() | color(Color::GrayDark);
  }

  const std::string content = FetchViewLineText(line);
  std::string prefix(static_cast<std::size_t>(std::max(0, line.indent)), ' ');
  if (line.marker) {
    switch (line.kind) {
      case ViewKind::Title:
        prefix += "▌ ";
        break;
      case ViewKind::Heading:
        prefix += (line.level <= 2) ? "▌ " : "▪ ";
        break;
      case ViewKind::ListItem:
        if (line.ordered) {
          prefix += std::to_string(line.ordinal) + ". ";
        } else {
          prefix += "• ";
        }
        break;
      case ViewKind::Quote:
      case ViewKind::Excerpt:
        prefix += "▎ ";
        break;
      default:
        break;
    }
  }

  switch (line.kind) {
    case ViewKind::Title:
      return text(prefix + content) | bold | color(Color::CyanLight);
    case ViewKind::Meta:
      return text(prefix + content) | color(Color::GrayLight);
    case ViewKind::Source:
      return text(prefix + content) | dim;
    case ViewKind::Excerpt:
      return text(prefix + content) | italic | color(Color::GrayLight);
    case ViewKind::Heading: {
      const Color heading_color =
          (line.level <= 1)
              ? Color::CyanLight
              : (line.level == 2 ? Color::Yellow : Color::White);
      return hbox({
          text(prefix) | bold | color(heading_color),
          text(content) | bold | color(heading_color) | xflex,
      });
    }
    case ViewKind::Paragraph:
      return text(prefix + content);
    case ViewKind::ListItem:
      return hbox({
          text(prefix) | color(Color::CyanLight),
          text(content),
      });
    case ViewKind::Quote:
      return hbox({
          text(prefix) | color(Color::Yellow),
          text(content) | italic | color(Color::GrayLight),
      });
    case ViewKind::CodeTop: {
      const int box_width = std::max(1, view_layout_width_);
      const int left_width = string_width("╭─");
      const int label_width = string_width(" 代码 ");
      const int fill = std::max(0, box_width - left_width - label_width - 1);
      std::string dashes;
      dashes.reserve(static_cast<std::size_t>(fill) * 3);
      for (int i = 0; i < fill; ++i) {
        dashes += "─";
      }
      return hbox({
          text("╭─") | color(Color::GrayDark),
          text(" 代码 ") | bold | color(Color::CyanLight),
          text(dashes + "╮") | color(Color::GrayDark),
      });
    }
    case ViewKind::CodeBottom:
    case ViewKind::ImageBottom: {
      const int box_width = std::max(1, view_layout_width_);
      std::string line_text = "╰";
      const int fill = std::max(0, box_width - 2);
      for (int i = 0; i < fill; ++i) {
        line_text += "─";
      }
      line_text += "╯";
      return text(line_text) | color(Color::GrayDark);
    }
    case ViewKind::ImageTop: {
      const int box_width = std::max(1, view_layout_width_);
      std::string line_text = "╭";
      const int fill = std::max(0, box_width - 2);
      for (int i = 0; i < fill; ++i) {
        line_text += "─";
      }
      line_text += "╮";
      return text(line_text) | color(Color::GrayDark);
    }
    case ViewKind::Code:
    case ViewKind::Image: {
      const int box_width = std::max(1, view_layout_width_);
      const int inner_width = std::max(1, box_width - 4);
      std::string body_text =
          line.kind == ViewKind::Image ? FormatImageText(content) : content;
      Element body = text(body_text) | color(Color::GrayLight) |
                     size(WIDTH, EQUAL, inner_width);
      return hbox({
          text("│ ") | color(Color::GrayDark),
          std::move(body),
          text(" │") | color(Color::GrayDark),
      });
    }
    case ViewKind::ImageTitle:
    case ViewKind::ImageAlt:
    case ViewKind::ImageSrc: {
      const int box_width = std::max(1, view_layout_width_);
      const int inner_width = std::max(1, box_width - 4);
      Element body;
      if (line.kind == ViewKind::ImageTitle) {
        body = text("▣ 图片") | bold | color(Color::CyanLight);
      } else if (line.kind == ViewKind::ImageAlt) {
        body = text(content) | italic | color(Color::GrayLight);
      } else {
        body = text(content) | dim;
      }
      body |= size(WIDTH, EQUAL, inner_width);
      return hbox({
          text("│ ") | color(Color::GrayDark),
          std::move(body),
          text(" │") | color(Color::GrayDark),
      });
    }
    case ViewKind::Separator:
    case ViewKind::Gap:
      break;
  }
  return text(prefix + content);
}

int ReaderUi::TotalViewLineCount() const {
  int total = static_cast<int>(view_cache_lines_.size());
  if (local_file_opened_ && local_index_) {
    total += local_index_->body_rows;
  }
  return total;
}

void ReaderUi::CollectVisibleLines(int top,
                                   int count,
                                   std::vector<ViewLine>& out) {
  const int safe_count = std::max(0, count);
  out.assign(static_cast<std::size_t>(safe_count), ViewLine{});
  for (ViewLine& line : out) {
    line.kind = ViewKind::Gap;
  }
  if (safe_count == 0) {
    return;
  }
  if (!local_file_opened_ || !local_index_ ||
      local_index_->body_rows == 0) {
    for (int i = 0; i < safe_count; ++i) {
      const int global_row = top + i;
      if (global_row >= 0 &&
          global_row < static_cast<int>(view_cache_lines_.size())) {
        out[static_cast<std::size_t>(i)] =
            view_cache_lines_[static_cast<std::size_t>(global_row)];
      }
    }
    return;
  }

  const int header_count = static_cast<int>(view_cache_lines_.size());
  const int body_rows = local_index_->body_rows;
  for (int i = 0; i < safe_count; ++i) {
    const int global_row = top + i;
    if (global_row >= 0 && global_row < header_count) {
      out[static_cast<std::size_t>(i)] =
          view_cache_lines_[static_cast<std::size_t>(global_row)];
    }
  }
  const int body_top = std::max(0, top - header_count);
  const int body_end =
      std::min(body_rows, top + safe_count - header_count);
  if (body_top >= body_end || local_index_->lines.empty()) {
    return;
  }

  auto marker_width = [](ViewKind kind, bool ordered, int ordinal) {
    if (kind == ViewKind::ListItem) {
      return ListMarkerWidth(ordered, ordinal);
    }
    if (kind == ViewKind::Title || kind == ViewKind::Heading ||
        kind == ViewKind::Quote || kind == ViewKind::Excerpt) {
      return 2;
    }
    return 0;
  };

  const auto& lines = local_index_->lines;
  auto it = std::upper_bound(
      lines.begin(), lines.end(), body_top,
      [](int value, const LocalDocLine& line) {
        return value < line.row_start;
      });
  if (it != lines.begin()) {
    --it;
  }
  for (; it != lines.end() && it->row_start < body_end; ++it) {
    const LocalDocLine& line = *it;
    if (line.row_start + line.rows <= body_top) {
      continue;
    }
    const int sub_begin = std::max(0, body_top - line.row_start);
    const int sub_end = std::min(line.rows, body_end - line.row_start);
    if (sub_begin >= sub_end) {
      continue;
    }
    if (!line.from_file) {
      for (int sub = sub_begin; sub < sub_end; ++sub) {
        const int global_row = header_count + line.row_start + sub;
        const int out_index = global_row - top;
        if (out_index < 0 || out_index >= safe_count) {
          continue;
        }
        ViewLine view_line;
        view_line.kind = line.kind;
        view_line.level = line.level;
        view_line.indent = line.indent;
        view_line.marker = line.marker && sub == 0;
        view_line.ordered = line.ordered;
        view_line.ordinal = line.ordinal;
        view_line.from_file = false;
        out[static_cast<std::size_t>(out_index)] = std::move(view_line);
      }
      continue;
    }

    const int prefix_width =
        line.marker ? marker_width(line.kind, line.ordered, line.ordinal) : 0;
    const int content_width =
        std::max(1, view_layout_width_ - line.indent - prefix_width);
    const std::string content =
        ReadLocalRange(line.stream_offset, line.stream_length);
    const auto ranges = WrapTextRanges(content, content_width);
    const int available_rows = std::min(
        line.rows, static_cast<int>(ranges.size()));
    for (int sub = sub_begin;
         sub < sub_end && sub < available_rows; ++sub) {
      const ByteRange& range = ranges[static_cast<std::size_t>(sub)];
      ViewLine view_line;
      view_line.kind = line.kind;
      view_line.level = line.level;
      view_line.ordered = line.ordered;
      view_line.ordinal = line.ordinal;
      view_line.marker = line.marker && sub == 0;
      view_line.indent =
          view_line.marker ? line.indent : line.indent + prefix_width;
      view_line.from_file = true;
      view_line.stream_offset = line.stream_offset + range.offset;
      view_line.stream_length = range.length;
      const int global_row = header_count + line.row_start + sub;
      const int out_index = global_row - top;
      if (out_index >= 0 && out_index < safe_count) {
        out[static_cast<std::size_t>(out_index)] = std::move(view_line);
      }
    }
  }
}

void ReaderUi::EnsureViewLayout(int width) {
  if (!view_layout_dirty_ && view_layout_width_ == width) {
    return;
  }
  width = std::max(1, width);
  view_cache_lines_.clear();
  view_cache_headings_.clear();
  view_layout_width_ = width;
  view_layout_dirty_ = false;

  auto pushGap = [&]() {
    ViewLine line;
    line.kind = ViewKind::Gap;
    view_cache_lines_.push_back(std::move(line));
  };

  auto pushDecoration = [&](ViewKind kind) {
    ViewLine line;
    line.kind = kind;
    view_cache_lines_.push_back(std::move(line));
  };

  auto marker_width = [](ViewKind kind, bool ordered, int ordinal) {
    if (kind == ViewKind::ListItem) {
      return ListMarkerWidth(ordered, ordinal);
    }
    if (kind == ViewKind::Title || kind == ViewKind::Heading ||
        kind == ViewKind::Quote || kind == ViewKind::Excerpt) {
      return 2;
    }
    return 0;
  };

  auto append_inline = [&](ViewKind kind, const std::string& text, int indent,
                           bool marker, int level, bool ordered, int ordinal) {
    int prefix_width = marker ? marker_width(kind, ordered, ordinal) : 0;
    int content_width = std::max(1, width - indent - prefix_width);
    bool first = true;
    std::size_t start = 0;
    while (true) {
      const std::size_t end = text.find('\n', start);
      const std::string_view segment(
          text.data() + start,
          (end == std::string::npos ? text.size() : end) - start);
      const auto ranges = WrapTextRanges(segment, content_width);
      for (const ByteRange& range : ranges) {
        ViewLine line;
        line.kind = kind;
        line.level = level;
        line.ordered = ordered;
        line.ordinal = ordinal;
        line.marker = marker && first;
        line.indent = (line.marker ? indent : indent + prefix_width);
        line.inline_text =
            std::string(segment.substr(range.offset, range.length));
        view_cache_lines_.push_back(std::move(line));
        first = false;
      }
      if (end == std::string::npos) {
        break;
      }
      start = end + 1;
    }
  };

  auto append_block_text = [&](ViewKind kind, int block_index,
                               const std::string& text, int indent,
                               bool marker, int level, bool ordered,
                               int ordinal) {
    int prefix_width = marker ? marker_width(kind, ordered, ordinal) : 0;
    int content_width = std::max(1, width - indent - prefix_width);
    bool first = true;
    std::size_t start = 0;
    while (true) {
      const std::size_t end = text.find('\n', start);
      const std::size_t seg_len =
          (end == std::string::npos ? text.size() : end) - start;
      const std::string_view segment(text.data() + start, seg_len);
      const auto ranges = WrapTextRanges(segment, content_width);
      for (const ByteRange& range : ranges) {
        ViewLine line;
        line.kind = kind;
        line.level = level;
        line.ordered = ordered;
        line.ordinal = ordinal;
        line.marker = marker && first;
        line.indent = (line.marker ? indent : indent + prefix_width);
        line.block_index = block_index;
        line.block_offset =
            static_cast<std::uint32_t>(start + range.offset);
        line.block_length = range.length;
        view_cache_lines_.push_back(std::move(line));
        first = false;
      }
      if (end == std::string::npos) {
        break;
      }
      start = end + 1;
    }
  };


  // 头部元信息。
  append_inline(ViewKind::Title,
                article_.title.empty() ? "（无标题）" : article_.title, 0,
                true, 0, false, 0);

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
  const bool has_source_lines = !meta.empty() || !article_.url.empty() ||
                                !local_file_path_.empty() ||
                                !save_error_.empty();
  if (has_source_lines) {
    pushGap();
    if (!meta.empty()) {
      append_inline(ViewKind::Meta, meta, 0, false, 0, false, 0);
    }
    if (!article_.url.empty()) {
      append_inline(ViewKind::Source, article_.url, 0, false, 0, false, 0);
    }
    if (!local_file_path_.empty()) {
      const std::string line =
          (local_file_opened_ ? "本地文件：" : "已保存：") + local_file_path_;
      append_inline(ViewKind::Source, line, 0, false, 0, false, 0);
    }
    if (!save_error_.empty()) {
      append_inline(ViewKind::Source, "保存本地失败：" + save_error_, 0,
                    false, 0, false, 0);
    }
  }
  if (!article_.excerpt.empty()) {
    pushGap();
    append_inline(ViewKind::Excerpt, article_.excerpt, 0, true, 0, false, 0);
  }
  pushGap();
  {
    ViewLine sep;
    sep.kind = ViewKind::Separator;
    view_cache_lines_.push_back(std::move(sep));
  }
  pushGap();

  if (local_file_opened_) {
    if (!local_file_) {
      append_inline(ViewKind::Meta, "（无法打开本地文件）", 0, false, 0, false,
                    0);
      return;
    }

    std::error_code path_error;
    const std::filesystem::path abs_path =
        std::filesystem::absolute(local_file_->path(), path_error);
    const std::string cache_key =
        (path_error ? local_file_->path() : abs_path)
            .lexically_normal()
            .string();
    std::error_code size_error;
    const std::uintmax_t file_size =
        std::filesystem::file_size(local_file_->path(), size_error);
    const bool have_size = !size_error;
    std::error_code time_error;
    const std::filesystem::file_time_type mtime =
        std::filesystem::last_write_time(local_file_->path(), time_error);
    const bool have_mtime = !time_error;

    auto resolve_pending = [&](const LocalIndex& index) {
      if (!pending_progress_valid_) {
        return;
      }
      std::uint64_t target = 0;
      if (pending_progress_chunk_ < local_chunks_.size()) {
        const LocalChunkInfo& info = local_chunks_[static_cast<std::size_t>(
            pending_progress_chunk_)];
        target = info.stream_start +
                 std::min(pending_progress_offset_, info.used_length);
      }
      int found = -1;
      for (const LocalDocLine& line : index.lines) {
        if (!line.from_file) {
          continue;
        }
        const std::uint64_t line_end =
            line.stream_offset +
            static_cast<std::uint64_t>(std::max<std::uint32_t>(
                1, line.stream_length));
        if (target >= line.stream_offset && target < line_end) {
          int subrow = 0;
          const std::size_t local_offset = static_cast<std::size_t>(
              std::min<std::uint64_t>(target - line.stream_offset,
                                      line.stream_length));
          if (local_offset > 0) {
            const int prefix_width =
                line.marker
                    ? marker_width(line.kind, line.ordered, line.ordinal)
                    : 0;
            const int content_width =
                std::max(1, width - line.indent - prefix_width);
            const std::string content =
                ReadLocalRange(line.stream_offset, line.stream_length);
            const std::string_view prefix(content.data(),
                                          std::min(local_offset, content.size()));
            subrow = static_cast<int>(
                CountWrappedRows(prefix, content_width) - 1);
            subrow = std::clamp(subrow, 0, std::max(0, line.rows - 1));
          }
          found = static_cast<int>(view_cache_lines_.size()) +
                  line.row_start + subrow;
          break;
        }
      }
      if (found < 0) {
        for (std::size_t i = index.lines.size(); i > 0; --i) {
          if (index.lines[i - 1].from_file) {
            found = static_cast<int>(view_cache_lines_.size()) +
                    index.lines[i - 1].row_start;
            break;
          }
        }
      }
      pending_progress_line_ = found >= 0 ? found : 0;
      pending_progress_valid_ = false;
    };

    auto cached = local_index_cache_.find(cache_key);
    if (cached != local_index_cache_.end() && cached->second &&
        cached->second->width == width &&
        (!have_size || cached->second->file_size == file_size) &&
        cached->second->have_mtime == have_mtime &&
        (!have_mtime || cached->second->mtime == mtime)) {
      local_index_ = cached->second;
      if (local_index_->body_rows == 0 && local_index_->lines.empty()) {
        append_inline(ViewKind::Meta, "（空文件）", 0, false, 0, false, 0);
      }
      const int fresh_header_rows =
          static_cast<int>(view_cache_lines_.size());
      const int old_header_rows =
          static_cast<int>(local_index_->header_lines.size());
      const int header_delta = fresh_header_rows - old_header_rows;
      view_cache_headings_.clear();
      view_cache_headings_.reserve(local_index_->headings.size());
      for (ViewHeading heading : local_index_->headings) {
        heading.line = std::max(0, heading.line + header_delta);
        view_cache_headings_.push_back(std::move(heading));
      }
      local_index_->header_lines = view_cache_lines_;
      local_index_->headings = view_cache_headings_;
      local_chunks_ = local_index_->chunks;
      resolve_pending(*local_index_);
      return;
    }

    auto index = std::make_shared<LocalIndex>();
    index->path = cache_key;
    index->width = width;
    index->file_size = have_size ? file_size : 0;
    index->have_mtime = have_mtime;
    index->mtime = have_mtime ? mtime : std::filesystem::file_time_type{};

    local_chunks_.clear();
    const std::uint64_t chunk_count = local_file_->chunkCount();
    local_chunks_.reserve(static_cast<std::size_t>(chunk_count));
    index->lines.reserve(
        static_cast<std::size_t>(std::min<std::uint64_t>(chunk_count * 8, 200000)));

    int local_body_rows = 0;
    auto push_local = [&](LocalDocLine line) {
      line.row_start = local_body_rows;
      if (line.rows < 1) {
        line.rows = 1;
      }
      local_body_rows += line.rows;
      index->lines.push_back(std::move(line));
    };
    auto push_local_gap = [&]() {
      LocalDocLine line;
      line.kind = ViewKind::Gap;
      line.from_file = false;
      line.rows = 1;
      push_local(std::move(line));
    };
    auto push_local_separator = [&]() {
      LocalDocLine line;
      line.kind = ViewKind::Separator;
      line.from_file = false;
      line.rows = 1;
      push_local(std::move(line));
    };
    auto push_local_decoration = [&](ViewKind kind) {
      LocalDocLine line;
      line.kind = kind;
      line.from_file = false;
      line.rows = 1;
      push_local(std::move(line));
    };
    auto append_local_text = [&](ViewKind kind, std::string_view text,
                                 std::uint64_t stream_start, int indent,
                                 bool marker, int level, bool ordered,
                                 int ordinal) {
      const int prefix_width =
          marker ? marker_width(kind, ordered, ordinal) : 0;
      const int content_width =
          std::max(1, width - indent - prefix_width);
      LocalDocLine line;
      line.kind = kind;
      line.level = level;
      line.indent = indent;
      line.marker = marker;
      line.ordered = ordered;
      line.ordinal = ordinal;
      line.from_file = true;
      line.stream_offset = stream_start;
      line.stream_length = static_cast<std::uint32_t>(text.size());
      line.rows = static_cast<int>(
          std::max<std::size_t>(1, CountWrappedRows(text, content_width)));
      push_local(std::move(line));
    };

    bool in_code = false;
    bool last_was_list = false;
    bool had_body = false;
    bool first_logical_line = true;
    std::size_t fence_length = 0;

    auto backtick_fence_length = [](std::string_view line,
                                    std::size_t& length) {
      if (line.size() < 3) {
        return false;
      }
      for (char c : line) {
        if (c != '`') {
          return false;
        }
      }
      length = line.size();
      return true;
    };

    auto process_line = [&](std::string_view line, std::uint64_t line_start) {
      if (first_logical_line) {
        first_logical_line = false;
        if (line == "!wtread-fmt 2") {
          return;
        }
      }
      if (in_code) {
        std::size_t length = 0;
        if (backtick_fence_length(line, length) &&
            length == fence_length) {
          in_code = false;
          fence_length = 0;
          push_local_decoration(ViewKind::CodeBottom);
          return;
        }
        append_local_text(ViewKind::Code, line, line_start, 4, false, 0,
                          false, 0);
        had_body = true;
        last_was_list = false;
        return;
      }
      {
        std::size_t length = 0;
        if (backtick_fence_length(line, length)) {
          in_code = true;
          fence_length = length;
          last_was_list = false;
          push_local_decoration(ViewKind::CodeTop);
          return;
        }
      }
      if (line.empty()) {
        push_local_gap();
        last_was_list = false;
        return;
      }
      if (line[0] == '\\') {
        append_local_text(ViewKind::Paragraph, line.substr(1),
                          line_start + 1, 0, false, 0, false, 0);
        had_body = true;
        last_was_list = false;
        return;
      }

      if (line[0] == '#') {
        std::size_t hashes = 0;
        while (hashes < line.size() && hashes < 7 && line[hashes] == '#') {
          ++hashes;
        }
        if (hashes >= 1 && hashes <= 6 && hashes < line.size() &&
            line[hashes] == ' ') {
          const std::size_t content_offset = hashes + 1;
          const std::string_view content = line.substr(content_offset);
          const int heading_line =
              static_cast<int>(view_cache_lines_.size()) + local_body_rows;
          append_local_text(ViewKind::Heading, content,
                            line_start + content_offset, 0, true,
                            static_cast<int>(hashes), false, 0);
          ViewHeading heading;
          heading.line = heading_line;
          heading.title = std::string(content);
          heading.level = static_cast<int>(hashes);
          view_cache_headings_.push_back(std::move(heading));
          had_body = true;
          last_was_list = false;
          return;
        }
      }

      if (StartsWithView(line, "│ ")) {
        const std::string_view content = line.substr(4);
        append_local_text(ViewKind::Quote, content, line_start + 4, 0, true,
                          0, false, 0);
        had_body = true;
        last_was_list = false;
        return;
      }

      std::size_t spaces = 0;
      while (spaces < line.size() && line[spaces] == ' ') {
        ++spaces;
      }
      bool list_matched = false;
      bool ordered = false;
      int ordinal = 0;
      std::size_t marker_bytes = 0;
      if (spaces < line.size()) {
        const std::string_view rest = line.substr(spaces);
        if (StartsWithView(rest, "• ") || StartsWithView(rest, "◦ ")) {
          list_matched = true;
          ordered = false;
          marker_bytes = 4;
        } else {
          std::size_t digits = 0;
          while (digits < rest.size() && rest[digits] >= '0' &&
                 rest[digits] <= '9') {
            ++digits;
          }
          if (digits > 0 && digits + 2 <= rest.size() &&
              rest[digits] == '.' && rest[digits + 1] == ' ') {
            list_matched = true;
            ordered = true;
            marker_bytes = digits + 2;
            int value = 0;
            for (std::size_t d = 0; d < digits; ++d) {
              if (value < 1000000) {
                value = value * 10 + (rest[d] - '0');
              }
            }
            ordinal = value;
          }
        }
      }
      if (list_matched) {
        const std::size_t content_offset = spaces + marker_bytes;
        const std::string_view content = line.substr(content_offset);
        append_local_text(ViewKind::ListItem, content,
                          line_start + content_offset,
                          static_cast<int>(spaces), true,
                          static_cast<int>(spaces / 2), ordered, ordinal);
        had_body = true;
        last_was_list = true;
        return;
      }
      if (last_was_list && spaces >= 2 && spaces < line.size()) {
        std::size_t content_offset = spaces;
        if (line[content_offset] == '\\') {
          ++content_offset;
        }
        append_local_text(ViewKind::ListItem, line.substr(content_offset),
                          line_start + content_offset,
                          static_cast<int>(spaces), false, 0, false, 0);
        had_body = true;
        last_was_list = true;
        return;
      }
      last_was_list = false;

      if (StartsWithView(line, "[图片")) {
        push_local_decoration(ViewKind::ImageTop);
        push_local_decoration(ViewKind::ImageTitle);
        constexpr std::string_view kImagePrefix = "[图片";
        const std::size_t close = line.find(']');
        bool parsed = false;
        if (close != std::string_view::npos &&
            close >= kImagePrefix.size()) {
          std::size_t alt_start = kImagePrefix.size();
          const std::size_t alt_end = close;
          if (alt_start + 2 <= alt_end && line[alt_start] == ':' &&
              line[alt_start + 1] == ' ') {
            alt_start += 2;
          }
          if (alt_start < alt_end) {
            append_local_text(
                ViewKind::ImageAlt,
                line.substr(alt_start, alt_end - alt_start),
                line_start + alt_start, 4, false, 0, false, 0);
          }
          std::size_t src_start = close + 1;
          while (src_start < line.size() && line[src_start] == ' ') {
            ++src_start;
          }
          if (src_start == line.size()) {
            parsed = true;
          } else if (src_start + 1 < line.size() &&
                     line[src_start] == '(' && line.back() == ')') {
            const std::size_t src_content_start = src_start + 1;
            const std::size_t src_content_end = line.size() - 1;
            if (src_content_start < src_content_end) {
              append_local_text(
                  ViewKind::ImageSrc,
                  line.substr(src_content_start,
                              src_content_end - src_content_start),
                  line_start + src_content_start, 4, false, 0, false, 0);
            }
            parsed = true;
          }
        }
        if (!parsed) {
          append_local_text(ViewKind::Image, line, line_start, 4, false, 0,
                            false, 0);
        }
        push_local_decoration(ViewKind::ImageBottom);
        had_body = true;
        return;
      }
      if (IsSeparatorLine(line)) {
        push_local_separator();
        had_body = true;
        return;
      }

      append_local_text(ViewKind::Paragraph, line, line_start, 0, false, 0,
                        false, 0);
      had_body = true;
    };

    std::string carry;
    std::uint64_t carry_base = 0;
    std::uint64_t stream_cursor = 0;
    for (std::uint64_t chunk_index = 0; chunk_index < chunk_count;
         ++chunk_index) {
      auto chunk = local_file_->readChunk(chunk_index);
      if (!chunk) {
        break;
      }
      const std::string& text = chunk.value->text;
      local_chunks_.push_back(LocalChunkInfo{
          stream_cursor, static_cast<std::uint32_t>(text.size())});
      stream_cursor += text.size();
      carry += text;
      std::size_t line_begin = 0;
      while (true) {
        const std::size_t nl = carry.find('\n', line_begin);
        if (nl == std::string::npos) {
          break;
        }
        process_line(std::string_view(carry).substr(line_begin, nl - line_begin),
                     carry_base + line_begin);
        line_begin = nl + 1;
      }
      if (line_begin > 0) {
        carry.erase(0, line_begin);
        carry_base += line_begin;
      }
    }
    if (!carry.empty()) {
      process_line(carry, carry_base);
    }
    if (!had_body) {
      append_inline(ViewKind::Meta, "（空文件）", 0, false, 0, false, 0);
    }

    index->body_rows = local_body_rows;
    index->header_lines = view_cache_lines_;
    index->headings = view_cache_headings_;
    index->chunks = local_chunks_;
    local_index_ = index;
    if (local_index_cache_.size() >= 16) {
      local_index_cache_.clear();
    }
    local_index_cache_[cache_key] = index;
    resolve_pending(*index);
    return;
  }
  if (article_.blocks.empty()) {
    append_inline(ViewKind::Meta, "（没有可显示的正文内容）", 0, false, 0,
                  false, 0);
    return;
  }

  const core::ContentBlock* previous = nullptr;
  std::vector<int> ordered_counters(8, 0);
  for (std::size_t block_index = 0; block_index < article_.blocks.size();
       ++block_index) {
    const core::ContentBlock& block = article_.blocks[block_index];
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
      pushGap();
    }
    switch (block.type) {
      case core::BlockType::Paragraph:
        append_block_text(ViewKind::Paragraph,
                          static_cast<int>(block_index), block.text, 0, false,
                          0, false, 0);
        break;
      case core::BlockType::Heading: {
        const int level = std::clamp(block.level <= 0 ? 1 : block.level, 1, 6);
        const int heading_line = static_cast<int>(view_cache_lines_.size());
        append_block_text(ViewKind::Heading,
                          static_cast<int>(block_index), block.text, 0, true,
                          level, false, 0);
        if (static_cast<int>(view_cache_lines_.size()) > heading_line) {
          ViewHeading heading;
          heading.line = heading_line;
          heading.title = block.text;
          heading.level = level;
          view_cache_headings_.push_back(std::move(heading));
        }
        break;
      }
      case core::BlockType::ListItem: {
        if (previous == nullptr ||
            previous->type != core::BlockType::ListItem) {
          std::fill(ordered_counters.begin(), ordered_counters.end(), 0);
        }
        const int max_level = std::min(6, std::max(0, (width - 6) / 2));
        const int level = std::clamp(block.level, 0, max_level);
        for (int i = level + 1;
             i < static_cast<int>(ordered_counters.size()); ++i) {
          ordered_counters[static_cast<std::size_t>(i)] = 0;
        }
        int ordinal = 0;
        if (block.ordered) {
          ++ordered_counters[static_cast<std::size_t>(level)];
          ordinal = ordered_counters[static_cast<std::size_t>(level)];
        } else {
          ordered_counters[static_cast<std::size_t>(level)] = 0;
        }
        append_block_text(ViewKind::ListItem,
                          static_cast<int>(block_index), block.text, level * 2,
                          true, level, block.ordered, ordinal);
        break;
      }
      case core::BlockType::Quote:
        append_block_text(ViewKind::Quote,
                          static_cast<int>(block_index), block.text, 0, true,
                          0, false, 0);
        break;
      case core::BlockType::Code:
        pushDecoration(ViewKind::CodeTop);
        append_block_text(ViewKind::Code, static_cast<int>(block_index),
                          block.text, 4, false, 0, false, 0);
        pushDecoration(ViewKind::CodeBottom);
        break;
      case core::BlockType::Image: {
        pushDecoration(ViewKind::ImageTop);
        pushDecoration(ViewKind::ImageTitle);
        if (!block.alt.empty()) {
          append_block_text(ViewKind::ImageAlt,
                            static_cast<int>(block_index), block.alt, 4,
                            false, 0, false, 0);
        }
        if (!block.src.empty()) {
          append_block_text(ViewKind::ImageSrc,
                            static_cast<int>(block_index), block.src, 4,
                            false, 0, false, 0);
        }
        pushDecoration(ViewKind::ImageBottom);
        break;
      }
      case core::BlockType::Separator: {
        ViewLine sep;
        sep.kind = ViewKind::Separator;
        view_cache_lines_.push_back(std::move(sep));
        break;
      }
    }
    previous = &block;
  }
}

void ReaderUi::ApplyPendingLocalProgress(int scroll_range) {
  if (pending_progress_line_ < 0) {
    return;
  }
  const int line = std::clamp(
      pending_progress_line_, 0,
      std::max(0, TotalViewLineCount() - 1));
  if (scroll_range > 0) {
    scroll_ = std::clamp(static_cast<double>(line) /
                             static_cast<double>(scroll_range),
                         0.0, 1.0);
  } else {
    scroll_ = 0.0;
  }
  pending_progress_line_ = -1;
}

void ReaderUi::SaveLocalProgress() {
  if (!local_file_ || !local_file_opened_ || local_chunks_.empty()) {
    return;
  }
  const int total = TotalViewLineCount();
  if (total <= 0) {
    return;
  }
  const int scroll_range = std::max(0, total - view_lines_);
  const int top =
      scroll_range <= 0
          ? 0
          : std::clamp(static_cast<int>(std::llround(
                           scroll_ * static_cast<double>(scroll_range))),
                       0, scroll_range);

  const int header_count = static_cast<int>(view_cache_lines_.size());
  if (top < header_count) {
    (void)local_file_->updateProgress(0, 0);
    return;
  }

  std::vector<ViewLine> one;
  ViewLine candidate;
  bool found = false;
  for (int row = top; row < total; ++row) {
    CollectVisibleLines(row, 1, one);
    if (!one.empty() && one[0].from_file) {
      candidate = one[0];
      found = true;
      break;
    }
  }
  if (!found) {
    for (int row = std::min(top, total - 1); row >= 0; --row) {
      CollectVisibleLines(row, 1, one);
      if (!one.empty() && one[0].from_file) {
        candidate = one[0];
        found = true;
        break;
      }
    }
  }
  if (!found) {
    return;
  }
  auto it = std::upper_bound(
      local_chunks_.begin(), local_chunks_.end(), candidate.stream_offset,
      [](std::uint64_t value, const LocalChunkInfo& info) {
        return value < info.stream_start;
      });
  if (it == local_chunks_.begin()) {
    return;
  }
  const std::size_t index =
      static_cast<std::size_t>(it - local_chunks_.begin() - 1);
  const LocalChunkInfo& info = local_chunks_[index];
  const std::uint64_t local_offset = candidate.stream_offset - info.stream_start;
  const std::uint32_t offset = static_cast<std::uint32_t>(
      std::min<std::uint64_t>(local_offset, info.used_length));
  (void)local_file_->updateProgress(static_cast<std::uint64_t>(index), offset);
}


ftxui::Element ReaderUi::RenderArticle() {
  const auto [term_w, term_h] = TermSize();
  const bool landscape = static_cast<double>(term_w) >
                         static_cast<double>(term_h) * kCellHeightToWidthRatio;
  if (landscape != last_landscape_) {
    last_landscape_ = landscape;
    toc_visible_ = landscape;
    toc_follow_current_ = true;
    toc_scroll_top_ = 0;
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

  EnsureViewLayout(text_width);
  total_lines_ = std::max(1, TotalViewLineCount());
  const int scroll_range = std::max(0, total_lines_ - view_lines_);

  heading_scrolls_.clear();
  toc_entries_.clear();
  const int toc_range = std::max(1, scroll_range);
  heading_scrolls_.reserve(view_cache_headings_.size());
  toc_entries_.reserve(view_cache_headings_.size());
  for (const ViewHeading& heading : view_cache_headings_) {
    const double position = std::clamp(
        static_cast<double>(heading.line) / static_cast<double>(toc_range),
        0.0, 1.0);
    heading_scrolls_.push_back(position);
    TocEntry entry;
    entry.title = heading.title;
    entry.level = heading.level;
    entry.scroll = position;
    toc_entries_.push_back(std::move(entry));
  }

  ApplyPendingLocalProgress(scroll_range);
  scroll_ = std::clamp(scroll_, 0.0, 1.0);
  const int top_line =
      scroll_range <= 0
          ? 0
          : std::clamp(
                static_cast<int>(std::llround(scroll_ *
                                              static_cast<double>(scroll_range))),
                0, scroll_range);

  std::vector<ViewLine> visible_descriptors;
  CollectVisibleLines(top_line, view_lines_, visible_descriptors);
  Elements visible_lines;
  visible_lines.reserve(visible_descriptors.size());
  for (const ViewLine& line : visible_descriptors) {
    visible_lines.push_back(RenderViewLine(line));
  }
  Element body = vbox(std::move(visible_lines)) |
                 size(HEIGHT, EQUAL, view_lines_) |
                 size(WIDTH, EQUAL, text_width);
  Element scroller =
      hbox({filler(), std::move(body), filler()}) | flex;

  Element body_element;
  if (landscape) {
    Element content_window =
        window(text(" 正文 ") | bold | color(Color::CyanLight),
               std::move(scroller)) |
        size(WIDTH, EQUAL, content_width);
    if (toc_visible_) {
      const int toc_width = std::clamp(term_w / 4, 18, 28);
      Element toc_window =
          window(RenderTocTitle(),
                 RenderTocList(std::max(1, toc_width - 4),
                               std::max(1, view_lines_))) |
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
      article_close_tab_button_,    article_quit_button_,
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
        {article_help_button_, article_close_tab_button_,
         article_quit_button_}, percent_text));
  }
  footer_rows_elements.push_back(std::move(auto_row));
  Element footer = vbox(std::move(footer_rows_elements));
  return RenderScaffold(subtitle, std::move(body_element), std::move(footer));
}

void ReaderUi::ScrollTocBy(int delta) {
  if (!toc_visible_ || toc_entries_.empty() || delta == 0) {
    return;
  }
  toc_follow_current_ = false;
  const int count = static_cast<int>(toc_entries_.size());
  const int max_top =
      std::max(0, count - std::max(1, toc_visible_rows_));
  toc_scroll_top_ =
      std::clamp(toc_scroll_top_ + delta, 0, max_top);
  toc_hover_index_ = -1;
}

void ReaderUi::ScrollTocTo(bool bottom) {
  if (!toc_visible_ || toc_entries_.empty()) {
    return;
  }
  toc_follow_current_ = false;
  const int count = static_cast<int>(toc_entries_.size());
  const int max_top =
      std::max(0, count - std::max(1, toc_visible_rows_));
  toc_scroll_top_ = bottom ? max_top : 0;
  toc_hover_index_ = -1;
}

ftxui::Element ReaderUi::RenderTocTitle() {
  toc_top_box_ = Box{0, -1, 0, -1};
  toc_bottom_box_ = Box{0, -1, 0, -1};
  auto symbol = [](const char* glyph, bool hover, Box& box) {
    Element element = text(glyph) | bold |
                      color(hover ? Color::Yellow : Color::GrayLight);
    element |= reflect(box);
    return element;
  };
  return hbox({
      text(" 目录 ") | bold | color(Color::CyanLight),
      symbol("⤒", toc_top_hover_, toc_top_box_),
      text(" "),
      symbol("⤓", toc_bottom_hover_, toc_bottom_box_),
      text(" "),
  });
}

ftxui::Element ReaderUi::RenderTocList(int width, int height) {
  toc_area_box_ = Box{0, -1, 0, -1};
  const int visible_rows = std::max(1, height);
  toc_visible_rows_ = visible_rows;
  if (toc_entries_.empty()) {
    toc_item_boxes_.clear();
    toc_hover_index_ = -1;
    return vbox({text(" （无目录）") | dim}) | flex |
           reflect(toc_area_box_);
  }
  int current = 0;
  for (std::size_t i = 0; i < toc_entries_.size(); ++i) {
    if (toc_entries_[i].scroll <= scroll_ + 1e-4) {
      current = static_cast<int>(i);
    } else {
      break;
    }
  }
  const int count = static_cast<int>(toc_entries_.size());
  const int max_top = std::max(0, count - visible_rows);
  if (toc_follow_current_) {
    if (current < toc_scroll_top_) {
      toc_scroll_top_ = current;
    } else if (current >= toc_scroll_top_ + visible_rows) {
      toc_scroll_top_ = current - visible_rows + 1;
    }
  }
  toc_scroll_top_ = std::clamp(toc_scroll_top_, 0, max_top);
  toc_item_boxes_.assign(toc_entries_.size(), Box{0, -1, 0, -1});
  toc_hover_index_ = std::clamp(
      toc_hover_index_, -1,
      static_cast<int>(toc_entries_.size()) - 1);
  Elements rows;
  const int end = std::min(count, toc_scroll_top_ + visible_rows);
  rows.reserve(static_cast<std::size_t>(std::max(0, end - toc_scroll_top_)));
  for (int i = toc_scroll_top_; i < end; ++i) {
    const TocEntry& entry = toc_entries_[static_cast<std::size_t>(i)];
    const int indent = std::max(0, entry.level - 1) * 2;
    const std::string title =
        entry.title.empty() ? std::string("（无标题）") : entry.title;
    const std::string line =
        std::string(static_cast<std::size_t>(indent), ' ') +
        TruncateToWidth(title, std::max(4, width - indent));
    Element row = text(line);
    if (i == current) {
      row |= bold | color(Color::CyanLight);
    } else {
      row |= color(Color::GrayLight);
    }
    if (i == toc_hover_index_) {
      row |= bgcolor(Color::GrayDark);
    }
    row |= reflect(toc_item_boxes_[static_cast<std::size_t>(i)]);
    rows.push_back(std::move(row));
  }
  return vbox(std::move(rows)) | flex | reflect(toc_area_box_);
}

ftxui::Element ReaderUi::RenderPortraitTocOverlay() {
  const auto [term_w, term_h] = TermSize();
  int panel_w = std::min(56, std::max(20, term_w - 4));
  if (panel_w >= term_w) {
    panel_w = std::max(8, term_w - 2);
  }
  const int panel_h = std::max(3, term_h - 10);
  Element panel = window(
      RenderTocTitle(),
      vbox({
          RenderTocList(std::max(1, panel_w - 4),
                        std::max(1, panel_h - 4)) | flex,
          separator() | color(Color::GrayDark),
          text(" 滚轮(Ctrl 加速) / Ctrl+↑↓ 滚动；Ctrl+Home/End 或点 ⤒⤓ 到顶底；t 关闭") | dim,
      })) |
      size(WIDTH, EQUAL, panel_w) | size(HEIGHT, EQUAL, panel_h);
  return center(clear_under(std::move(panel)));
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
  rows.push_back(row("标签页", "点击标签切换；Ctrl+W / × 关闭当前标签；+ 新建初始页面"));
  rows.push_back(row("r", "重新加载当前文章"));
  rows.push_back(row("Esc / c", "加载中取消加载"));
  rows.push_back(row("?  /  F1", "打开 / 关闭本帮助"));
  rows.push_back(row("q / Ctrl+Q", "退出 wtread（Ctrl+C 不退出）"));
  rows.push_back(row("a / s", "切换自动翻页 / 输入浮点数设置速度（秒/行）"));
  rows.push_back(row("t", "显示 / 隐藏目录；滚轮（Ctrl 加速）、Ctrl+↑/↓ 滚动；Ctrl+Home/End 或点标题 ⤒/⤓ 到顶/底"));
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
