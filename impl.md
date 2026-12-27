# wtread core 实现说明

> 本文只描述 `src/core/` 和 `readability_embed/wtread_adapter.js` 的实现。
> 不包含 UI、终端布局、按键绑定等上层内容。
>
> 当前状态：core 数据链路已实现，可通过 `zig build test` 运行手动比对测试。

---

## 1. 模块总览

```
src/core/
├── Error.hpp                    # ErrorCode / Error / Status / Result<T>
├── curl_impl.hpp                # libcurl RAII（Global / Easy）
├── quickjs_impl.hpp             # QuickJS RAII（Runtime / Context / Value）
├── Article.hpp / Article.cpp    # Article / ContentBlock + JSON 解析
├── HttpFetcher.hpp / .cpp       # normalizeUrl + libcurl 抓取
├── TextDecode.hpp / .cpp        # charset 检测 / iconv 转 UTF-8
├── ReadabilityExtractor.hpp/.cpp# JS 资源定位、QuickJS 加载、Readability 调用
├── ArticleFile.hpp / .cpp       # 格式化正文的磁盘文件格式 + 分块读取/进度
└── ReaderService.hpp / .cpp     # 门面、同步/异步管线、进度、取消、配置

readability_embed/
├── JSDOMParser.js               # 上游 DOM 解析器
├── Readability.js               # 上游 Readability
└── wtread_adapter.js            # 本项目的 JS 入口与 blocks 生成
```

依赖关系：

```
ReaderService
 ├─ normalizeUrl / HttpFetcher        (libcurl)
 ├─ decodeHtmlToUtf8                  (iconv)
 ├─ ReadabilityExtractor              (quickjs_impl + adapter JS)
 └─ parseArticleJson                  (nlohmann/json)

HttpFetcher         → curl_impl.hpp
ReadabilityExtractor→ quickjs_impl.hpp
ReaderService       → 以上所有模块
```

所有对外结果统一使用 `core::Result<T>` / `core::Status`、`core::Error` 表达，不向外抛异常。

---

## 2. `Error.hpp`：错误模型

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

struct Error {
  ErrorCode code = ErrorCode::Internal;
  std::string message;
  long httpStatus = 0;
};

struct Status {
  std::optional<Error> error;
  bool ok() const noexcept;
  explicit operator bool() const noexcept;
};

template <typename T>
struct Result {
  std::optional<T> value;
  std::optional<Error> error;
  bool ok() const noexcept;
  explicit operator bool() const noexcept;
};

Error makeError(ErrorCode code, std::string message, long httpStatus = 0);

template <typename T> Result<T> Ok(T value);
template <typename T> Result<T> Fail(Error error);
```

- `Status` 用于没有返回值的操作。
- `Result<T>` 成功时 `value` 有值，失败时 `error` 有值。
- 底层 RAII 类（`curl::Easy`、`qjs::Runtime` 等）在构造失败时抛 `std::runtime_error`；上层模块捕获后转换为 `core::Error`。

错误来源对应关系：

| ErrorCode | 来源 |
|---|---|
| `InvalidUrl` | `normalizeUrl()` 输入为空、解析失败、非 http/https、无 host |
| `CurlInitFailed` | `curl::Global::acquire()` / `curl::Easy` 初始化失败 |
| `NetworkError` | curl `perform` 失败（DNS、TLS、超时、连接失败等） |
| `HttpError` | HTTP 状态码非 2xx，`httpStatus` 保存状态码 |
| `UnsupportedContent` | 缺少 Content-Type，或不是 `text/html` / `application/xhtml+xml` |
| `TooLarge` | 响应体超过 `FetchOptions::maxBytes` |
| `CharsetError` | charset 不支持、iconv 失败、非法字节序列 |
| `JsRuntimeError` | QuickJS 初始化失败、JS 超时、JS 资源目录/文件错误 |
| `JsException` | JS 执行异常、adapter 未定义入口、返回值类型错误 |
| `ReadabilityFailed` | Readability `parse()` 返回 null（不可读页面） |
| `JsonError` | 配置文件或 adapter JSON 格式/字段类型错误 |
| `Cancelled` | 调用方取消或服务已关闭 |
| `Internal` | 配置/参数设置失败、回调异常、未知异常 |

---

## 3. 底层 RAII 封装

### 3.1 `curl_impl.hpp`

命名空间：`core::curl`

```cpp
class Global {
 public:
  static std::shared_ptr<const Global> acquire();
};

class Easy {
 public:
  Easy();
  ~Easy();

  Easy(Easy&& other) noexcept;
  Easy& operator=(Easy&& other) noexcept;
  Easy(const Easy&) = delete;
  Easy& operator=(const Easy&) = delete;

  CURL* get() const noexcept;
  explicit operator bool() const noexcept;
  void reset() noexcept;
};
```

- `Global`：
  - `acquire()` 用函数内静态对象保证 `curl_global_init(CURL_GLOBAL_DEFAULT)` 只执行一次。
  - 程序退出时静态对象析构调用 `curl_global_cleanup()`。
  - 所有 `Easy` 持有 `shared_ptr<const Global>`，保证全局初始化先于句柄、清理晚于句柄。
- `Easy`：
  - 构造时调用 `curl_easy_init()`，析构 / `reset()` 时优先 `curl_easy_cleanup()`，再释放 `Global` 引用。
  - 不可拷贝、可移动；移动后源对象为空（`operator bool()` 为 false）。
  - `get()` 返回裸 `CURL*`，用于设置选项，不转移所有权。

### 3.2 `quickjs_impl.hpp`

命名空间：`core::qjs`

```cpp
class Runtime {
 public:
  Runtime();                  // JS_NewRuntime()
  ~Runtime();
  Runtime(Runtime&&) noexcept;
  Runtime& operator=(Runtime&&) noexcept;
  Runtime(const Runtime&) = delete;
  Runtime& operator=(const Runtime&) = delete;
  JSRuntime* get() const noexcept;
};

