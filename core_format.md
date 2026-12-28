# ArticleFile 磁盘格式与接口（core）

头文件：

```cpp
#include "core/ArticleFile.hpp"
```

`ArticleFile` 负责把裁剪后的 `core::Article` 格式化成连续文本，写成固定大小 chunk 的磁盘文件，并提供按块读取和阅读进度接口。

**滑动窗口、预取、释放、跨 chunk 拼接、终端换行、滚动都归 UI 负责。Core 只负责文件格式和指定 chunk 的读取。**

---

## 1. 文件整体布局

```text
+------------------------------------+  offset 0
| 固定 Header（256 字节）            |
+------------------------------------+  offset 256
| Metadata JSON（UTF-8）             |
+------------------------------------+  offset dataOffset（4096 对齐）
| Chunk slot 0                       |
| Chunk slot 1                       |
| ...                                |
+------------------------------------+
```

- 所有整数使用**小端序、固定宽度**，不是 C++ struct 直接落盘。
- Header 固定 256 字节。
- Metadata 紧跟在 Header 后面，长度由 Header 的 `metadataLength` 给出。
- 正文区从 `dataOffset` 开始，`dataOffset` 必须是 4096 的倍数。
- Chunk slot 大小固定：`slotSize = 4 + chunkSize`。
- 默认 `chunkSize = 8192`（可写范围 `[256, 1048576]`）。
- 默认 `slotSize = 8196`。

---

## 2. Header 字段（v1）

所有字段都按小端序写入/读取：

| 文件偏移 | 大小 | 字段 | 类型 | 说明 |
|---:|---:|---|---|---|
| 0 | 4 | `magic` | bytes | 固定为 ASCII `"WTRD"` |
| 4 | 4 | `version` | u32 | 当前为 `1` |
| 8 | 4 | `headerSize` | u32 | 固定为 `256` |
| 12 | 4 | `chunkSize` | u32 | 每个 chunk 的正文容量，默认 `8192` |
| 16 | 4 | `slotSize` | u32 | 必须等于 `chunkSize + 4` |
| 20 | 4 | `flags` | u32 | 当前为 `0` |
| 24 | 8 | `chunkCount` | u64 | chunk 数量，可以为 `0` |
| 32 | 8 | `metadataOffset` | u64 | 固定为 `256` |
| 40 | 8 | `metadataLength` | u64 | Metadata JSON 的字节数 |
| 48 | 8 | `dataOffset` | u64 | 第一个 chunk slot 的偏移，4096 对齐 |
| 56 | 8 | `contentHash` | u64 | 格式化正文的 FNV-1a 64 |
| 64 | 8 | `progressChunk` | u64 | 阅读进度：chunk 编号 |
| 72 | 4 | `progressOffset` | u32 | 阅读进度：chunk 内 UTF-8 字节偏移 |
| 76 | 4 | `reserved` | u32 | 固定为 `0` |
| 80 | 176 | `reserved` | bytes | 固定为 `0` |

规则：

- `version != 1`、`magic` 不匹配、`headerSize != 256`、`flags != 0` 都视为不支持的文件。
- `progressChunk` 和 `progressOffset` 在写入新文件时都写 `0`。
- 更新阅读进度只需用 `pwrite` 写文件偏移 64 开始的 12 字节，不重写 Header 其他部分。
- `contentHash` 覆盖格式化后全部正文文本字节，不包含 Header、Metadata JSON、padding。

---

## 3. Metadata JSON

Header 后紧跟一段 UTF-8 JSON，文本由 `nlohmann/ordered_json` 生成。

字段：

```json
{
  "url": "https://example.com/article",
  "title": "文章标题",
  "byline": "作者",
  "dir": "ltr",
  "lang": "zh-CN",
  "siteName": "站点名",
  "publishedTime": "2024-01-02T03:04:05Z",
  "excerpt": "摘要",
  "length": 1234
}
```

对应结构：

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
```

读取规则：

- 缺失字段或 `null` → 空字符串 / `0`
- 字符串字段不是字符串 → `JsonError`
- `length` 不是非负整数 → `JsonError`
- JSON 语法错误 / 顶层不是对象 → `JsonError`

Metadata 末尾到 `dataOffset` 之间用 `0` 填充，不计入正文内容和 `contentHash`。

---

## 4. Chunk slot 格式

每个 slot 固定大小：

```text
slotSize = 4 + chunkSize
```

内容：

```text
+----------------+----------------------------------+----------------------+
| usedLength u32 | text bytes（usedLength 字节）     | padding（补 0）       |
+----------------+----------------------------------+----------------------+
  offset 0          offset 4                           offset 4 + chunkSize
