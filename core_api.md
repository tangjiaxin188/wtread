# ReaderService API（core）

头文件：

```cpp
#include "core/ReaderService.hpp"
```

`ReaderService` 是 core 对外的主要门面。上层只需要使用它以及它暴露的数据类型，不需要直接调用 `HttpFetcher`、`TextDecode`、`ReadabilityExtractor` 或 `parseArticleJson`。

---

## 1. 配置类型

### `CoreConfig`

```cpp
struct CoreConfig {
  std::string jsDir;                                      // 空 = 自动查找
  std::string userAgent = "wtread/0.1";
  long connectTimeoutMs = 10'000;
  long requestTimeoutMs = 30'000;
  long extractionTimeoutMs = 15'000;
  std::size_t maxHtmlBytes = 8u * 1024 * 1024;
  std::size_t quickjsMemoryLimitBytes = 256u * 1024 * 1024;
  ExtractOptions readability;
};
```

| 字段 | 默认值 | 说明 |
|---|---|---|
| `jsDir` | `""` | 指定 JS 资源目录；空字符串时自动查找 |
| `userAgent` | `"wtread/0.1"` | HTTP User-Agent |
| `connectTimeoutMs` | `10000` | 连接超时毫秒；`<= 0` 不设置 |
| `requestTimeoutMs` | `30000` | 请求总超时毫秒；`<= 0` 不设置 |
| `extractionTimeoutMs` | `15000` | QuickJS 提取超时毫秒；`<= 0` 不设置 deadline |
| `maxHtmlBytes` | `8388608`（8 MB） | 响应体字节上限；`0` 表示不限制 |
| `quickjsMemoryLimitBytes` | `268435456`（256 MB） | 每次提取的 QuickJS 内存上限；`0` 表示不设置 |
| `readability` | 默认 `ExtractOptions` | Readability 选项 |

### `ExtractOptions`

```cpp
struct ExtractOptions {
  int charThreshold = 500;
  int maxElemsToParse = 100'000;
  bool keepClasses = false;
  bool disableJsonLd = false;
  bool debug = false;
};
```

| 字段 | 默认值 | 说明 |
|---|---|---|
| `charThreshold` | `500` | Readability 最小正文字符数 |
| `maxElemsToParse` | `100000` | 最大解析元素数，`0` 表示不限制 |
| `keepClasses` | `false` | 是否保留元素 class |
| `disableJsonLd` | `false` | 是否禁用 JSON-LD 元数据提取 |
| `debug` | `false` | 是否输出 Readability debug 日志 |

### `loadCoreConfig()`

```cpp
Result<CoreConfig> loadCoreConfig();
```

行为：

1. 从默认 `CoreConfig` 开始。
2. 读取 `/etc/wtread/config.json`，存在则应用其中字段。
3. 读取 `~/.config/wtread/config.json`（通过 `$HOME` 展开），存在则覆盖前面的配置。
4. 文件不存在时跳过。
5. 文件存在但读取失败、JSON 非法、顶层不是对象或字段类型错误时，返回 `ErrorCode::JsonError`，message 包含文件路径和字段名。
6. 缺失字段保留默认值/前一份配置的值；未知字段忽略。

支持的 JSON 字段：

```json
{
  "jsDir": "",
  "userAgent": "wtread/0.1",
  "connectTimeoutMs": 10000,
  "requestTimeoutMs": 30000,
  "extractionTimeoutMs": 15000,
  "maxHtmlBytes": 8388608,
  "quickjsMemoryLimitBytes": 268435456,
  "readability": {
    "charThreshold": 500,
    "maxElemsToParse": 100000,
    "keepClasses": false,
    "disableJsonLd": false,
    "debug": false
  }
}
```

示例文件见项目根目录 `config_example.json`。

---

## 2. 进度与任务类型

### `LoadStage`

```cpp
enum class LoadStage {
  Idle,
  Fetching,
  Decoding,
  Checking,
  Extracting,
  Parsing,
  Done,
  Failed,
};
```

阶段顺序：

- 加载文章（`loadSync` / `loadAsync`）：
  `Fetching -> Decoding -> Extracting -> Parsing -> Done / Failed`
- 快速检测（`isProbablyReaderable`）：
  `Fetching -> Decoding -> Checking -> Done / Failed`

### `LoadProgress`

```cpp
struct LoadProgress {
  LoadStage stage = LoadStage::Idle;
  std::size_t bytesReceived = 0;
  std::size_t bytesTotal = 0;   // 0 表示未知
  std::string message;
};
```

`Fetching` 阶段会上报已接收字节数和总字节数（未知时为 0）。其他阶段一般为 0。