class Context {
 public:
  explicit Context(const Runtime& runtime);  // JS_NewContext()
  ~Context();
  Context(Context&&) noexcept;
  Context& operator=(Context&&) noexcept;
  Context(const Context&) = delete;
  Context& operator=(const Context&) = delete;
  JSContext* get() const noexcept;
};

class Value {
 public:
  Value() noexcept;
  Value(const Context& context, JSValue value) noexcept; // 接管 value 所有权
  ~Value();                   // JS_FreeValue()
  Value(Value&&) noexcept;
  Value& operator=(Value&&) noexcept;
  Value(const Value&) = delete;
  Value& operator=(const Value&) = delete;

  bool valid() const noexcept;
  JSValue get() const noexcept; // 借用值，不转移所有权
  void reset() noexcept;
};
```

生命周期设计：

- `Runtime` 内部持有 `shared_ptr<detail::RuntimeState>`，`RuntimeState` 析构时调用 `JS_FreeRuntime()`。
- `Context` 内部持有 `shared_ptr<detail::ContextState>`；`ContextState` 同时持有 `RuntimeState` 的 `shared_ptr`，析构函数体调用 `JS_FreeContext()`，因此：
  - Context 可以比 Runtime 包装对象活得更久；
  - 只要 Context 还存在，Runtime 就不会被释放。
- `Value` 内部持有 `ContextState` 的 `shared_ptr`，析构时调用 `JS_FreeValue(ctx, value_)`，因此 Value 可以比 Context 包装对象活得更久。
- 析构顺序链：`Value` → `ContextState::JS_FreeContext` → `RuntimeState::JS_FreeRuntime`。
- `Value::get()` 返回的 `JSValue` 是借用值，调用方不得手动 `JS_FreeValue`。
- 一个 `Runtime`/`Context`/`Value` 实例只能在一个线程中使用。
- 条件允许时使用 C++17 编译；默认不启用 `JS_CHECK_JSVALUE` 指针模式。

---

## 4. 数据模型与 JSON 解析

### 4.1 `Article.hpp`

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
  int level = 0;         // 标题级别 1..6；列表嵌套层级
  bool ordered = false;  // 是否为有序列表
  std::string text;
  std::string src;       // 图片地址
  std::string alt;       // 图片描述
};

struct Article {
  std::string url;       // 最终 URL
  std::string title;
  std::string byline;
  std::string dir;
  std::string lang;
  std::string siteName;
  std::string publishedTime;
  std::string excerpt;
  std::string contentHtml; // Readability 的 content
  std::string textContent;
  std::size_t length = 0;
  std::vector<ContentBlock> blocks;
};

Result<Article> parseArticleJson(std::string jsonText,
                                 std::string_view sourceUrl);
```

### 4.2 adapter 返回的 JSON 结构

```json
{
  "title": "...",
  "byline": "...",
  "dir": "ltr",
  "lang": "zh-CN",
  "content": "<div id=\"readability-page-1\">...</div>",
  "textContent": "...",
  "length": 1234,
  "excerpt": "...",
  "siteName": "...",
  "publishedTime": "...",
  "blocks": [
    { "type": "heading", "level": 2, "text": "..." },
    { "type": "paragraph", "text": "..." },
    { "type": "listItem", "level": 0, "ordered": false, "text": "..." },
    { "type": "quote", "text": "..." },
    { "type": "code", "text": "..." },
    { "type": "image", "src": "...", "alt": "..." },
    { "type": "separator" }
  ]
}
```

### 4.3 `parseArticleJson()` 行为

```cpp
Result<Article> parseArticleJson(std::string jsonText,
                                 std::string_view sourceUrl);
```

- 参数 `jsonText` 按值传入，推荐 `std::move`：
  1. `nlohmann::json::parse()` 构造 JSON DOM；
  2. 立即 `std::string().swap(jsonText)` 释放原始 JSON 字符串；
  3. 从 JSON DOM 构造 `Article`；
  4. 函数返回时 JSON DOM 自动销毁。
- 字符串字段（`title`、`byline`、`dir`、`lang`、`siteName`、`publishedTime`、`excerpt`、`content`→`contentHtml`、`textContent`）：
  - 缺失或 `null` → 空字符串；
  - 非字符串 → 返回 `JsonError`，message 包含字段路径。
- `length`：
  - 整数且非负 → 使用该值；
  - 缺失 / `null` / 非整数 / 负数 → 回退为 `textContent.size()`。
- `blocks`：
  - 缺失、`null`、非数组或空数组：若 `textContent` 非空，生成一个 `Paragraph` 块作为 fallback；
  - 数组：逐项严格解析，出现以下情况返回 `JsonError`：
    - 元素不是对象
    - `type` 缺失/非字符串/未知
    - `text`、`src`、`alt` 非字符串且非 `null`
    - `level` 非整数且非 `null`
    - `ordered` 非布尔且非 `null`
  - 错误信息带路径，例如 `blocks[2].level: expected integer or null`。
  - `level` 负数归零，超过 `int` 上限截断为 `INT_MAX`。
- `sourceUrl` 直接写入 `Article::url`。
- 直接调用 `parseArticleJson()` 时 `contentHtml`、`textContent` 会保留；`ReaderService` 在返回前会清理它们（见第 8 节）。

---

## 5. 网络抓取：`HttpFetcher`

### 5.1 接口

