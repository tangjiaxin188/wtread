#include "ReaderService.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>

#include "HttpFetcher.hpp"
#include "TextDecode.hpp"
#include "curl_impl.hpp"

#if !defined(_WIN32)
#include <pthread.h>
#endif

namespace core {
namespace {

#if !defined(_WIN32)
// musl 的默认线程栈只有 128 KiB；QuickJS 的栈上限设置为 2 MiB，
// 如果直接使用 std::thread，实际线程栈会先溢出。这里用 pthread 显式分配更大的栈。
class WorkerThread {
 public:
  using Entry = void (*)(void*);

  WorkerThread() = default;
  ~WorkerThread() {
    if (!joinable_) {
      return;
    }
    if (isCurrentThread()) {
      pthread_detach(thread_);
    } else {
      pthread_join(thread_, nullptr);
    }
    joinable_ = false;
  }
  WorkerThread(const WorkerThread&) = delete;
  WorkerThread& operator=(const WorkerThread&) = delete;

  void start(Entry entry, void* arg) {
    entry_ = entry;
    arg_ = arg;
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (rc != 0) {
      throw std::runtime_error("pthread_attr_init failed: " +
                               std::string(std::strerror(rc)));
    }
    const std::size_t candidates[] = {
        8u * 1024u * 1024u,
        4u * 1024u * 1024u,
        1u * 1024u * 1024u,
    };
    bool stackConfigured = false;
    for (std::size_t size : candidates) {
      if (pthread_attr_setstacksize(&attr, size) == 0) {
        stackConfigured = true;
        break;
      }
    }
    if (!stackConfigured) {
      pthread_attr_destroy(&attr);
      throw std::runtime_error("pthread_attr_setstacksize failed");
    }
    rc = pthread_create(&thread_, &attr, &WorkerThread::trampoline, this);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
      throw std::runtime_error("pthread_create failed: " +
                               std::string(std::strerror(rc)));
    }
    joinable_ = true;
  }

  bool joinable() const noexcept { return joinable_; }

  bool isCurrentThread() const noexcept {
    return joinable_ && pthread_equal(thread_, pthread_self()) != 0;
  }

  void join() noexcept {
    if (joinable_) {
      pthread_join(thread_, nullptr);
      joinable_ = false;
    }
  }

 private:
  static void* trampoline(void* opaque) {
    auto* self = static_cast<WorkerThread*>(opaque);
    if (self->entry_ != nullptr) {
      self->entry_(self->arg_);
    }
    return nullptr;
  }

  pthread_t thread_{};
  Entry entry_ = nullptr;
  void* arg_ = nullptr;
  bool joinable_ = false;
};
#else
class WorkerThread {
 public:
  using Entry = void (*)(void*);

  ~WorkerThread() {
    if (thread_.joinable()) {
      if (thread_.get_id() == std::this_thread::get_id()) {
        thread_.detach();
      } else {
        thread_.join();
      }
    }
  }
  WorkerThread(const WorkerThread&) = delete;
  WorkerThread& operator=(const WorkerThread&) = delete;

  void start(Entry entry, void* arg) {
    thread_ = std::thread([entry, arg] {
      if (entry != nullptr) {
        entry(arg);
      }
    });
  }

  bool joinable() const noexcept { return thread_.joinable(); }
  bool isCurrentThread() const noexcept {
    return thread_.joinable() && thread_.get_id() == std::this_thread::get_id();
  }
  void join() noexcept {
    if (thread_.joinable()) {
      thread_.join();
    }
  }

 private:
  std::thread thread_;
};
#endif

class ProgressEmitter {
 public:
  explicit ProgressEmitter(ProgressCallback callback)
      : callback_(std::move(callback)) {}

