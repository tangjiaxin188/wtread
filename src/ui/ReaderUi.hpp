#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <ftxui/component/app.hpp>
#include <ftxui/component/component.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/box.hpp>

#include "core/Article.hpp"
#include "core/ReaderService.hpp"

namespace wtread::ui {

// 终端阅读器界面。只通过 core::ReaderService 与 core 交互。
// 所有界面状态在主线程（FTXUI 事件循环）中修改；worker 线程回调只把结果
// 投递到内部队列并通过 App::PostEvent 唤醒主循环。
class ReaderUi {
 public:
  ReaderUi(std::unique_ptr<core::ReaderService> service,
           std::string startup_error,
           ftxui::App* screen,
           double auto_scroll_seconds = 5.0,
           std::string initial_url = {});
  ~ReaderUi();

  ReaderUi(const ReaderUi&) = delete;
  ReaderUi& operator=(const ReaderUi&) = delete;

  ftxui::Component GetComponent();

  // 在 FTXUI Loop 创建之后、RunOnce 之前调用。
  void OnLoopStart();
  // 在终端循环退出之后、App 析构之前调用。
  void OnLoopExit();

  // 加载过程中需要定时刷新 spinner。
  bool NeedsAnimation() const;
  void AdvanceAnimation();

 private:
  enum class Mode {
    Home,
    Loading,
    Article,
    Error,
  };

  enum class InputReturn {
    Home,
    Article,
    Error,
  };

  struct ProgressEvent {
    std::uint64_t tab_id = 0;
    std::uint64_t serial = 0;
    core::LoadId id = 0;
    core::LoadProgress progress;
  };

  struct DoneEvent {
    std::uint64_t tab_id = 0;
    std::uint64_t serial = 0;
    core::LoadId id = 0;
    core::Result<core::Article> result;
  };

  struct TabSnapshot {
    std::uint64_t id = 0;
    Mode mode = Mode::Home;
    InputReturn input_return = InputReturn::Home;
    std::string url;
    std::string status_message;
    core::Article article;
    bool has_article = false;
    bool local_file_opened = false;
    std::string formatted_text;
    std::string local_file_path;
    std::string save_error;
    core::Error last_error;
    bool has_error = false;
    core::LoadProgress progress;
    std::uint64_t serial = 0;
    core::LoadId current_load_id = 0;
    double scroll = 0.0;
    int total_lines = 1;
    int view_lines = 1;
    std::vector<double> heading_scrolls;
    bool toc_visible = false;
    bool last_landscape = false;
    bool auto_scroll_enabled = false;
  };

  // --- 事件入口 ---
  bool HandleEvent(ftxui::Event event);
  void ProcessAsyncEvents();
  void EnqueueProgress(std::uint64_t tab_id,
                       std::uint64_t serial,
                       core::LoadId id,
                       const core::LoadProgress& progress);
  void EnqueueDone(std::uint64_t tab_id,
                   std::uint64_t serial,
                   core::LoadId id,
                   core::Result<core::Article> result);
  void NotifyUi();

  // --- 操作 ---
  void OnUrlEnter();
  void StartLoad(std::string raw_url);
  void OpenLocalFile(const std::filesystem::path& path);
  void CancelLoad();
  bool RetryCreateService();
  void Quit();
  void ReloadCurrentArticle();
  void ShowErrorUrlEditor();
  void ShowErrorHome();
  void ScrollLines(double lines);
  void PageScroll(int direction);
  void ScrollTo(bool bottom);
  void JumpToNextHeading(int direction);
  void ToggleAutoScroll();
  void StopAutoScroll();
  void UpdateAutoButtonLabel();
  void UpdateSpeedButtonLabel();
  std::string AutoSpeedNumber() const;
  void OpenAutoSpeedDialog(bool start_after_confirm);
  void HandleAutoSpeedInputKey(const ftxui::Event& event);
  void JumpToTocEntry(int index);
  bool HandleTocMouse(ftxui::Event& event);
  void UpdatePathSuggestions();
  void CompletePathSuggestion(int index);
  bool HandlePathSuggestionMouse(ftxui::Event& event);
  TabSnapshot CaptureActiveTab() const;
  void SyncActiveTabSnapshot();
  void ApplyTabSnapshot(const TabSnapshot& snapshot);
  void SwitchTab(int index);
  void AddNewTab();
  void CloseTab(int index);
  void SaveHistory();
  bool LoadHistory();
  bool LoadSnapshotFromFile(TabSnapshot& snapshot,
                            const std::filesystem::path& path) const;
  std::string TabTitleFor(const TabSnapshot& snapshot) const;
  std::string ActiveTabTitle() const;
  bool HandleTabBarMouse(ftxui::Event& event);
  void ScrollMouse(ftxui::Event event);
  void HandleLoadingKey(const ftxui::Event& event);
  void HandleArticleKey(const ftxui::Event& event);
  void HandleErrorKey(const ftxui::Event& event);

  // --- 渲染 ---
  ftxui::Element RenderApp();
  ftxui::Element RenderTabBar();
  ftxui::Element RenderHome();
  ftxui::Element RenderLoading();
  ftxui::Element RenderArticle();
  ftxui::Element RenderError();
  ftxui::Element RenderTocList(int width);
  ftxui::Element RenderPortraitTocOverlay();
  ftxui::Element RenderHelpModal();
  ftxui::Element RenderScaffold(const std::string& subtitle,
                                ftxui::Element body,
                                ftxui::Element hints);
  ftxui::Element BuildArticleBody(int width,
                                  int& line_count,
                                  std::vector<int>& heading_lines,
                                  std::vector<std::string>& heading_texts,
                                  std::vector<int>& heading_levels) const;
  ftxui::Element TopBar(const std::string& subtitle) const;

