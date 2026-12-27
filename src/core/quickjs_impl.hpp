#pragma once

#include <quickjs.h>

#include <memory>
#include <stdexcept>
#include <utility>

namespace core::qjs {

namespace detail {

struct RuntimeState {
  JSRuntime* rt = nullptr;

  RuntimeState() = default;
  RuntimeState(const RuntimeState&) = delete;
  RuntimeState& operator=(const RuntimeState&) = delete;

  ~RuntimeState() {
    if (rt != nullptr) {
      JS_FreeRuntime(rt);
    }
  }
};

struct ContextState {
  std::shared_ptr<RuntimeState> runtime;
  JSContext* ctx = nullptr;

  ContextState() = default;
  ContextState(const ContextState&) = delete;
  ContextState& operator=(const ContextState&) = delete;

  ~ContextState() {
    if (ctx != nullptr) {
      JS_FreeContext(ctx);
    }
  }
};

}  // namespace detail

// RAII 封装 JSRuntime*：构造时 JS_NewRuntime，最后一个引用释放时 JS_FreeRuntime。
class Runtime {
 public:
  Runtime() : state_(std::make_shared<detail::RuntimeState>()) {
    state_->rt = JS_NewRuntime();
    if (state_->rt == nullptr) {
      throw std::runtime_error("JS_NewRuntime failed");
    }
  }

  ~Runtime() = default;

  Runtime(Runtime&&) noexcept = default;
  Runtime& operator=(Runtime&&) noexcept = default;

  Runtime(const Runtime&) = delete;
  Runtime& operator=(const Runtime&) = delete;

  JSRuntime* get() const noexcept { return state_ ? state_->rt : nullptr; }

 private:
  std::shared_ptr<detail::RuntimeState> state_;

  friend class Context;
};

// RAII 封装 JSContext*：构造时 JS_NewContext，最后一个引用释放时 JS_FreeContext。
// 内部持有 Runtime 的共享所有权，因此 Context 可以比 Runtime 包装对象活得更久。
class Context {
 public:
  explicit Context(const Runtime& runtime) {
    JSRuntime* rt = runtime.get();
    if (rt == nullptr) {
      throw std::logic_error("qjs::Context requires a valid Runtime");
    }

    auto state = std::make_shared<detail::ContextState>();
    state->ctx = JS_NewContext(rt);
    if (state->ctx == nullptr) {
      throw std::runtime_error("JS_NewContext failed");
    }
    state->runtime = runtime.state_;
    state_ = std::move(state);
  }

  ~Context() = default;

  Context(Context&&) noexcept = default;
  Context& operator=(Context&&) noexcept = default;

  Context(const Context&) = delete;
  Context& operator=(const Context&) = delete;

  JSContext* get() const noexcept { return state_ ? state_->ctx : nullptr; }

 private:
  std::shared_ptr<detail::ContextState> state_;

  friend class Value;
};

// RAII 封装拥有的 JSValue：析构时 JS_FreeValue。
// 构造时接管 value 的所有权；get() 返回借用值，不要对它调用 JS_FreeValue。
// 内部持有 Context 的共享所有权，因此 Value 可以比 Context 包装对象活得更久。
class Value {
 public:
  Value() noexcept = default;

  Value(const Context& context, JSValue value) noexcept
      : state_(context.state_), value_(value) {}

  ~Value() { reset(); }

  Value(Value&& other) noexcept
      : state_(std::move(other.state_)), value_(other.value_) {
    other.value_ = JS_UNDEFINED;
  }

  Value& operator=(Value&& other) noexcept {
    if (this != &other) {
      reset();
      state_ = std::move(other.state_);
      value_ = other.value_;
      other.value_ = JS_UNDEFINED;
    }
    return *this;
  }

  Value(const Value&) = delete;
  Value& operator=(const Value&) = delete;

  bool valid() const noexcept { return static_cast<bool>(state_); }

  // 借用值，所有权仍归 Value。
  JSValue get() const noexcept { return value_; }

  void reset() noexcept {
    if (state_) {
      JS_FreeValue(state_->ctx, value_);
      value_ = JS_UNDEFINED;
      state_.reset();
    }
  }

 private:
  std::shared_ptr<detail::ContextState> state_;
  JSValue value_ = JS_UNDEFINED;
};

}  // namespace core::qjs
