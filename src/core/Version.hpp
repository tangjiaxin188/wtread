#pragma once

#include <string_view>

// 由 build.zig 从 build.zig.zon 的 .version 读取并注入。
// 单独编译 core 源文件时保留一个兜底值，避免缺少宏时编译失败。
#ifndef WTREAD_VERSION
#define WTREAD_VERSION "0.0.0"
#endif

namespace core {

inline constexpr std::string_view kVersion = WTREAD_VERSION;
inline constexpr const char* kUserAgentDefault = "wtread/" WTREAD_VERSION;

inline constexpr std::string_view version() noexcept {
  return WTREAD_VERSION;
}

}  // namespace core