```cpp
struct FetchOptions {
  std::string url;
  long connectTimeoutMs = 10'000;
  long timeoutMs = 30'000;
  long maxRedirects = 5;
  std::size_t maxBytes = 8u * 1024 * 1024; // 0 表示不限制
  std::string userAgent = "wtread/0.1";
  std::string accept =
      "text/html,application/xhtml+xml;q=0.9,*/*;q=0.1";
};

struct FetchResult {
  std::string finalUrl;     // CURLINFO_EFFECTIVE_URL
  std::string body;         // 原始字节，尚未转码
  std::string contentType;  // 小写 mime，不含参数
  std::string charset;      // Content-Type 中解析出的 charset，可为空
  long httpStatus = 0;
};

using FetchProgress =
    std::function<void(std::size_t received, std::size_t total)>;

Result<std::string> normalizeUrl(std::string_view input);

class HttpFetcher {
 public:
  HttpFetcher();
  ~HttpFetcher();
  HttpFetcher(const HttpFetcher&) = delete;
  HttpFetcher& operator=(const HttpFetcher&) = delete;

  Result<FetchResult> fetch(const FetchOptions& options,
                            const std::atomic_bool* cancel = nullptr,
                            const FetchProgress& onProgress = {});
};
```

### 5.2 `normalizeUrl()`

1. 去掉首尾空白；空字符串返回 `InvalidUrl`。
2. 检查是否已有 `scheme://` 前缀：
   - 有则保留；
   - 没有则补 `https://`。
3. 使用 libcurl URL API（`curl_url` / `curl_url_set` / `curl_url_get`）解析。
4. 校验 scheme 只允许 `http` / `https`。
5. 校验 host 非空；`http:///a` 这类无 host 输入会被拒绝。
6. 返回规范化后的 URL。

### 5.3 `HttpFetcher::fetch()` 行为

- 内部先调用 `normalizeUrl()`；失败直接返回错误。
- 使用局部 `core::curl::Easy`：
  - 自动获得 `Global` 初始化；
  - 析构时清理句柄。
- 设置的主要 curl 选项：
  - `CURLOPT_URL`、`CURLOPT_NOSIGNAL`
  - `CURLOPT_FOLLOWLOCATION`、`CURLOPT_MAXREDIRS`
  - `CURLOPT_CONNECTTIMEOUT_MS`、`CURLOPT_TIMEOUT_MS`（`> 0` 时才设置）
  - `CURLOPT_USERAGENT`
  - `CURLOPT_ACCEPT_ENCODING = ""`（自动解压 gzip/deflate/br）
  - `CURLOPT_HTTPHEADER`：`Accept: ...`（`accept` 非空时）
  - `CURLOPT_WRITEFUNCTION` / `WRITEDATA`
  - `CURLOPT_HEADERFUNCTION` / `HEADERDATA`
  - `CURLOPT_XFERINFOFUNCTION` / `XFERINFODATA` / `CURLOPT_NOPROGRESS = 0`
  - `CURLOPT_ERRORBUFFER`
- 写回调：
  - 累计响应体到 `TransferContext::body`；
  - 校验乘法溢出；
  - `maxBytes` 非 0 时超出限制置 `tooLarge` 并返回 0 中止；
  - `std::string::append` 异常在回调内捕获并置 `writeFailed`，异常不穿过 C 边界。
- 头回调：
  - 按 `\n` 切行解析，支持跨回调拼接；
  - 遇到 `HTTP/` 状态行清空之前记录的 `Content-Type` / `charset`（处理重定向、`100 Continue`）；
  - 解析 `Content-Type` 为小写 mime 和 `charset` 参数，支持带引号的值；
  - 头缓冲区上限 64 KB，超过置 `headerFailed`。
- 进度回调：
  - 先检查 `cancel` 原子标志，置 `cancelled` 并返回 1 中止；
  - 调用 `onProgress(received, total)`；回调异常捕获并置 `progressFailed`。
- `curl_easy_perform()` 返回后判定顺序：
  1. `ctx.cancelled` 或外部 `cancel` 为真 → `Cancelled`
  2. `ctx.tooLarge` → `TooLarge`
  3. `ctx.writeFailed` → `Internal`
  4. `ctx.headerFailed` → `Internal`
  5. `ctx.progressFailed` → `Internal`
  6. curl 错误码非 `CURLE_OK` → `NetworkError`（超时带 `request timed out` 前缀）
- 状态码：
  - 通过 `CURLINFO_RESPONSE_CODE` 获取；
  - 非 2xx → `HttpError`，`Error::httpStatus` 保存状态码。
- Content-Type：
  - 若头回调没有解析到，再尝试 `CURLINFO_CONTENT_TYPE`；
  - 缺失 → `UnsupportedContent`；
  - 不是 `text/html` 或 `application/xhtml+xml` → `UnsupportedContent`。
- 成功返回 `FetchResult`：
  - `body` 是原始字节，未做字符集转换；
  - `finalUrl` 来自 `CURLINFO_EFFECTIVE_URL`，失败时回退到规范化 URL。
- 声明顺序保证 `curl_slist`、错误缓冲区、回调上下文比 `Easy` 活得更久，`curl_easy_cleanup` 时相关内存仍有效。
- `HttpFetcher::fetch()` 不向外抛异常；所有异常在内部转换为 `Result` 错误。

---

## 6. 字符集解码：`TextDecode`

### 6.1 接口

```cpp
std::string stripUtf8Bom(std::string_view bytes);

std::string detectCharset(std::string_view bytes,
                          std::string_view contentType);

Result<std::string> decodeHtmlToUtf8(std::string bytes,
                                     std::string_view contentType);
```

### 6.2 `detectCharset()`

优先级：

1. BOM：
   - `EF BB BF` → `utf-8`
   - `FF FE` → `utf-16le`
   - `FE FF` → `utf-16be`
2. `contentType` 参数中的 charset：
   - 支持完整头 `text/html; charset=GBK`；
   - 也支持直接传裸字符集名（例如 `FetchResult::charset`）；
   - 支持双引号/单引号值。
3. HTML 前 4 KiB 中的 `<meta>`：
   - `<meta charset=...>`
   - `<meta http-equiv="Content-Type" content="...charset=...">`
   - 属性顺序、大小写、引号/无引号均支持
   - `<?xml ... encoding="..."?>` 声明
