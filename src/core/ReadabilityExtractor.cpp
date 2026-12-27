#include "ReadabilityExtractor.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <unistd.h>
#endif

#include "quickjs_impl.hpp"

namespace core {
namespace {

constexpr std::string_view kNotReaderableMarker = "__WTREAD_NOT_READERABLE__";

std::string jsValueToString(const qjs::Context& context, JSValueConst value) {
  if (JS_IsUndefined(value)) {
    return {};
  }
  JSContext* ctx = context.get();
  std::size_t length = 0;
  const char* text = JS_ToCStringLen(ctx, &length, value);
  if (text == nullptr) {
    qjs::Value ignored(context, JS_GetException(ctx));
    return {};
  }
  struct Guard {
    JSContext* ctx;
    const char* text;
    ~Guard() { JS_FreeCString(ctx, text); }
  } guard{ctx, text};
  return std::string(text, length);
}

std::string takeExceptionMessage(const qjs::Context& context) {
  JSContext* ctx = context.get();
  qjs::Value exception(context, JS_GetException(ctx));

  std::string message;
  if (JS_IsObject(exception.get())) {
    qjs::Value messageValue(
        context, JS_GetPropertyStr(ctx, exception.get(), "message"));
    if (JS_IsException(messageValue.get())) {
      qjs::Value ignored(context, JS_GetException(ctx));
    } else {
      message = jsValueToString(context, messageValue.get());
    }
  }
  if (message.empty()) {
    message = jsValueToString(context, exception.get());
  }

  if (JS_IsObject(exception.get())) {
    qjs::Value stackValue(
        context, JS_GetPropertyStr(ctx, exception.get(), "stack"));
    if (JS_IsException(stackValue.get())) {
      qjs::Value ignored(context, JS_GetException(ctx));
    } else {
      const std::string stack = jsValueToString(context, stackValue.get());
      if (!stack.empty()) {
        if (!message.empty()) {
          message += "\n";
        }
        message += stack;
      }
    }
  }

  if (message.empty()) {
    message = "JavaScript exception";
  }
  return message;
}

Result<qjs::Value> evalGlobalScript(const qjs::Context& context,
                                    std::string_view source,
                                    std::string_view filename) {
  JSContext* ctx = context.get();
  const std::string filenameOwned(filename);
  const char* sourceData = source.empty() ? "" : source.data();
  qjs::Value value(context, JS_Eval(ctx, sourceData, source.size(),
                                    filenameOwned.c_str(),
                                    JS_EVAL_TYPE_GLOBAL));
  if (JS_IsException(value.get())) {
    return Fail<qjs::Value>(makeError(
        ErrorCode::JsException,
        "failed to evaluate " + filenameOwned + ": " +
            takeExceptionMessage(context)));
  }
  return Ok(std::move(value));
}

Result<bool> globalFunctionExists(const qjs::Context& context,
                                  const char* name) {
  JSContext* ctx = context.get();
  qjs::Value global(context, JS_GetGlobalObject(ctx));
  if (JS_IsException(global.get())) {
    return Fail<bool>(
        makeError(ErrorCode::JsException, takeExceptionMessage(context)));
  }
  qjs::Value function(
      context, JS_GetPropertyStr(ctx, global.get(), name));
  if (JS_IsException(function.get())) {
    return Fail<bool>(
        makeError(ErrorCode::JsException, takeExceptionMessage(context)));
  }
  return Ok(JS_IsFunction(ctx, function.get()));
}

struct InterruptState {
  const std::atomic_bool* cancel = nullptr;
  std::chrono::steady_clock::time_point deadline =
      std::chrono::steady_clock::time_point::max();
  bool cancelled = false;
  bool timedOut = false;
};

int interruptHandler(JSContext*, void* opaque) noexcept {
  auto* state = static_cast<InterruptState*>(opaque);
  if (state == nullptr) {
    return 0;
  }
  if (state->cancel != nullptr &&
      state->cancel->load(std::memory_order_relaxed)) {
    state->cancelled = true;
    return 1;
  }
  if (std::chrono::steady_clock::now() >= state->deadline) {
    state->timedOut = true;
    return 1;
  }
  return 0;
}

struct InterruptHandlerReset {
  JSRuntime* runtime;
  ~InterruptHandlerReset() {
    if (runtime != nullptr) {
      JS_SetInterruptHandler(runtime, nullptr, nullptr);
    }
  }
};

struct JsGcGuard {
  JSRuntime* runtime;
  ~JsGcGuard() {
    if (runtime != nullptr) {
      JS_RunGC(runtime);
    }
  }
};

Result<qjs::Value> callAdapterValue(const qjs::Runtime& runtime,
                                      const qjs::Context& context,
                                      const char* functionName,
                                      std::string html,
                                      std::string_view url,
                                      std::string_view optionsJson,
                                      const std::atomic_bool* cancel,
                                      std::chrono::milliseconds timeout) {
  JSContext* ctx = context.get();
  if (ctx == nullptr || runtime.get() == nullptr) {
    return Fail<qjs::Value>(
        makeError(ErrorCode::JsRuntimeError, "QuickJS is not initialized"));
  }
  if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
    return Fail<qjs::Value>(
        makeError(ErrorCode::Cancelled, "extraction cancelled"));
  }

