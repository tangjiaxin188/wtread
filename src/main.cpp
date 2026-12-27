#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cerrno>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include <ftxui/component/app.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/loop.hpp>

#include "core/ReaderService.hpp"
#include "core/Version.hpp"
#include "ui/ReaderUi.hpp"

namespace {

void PrintUsage(std::ostream& out) {
  out << "wtread - 终端网页阅读器\n"
      << "\n"
      << "用法:\n"
      << "  wtread [options] [url | article.wtrd]\n"
      << "\n"
      << "选项:\n"
      << "  -h, --help               显示本帮助\n"
      << "  -v, --version            显示版本\n"
      << "  --auto-speed <seconds>   自动翻页速度：每行多少秒（浮点数，默认 5）\n"
      << "\n"
      << "说明:\n"
      << "  启动后可在界面中输入文章 URL 或本地 .wtrd 文件路径并回车。\n"
      << "  网络文章加载成功后会保存到当前运行目录，文件名为 URL\n"
      << "  最后一级路径去掉 .html 后加 .wtrd。运行目录下会生成\n"
      << "  history.wtrh，记录当前标签页对应的文档并在下次启动时恢复。\n"
      << "配置文件位于:\n"
      << "    /etc/wtread/config.json\n"
      << "    ~/.config/wtread/config.json\n";
}

std::string StartupErrorText(const core::Error& error) {
  std::string message = error.message;
  if (message.empty()) {
    message = "错误码 " + std::to_string(static_cast<int>(error.code));
  }
  return message;
}

}  // namespace

int main(int argc, char** argv) {
  std::string initial_url;
  bool have_url = false;
  double auto_speed = 5.0;

  auto parse_speed = [](const std::string& text, double* out) {
    if (text.empty()) {
      return false;
    }
    char* end = nullptr;
    errno = 0;
    const double value = std::strtod(text.c_str(), &end);
    if (errno != 0 || end == text.c_str() || *end != '\0' ||
        !std::isfinite(value) || value <= 0.0) {
      return false;
    }
    *out = value;
    return true;
  };

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "-h" || arg == "--help") {
      PrintUsage(std::cout);
      return 0;
    }
    if (arg == "-v" || arg == "--version") {
      std::cout << "wtread " << core::kVersion << "\n";
      return 0;
    }
    if (arg == "--auto-speed" ||
        arg.rfind("--auto-speed=", 0) == 0) {
      std::string value_text;
      if (arg == "--auto-speed") {
        if (i + 1 >= argc) {
          std::cerr << "--auto-speed 需要一个浮点数参数（秒/行）\n";
          return 2;
        }
        value_text = argv[++i];
      } else {
        value_text = arg.substr(std::string("--auto-speed=").size());
      }
      if (!parse_speed(value_text, &auto_speed)) {
        std::cerr << "无效的 --auto-speed 值: " << value_text
                  << "（需要大于 0 的浮点数）\n";
        return 2;
      }
      continue;
    }
    if (!arg.empty() && arg[0] == '-') {
      std::cerr << "未知选项: " << arg << "\n\n";
      PrintUsage(std::cerr);
      return 2;
    }
    if (have_url) {
      std::cerr << "只能提供一个 URL（多余的参数: " << arg << "）\n";
      return 2;
    }
    initial_url = arg;
    have_url = true;
  }

  std::unique_ptr<core::ReaderService> service;
  std::string startup_error;
  {
    core::Result<std::unique_ptr<core::ReaderService>> created =
        core::ReaderService::create();
    if (created) {
      service = std::move(*created.value);
    } else if (created.error) {
      startup_error = StartupErrorText(*created.error);
    } else {
      startup_error = "未知错误";
    }
  }

  auto screen = ftxui::App::Fullscreen();
  wtread::ui::ReaderUi ui(std::move(service), std::move(startup_error),
                          &screen, auto_speed, std::move(initial_url));

  {
    ftxui::Loop loop(&screen, ui.GetComponent());
    ui.OnLoopStart();

    while (!loop.HasQuitted()) {
      if (ui.NeedsAnimation()) {
        loop.RunOnce();
        if (!loop.HasQuitted() && ui.NeedsAnimation()) {
          ui.AdvanceAnimation();
          screen.PostEvent(ftxui::Event::Custom);
          std::this_thread::sleep_for(std::chrono::milliseconds(60));
        }
      } else {
        // 阻塞等待一个事件；加载完成/进度回调会通过 PostEvent(Event::Custom)
        // 唤醒主循环。
        loop.RunOnceBlocking();
      }
    }

    // 先禁止后台回调投递事件，再关闭服务（join worker 线程）。
    ui.OnLoopExit();
  }

  return 0;
}