```

- `usedLength`：小端序 u32，满足 `0 <= usedLength <= chunkSize`
- `text bytes`：格式化正文的 UTF-8 字节片段，**不含 padding**
- `padding`：补 `0` 到 `chunkSize` 字节

第 `i` 个 chunk 的 slot 文件偏移：

```text
slotOffset(i) = dataOffset + i * slotSize
```

### UTF-8 边界

写入时按 UTF-8 码点切分：

- 如果当前 chunk 剩余空间放不下下一个完整字符，先 flush 当前 chunk
- 该字符放到下一个 chunk
- 每个 chunk 的 `text` 自身是合法 UTF-8
- 拼接所有 chunk 的 `text` 能精确还原完整 formatted text
- **chunk 边界不会隐含插入换行、空格或分隔符**

注意：chunk 是物理存储分块，可能把同一个段落拆到相邻 chunk。UI 读取相邻 chunk 后应按连续文本重新拼接和换行。

---

## 5. 正文格式化规则

`ArticleFile::write()` 只使用 `Article` 的元信息和 `blocks`，忽略 `contentHtml` / `textContent`。

格式化规则（固定，UI 不需要知道原 block 类型）：

- 第一行固定写入格式版本标记 `!wtread-fmt 2\n`（解析时跳过该行）；缺少该标记的文件视为不支持的旧格式并拒绝打开
- 换行归一化：`\r\n`、`\r` → `\n`
- 块与块之间插入一个空行（两个 `\n`）
- 最终文本如果非空，以单个 `\n` 结尾；开头无空行
- `Paragraph`：逐行写入文本；若某一行本身会被误认为标题 / 列表 / 代码围栏 / 引用 / 图片 / 分隔线 / 已是反斜杠开头，则在该行行首加一个 `\` 转义；解析时对行首 `\` 去掉一个并作为普通段落文本输出
- `Heading`：写为 Markdown 风格标题 `#` * level + 空格 + 文本（level 限制在 1..6，标题内换行压成空格），前后由块分隔空行隔开
- `ListItem`：
  - 层级 `level` 限制在 `0..32`
  - 缩进：`2 * level` 个空格
  - 无序：前缀 `"• "`
  - 有序：同层级连续编号，前缀 `"1. "`、`"2. "`...
  - 多行列表项：后续行使用缩进 + 两个空格 + 一个 `\` 转义符，再跟正文；解析时去掉该 `\`，避免正文内容以列表标记开头时被误识别为新的列表项
  - 遇到非 `ListItem` 块时有序计数器清零
- `Quote`：每行前缀 `"│ "`，多行之间保留 `\n`；内容本身以标记字符开头不会被再次解析
- `Code`：前后各写一行由反引号组成的围栏；围栏长度 = `max(3, 正文中最长连续反引号数 + 1)`，因此代码正文里即使包含 ```` ``` ```` 也不会提前结束代码块；围栏内保留内部原始换行和缩进，仅做换行归一化
- `Image`：
  - alt/src 中的 `\r` / `\n` 替换为空格
  - 有 alt 和 src：`[图片: <alt>] (<src>)`
  - 只有 alt：`[图片: <alt>]`
  - 只有 src：`[图片] (<src>)`
  - 都没有：`[图片]`
- `Separator`：固定字符串 `"────────────────"`（16 个 U+2500）
- 纯空白文本的 Paragraph / Heading / ListItem / Quote / Code 不输出
- 没有任何可输出块时：`chunkCount = 0`，正文区为空

正文里的 `!wtread-fmt 2` 版本行、标题 `#` 前缀、代码块反引号围栏、列表前缀、引用前缀、图片占位和分隔线本身就携带了样式信息，因此阅读端可以直接从 `.wtrd` 的格式化文本恢复段落 / 标题 / 列表 / 引用 / 代码块样式，**不再需要 `.blocks.json` sidecar**。

转义规则保证正文内容和结构标记不会冲突：