### 任务 ID 与回调

```cpp
using LoadId = std::uint64_t;

using ProgressCallback =
    std::function<void(const LoadProgress&)>;

using AsyncProgressCallback =
    std::function<void(LoadId, const LoadProgress&)>;

using LoadCallback =
    std::function<void(LoadId, Result<Article>)>;
```

`LoadId` 为 0 表示无效任务。

---

## 3. `ReaderService` 接口

```cpp
class ReaderService {
 public:
  static Result<std::unique_ptr<ReaderService>> create();
  static Result<std::unique_ptr<ReaderService>> create(CoreConfig config);

  ~ReaderService();
  ReaderService(const ReaderService&) = delete;
  ReaderService& operator=(const ReaderService&) = delete;

  Result<Article> loadSync(std::string_view url,
                           const ProgressCallback& progress = {},
                           const std::atomic_bool* cancel = nullptr);

  Result<bool> isProbablyReaderable(
      std::string_view url,
      const ProgressCallback& progress = {},
      const std::atomic_bool* cancel = nullptr);

  LoadId loadAsync(std::string url,
                   LoadCallback onDone,
                   AsyncProgressCallback onProgress = {});

  void cancel(LoadId id);
  void cancelAll();
  void waitIdle();
  void shutdown();
};
```

### `create()`

```cpp
static Result<std::unique_ptr<ReaderService>> create();
```

- 调用 `loadCoreConfig()` 读取 `/etc/wtread/config.json` 和 `~/.config/wtread/config.json`。
- 使用读取后的配置创建服务。
- 配置读取失败时返回对应错误（通常是 `JsonError`）。

### `create(CoreConfig)`

```cpp
static Result<std::unique_ptr<ReaderService>> create(CoreConfig config);
```

- 使用调用方提供的配置创建服务，不再读取配置文件。
- 内部会：
  - 初始化 libcurl 全局状态；
  - 定位并加载 JS 资源（`JSDOMParser.js`、`Readability.js`、`wtread_adapter.js`）；
  - 启动内部 worker 线程。
- 可能返回的错误：
  - `CurlInitFailed`：libcurl 初始化失败
  - `JsRuntimeError`：JS 目录/文件找不到或加载失败
  - `Internal`：worker 线程启动失败

### `loadSync()`

```cpp
Result<Article> loadSync(std::string_view url,
                         const ProgressCallback& progress = {},
                         const std::atomic_bool* cancel = nullptr);
```

- 同步执行完整加载流程：
  `merge URL -> fetch -> decode -> extract -> parse -> prune`
- `progress` 在**调用线程**同步回调。
- `cancel` 可为空；非空时在阶段之间和传输/JS 执行中检查取消。
- 成功返回 `Article`：
  - 元信息字段保留；
  - `blocks` 已生成；
  - **`contentHtml` 和 `textContent` 会被清空**，只保留块结构和元信息。
- 成功/失败的进度最后分别上报 `Done` / `Failed`。
- 服务 `shutdown()` 后调用返回 `Cancelled`。

### `isProbablyReaderable()`

```cpp
Result<bool> isProbablyReaderable(
    std::string_view url,
    const ProgressCallback& progress = {},
    const std::atomic_bool* cancel = nullptr);
```

- 同步执行：
  `normalize URL -> fetch -> decode -> JS isProbablyReaderable`
- 不进行完整正文提取，不生成 JSON/Article。
- `progress` 在调用线程回调。
- 返回：
  - `Result<bool>`：`true` 表示页面可能适合阅读模式；
  - 网络/HTTP/编码/JS 错误按对应 `ErrorCode` 返回；
  - 取消返回 `Cancelled`。
- 服务 `shutdown()` 后调用返回 `Cancelled`。

### `loadAsync()`

```cpp
LoadId loadAsync(std::string url,
                 LoadCallback onDone,
                 AsyncProgressCallback onProgress = {});
```

- 立即返回任务 ID，不阻塞调用线程；实际加载在内部 worker 线程执行。
- 返回值：
  - `> 0`：任务已加入队列；
  - `0`：服务已停止，未接受任务，不会调用任何回调。
- 回调线程：
  - `onDone(id, result)` 在 worker 线程调用；
  - `onProgress(id, progress)` 在 worker 线程调用。
- 回调次数：
  - 被接受的任务，`onDone` 至多调用一次；
  - 正常完成、失败、取消都会通过 `onDone` 返回对应 `Result`；
  - `shutdown()` 时仍在等待队列中的任务会被丢弃，不调用 `onDone`。