  void emit(LoadStage stage,
            std::size_t bytesReceived = 0,
            std::size_t bytesTotal = 0,
            std::string message = {}) {
    if (!callback_) {
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (stage == lastStage_ && now - lastEmit_ < std::chrono::milliseconds(100)) {
      return;
    }
    lastStage_ = stage;
    lastEmit_ = now;
    try {
      callback_(LoadProgress{stage, bytesReceived, bytesTotal, std::move(message)});
    } catch (...) {
      // 进度回调异常不影响加载流程。
    }
  }

 private:
  ProgressCallback callback_;
  LoadStage lastStage_ = LoadStage::Idle;
  std::chrono::steady_clock::time_point lastEmit_{};
};

void pruneArticle(Article& article) {
  if (article.blocks.empty() && !article.textContent.empty()) {
    ContentBlock fallback;
    fallback.type = BlockType::Paragraph;
    fallback.text = std::move(article.textContent);
    article.blocks.push_back(std::move(fallback));
  }
  std::string().swap(article.contentHtml);
  std::string().swap(article.textContent);
}

struct DecodedPage {
  std::string finalUrl;
  std::string html;
};

Result<DecodedPage> fetchAndDecode(const CoreConfig& config,
                                   std::string_view url,
                                   ProgressEmitter& emit,
                                   const std::atomic_bool* cancel) {
  if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
    return Fail<DecodedPage>(
        makeError(ErrorCode::Cancelled, "request cancelled"));
  }

  auto normalized = normalizeUrl(url);
  if (!normalized) {
    return Fail<DecodedPage>(std::move(*normalized.error));
  }

  emit.emit(LoadStage::Fetching);
  FetchOptions fetchOptions;
  fetchOptions.url = *normalized.value;
  fetchOptions.connectTimeoutMs = config.connectTimeoutMs;
  fetchOptions.timeoutMs = config.requestTimeoutMs;
  fetchOptions.maxBytes = config.maxHtmlBytes;
  fetchOptions.userAgent = config.userAgent;

  std::string finalUrl;
  std::string charset;
  std::string rawBody;
  {
    HttpFetcher fetcher;
    auto fetched = fetcher.fetch(
        fetchOptions, cancel,
        [&emit](std::size_t received, std::size_t total) {
          emit.emit(LoadStage::Fetching, received, total);
        });
    if (!fetched) {
      return Fail<DecodedPage>(std::move(*fetched.error));
    }
    finalUrl = std::move(fetched.value->finalUrl);
    charset = std::move(fetched.value->charset);
    rawBody = std::move(fetched.value->body);
  }

  if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
    return Fail<DecodedPage>(
        makeError(ErrorCode::Cancelled, "request cancelled"));
  }

  emit.emit(LoadStage::Decoding);
  auto decoded = decodeHtmlToUtf8(std::move(rawBody), charset);
  std::string().swap(rawBody);
  if (!decoded) {
    return Fail<DecodedPage>(std::move(*decoded.error));
  }

  DecodedPage page;
  page.finalUrl = std::move(finalUrl);
  page.html = std::move(*decoded.value);
  decoded.value.reset();
  return Ok(std::move(page));
}

Result<Article> runPipelineStages(const CoreConfig& config,
                                  const JsAssets& assets,
                                  std::string_view url,
                                  ProgressEmitter& emit,
                                  const std::atomic_bool* cancel) {
  auto pageResult = fetchAndDecode(config, url, emit, cancel);
  if (!pageResult) {
    return Fail<Article>(std::move(*pageResult.error));
  }
  std::string finalUrl = std::move(pageResult.value->finalUrl);
  std::string html = std::move(pageResult.value->html);
  pageResult.value.reset();

  if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
    return Fail<Article>(
        makeError(ErrorCode::Cancelled, "request cancelled"));
  }

  emit.emit(LoadStage::Extracting);
  std::string json;
  {
    auto extractorResult = ReadabilityExtractor::create(
        assets, config.quickjsMemoryLimitBytes);
    if (!extractorResult) {
      return Fail<Article>(std::move(*extractorResult.error));
    }
    auto extractor = std::move(*extractorResult.value);
    auto jsonResult = extractor->extractJson(
        std::move(html), finalUrl, config.readability, cancel,
        std::chrono::milliseconds(config.extractionTimeoutMs));
    std::string().swap(html);
    if (!jsonResult) {
      return Fail<Article>(std::move(*jsonResult.error));
    }
    json = std::move(*jsonResult.value);
  }

  if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
    return Fail<Article>(
        makeError(ErrorCode::Cancelled, "request cancelled"));
  }

  emit.emit(LoadStage::Parsing);
  auto articleResult = parseArticleJson(std::move(json), finalUrl);
  if (!articleResult) {
    return Fail<Article>(std::move(*articleResult.error));
  }

  Article article = std::move(*articleResult.value);
  pruneArticle(article);
  return Ok(std::move(article));
}