- 正文行如果本身以 `\`、`#`、`` ` ``、`│ `、`[图片`、`• `、`◦ `、`N. `、`─` 等结构标记开头，写入时会加一个前导 `\`
- 解析时看到行首 `\` 会去掉一个 `\` 并作为普通段落文本处理，不再识别内部标记
- 列表续行统一带 `\` 转义，因此续行正文即使以 `• ` 开头也不会被当成新列表项
- 代码块围栏长度动态选择，超过代码正文里的最长连续反引号数，因此代码含反引号也不会与围栏冲突

阅读端不再兼容没有 `!wtread-fmt 2` 标记行的旧版 v1 正文格式；缺少该标记时会返回不支持的格式错误。

`contentHash` 使用 FNV-1a 64 计算格式化正文的全部字节：

```text
offset_basis = 14695981039346656037
prime        = 1099511628211
```

---

## 6. 写入过程

`ArticleFile::write()` 的内存和文件行为：

1. 校验 `chunkSize` 和 `path`
2. 自动创建父目录（如果不存在）
3. 创建临时文件 `<path>.tmp`
4. 写入 256 字节 Header 占位
5. 写入 Metadata JSON
6. 写 0 补齐到 4096 对齐的 `dataOffset`
7. 遍历 `Article.blocks`，通过 `ChunkWriter` 流式格式化：
   - 不需要把整篇 formatted text 拼成一个完整 `std::string`
   - 只有当前 chunk 缓冲区（默认 8 KiB）
   - 按 UTF-8 码点安全切块
   - 增量更新 FNV-1a `contentHash`
   - 满一个 slot 就写入 `[usedLength][payload][padding]`
8. 写完当前缓冲区最后一个 partial chunk（如果非空）
9. `pwrite` 回写最终 Header：
   - `chunkCount`
   - `metadataLength`
   - `dataOffset`
   - `contentHash`
   - `progressChunk = 0`
   - `progressOffset = 0`
10. 关闭临时文件，`rename` 原子替换目标文件
11. 任何步骤失败都可能清理 `<path>.tmp`

覆盖已有文件时旧文件会被替换，阅读进度重置为 `{0, 0}`。

---

## 7. 读取接口

```cpp
struct Chunk {
  std::uint64_t index = 0;
  std::string text;  // usedLength 字节，合法 UTF-8
};

struct ReadingProgress {
  std::uint64_t chunkIndex = 0;
  std::uint32_t offsetInChunk = 0;  // UTF-8 字节边界
};

class ArticleFile {
 public:
  static Status write(const std::filesystem::path& path,
                      const Article& article,
                      std::uint32_t chunkSize = 8192);

  static Result<std::unique_ptr<ArticleFile>> open(
      const std::filesystem::path& path,
      bool writable = false);

  ~ArticleFile();

  ArticleFile(const ArticleFile&) = delete;
  ArticleFile& operator=(const ArticleFile&) = delete;

  const ArticleMetadata& metadata() const noexcept;
  std::uint64_t contentHash() const noexcept;
  std::uint32_t chunkSize() const noexcept;
  std::uint64_t chunkCount() const noexcept;
  const std::filesystem::path& path() const noexcept;

  Result<Chunk> readChunk(std::uint64_t index) const;

  Result<ReadingProgress> readProgress() const;