  qjs::Value global(context, JS_GetGlobalObject(ctx));
  if (JS_IsException(global.get())) {
    return Fail<qjs::Value>(makeError(ErrorCode::JsException,
                                      takeExceptionMessage(context)));
  }
  qjs::Value function(
      context, JS_GetPropertyStr(ctx, global.get(), functionName));
  if (JS_IsException(function.get())) {
    return Fail<qjs::Value>(makeError(ErrorCode::JsException,
                                      takeExceptionMessage(context)));
  }
  if (!JS_IsFunction(ctx, function.get())) {
    return Fail<qjs::Value>(makeError(
        ErrorCode::JsException, std::string(functionName) + " is not a function"));
  }

  auto makeArg = [&](std::string_view text) -> Result<qjs::Value> {
    const char* data = text.empty() ? "" : text.data();
    qjs::Value value(context, JS_NewStringLen(ctx, data, text.size()));
    if (JS_IsException(value.get())) {
      return Fail<qjs::Value>(makeError(ErrorCode::JsException,
                                        takeExceptionMessage(context)));
    }
    return Ok(std::move(value));
  };

  auto htmlValue = makeArg(html);
  if (!htmlValue) {
    return Fail<qjs::Value>(std::move(*htmlValue.error));
  }
  // JS 字符串已经拿到副本，立即释放 C++ 侧的 HTML。
  std::string().swap(html);

  auto urlValue = makeArg(url);
  if (!urlValue) {
    return Fail<qjs::Value>(std::move(*urlValue.error));
  }
  auto optionsValue = makeArg(optionsJson);
  if (!optionsValue) {
    return Fail<qjs::Value>(std::move(*optionsValue.error));
  }

  InterruptState interrupt;
  interrupt.cancel = cancel;
  if (timeout > std::chrono::milliseconds::zero()) {
    interrupt.deadline = std::chrono::steady_clock::now() + timeout;
  }
  JS_SetInterruptHandler(runtime.get(), &interruptHandler, &interrupt);
  InterruptHandlerReset interruptReset{runtime.get()};