Result<bool> runReaderableCheck(const CoreConfig& config,
                                const JsAssets& assets,
                                std::string_view url,
                                ProgressEmitter& emit,
                                const std::atomic_bool* cancel) {
  auto pageResult = fetchAndDecode(config, url, emit, cancel);
  if (!pageResult) {
    return Fail<bool>(std::move(*pageResult.error));
  }
  std::string finalUrl = std::move(pageResult.value->finalUrl);
  std::string html = std::move(pageResult.value->html);
  pageResult.value.reset();

  if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
    return Fail<bool>(makeError(ErrorCode::Cancelled, "request cancelled"));
  }

  emit.emit(LoadStage::Checking);
  auto extractorResult =
      ReadabilityExtractor::create(assets, config.quickjsMemoryLimitBytes);
  if (!extractorResult) {
    return Fail<bool>(std::move(*extractorResult.error));
  }
  auto extractor = std::move(*extractorResult.value);
  auto checked = extractor->isProbablyReaderable(
      std::move(html), finalUrl, cancel,
      std::chrono::milliseconds(config.extractionTimeoutMs));
  std::string().swap(html);
  if (!checked) {
    return Fail<bool>(std::move(*checked.error));
  }
  return Ok(*checked.value);
}

Result<Article> executePipeline(const CoreConfig& config,
                                const JsAssets& assets,
                                std::string_view url,
                                const ProgressCallback& progress,
                                const std::atomic_bool* cancel) {
  ProgressEmitter emit(progress);
  Result<Article> result =
      runPipelineStages(config, assets, url, emit, cancel);
  if (result) {
    emit.emit(LoadStage::Done);
  } else {
    emit.emit(LoadStage::Failed, 0, 0, result.error->message);
  }
  return result;
}

using Json = nlohmann::json;

std::string configField(const std::string& prefix, const char* key) {
  return prefix.empty() ? std::string(key) : prefix + "." + key;
}

Error configFieldError(const std::filesystem::path& path,
                       const std::string& field,
                       const char* expected) {
  return makeError(ErrorCode::JsonError,
                   path.string() + ": " + field + " must be " + expected);
}

std::optional<long long> configInt64(const Json& value) {
  if (value.is_number_unsigned()) {
    const unsigned long long unsignedValue =
        value.get<unsigned long long>();
    if (unsignedValue >
        static_cast<unsigned long long>(
            std::numeric_limits<long long>::max())) {
      return std::nullopt;
    }
    return static_cast<long long>(unsignedValue);
  }
  if (value.is_number_integer()) {
    return value.get<long long>();
  }
  return std::nullopt;
}

std::optional<Error> readStringField(const Json& object,
                                     const char* key,
                                     const std::string& prefix,
                                     const std::filesystem::path& path,
                                     std::string& target) {
  const auto it = object.find(key);
  if (it == object.end() || it->is_null()) {
    return std::nullopt;
  }
  if (!it->is_string()) {
    return configFieldError(path, configField(prefix, key), "a string");
  }
  target = it->get<std::string>();
  return std::nullopt;
}