4. 默认 `utf-8`。

常见别名归一化：

- `utf8` → `utf-8`
- `gb2312` / `x-gbk` / `cp936` / `ms936` / `windows-936` → `gbk`
- `shift-jis` / `sjis` / `x-sjis` / `ms_kanji` / `csshiftjis` / `windows-31j` / `cp932` → `shift_jis`
- `ks_c_5601-1987` / `korean` / `windows-949` / `cp949` → `euc-kr`
- `latin1` / `latin-1` / `l1` / `iso_8859-1` → `iso-8859-1`
- `cp1252` / `x-cp1252` → `windows-1252`
- `ascii` / `us-ascii` → `us-ascii`

保留 `utf-16` → 按 `utf-16le`（有 BOM 时 BOM 检测已先命中）。

### 6.3 `decodeHtmlToUtf8()`

参数 `bytes` 按值传入，推荐 `std::move`：

- 空输入 → 返回空字符串。
- 先 `detectCharset()`：
  - `utf-8`：
    - 若有 UTF-8 BOM，原地 `erase(0, 3)`；
    - `std::move(bytes)` 返回，不复制。
  - 其他编码：
    - 调用 iconv：`iconv_open("UTF-8", canonicalName)`；
    - 分块转换，输出到新 `std::string`；
    - 输入用完后 `std::string().swap(bytes)` 释放原始字节；
    - 再进行一次 iconv 刷新，处理有状态编码尾部序列。
- iconv 失败映射为 `CharsetError`：
  - `iconv_open` 失败：`unsupported charset`
  - 转换失败：带字节偏移 `failed to convert charset ... at byte N`
  - 刷新失败：带错误原因
- UTF-16LE/BE 会先去掉对应 BOM 再交给 iconv。
- iconv 来自系统 libc（glibc 或 musl）；glibc/musl 下通常无需额外 `-liconv`。

---

## 7. Readability 提取：`ReadabilityExtractor`

### 7.1 接口

```cpp
struct JsAssets {
  std::string jsdomParserSource;
  std::string readabilitySource;
  std::string adapterSource;
};

struct ExtractOptions {
  int charThreshold = 500;
  int maxElemsToParse = 100'000;
  bool keepClasses = false;
  bool disableJsonLd = false;
  bool debug = false;
};

Result<std::filesystem::path> locateJsDir(const std::string& explicitDir = {});

Result<JsAssets> loadJsAssets(const std::filesystem::path& jsDir);

class ReadabilityExtractor {
 public:
  static Result<std::unique_ptr<ReadabilityExtractor>> create(
      const JsAssets& assets,
      std::size_t memoryLimitBytes = 256u * 1024 * 1024);

  ~ReadabilityExtractor();
  ReadabilityExtractor(ReadabilityExtractor&&) noexcept;
  ReadabilityExtractor& operator=(ReadabilityExtractor&&) noexcept;
  ReadabilityExtractor(const ReadabilityExtractor&) = delete;
  ReadabilityExtractor& operator=(const ReadabilityExtractor&) = delete;

  Result<std::string> extractJson(
      std::string html,
      std::string_view url,
      const ExtractOptions& options = {},
      const std::atomic_bool* cancel = nullptr,
      std::chrono::milliseconds timeout = std::chrono::milliseconds(15'000));

  Result<bool> isProbablyReaderable(
      std::string html,
      std::string_view url,
      const std::atomic_bool* cancel = nullptr,
      std::chrono::milliseconds timeout = std::chrono::milliseconds(15'000));
};
```

### 7.2 `locateJsDir()` 查找顺序

1. `explicitDir` 非空：必须有效，否则立即返回 `JsRuntimeError`。
2. 环境变量 `WTREAD_JS_DIR`（若设置）。
3. `./`：当前工作目录下直接有 JS 文件。
4. `<exe>/../share/wtread/js`（Linux 下通过 `/proc/self/exe` 获取可执行文件路径）。
5. `/usr/share/wtread/js`。
6. `~/.local/share/wtread/js`（通过 `$HOME`）。
7. 编译宏 `WTREAD_READABILITY_DIR`（若定义，作为补充回退）。

目录必须同时包含：

- `JSDOMParser.js`
- `Readability.js`
- `wtread_adapter.js`

找不到时错误信息列出所有尝试过的路径。

### 7.3 `loadJsAssets()`

- 从给定目录读取 `JSDOMParser.js`、`Readability.js`、`wtread_adapter.js`。
- 读取失败 / 文件打不开返回 `JsRuntimeError`，message 包含路径。
- 返回 `JsAssets`，由调用方持有；`ReaderService` 在 `Impl` 中长期持有 `JsAssets`，每个提取任务只复制其中的字符串引用进行脚本求值（不重复读盘）。

### 7.4 `ReadabilityExtractor::create()`

- 创建 `qjs::Runtime` 和 `qjs::Context`；初始化失败映射为 `JsRuntimeError`。
- 设置：
  - `JS_SetMaxStackSize(runtime, 2 MiB)`：本 fork 默认 `JS_DEFAULT_STACK_SIZE` 为 1 MiB；Debug 构建下解析嵌套 HTML 时 1 MiB 容易溢出，因此提高到 2 MiB；
  - `JS_SetMemoryLimit(runtime, memoryLimitBytes)`（`> 0` 时）。
- 以 `JS_EVAL_TYPE_GLOBAL` 依次求值：
  1. `JSDOMParser.js`
  2. `Readability.js`
  3. `wtread_adapter.js`
- 求值异常 → `JsException`，message 包含文件名和 JS 异常/堆栈。
- 校验全局函数存在：
  - `__wtread_extract`
  - `__wtread_is_probably_readerable`