  JSValue argv[3] = {htmlValue.value->get(), urlValue.value->get(),
                     optionsValue.value->get()};
  qjs::Value result(
      context, JS_Call(ctx, function.get(), JS_UNDEFINED, 3, argv));
  if (JS_IsException(result.get())) {
    if (interrupt.cancelled) {
      return Fail<qjs::Value>(
          makeError(ErrorCode::Cancelled, "extraction cancelled"));
    }
    if (interrupt.timedOut) {
      return Fail<qjs::Value>(makeError(
          ErrorCode::JsRuntimeError,
          "JavaScript execution timed out after " +
              std::to_string(timeout.count()) + " ms"));
    }
    std::string message = takeExceptionMessage(context);
    if (message.find(kNotReaderableMarker) != std::string::npos) {
      return Fail<qjs::Value>(makeError(
          ErrorCode::ReadabilityFailed, "page is not readerable"));
    }
    return Fail<qjs::Value>(
        makeError(ErrorCode::JsException, std::move(message)));
  }
  return Ok(std::move(result));
}

Result<std::string> readFile(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return Fail<std::string>(makeError(
        ErrorCode::JsRuntimeError,
        "failed to open JS asset: " + path.string()));
  }
  std::string content((std::istreambuf_iterator<char>(input)),
                      std::istreambuf_iterator<char>());
  if (input.bad()) {
    return Fail<std::string>(makeError(
        ErrorCode::JsRuntimeError,
        "failed to read JS asset: " + path.string()));
  }
  return Ok(std::move(content));
}

bool hasJsAssets(const std::filesystem::path& dir) {
  std::error_code ec;
  const bool hasParser =
      std::filesystem::is_regular_file(dir / "JSDOMParser.js", ec);
  ec.clear();
  const bool hasReadability =
      std::filesystem::is_regular_file(dir / "Readability.js", ec);
  ec.clear();
  const bool hasAdapter =
      std::filesystem::is_regular_file(dir / "wtread_adapter.js", ec);
  return hasParser && hasReadability && hasAdapter;
}

std::filesystem::path executablePath() {
#if defined(__linux__)
  std::array<char, 4096> buffer{};
  const ssize_t length =
      ::readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
  if (length > 0) {
    buffer[static_cast<std::size_t>(length)] = '\0';
    return std::filesystem::path(buffer.data());
  }
#endif
  return {};
}

}  // namespace

struct ReadabilityExtractor::Impl {
  qjs::Runtime runtime;
  qjs::Context context;

  explicit Impl(std::size_t memoryLimitBytes) : runtime(), context(runtime) {
    // 本 fork 的 JS_DEFAULT_STACK_SIZE 是 1 MiB；Debug 构建下解析嵌套 HTML 时容易溢出。
    JS_SetMaxStackSize(runtime.get(), 2u * 1024u * 1024u);
    if (memoryLimitBytes > 0) {
      JS_SetMemoryLimit(runtime.get(), memoryLimitBytes);
    }
  }
};

Result<std::filesystem::path> locateJsDir(const std::string& explicitDir) {
  if (!explicitDir.empty()) {
    const std::filesystem::path explicitPath(explicitDir);
    if (hasJsAssets(explicitPath)) {
      return Ok(explicitPath.lexically_normal());
    }
    return Fail<std::filesystem::path>(makeError(
        ErrorCode::JsRuntimeError,
        "JS directory does not contain JSDOMParser.js, Readability.js and "
        "wtread_adapter.js: " +
            explicitPath.string()));
  }

  std::vector<std::filesystem::path> candidates;
  auto addCandidate = [&](const std::filesystem::path& path) {
    if (!path.empty()) {
      candidates.push_back(path);
    }
  };

  if (const char* env = std::getenv("WTREAD_JS_DIR");
      env != nullptr && env[0] != '\0') {
    addCandidate(std::filesystem::path(env));
  }

  // 默认运行时查找顺序：
  //   ./ -> <exe>/../share/wtread/js -> /usr/share/wtread/js
  //   -> ~/.local/share/wtread/js
  std::error_code ec;
  const std::filesystem::path cwd = std::filesystem::current_path(ec);
  if (!ec) {
    addCandidate(cwd);
  }

  const std::filesystem::path exePath = executablePath();
  if (!exePath.empty()) {
    addCandidate(exePath.parent_path() / ".." / "share" / "wtread" / "js");
  }

  addCandidate(std::filesystem::path("/usr/share/wtread/js"));

  if (const char* home = std::getenv("HOME");
      home != nullptr && home[0] != '\0') {
    addCandidate(std::filesystem::path(home) / ".local" / "share" / "wtread" /
                 "js");
  }

#ifdef WTREAD_READABILITY_DIR
  addCandidate(std::filesystem::path(WTREAD_READABILITY_DIR));
#endif

  std::string tried;
  for (const auto& candidate : candidates) {
    if (!tried.empty()) {
      tried += ", ";
    }
    tried += candidate.lexically_normal().string();
    if (hasJsAssets(candidate)) {
      return Ok(candidate.lexically_normal());
    }
  }

  if (tried.empty()) {
    tried = "(none)";
  }
  return Fail<std::filesystem::path>(makeError(
      ErrorCode::JsRuntimeError,
      "cannot locate readability JS directory; tried: " + tried));
}