std::optional<Error> readBoolField(const Json& object,
                                   const char* key,
                                   const std::string& prefix,
                                   const std::filesystem::path& path,
                                   bool& target) {
  const auto it = object.find(key);
  if (it == object.end() || it->is_null()) {
    return std::nullopt;
  }
  if (!it->is_boolean()) {
    return configFieldError(path, configField(prefix, key),
                            "a boolean");
  }
  target = it->get<bool>();
  return std::nullopt;
}

std::optional<Error> readLongField(const Json& object,
                                   const char* key,
                                   const std::string& prefix,
                                   const std::filesystem::path& path,
                                   long& target) {
  const auto it = object.find(key);
  if (it == object.end() || it->is_null()) {
    return std::nullopt;
  }
  const auto value = configInt64(*it);
  if (!value) {
    return configFieldError(path, configField(prefix, key),
                            "an integer");
  }
  if (*value < std::numeric_limits<long>::min() ||
      *value > std::numeric_limits<long>::max()) {
    return configFieldError(path, configField(prefix, key),
                            "within long range");
  }
  target = static_cast<long>(*value);
  return std::nullopt;
}

std::optional<Error> readIntField(const Json& object,
                                  const char* key,
                                  const std::string& prefix,
                                  const std::filesystem::path& path,
                                  int& target) {
  const auto it = object.find(key);
  if (it == object.end() || it->is_null()) {
    return std::nullopt;
  }
  const auto value = configInt64(*it);
  if (!value) {
    return configFieldError(path, configField(prefix, key),
                            "an integer");
  }
  if (*value < std::numeric_limits<int>::min() ||
      *value > std::numeric_limits<int>::max()) {
    return configFieldError(path, configField(prefix, key),
                            "within int range");
  }
  target = static_cast<int>(*value);
  return std::nullopt;
}

std::optional<Error> readSizeField(const Json& object,
                                   const char* key,
                                   const std::string& prefix,
                                   const std::filesystem::path& path,
                                   std::size_t& target) {
  const auto it = object.find(key);
  if (it == object.end() || it->is_null()) {
    return std::nullopt;
  }
  const auto value = configInt64(*it);
  if (!value) {
    return configFieldError(path, configField(prefix, key),
                            "a non-negative integer");
  }
  if (*value < 0) {
    return configFieldError(path, configField(prefix, key),
                            "a non-negative integer");
  }
  const auto unsignedValue = static_cast<unsigned long long>(*value);
  if (unsignedValue >
      static_cast<unsigned long long>(
          std::numeric_limits<std::size_t>::max())) {
    return configFieldError(path, configField(prefix, key),
                            "within size_t range");
  }
  target = static_cast<std::size_t>(unsignedValue);
  return std::nullopt;
}

Status applyConfigJson(CoreConfig& config,
                       const Json& root,
                       const std::filesystem::path& path) {
  if (!root.is_object()) {
    return Status{makeError(
        ErrorCode::JsonError,
        path.string() + ": top-level value must be an object")};
  }

  if (auto err = readStringField(root, "jsDir", "", path, config.jsDir)) {
    return Status{std::move(*err)};
  }
  if (auto err =
          readStringField(root, "userAgent", "", path, config.userAgent)) {
    return Status{std::move(*err)};
  }
  if (auto err = readLongField(root, "connectTimeoutMs", "", path,
                               config.connectTimeoutMs)) {
    return Status{std::move(*err)};
  }
  if (auto err = readLongField(root, "requestTimeoutMs", "", path,
                               config.requestTimeoutMs)) {
    return Status{std::move(*err)};
  }
  if (auto err = readLongField(root, "extractionTimeoutMs", "", path,
                               config.extractionTimeoutMs)) {
    return Status{std::move(*err)};
  }
  if (auto err = readSizeField(root, "maxHtmlBytes", "", path,
                               config.maxHtmlBytes)) {
    return Status{std::move(*err)};
  }
  if (auto err = readSizeField(root, "quickjsMemoryLimitBytes", "", path,
                               config.quickjsMemoryLimitBytes)) {
    return Status{std::move(*err)};
  }

  const auto readabilityIt = root.find("readability");
  if (readabilityIt != root.end() && !readabilityIt->is_null()) {
    if (!readabilityIt->is_object()) {
      return Status{makeError(
          ErrorCode::JsonError,
          path.string() + ": readability must be an object")};
    }
    const Json& readability = *readabilityIt;
    if (auto err = readIntField(readability, "charThreshold", "readability",
                                path, config.readability.charThreshold)) {
      return Status{std::move(*err)};
    }
    if (auto err =
            readIntField(readability, "maxElemsToParse", "readability",
                         path, config.readability.maxElemsToParse)) {
      return Status{std::move(*err)};
    }
    if (auto err = readBoolField(readability, "keepClasses", "readability",
                                 path, config.readability.keepClasses)) {
      return Status{std::move(*err)};
    }
    if (auto err = readBoolField(readability, "disableJsonLd", "readability",
                                 path, config.readability.disableJsonLd)) {
      return Status{std::move(*err)};
    }
    if (auto err = readBoolField(readability, "debug", "readability", path,
                                 config.readability.debug)) {
      return Status{std::move(*err)};
    }
  }

  return Status{};
}