- 一个 `ReadabilityExtractor` 实例绑定一套 QuickJS runtime/context，**非线程安全**；每个线程应使用自己的实例。

### 7.5 `extractJson()`

- `html` 按值传入，推荐 `std::move`；`url` 用作 Readability 的文档 URL。
- `options` 序列化为 JSON：

```json
{
  "charThreshold": 500,
  "maxElemsToParse": 100000,
  "keepClasses": false,
  "disableJSONLD": false,
  "debug": false
}
```

- 调用全局 JS 函数：

```js
__wtread_extract(html, url, optionsJson)
```

- 传参使用 `JS_NewStringLen` 按长度创建 JS 字符串，不拼接 JS 源码。
- JS 字符串创建完成后立即 `std::string().swap(html)` 释放 C++ 侧 HTML。
- `JS_SetInterruptHandler` 安装中断处理器：
  - 检查 `cancel` 原子标志 → 返回 1 中止，标记 `cancelled`；
  - 检查 deadline 超时 → 返回 1 中止，标记 `timedOut`；
  - 调用结束用 RAII 重置处理器为 `nullptr`。
- 结果处理：
  - JS 返回异常：
    - `interrupt.cancelled` → `Cancelled`
    - `interrupt.timedOut` → `JsRuntimeError`，message 包含超时毫秒数
    - 异常消息包含 `__WTREAD_NOT_READERABLE__` → `ReadabilityFailed`（message: `page is not readerable`）
    - 其他 → `JsException`，message 包含异常消息和 `stack`
  - 返回值不是字符串 → `JsException`
  - 用 `JS_ToCStringLen` 复制为 `std::string`；`JS_FreeCString` 有 RAII 保护。
- 使用 `JsGcGuard`：函数返回前调用 `JS_RunGC(runtime)`，及时回收 DOM 循环引用。
- `catch (std::exception&)` / `catch (...)` 兜底转换为 `Internal`。

### 7.6 `isProbablyReaderable()`

- 与 `extractJson()` 类似地管理 JS 参数、HTML 释放、取消/超时、GC、异常。
- 调用 JS 函数：

```js
__wtread_is_probably_readerable(html, url, optionsJson)
```

- 这里传入 `optionsJson = "{}"`，JS 使用默认阈值：
  - `minContentLength = 140`
  - `minScore = 20`
- 返回值通过 `JS_ToBool` 转成 `bool`；`JS_ToBool` 返回负值表示异常 → `JsException`。
- 检测思路在 JS 中实现：
  - 先 `normalizeHtml(html)`，再用 `JSDOMParser` 解析；
  - 遍历 `p`、`pre`、`article`，以及有直接 `<br>` 子节点的 `div`；
  - 跳过不可见节点（`style="display:none"`、`hidden`、`aria-hidden="true"`）；
  - 跳过 `li` 内的 `p`；
  - class/id 命中 unlikelyCandidates 且不命中 okMaybeItsCandidate 的节点跳过；
  - 文本长度需 ≥ `minContentLength`，累计 `sqrt(len - minContentLength)`，超过 `minScore` 返回 true。

### 7.7 `wtread_adapter.js`

文件：`readability_embed/wtread_adapter.js`，整体包在 IIFE 中，只暴露两个全局函数：

```js
global.__wtread_extract = __wtread_extract;
global.__wtread_is_probably_readerable = __wtread_is_probably_readerable;
```

内部辅助函数：

- `isBlockTag(tag)`：块级标签判断。
- `normalizeHtml(html, maxDepth)`：
  - 扫描 HTML 标签，跳过注释、CDATA、`<!...>`、`<?...>`；
  - 对 `area/base/br/col/command/embed/hr/img/input/link/meta/param/source/track/wbr` 等 void 标签自动补 `/>`；
  - 规范化开始标签属性：`JSDOMParser` 要求 `name="value"`，因此把布尔属性（如 `hidden`、`checked`、`disabled`）补成 `name=""`，把未加引号的属性值补成双引号形式，并去掉属性名与 `=` 之间的空白；
  - 对 `script` / `style` / `textarea` / `title` 的原始文本内容，把 `<` 转义为 `&lt;`（JSDOMParser 的 `textContent` 会解码回 `<`），避免内容中的 `<` 干扰解析；
  - 维护开始标签栈，处理缺失结束标签和多余结束标签：遇到结束标签时自动闭合中间未闭合的元素，扫描结束时自动闭合剩余元素；
  - `maxDepth = 0` 表示不限制嵌套层数；`maxDepth > 0` 时，超过层数的开始标签和对应结束标签会被丢弃（拍平），内部文本和子结构保留；
  - 原因：`JSDOMParser` 要求较严格的 XML 风格，未自闭合的 void 标签会被错误解析并丢弃后续内容，深层嵌套也会耗尽 JS 调用栈。
- `normalizeText(text)`：统一换行、压缩空白、合并空行。
- `collectBlocks(root)`：
  - 递归遍历 Readability 返回的内容 DOM；
  - 支持块类型：
    - `h1`~`h6` → `heading` + `level`
    - `p` / 连续 inline 文本 → `paragraph`
    - `ul` / `ol` / `li` → `listItem` + `level` + `ordered`
    - `blockquote` → `quote`
    - `pre` → `code`（保留内部换行和空格）
    - `img` → `image` + `src` + `alt`
    - `hr` → `separator`
  - 对缺失 `</li>` 导致的嵌套 `li` 做兼容：同一层的嵌套 `li` 按兄弟项展开；
  - 忽略 `script` / `style` / `noscript` / `template` / `svg`。
- 深度降级：`MAX_TAG_DEPTH = 128`，`withDepthFallback(html, url, action)`：
  1. 第一次用 `normalizeHtml(html, 0)` + `JSDOMParser.parse()` 完整解析；
  2. 如果解析或后续处理抛出 `Maximum call stack size exceeded` / `stack overflow` 类异常，用 `normalizeHtml(html, MAX_TAG_DEPTH)` 拍平超过 128 层的标签后重新解析并重试一次；
  3. 其他异常不重试，直接抛出。