- 进度回调节流：同一阶段至少间隔 100ms；阶段切换立即上报。
- `onDone` / `onProgress` 内部抛出的异常会被捕获，不会终止 worker 线程。
- 不要在回调里调用 `waitIdle()` / `shutdown()`，避免自等待或析构时序问题。

### `cancel()`

```cpp
void cancel(LoadId id);
```

- 非阻塞地设置指定任务的取消标志。
- 对排队中任务：worker 取到任务后检测到取消，返回 `Cancelled` 结果并调用 `onDone`。
- 对运行中任务：
  - 网络阶段由 curl 进度回调检查取消并中断；
  - JS 阶段由 QuickJS interrupt handler 检查取消并中断；
  - 各阶段之间也会检查取消标志。
- 任务完成后 `cancels` 映射中的条目会被清除；重复取消无副作用。

### `cancelAll()`

```cpp
void cancelAll();
```

- 置位所有当前已知任务的取消标志。
- 不会清空队列；排队任务仍会按顺序被 worker 取到并返回 `Cancelled` 结果（不同于 `shutdown()`）。

### `waitIdle()`

```cpp
void waitIdle();
```

- 阻塞直到任务队列为空且当前没有正在执行的任务。
- 不要从 worker 回调内部调用，否则会等待自身而卡住。

### `shutdown()`

```cpp
void shutdown();
```

- 幂等。
- 行为：
  1. 标记服务停止；
  2. 置位所有任务取消标志；
  3. 清空尚未开始的等待队列（这些任务不会回调 `onDone`）；
  4. 唤醒 worker 并 join（如果在 worker 线程内调用则跳过 join）；
  5. 清空取消标志表。
- `shutdown()` 返回后不会再调用任何回调。
- 之后：
  - `loadAsync()` 返回 0；
  - `loadSync()` / `isProbablyReaderable()` 返回 `Cancelled`。
- `~ReaderService()` 会自动调用 `shutdown()`。

---

## 4. 返回结果：`Article`

```cpp
struct Article {
  std::string url;
  std::string title;
  std::string byline;
  std::string dir;
  std::string lang;
  std::string siteName;
  std::string publishedTime;
  std::string excerpt;
  std::string contentHtml; // ReaderService 返回时已清空
  std::string textContent; // ReaderService 返回时已清空
  std::size_t length = 0;
  std::vector<ContentBlock> blocks;
};
```

`ReaderService` 返回的 `Article` 约定：

- `contentHtml` / `textContent` 已清空，展示应使用 `blocks`；
- `blocks` 至少包含正文的 `Paragraph` fallback（如果 adapter 没有提供 blocks）；
- 元信息字段为空时是空字符串（不是 null）。

`ContentBlock`：

```cpp
enum class BlockType {
  Paragraph,
  Heading,
  ListItem,
  Quote,
  Code,
  Image,
  Separator,
};

struct ContentBlock {
  BlockType type = BlockType::Paragraph;
  int level = 0;         // 标题级别或列表层级
  bool ordered = false;  // 列表是否有序
  std::string text;
  std::string src;       // image
  std::string alt;       // image
};
```

---

## 5. 错误码

```cpp
enum class ErrorCode {
  Ok = 0,
  InvalidUrl,
  CurlInitFailed,
  NetworkError,
  HttpError,
  UnsupportedContent,
  TooLarge,
  CharsetError,
  JsRuntimeError,
  JsException,
  ReadabilityFailed,
  JsonError,
  Cancelled,
  Internal,
};
```

通过 `ReaderService` 接口可能遇到：

| ErrorCode | 典型场景 |
|---|---|
| `InvalidUrl` | URL 为空、解析失败、非 http/https、无 host |
| `CurlInitFailed` | libcurl 初始化失败 |
| `NetworkError` | DNS、连接、TLS、超时、传输错误 |
| `HttpError` | 非 2xx 状态码，`Error::httpStatus` 保存状态码 |
| `UnsupportedContent` | 缺少 Content-Type 或不是 HTML/XHTML |
| `TooLarge` | 响应体超过 `maxHtmlBytes` |
| `CharsetError` | 编码不支持或转码失败 |
| `JsRuntimeError` | JS 目录/资源错误、QuickJS 初始化失败、JS 超时 |
| `JsException` | JS 执行异常、adapter 返回类型错误 |
| `ReadabilityFailed` | 页面不适合阅读模式（Readability 返回 null） |
| `JsonError` | 配置文件或 adapter JSON 解析/字段错误 |
| `Cancelled` | 取消、服务已关闭 |
| `Internal` | 其他内部错误、未知异常 |

`Error`：

```cpp
struct Error {
  ErrorCode code = ErrorCode::Internal;
  std::string message;
  long httpStatus = 0;
};
```

`Result<T>`：