Status applyConfigFile(CoreConfig& config,
                       const std::filesystem::path& path) {
  std::error_code ec;
  const bool exists = std::filesystem::exists(path, ec);
  if (ec) {
    return Status{makeError(
        ErrorCode::JsonError,
        "failed to check config file " + path.string() + ": " + ec.message())};
  }
  if (!exists) {
    return Status{};
  }

  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return Status{makeError(
        ErrorCode::JsonError,
        "failed to open config file: " + path.string())};
  }
  std::string text((std::istreambuf_iterator<char>(input)),
                   std::istreambuf_iterator<char>());
  if (input.bad()) {
    return Status{makeError(
        ErrorCode::JsonError,
        "failed to read config file: " + path.string())};
  }

  const Json root = Json::parse(text.begin(), text.end(), nullptr,
                                /*allow_exceptions=*/false);
  if (root.is_discarded()) {
    return Status{makeError(
        ErrorCode::JsonError, path.string() + ": invalid JSON")};
  }
  return applyConfigJson(config, root, path);
}

}  // namespace

struct ReaderService::Impl {
  struct Job {
    LoadId id = 0;
    std::string url;
    LoadCallback onDone;
    AsyncProgressCallback onProgress;
    std::shared_ptr<std::atomic_bool> cancel;
  };

  CoreConfig config;
  JsAssets assets;

  std::mutex mutex;
  std::condition_variable cv;
  std::deque<Job> queue;
  std::unordered_map<LoadId, std::shared_ptr<std::atomic_bool>> cancels;
  WorkerThread worker;
  std::atomic<LoadId> nextId{1};
  std::atomic<bool> stopping{false};
  bool busy = false;

  ~Impl() { shutdown(); }

  static void workerEntry(void* opaque) {
    try {
      static_cast<Impl*>(opaque)->workerLoop();
    } catch (...) {
      // workerLoop 内部已有异常转换；这里兜底避免异常逃出线程导致 terminate。
    }
  }

  void start() { worker.start(&Impl::workerEntry, this); }

  void workerLoop();
  void executeJob(Job job);
  void shutdown();
};

void ReaderService::Impl::workerLoop() {
  for (;;) {
    Job job;
    {
      std::unique_lock<std::mutex> lock(mutex);
      cv.wait(lock, [this] {
        return stopping.load(std::memory_order_relaxed) || !queue.empty();
      });
      if (queue.empty()) {
        if (stopping.load(std::memory_order_relaxed)) {
          break;
        }
        continue;
      }
      job = std::move(queue.front());
      queue.pop_front();
      busy = true;
    }

    const LoadId id = job.id;
    executeJob(std::move(job));

    {
      std::lock_guard<std::mutex> lock(mutex);
      cancels.erase(id);
      busy = false;
      cv.notify_all();
    }
  }

  std::lock_guard<std::mutex> lock(mutex);
  busy = false;
  cv.notify_all();
}