- `__wtread_extract(html, url, optionsJson)`：
  1. `JSON.parse(optionsJson)`；
  2. 通过 `withDepthFallback` 获取解析后的 `doc`；
  3. 设置 `options.serializer = function (el) { return el; }`，让 Readability 返回内容 DOM 元素便于遍历；
  4. `new Readability(doc, options).parse()`；
  5. 返回 null 时抛 `Error("__WTREAD_NOT_READERABLE__: ...")`；
  6. 取 `article.content` 的 `innerHTML` 作为 `content`；
  7. `collectBlocks(contentEl)` 生成 `blocks`；
  8. 返回 `JSON.stringify({...标准字段..., content, blocks})`。
- `__wtread_is_probably_readerable(html, url, optionsJson)`：同样通过 `withDepthFallback` 获取 DOM，然后实现第 7.6 节的快速检测。

已知限制：

- QuickJS 没有全局 `URL` 对象；Readability/`JSDOMParser` 中 `new URL(...)` 的异常会被 `try/catch` 吞掉，因此相对链接保持原样，不会转成绝对 URL。
- `JSDOMParser` 不是完整 HTML5 解析器；`normalizeHtml` 只处理了常见问题，极端畸形 HTML 可能仍与浏览器/jsdom 有差异。
- 发生栈溢出降级时，超过 `MAX_TAG_DEPTH=128` 层的包裹标签会被拍平；文本内容保留，但超深层的标题/列表/引用/代码块等语义结构可能退化为普通段落。

---

## 8. `ReaderService`

> 对外接口速查见 `core_api.md`；本节侧重实现说明。

### 8.1 配置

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

Result<CoreConfig> loadCoreConfig();
```

`loadCoreConfig()`：

1. 从默认 `CoreConfig` 开始。
2. 读取 `/etc/wtread/config.json`，存在则应用其中字段。
3. 读取 `~/.config/wtread/config.json`（`$HOME` 展开），存在则覆盖前面的值。
4. 文件不存在：跳过。
5. 文件存在但检查/打开/读取失败、JSON 非法、顶层不是对象、字段类型不对：返回 `JsonError`，message 包含路径与字段名。
6. 支持字段：`jsDir`、`userAgent`、`connectTimeoutMs`、`requestTimeoutMs`、`extractionTimeoutMs`、`maxHtmlBytes`、`quickjsMemoryLimitBytes`、`readability.{charThreshold,maxElemsToParse,keepClasses,disableJsonLd,debug}`。
7. 缺失字段保持默认/前一份配置值；未知字段忽略。
8. 数值检查范围：长整数需在 `long` 范围，`int` 需在 `int` 范围，`size_t` 字段需为非负整数。

参考示例：项目根目录 `config_example.json`。

### 8.2 进度与任务类型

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

struct LoadProgress {
  LoadStage stage = LoadStage::Idle;
  std::size_t bytesReceived = 0;
  std::size_t bytesTotal = 0; // 0 表示未知
  std::string message;
};

using LoadId = std::uint64_t;

using ProgressCallback =
    std::function<void(const LoadProgress&)>;
using AsyncProgressCallback =
    std::function<void(LoadId, const LoadProgress&)>;
using LoadCallback =
    std::function<void(LoadId, Result<Article>)>;
```

### 8.3 接口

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

行为说明：

- `create()`：
  1. `loadCoreConfig()` 读取配置；
  2. 调 `create(CoreConfig)`。
- `create(CoreConfig)`：
  1. 调用 `core::curl::Global::acquire()` 确保 libcurl 全局初始化（失败 → `CurlInitFailed`）；
  2. `locateJsDir(config.jsDir)` + `loadJsAssets()`（失败保留原错误码）；
  3. 构造 `Impl`，保存 `config`、`assets`，启动一个 worker 线程。
- `loadSync()`：
  - 在调用线程同步执行完整管线；
  - `progress` 在调用线程回调；
  - 返回的 `Article` 中 `contentHtml` / `textContent` 已被清空。
- `isProbablyReaderable()`：
  - 在调用线程同步执行 `Fetching → Decoding → Checking`；
  - 不提取正文，不生成 JSON/Article；
  - 返回 `Result<bool>`。
- `loadAsync()`：
  - 创建 `shared_ptr<atomic_bool>` 取消标志和 `LoadId`；
  - 把 `Job{id, url, onDone, onProgress, cancel}` 放入队列并唤醒 worker；
  - 服务停止后返回 0 且不调用回调。
- `cancel(id)`：查找 `cancels` 映射并置位对应取消标志；非阻塞。
- `cancelAll()`：置位所有已知任务取消标志。
- `waitIdle()`：等待 `queue.empty() && !busy`；不可在 worker 回调内部调用。
- `shutdown()`：
  1. 设 `stopping = true`；
  2. 置位所有取消标志；
  3. 清空等待队列（被清掉的排队任务不会收到回调）；
  4. 唤醒 worker 并 join（如果在 worker 线程内调用则跳过 join）；
  5. 清空 `cancels`，`busy = false`，唤醒等待者。
  - 幂等；`shutdown()` 返回后不再有新回调。
  - `loadSync` / `isProbablyReaderable` 在停止后返回 `Cancelled`。
- 进度规则：
  - 相同阶段内至少间隔 100ms 才重复上报；
  - 阶段切换立即上报；
  - 回调异常被捕获忽略，不影响加载。
- 回调线程：
  - `loadAsync` 的 `onDone` / `onProgress` 在 worker 线程执行；调用方不得在回调内阻塞主逻辑，也不要在回调里调用 `shutdown`/`waitIdle` 造成自等待。
  - 回调异常由 worker 捕获忽略，线程继续运行。