Result<JsAssets> loadJsAssets(const std::filesystem::path& jsDir) {
  auto parser = readFile(jsDir / "JSDOMParser.js");
  if (!parser) {
    return Fail<JsAssets>(std::move(*parser.error));
  }
  auto readability = readFile(jsDir / "Readability.js");
  if (!readability) {
    return Fail<JsAssets>(std::move(*readability.error));
  }
  auto adapter = readFile(jsDir / "wtread_adapter.js");
  if (!adapter) {
    return Fail<JsAssets>(std::move(*adapter.error));
  }

  JsAssets assets;
  assets.jsdomParserSource = std::move(*parser.value);
  assets.readabilitySource = std::move(*readability.value);
  assets.adapterSource = std::move(*adapter.value);
  return Ok(std::move(assets));
}

ReadabilityExtractor::ReadabilityExtractor(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

ReadabilityExtractor::~ReadabilityExtractor() = default;
ReadabilityExtractor::ReadabilityExtractor(ReadabilityExtractor&&) noexcept =
    default;
ReadabilityExtractor& ReadabilityExtractor::operator=(
    ReadabilityExtractor&&) noexcept = default;

Result<std::unique_ptr<ReadabilityExtractor>> ReadabilityExtractor::create(
    const JsAssets& assets,
    std::size_t memoryLimitBytes) {
  try {
    auto impl = std::make_unique<Impl>(memoryLimitBytes);

    struct ScriptRef {
      const std::string* source;
      const char* filename;
    };
    const ScriptRef scripts[] = {
        {&assets.jsdomParserSource, "JSDOMParser.js"},
        {&assets.readabilitySource, "Readability.js"},
        {&assets.adapterSource, "wtread_adapter.js"},
    };
    for (const auto& script : scripts) {
      auto result =
          evalGlobalScript(impl->context, *script.source, script.filename);
      if (!result) {
        return Fail<std::unique_ptr<ReadabilityExtractor>>(
            std::move(*result.error));
      }
    }

    for (const char* functionName :
         {"__wtread_extract", "__wtread_is_probably_readerable"}) {
      auto hasFunction =
          globalFunctionExists(impl->context, functionName);
      if (!hasFunction) {
        return Fail<std::unique_ptr<ReadabilityExtractor>>(
            std::move(*hasFunction.error));
      }
      if (!*hasFunction.value) {
        return Fail<std::unique_ptr<ReadabilityExtractor>>(makeError(
            ErrorCode::JsException,
            std::string("wtread_adapter.js did not define ") + functionName));
      }
    }

    return Ok(std::unique_ptr<ReadabilityExtractor>(
        new ReadabilityExtractor(std::move(impl))));
  } catch (const std::exception& e) {
    return Fail<std::unique_ptr<ReadabilityExtractor>>(makeError(
        ErrorCode::JsRuntimeError,
        std::string("failed to initialize QuickJS extractor: ") + e.what()));
  } catch (...) {
    return Fail<std::unique_ptr<ReadabilityExtractor>>(makeError(
        ErrorCode::JsRuntimeError,
        "failed to initialize QuickJS extractor: unknown error"));
  }
}

Result<std::string> ReadabilityExtractor::extractJson(
    std::string html,
    std::string_view url,
    const ExtractOptions& options,
    const std::atomic_bool* cancel,
    std::chrono::milliseconds timeout) {
  try {
    if (!impl_) {
      return Fail<std::string>(makeError(
          ErrorCode::JsRuntimeError, "ReadabilityExtractor is not initialized"));
    }
    if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
      return Fail<std::string>(
          makeError(ErrorCode::Cancelled, "extraction cancelled"));
    }

    const nlohmann::json optionsJson = {
        {"charThreshold", options.charThreshold},
        {"maxElemsToParse", options.maxElemsToParse},
        {"keepClasses", options.keepClasses},
        {"disableJSONLD", options.disableJsonLd},
        {"debug", options.debug},
    };
    const std::string optionsText = optionsJson.dump();

    JsGcGuard gc{impl_->runtime.get()};
    auto result = callAdapterValue(
        impl_->runtime, impl_->context, "__wtread_extract", std::move(html),
        url, optionsText, cancel, timeout);
    if (!result) {
      return Fail<std::string>(std::move(*result.error));
    }

    JSContext* ctx = impl_->context.get();
    if (!JS_IsString(result.value->get())) {
      return Fail<std::string>(makeError(
          ErrorCode::JsException,
          "__wtread_extract did not return a JSON string"));
    }
    std::size_t length = 0;
    const char* text = JS_ToCStringLen(ctx, &length, result.value->get());
    if (text == nullptr) {
      return Fail<std::string>(makeError(ErrorCode::JsException,
                                         takeExceptionMessage(impl_->context)));
    }
    struct CStringGuard {
      JSContext* ctx;
      const char* text;
      ~CStringGuard() { JS_FreeCString(ctx, text); }
    } guard{ctx, text};
    return Ok(std::string(text, length));
  } catch (const std::exception& e) {
    return Fail<std::string>(makeError(
        ErrorCode::Internal,
        std::string("unexpected exception during JS extraction: ") + e.what()));
  } catch (...) {
    return Fail<std::string>(makeError(
        ErrorCode::Internal, "unexpected unknown exception during JS extraction"));
  }
}