void ReaderService::Impl::executeJob(Job job) {
  auto progress = [&job](const LoadProgress& p) {
    if (!job.onProgress) {
      return;
    }
    try {
      job.onProgress(job.id, p);
    } catch (...) {
    }
  };

  Result<Article> result;
  try {
    if (job.cancel && job.cancel->load(std::memory_order_relaxed)) {
      result =
          Fail<Article>(makeError(ErrorCode::Cancelled, "request cancelled"));
      progress(LoadProgress{LoadStage::Failed, 0, 0, "request cancelled"});
    } else {
      result = executePipeline(config, assets, job.url, progress,
                               job.cancel.get());
    }
  } catch (const std::exception& e) {
    result = Fail<Article>(makeError(
        ErrorCode::Internal,
        std::string("worker exception: ") + e.what()));
    progress(LoadProgress{LoadStage::Failed, 0, 0, result.error->message});
  } catch (...) {
    result = Fail<Article>(
        makeError(ErrorCode::Internal, "worker unknown exception"));
    progress(LoadProgress{LoadStage::Failed, 0, 0, result.error->message});
  }

  if (job.onDone) {
    try {
      job.onDone(job.id, std::move(result));
    } catch (...) {
    }
  }
}

void ReaderService::Impl::shutdown() {
  {
    std::lock_guard<std::mutex> lock(mutex);
    stopping.store(true, std::memory_order_relaxed);
    for (auto& entry : cancels) {
      entry.second->store(true, std::memory_order_relaxed);
    }
    queue.clear();
    cv.notify_all();
  }

  if (worker.joinable() && !worker.isCurrentThread()) {
    worker.join();
  }

  {
    std::lock_guard<std::mutex> lock(mutex);
    cancels.clear();
    busy = false;
    cv.notify_all();
  }
}