### 8.4 worker 队列模型

```
ReaderService::Impl
├─ config / assets
├─ mutex + condition_variable
├─ deque<Job> queue
├─ unordered_map<LoadId, shared_ptr<atomic_bool>> cancels
├─ thread worker
├─ atomic<LoadId> nextId = 1
├─ atomic<bool> stopping = false
└─ bool busy = false
```

worker 循环：

1. 等待 `stopping || !queue.empty()`；
2. 取队首 job，`busy = true`；
3. 执行 `executeJob`；
4. 加锁：`cancels.erase(job.id)`、`busy = false`、通知等待者；
5. 回到等待状态；`stopping && queue.empty()` 时退出。

`executeJob`：

- 如果 job 的取消标志已置位：直接生成 `Cancelled` 结果，上报一次 `Failed` 进度，调用 `onDone`；
- 否则执行 `executePipeline()`；
- 无论成功/失败都调用一次 `onDone(id, result)`（若回调非空）。

---

## 9. Service 具体执行过程与内存生命周期

### 9.1 `loadSync` / 异步任务 `executePipeline` 的共同流程

`executePipeline()` 创建 `ProgressEmitter`，调用 `runPipelineStages()`，最后根据结果上报 `Done` 或 `Failed`。

`runPipelineStages()` 分两步：

#### 第一步：`fetchAndDecode()`

1. 检查 `cancel`；已取消 → 立即 `Cancelled`。
2. `normalizeUrl(url)`：
   - 使用 libcurl URL API，分配少量 URL 缓冲区和解析后的字符串；
   - 返回 `std::string normalized`（小内存，函数结束释放）。
3. 上报 `LoadStage::Fetching`。
4. 构造 `FetchOptions`：
   - 从 `CoreConfig` 复制 `connectTimeoutMs` / `requestTimeoutMs` / `maxHtmlBytes` / `userAgent`；
   - `url` 为规范化 URL。
5. 调用 `HttpFetcher::fetch()`：
   - 局部 `HttpFetcher fetcher`；
   - 内部创建 `curl::Easy`（加上全局 `curl::Global`）；
   - 栈上 `TransferContext` 保存 `body`、`headerBuffer`、`contentType`、`charset` 和状态标志；
   - curl 使用完成后 `Easy` 析构，`curl_easy_cleanup`；
   - 返回 `Result<FetchResult>`，其中 `FetchResult::body` 是原始字节。
6. 从 `FetchResult` 中 `std::move` 出：
   - `finalUrl`
   - `charset`
   - `rawBody`（原始字节）
   - 然后 `FetchResult` 离开作用域销毁；`contentType`（小字符串）等随之释放。
7. 检查 `cancel`。
8. 上报 `LoadStage::Decoding`。
9. `decodeHtmlToUtf8(std::move(rawBody), charset)`：
   - 按值参数接管 `rawBody` 缓冲区；
   - UTF-8 路径：原地去 BOM（`erase(0,3)`），直接 `std::move` 返回，不产生第二份大字符串；
   - 非 UTF-8 路径：iconv 输出到新的 UTF-8 `std::string`，转换完成后 `std::string().swap(bytes)` 释放原始字节；
   - 得到的 `DecodedPage` 持有 `finalUrl` 和 UTF-8 `html`。
10. `rawBody` 被显式 `std::string().swap(rawBody)` 清空；`decoded.value` move 出 `html` 后 `reset()`。
11. 返回 `DecodedPage{finalUrl, html}`。

此阶段峰值：

- 抓取期间：curl 内部缓冲 + `TransferContext::body`；
- iconv 转码期间：原始 `bytes` + UTF-8 输出同时存在；
- 转码结束后：仅保留 UTF-8 `html`（+ 小字段 `finalUrl`）。

#### 第二步：提取、解析、裁剪

1. 从 `DecodedPage` `std::move` 出 `finalUrl` / `html`，`DecodedPage` 的 `value.reset()` 立即释放其包装对象。
2. 检查 `cancel`。
3. 上报 `LoadStage::Extracting`。
4. 进入一个作用域创建 `ReadabilityExtractor`：
   - `ReadabilityExtractor::create(assets, quickjsMemoryLimitBytes)`：
     - 分配 `qjs::Runtime` / `qjs::Context`；
     - 设置 QuickJS 内存上限（默认 256 MB）和 2 MB 栈上限；
     - 依次 `JS_Eval` `JSDOMParser.js`、`Readability.js`、`wtread_adapter.js`（脚本驻留在 QuickJS 堆中）；
   - `extractor->extractJson(std::move(html), finalUrl, config.readability, cancel, extractionTimeout)`：
     - `html` 移动进函数；
     - 创建三个 JS 字符串参数（HTML / URL / options JSON），`JS_NewStringLen` 把 HTML 复制进 QuickJS 堆；
     - 创建完 HTML 的 JS 字符串后，`std::string().swap(html)` **立即释放 C++ 侧整份 HTML**；
     - 调用 `__wtread_extract`：
       - JS 内部执行 `normalizeHtml()`（生成规范化 HTML 字符串）、`JSDOMParser.parse()`（DOM 节点）、`Readability.parse()`、`collectBlocks()`、`JSON.stringify()`；
       - 这部分内存都在 QuickJS 堆中，受 `quickjsMemoryLimitBytes` 限制；
       - 中断处理器检查 `cancel` 和 `timeout`；
     - 返回 JS JSON 字符串，通过 `JS_ToCStringLen` 复制到 C++ `std::string json`；
     - 结果 `qjs::Value` 销毁后，`JsGcGuard` 调用 `JS_RunGC(runtime)` 回收 DOM 循环引用；
   - 离开作用域：`ReadabilityExtractor` 析构 → `qjs::Context` / `Runtime` 销毁 → `JS_FreeContext()` → `JS_FreeRuntime()`，释放全部 QuickJS 堆（脚本、DOM、临时字符串）。
   - 此时只剩 C++ 侧的 `json` 字符串和少量字段。