Result<bool> ReadabilityExtractor::isProbablyReaderable(
    std::string html,
    std::string_view url,
    const std::atomic_bool* cancel,
    std::chrono::milliseconds timeout) {
  try {
    if (!impl_) {
      return Fail<bool>(makeError(
          ErrorCode::JsRuntimeError, "ReadabilityExtractor is not initialized"));
    }
    if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
      return Fail<bool>(
          makeError(ErrorCode::Cancelled, "extraction cancelled"));
    }

    const std::string optionsText = "{}";
    JsGcGuard gc{impl_->runtime.get()};
    auto result = callAdapterValue(
        impl_->runtime, impl_->context, "__wtread_is_probably_readerable",
        std::move(html), url, optionsText, cancel, timeout);
    if (!result) {
      return Fail<bool>(std::move(*result.error));
    }

    JSContext* ctx = impl_->context.get();
    const int value = JS_ToBool(ctx, result.value->get());
    if (value < 0) {
      return Fail<bool>(makeError(ErrorCode::JsException,
                                  takeExceptionMessage(impl_->context)));
    }
    return Ok(value != 0);
  } catch (const std::exception& e) {
    return Fail<bool>(makeError(
        ErrorCode::Internal,
        std::string("unexpected exception during JS readability check: ") +
            e.what()));
  } catch (...) {
    return Fail<bool>(makeError(
        ErrorCode::Internal,
        "unexpected unknown exception during JS readability check"));
  }
}

}  // namespace core