ReaderService::ReaderService(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

ReaderService::~ReaderService() = default;

Result<CoreConfig> loadCoreConfig() {
  CoreConfig config;
  Status status =
      applyConfigFile(config, std::filesystem::path("/etc/wtread/config.json"));
  if (!status.ok()) {
    return Fail<CoreConfig>(std::move(*status.error));
  }

  if (const char* home = std::getenv("HOME");
      home != nullptr && home[0] != '\0') {
    status = applyConfigFile(
        config, std::filesystem::path(home) / ".config" / "wtread" /
                    "config.json");
    if (!status.ok()) {
      return Fail<CoreConfig>(std::move(*status.error));
    }
  }
  return Ok(std::move(config));
}

Result<std::unique_ptr<ReaderService>> ReaderService::create() {
  auto config = loadCoreConfig();
  if (!config) {
    return Fail<std::unique_ptr<ReaderService>>(std::move(*config.error));
  }
  return create(std::move(*config.value));
}

Result<std::unique_ptr<ReaderService>> ReaderService::create(CoreConfig config) {
  try {
    (void)curl::Global::acquire();
  } catch (const std::exception& e) {
    return Fail<std::unique_ptr<ReaderService>>(
        makeError(ErrorCode::CurlInitFailed, e.what()));
  }

  auto jsDir = locateJsDir(config.jsDir);
  if (!jsDir) {
    return Fail<std::unique_ptr<ReaderService>>(std::move(*jsDir.error));
  }
  auto assets = loadJsAssets(*jsDir.value);
  if (!assets) {
    return Fail<std::unique_ptr<ReaderService>>(std::move(*assets.error));
  }

  try {
    auto impl = std::make_unique<Impl>();
    impl->config = std::move(config);
    impl->assets = std::move(*assets.value);
    auto service =
        std::unique_ptr<ReaderService>(new ReaderService(std::move(impl)));
    service->impl_->start();
    return Ok(std::move(service));
  } catch (const std::exception& e) {
    return Fail<std::unique_ptr<ReaderService>>(makeError(
        ErrorCode::Internal,
        std::string("failed to start reader service: ") + e.what()));
  } catch (...) {
    return Fail<std::unique_ptr<ReaderService>>(makeError(
        ErrorCode::Internal, "failed to start reader service: unknown error"));
  }
}

Result<Article> ReaderService::loadSync(std::string_view url,
                                        const ProgressCallback& progress,
                                        const std::atomic_bool* cancel) {
  if (!impl_) {
    return Fail<Article>(
        makeError(ErrorCode::Internal, "ReaderService is not initialized"));
  }
  if (impl_->stopping.load(std::memory_order_relaxed)) {
    return Fail<Article>(
        makeError(ErrorCode::Cancelled, "reader service is shut down"));
  }
  try {
    return executePipeline(impl_->config, impl_->assets, url, progress, cancel);
  } catch (const std::exception& e) {
    return Fail<Article>(makeError(
        ErrorCode::Internal, std::string("unexpected exception: ") + e.what()));
  } catch (...) {
    return Fail<Article>(makeError(
        ErrorCode::Internal, "unexpected unknown exception"));
  }
}

Result<bool> ReaderService::isProbablyReaderable(
    std::string_view url,
    const ProgressCallback& progress,
    const std::atomic_bool* cancel) {
  if (!impl_) {
    return Fail<bool>(
        makeError(ErrorCode::Internal, "ReaderService is not initialized"));
  }
  if (impl_->stopping.load(std::memory_order_relaxed)) {
    return Fail<bool>(
        makeError(ErrorCode::Cancelled, "reader service is shut down"));
  }
  try {
    ProgressEmitter emit(progress);
    Result<bool> result =
        runReaderableCheck(impl_->config, impl_->assets, url, emit, cancel);
    if (result) {
      emit.emit(LoadStage::Done);
    } else {
      emit.emit(LoadStage::Failed, 0, 0, result.error->message);
    }
    return result;
  } catch (const std::exception& e) {
    return Fail<bool>(makeError(
        ErrorCode::Internal, std::string("unexpected exception: ") + e.what()));
  } catch (...) {
    return Fail<bool>(
        makeError(ErrorCode::Internal, "unexpected unknown exception"));
  }
}

LoadId ReaderService::loadAsync(std::string url,
                                LoadCallback onDone,
                                AsyncProgressCallback onProgress) {
  if (!impl_ || impl_->stopping.load(std::memory_order_relaxed)) {
    return 0;
  }

  auto cancel = std::make_shared<std::atomic_bool>(false);
  const LoadId id = impl_->nextId.fetch_add(1);

  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->stopping.load(std::memory_order_relaxed)) {
      return 0;
    }
    impl_->cancels.emplace(id, cancel);
    Impl::Job job;
    job.id = id;
    job.url = std::move(url);
    job.onDone = std::move(onDone);
    job.onProgress = std::move(onProgress);
    job.cancel = cancel;
    impl_->queue.push_back(std::move(job));
  }
  impl_->cv.notify_one();
  return id;
}

void ReaderService::cancel(LoadId id) {
  if (!impl_ || id == 0) {
    return;
  }
  std::lock_guard<std::mutex> lock(impl_->mutex);
  auto it = impl_->cancels.find(id);
  if (it != impl_->cancels.end()) {
    it->second->store(true, std::memory_order_relaxed);
  }
}

void ReaderService::cancelAll() {
  if (!impl_) {
    return;
  }
  std::lock_guard<std::mutex> lock(impl_->mutex);
  for (auto& entry : impl_->cancels) {
    entry.second->store(true, std::memory_order_relaxed);
  }
}

void ReaderService::waitIdle() {
  if (!impl_) {
    return;
  }
  std::unique_lock<std::mutex> lock(impl_->mutex);
  impl_->cv.wait(lock, [this] {
    return impl_->queue.empty() && !impl_->busy;
  });
}

void ReaderService::shutdown() {
  if (impl_) {
    impl_->shutdown();
  }
}

}  // namespace core