  // --- 工具 ---
  double ScrollStep() const;
  double PageStep() const;
  std::string StageLabel(core::LoadStage stage) const;
  std::string ErrorLabel(const core::Error& error) const;
  std::string ErrorHint(const core::Error& error) const;

  // --- 状态 ---
  std::unique_ptr<core::ReaderService> service_;
  std::string startup_error_;
  ftxui::App* screen_ = nullptr;
  std::string initial_url_;

  ftxui::Component input_component_;
  ftxui::Component component_;
  int page_selector_ = 0;  // Container::Tab 当前页：0..3 对应 Mode，4 = 帮助

  // 首页按钮
  ftxui::Component home_load_button_;
  ftxui::Component home_retry_service_button_;
  ftxui::Component home_help_button_;
  ftxui::Component home_quit_button_;
  // 加载中按钮
  ftxui::Component loading_cancel_button_;
  ftxui::Component loading_help_button_;
  ftxui::Component loading_quit_button_;
  // 文章页按钮
  ftxui::Component article_scroll_up_button_;
  ftxui::Component article_scroll_down_button_;
  ftxui::Component article_page_up_button_;
  ftxui::Component article_page_down_button_;
  ftxui::Component article_top_button_;
  ftxui::Component article_bottom_button_;
  ftxui::Component article_prev_heading_button_;
  ftxui::Component article_next_heading_button_;
  ftxui::Component article_reload_button_;
  ftxui::Component article_help_button_;
  ftxui::Component article_quit_button_;
  ftxui::Component article_auto_button_;
  ftxui::Component article_speed_button_;
  ftxui::Component article_toc_button_;
  std::string auto_button_label_ = "自动翻页 关 a";
  std::string speed_button_label_ = "速度5s/行";
  bool auto_speed_editing_ = false;
  bool auto_speed_start_after_confirm_ = false;
  bool auto_speed_replace_on_type_ = true;
  std::string auto_speed_input_;
  std::string auto_speed_error_;
  // 错误页按钮
  ftxui::Component error_retry_button_;
  ftxui::Component error_edit_button_;
  ftxui::Component error_home_button_;
  ftxui::Component error_help_button_;
  ftxui::Component error_quit_button_;
  // 帮助弹窗
  ftxui::Component help_close_button_;

  std::vector<TabSnapshot> tabs_;
  int active_tab_ = 0;
  std::uint64_t active_tab_id_ = 0;
  std::uint64_t next_tab_id_ = 1;
  std::vector<ftxui::Box> tab_bar_boxes_;
  std::vector<ftxui::Box> tab_close_boxes_;
  ftxui::Box plus_tab_box_;
  int tab_hover_index_ = -1;        // -1 无；tabs_.size() 表示 + 按钮
  int tab_close_hover_index_ = -1;  // 关闭按钮悬停

  Mode mode_ = Mode::Home;
  InputReturn input_return_ = InputReturn::Home;
  bool help_visible_ = false;

  std::string url_;
  std::string status_message_;

  struct PathSuggestion {
    std::string display;
    std::string value;
    bool is_dir = false;
  };
  std::vector<PathSuggestion> path_suggestions_;
  std::vector<ftxui::Box> path_suggestion_boxes_;
  int path_suggestion_selected_ = 0;
  int path_suggestion_hover_ = -1;
  bool path_suggestions_visible_ = false;
  std::string path_suggestion_input_;
  std::string path_suggestion_dir_;

  core::Article article_;
  bool has_article_ = false;
  bool local_file_opened_ = false;
  std::string formatted_text_;
  std::string local_file_path_;
  std::string save_error_;
  core::Error last_error_;
  bool has_error_ = false;
  core::LoadProgress progress_;

  std::uint64_t serial_ = 0;
  core::LoadId current_load_id_ = 0;

  struct TocEntry {
    std::string title;
    int level = 1;
    double scroll = 0.0;
  };

  bool IsLandscape() const;
  std::string AutoSpeedText() const;

  double scroll_ = 0.0;
  int total_lines_ = 1;
  int view_lines_ = 1;
  std::vector<double> heading_scrolls_;
  std::vector<TocEntry> toc_entries_;
  std::vector<ftxui::Box> toc_item_boxes_;
  int toc_hover_index_ = -1;
  bool toc_visible_ = false;
  bool last_landscape_ = false;
  double auto_scroll_seconds_ = 5.0;
  bool auto_scroll_enabled_ = false;
  bool auto_tick_initialized_ = false;
  double auto_accumulated_ = 0.0;
  std::chrono::steady_clock::time_point auto_last_tick_;
  std::size_t spinner_index_ = 0;

  // worker 线程 -> 主线程事件队列
  mutable std::mutex queue_mutex_;
  std::vector<ProgressEvent> progress_events_;
  std::vector<DoneEvent> done_events_;

  // 保护 ui_alive_ 与 screen_ 的投递，避免退出后继续 PostEvent。
  std::mutex notify_mutex_;
  bool ui_alive_ = false;
};

}  // namespace wtread::ui