```cpp
template <typename T>
struct Result {
  std::optional<T> value;
  std::optional<Error> error;

  bool ok() const noexcept;
  explicit operator bool() const noexcept;
};
```

判断方式：

```cpp
auto result = service.loadSync("https://example.com/article");
if (!result) {
  // result.error->code / result.error->message / result.error->httpStatus
} else {
  // *result.value / result.value->
}
```

---

## 6. 使用示例

### 同步加载

```cpp
core::CoreConfig config;
auto serviceResult = core::ReaderService::create(config);
if (!serviceResult) {
  return 1;
}
auto& service = **serviceResult.value;

auto articleResult = service.loadSync("https://example.com/article",
    [](const core::LoadProgress& p) {
      // p.stage / p.bytesReceived / p.bytesTotal
    });

if (articleResult) {
  const core::Article& article = *articleResult.value;
  // 使用 article.title / article.blocks 等
}
```

### 异步加载

```cpp
core::LoadId id = service.loadAsync(
    "https://example.com/article",
    [](core::LoadId jobId, core::Result<core::Article> result) {
      // 在 worker 线程回调；更新共享状态时自行加锁或投递到主线程
    },
    [](core::LoadId jobId, const core::LoadProgress& progress) {
      // 进度在 worker 线程回调
    });

// 取消
service.cancel(id);

// 等待所有任务完成
service.waitIdle();
```

### 快速检测

```cpp
auto check = service.isProbablyReaderable(
    "https://example.com/article",
    [](const core::LoadProgress& p) {
      // Fetching / Decoding / Checking / Done / Failed
    });

if (check) {
  bool readerable = *check.value;
}
```

### 读取配置文件创建服务

```cpp
auto serviceResult = core::ReaderService::create(); // 自动读取配置
if (!serviceResult) {
  // 可能是 JsonError：配置文件格式/字段错误
}
```

### 退出时关闭

```cpp
service.cancelAll();
service.waitIdle();
service.shutdown();
```

---

## 7. ArticleFile（磁盘文章文件）

完整格式和接口行为见 `core_format.md`。这里只列 UI 需要的接口速查。

头文件：

```cpp
#include "core/ArticleFile.hpp"
```

```cpp
struct ArticleMetadata {
  std::string url;
  std::string title;
  std::string byline;
  std::string dir;
  std::string lang;
  std::string siteName;
  std::string publishedTime;
  std::string excerpt;
  std::size_t length = 0;
};

struct Chunk {
  std::uint64_t index = 0;
  std::string text;  // 合法 UTF-8，不含 padding
};

struct ReadingProgress {
  std::uint64_t chunkIndex = 0;
  std::uint32_t offsetInChunk = 0;  // chunk 内 UTF-8 字节偏移
};

class ArticleFile {
 public:
  static Status write(const std::filesystem::path& path,
                      const Article& article,
                      std::uint32_t chunkSize = 8192);

  static Result<std::unique_ptr<ArticleFile>> open(
      const std::filesystem::path& path,
      bool writable = false);

  const ArticleMetadata& metadata() const noexcept;
  std::uint64_t contentHash() const noexcept;
  std::uint32_t chunkSize() const noexcept;
  std::uint64_t chunkCount() const noexcept;

  Result<Chunk> readChunk(std::uint64_t index) const;
  Result<ReadingProgress> readProgress() const;
  Status updateProgress(std::uint64_t chunkIndex,
                        std::uint32_t offsetInChunk);
};
```

使用约定：

- `ArticleFile::write(path, article)` 把 `Article` 的元信息和 `blocks` 格式化成连续文本，按固定大小 chunk 写入磁盘；写入使用临时文件 + 原子 `rename`，覆盖旧文件时阅读进度重置为 `{0, 0}`
- `open(path, /*writable=*/true)` 才能调用 `updateProgress()`；只读打开时调用返回错误
- `readChunk(index)` 只读取指定 chunk 的 `usedLength` 字节文本，不含 padding；内部使用 `pread`，可并发调用
- `readProgress()` 返回 `{chunkIndex, offsetInChunk}`；越界时回退到 `{0, 0}`
- `updateProgress(chunkIndex, offsetInChunk)` 校验 chunk 范围和 UTF-8 字符边界，只更新 Header 中的 12 字节进度字段
- 文件格式 v1、Header 字段偏移、chunk slot、正文格式化规则见 `core_format.md`

UI 侧职责：

- 用 `readChunk()` 实现滑动窗口、预取和释放
- 把相邻 chunk 文本连续拼接后再按终端宽度换行
- 不要假设 chunk 边界等于段落边界
- 滚动停止后 debounce 保存 `updateProgress()`
