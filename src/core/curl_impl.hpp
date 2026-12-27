#pragma once

#include <curl/curl.h>

#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

namespace core::curl {

// 进程级 libcurl 初始化。首次 acquire() 时调用 curl_global_init，
// 程序退出时由静态对象调用 curl_global_cleanup。
class Global {
 public:
  static std::shared_ptr<const Global> acquire() {
    static const std::shared_ptr<const Global> instance = create();
    return instance;
  }

  Global(const Global&) = delete;
  Global& operator=(const Global&) = delete;

  ~Global() { curl_global_cleanup(); }

 private:
  Global() = default;

  static std::shared_ptr<const Global> create() {
    const CURLcode rc = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (rc != CURLE_OK) {
      throw std::runtime_error(std::string("curl_global_init failed: ") +
                               curl_easy_strerror(rc));
    }
    return std::shared_ptr<const Global>(new Global());
  }
};

// RAII 封装 CURL*：构造时 curl_easy_init，析构时 curl_easy_cleanup。
// 不可拷贝；可移动。通过 get() 取得裸句柄设置选项，但不要手动 cleanup。
class Easy {
 public:
  Easy() : global_(Global::acquire()) {
    handle_ = curl_easy_init();
    if (handle_ == nullptr) {
      throw std::runtime_error("curl_easy_init failed");
    }
  }

  ~Easy() { reset(); }

  Easy(Easy&& other) noexcept
      : handle_(std::exchange(other.handle_, nullptr)),
        global_(std::move(other.global_)) {}

  Easy& operator=(Easy&& other) noexcept {
    if (this != &other) {
      reset();
      handle_ = std::exchange(other.handle_, nullptr);
      global_ = std::move(other.global_);
    }
    return *this;
  }

  Easy(const Easy&) = delete;
  Easy& operator=(const Easy&) = delete;

  CURL* get() const noexcept { return handle_; }

  explicit operator bool() const noexcept { return handle_ != nullptr; }

  void reset() noexcept {
    if (handle_ != nullptr) {
      curl_easy_cleanup(handle_);
      handle_ = nullptr;
    }
    global_.reset();
  }

 private:
  CURL* handle_ = nullptr;
  std::shared_ptr<const Global> global_;
};

}  // namespace core::curl