  Status updateProgress(std::uint64_t chunkIndex,
                        std::uint32_t offsetInChunk);
};
```

### `ArticleFile::open(path, writable)`

- `writable = false`：只读打开，不允许 `updateProgress()`
- `writable = true`：读写打开，允许 `updateProgress()`
- 打开后校验：
  - 文件至少有 256 字节
  - `magic == "WTRD"`
  - `version == 1`
  - `headerSize == 256`
  - `chunkSize` 在 `[256, 1 MiB]`
  - `slotSize == chunkSize + 4`
  - `metadataOffset == 256`
  - `metadataOffset + metadataLength <= 文件大小`
  - `dataOffset` 4096 对齐且不越界
  - `chunkCount * slotSize` 不溢出且不超出文件大小
- 读取并解析 Metadata JSON
- 校验失败返回：
  - 格式/IO/截断：`Internal`
  - Metadata JSON 问题：`JsonError`

### `readChunk(index)`

- 需要 `index < chunkCount()`，否则返回 `Internal`
- 计算偏移：

```cpp
slotOffset = dataOffset + index * (4 + chunkSize);
```

- 用 `pread` 读取整个 slot（不改变文件读写位置，可并发调用）
- 读取前 4 字节 `usedLength`
- 校验 `usedLength <= chunkSize`
- 返回：

```cpp
Chunk{ index, std::string(payload, usedLength) }
```

- 不返回 padding

### `readProgress()`

- 读取 Header 文件偏移 64 的 12 字节
- 返回 `ReadingProgress{chunkIndex, offsetInChunk}`
- 校验失败时回退为 `{0, 0}`：
  - `chunkCount == 0`
  - `chunkIndex >= chunkCount`
  - `offsetInChunk > chunkSize`

### `updateProgress(chunkIndex, offsetInChunk)`

- 必须通过 `open(path, /*writable=*/true)` 打开，否则返回 `Internal`
- 校验：
  - `chunkCount == 0`：只允许 `{0, 0}`
  - `chunkIndex < chunkCount`
  - `offsetInChunk <= chunkSize`
  - `offsetInChunk <= 该 chunk 的 usedLength`
  - 如果 `offsetInChunk < usedLength`，该位置字节不能是 UTF-8 continuation 字节（`byte & 0xC0 != 0x80`）
- 用 `pwrite` 只写 Header 偏移 64 开始的 12 字节
- 使用内部互斥锁保护进度更新；不修改正文、Metadata、`contentHash`

---

## 8. Core 与 UI 的职责边界

Core 提供：

```text
ArticleFile::write(path, article, chunkSize?)
ArticleFile::open(path, writable?)
  ├─ metadata()
  ├─ chunkCount()
  ├─ chunkSize()
  ├─ readChunk(index)
  ├─ readProgress()
  └─ updateProgress(chunkIndex, offsetInChunk)
```

UI 负责：

- 滑动窗口：保留当前 chunk 前后若干块
- 读取缺少的 chunk：按需调用 `readChunk(index)`
- 释放离开窗口的 chunk
- 把窗口内相邻 chunk 的 `text` 直接拼接成连续文本
- 按当前终端宽度换行（CJK 宽字符处理）
- 滚动时计算新的视口位置
- 滚动停止后 debounce 调用 `updateProgress(chunkIndex, offsetInChunk)`
- 终端宽度变化时根据 `ReadingProgress` 重新定位
- 不假设 chunk 边界等于段落边界；不要在每个 chunk 末尾强制换行

阅读进度语义：

```text
chunkIndex = 阅读位置所在 chunk 编号
offsetInChunk = 该 chunk 的 text 内，阅读位置对应的 UTF-8 字节偏移
```

因为不保存“第几行”，终端宽度变化不会让进度失效；UI 只需要按当前宽度重新换行并定位到该字符偏移附近。

---

## 9. 示例

```cpp
core::Article article = /* loadSync / loadAsync 返回的 Article */;

auto writeStatus = core::ArticleFile::write(
    "/home/user/.cache/wtread/articles/abc123.wtrd", article);
if (!writeStatus) {
  // writeStatus.error->code / message
}

auto fileResult = core::ArticleFile::open(
    "/home/user/.cache/wtread/articles/abc123.wtrd", /*writable=*/true);
if (!fileResult) {
  // fileResult.error
}
auto& file = **fileResult.value;

// 初始进度
auto progress = file.readProgress();
std::uint64_t startChunk = progress ? progress.value->chunkIndex : 0;

// UI 读取窗口需要的 chunk
std::string windowText;
for (std::uint64_t i = startChunk;
     i < file.chunkCount() && i < startChunk + 3; ++i) {
  auto chunk = file.readChunk(i);
  if (!chunk) { /* handle error */ break; }
  windowText += chunk.value->text;
}

// 滚动停止后保存进度（offset 必须是 UTF-8 字符边界）
file.updateProgress(startChunk, 0);
```

---

## 10. 构建接入

`ArticleFile` 实现文件：

```text
src/core/ArticleFile.hpp
src/core/ArticleFile.cpp
```

接入 app target 时把 `core/ArticleFile.cpp` 加入 `app_sources`。它只依赖 C++17 标准库 + nlohmann/json + POSIX `open/pread/pwrite/rename`，不依赖 curl、QuickJS、iconv，也不依赖 UI。