5. 检查 `cancel`。
6. 上报 `LoadStage::Parsing`。
7. `parseArticleJson(std::move(json), finalUrl)`：
   - `json` 移动进函数；
   - `nlohmann::json::parse()` 构造 JSON DOM（`Json root`）；
   - 立刻 `std::string().swap(jsonText)` 释放原始 JSON 字符串；
   - `buildArticle(root, finalUrl)` 把字段复制到 `Article`：
     - 元信息字符串
     - `contentHtml`
     - `textContent`
     - `blocks`（逐项 `ContentBlock`）
   - 返回时 `root` 析构，JSON DOM 全部释放。
8. `pruneArticle(article)`：
   - 若 `blocks` 为空且 `textContent` 非空：生成一个 `Paragraph` fallback；
   - `std::string().swap(article.contentHtml)`；
   - `std::string().swap(article.textContent)`；
   - 最终 `Article` 只保留元信息 + `blocks`（以及 `url`、`length` 等小字段）。
9. 返回 `Result<Article>`：
   - 同步调用：结果直接返回；
   - 异步调用：`executeJob` 调用 `onDone(id, std::move(result))`，随后 job 销毁。

整个过程的驻留内存变化：

| 阶段 | 主要大块内存 | 释放时机 |
|---|---|---|
| 抓取 | curl 缓冲 + `TransferContext::body` | `fetch()` 返回后，body move 到 `rawBody`；fetch 内缓冲销毁 |
| 解码（UTF-8） | `rawBody` → `html` | 同一缓冲区 move，无复制；`rawBody` swap 清空 |
| 解码（iconv） | 原始 `bytes` + UTF-8 输出 | 转换后立即 `swap` 释放原始字节 |
| JS 提取 | QuickJS 堆（HTML 副本、DOM、blocks、JSON 字符串） | `JS_NewStringLen` 后释放 C++ HTML；`JS_RunGC` 回收；extractor 析构时 `JS_FreeRuntime` 全部释放 |
| JSON 解析 | `json` 原始字符串 + nlohmann DOM | `Json::parse` 后立即释放原始字符串；`parseArticleJson` 返回时 DOM 析构 |
| 最终结果 | `Article` 的元信息 + `blocks` | 返回给调用方；`contentHtml` / `textContent` 已被 `pruneArticle` 清空 |

### 9.2 `isProbablyReaderable` 的执行过程

1. 检查服务状态和 `cancel`。
2. `fetchAndDecode()`：与第 9.1 节第一步完全相同，结果 `DecodedPage{finalUrl, html}`。
3. 上报 `LoadStage::Checking`。
4. 创建临时 `ReadabilityExtractor`（独立 QuickJS runtime/context）。
5. 调用 `extractor->isProbablyReaderable(std::move(html), finalUrl, cancel, timeout)`：
   - 将 HTML 复制为 JS 字符串后立即释放 C++ HTML；
   - 调用 `__wtread_is_probably_readerable`；
   - 只返回一个 `bool`，不生成 JSON/Article；
   - JS 执行结束后 `JS_RunGC`。
6. 离开作用域：extractor 析构，QuickJS runtime 释放全部堆内存。
7. 上报 `Done` / `Failed`，返回 `Result<bool>`。

### 9.3 异步任务与内存

- `loadAsync()` 只把 `url`、回调和 `shared_ptr<atomic_bool>` 放入队列，不保存任何 HTML/DOM/JSON/Article。
- worker 一次只执行一个任务，因此同一时刻只存在一条管线的中间内存。
- 任务完成后：
  - 中间大对象已在前述各步释放；
  - 最终 `Article` 通过 `onDone` 移交给调用方；
  - `executeJob` 返回后 `Job`（url、回调）销毁；
  - worker 不缓存结果。
- `shutdown()` 清空等待队列，等待队列中的任务不会执行、不会调用 `onDone`；正在执行的任务被取消并结束。
- `ReaderService::Impl` 在整个生命周期中只长期保留：
  - `CoreConfig`（小字符串）；
  - `JsAssets`（三份 JS 源码字符串，约几十 KB～百 KB）；
  - 队列、取消标志表、互斥量、条件变量、worker 线程。
- 当前没有磁盘缓存实现。

---

## 10. 构建与测试

- `build.zig` 中 app 目标将 `wtread_adapter.js` 与 `JSDOMParser.js`、`Readability.js` 一起安装到 `<prefix>/share/wtread/js/`。
- 手动比对测试：`zig build test`
  - 编译 `test/test_readability.cpp`
  - 编译 `core/Article.cpp`、`HttpFetcher.cpp`、`TextDecode.cpp`、`ReadabilityExtractor.cpp`
  - 编译 embed QuickJS 源码（C 代码固定附加 `-O2`，避免 Debug 构建下 C 栈帧过大导致浅层 HTML 也触发 JS 栈溢出）
  - 链接 libcurl
  - 定义 `WTREAD_TEST_JS_DIR="readability_embed"`
  - 默认使用 fixture `test/fixtures/daringfireball-1`
  - 也支持传入本地 HTML 路径或 `http(s)://` URL 与输出前缀
  - 生成 `test/output/<prefix>-metadata.json` 和 `test/output/<prefix>.html`，供人工对比

---

## 11. ArticleFile 磁盘格式

`ArticleFile` 把裁剪后的 `Article`（元信息 + `blocks`）格式化成连续正文，写入固定大小 chunk 的磁盘文件，并提供按块读取和阅读进度接口。它不包含滑动窗口/换行逻辑，这些属于调用方。

- 完整格式规范与接口说明：`core_format.md`
- 代码：`src/core/ArticleFile.hpp` / `src/core/ArticleFile.cpp`
