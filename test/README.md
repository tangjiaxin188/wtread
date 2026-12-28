# 手动比对测试

默认测试使用从 `readability/test/test-pages/` 选的 `daringfireball-1`：

- `test/fixtures/daringfireball-1/source.html`：输入网页
- `test/fixtures/daringfireball-1/expected-metadata.json`：readability 期望的元数据
- `test/fixtures/daringfireball-1/expected.html`：readability 期望的处理后文档

## 运行

在项目根目录执行：

```bash
zig build test
```

也可以传入一个 HTML 地址（支持本地路径、目录、`http://` 或 `https://` URL）和可选的输出前缀：

```bash
# 本地 HTML 文件
zig build test -- path/to/page.html mypage

# 本地 fixture 目录（读取其中的 source.html）
zig build test -- test/fixtures/daringfireball-1 fp-test

# 远程/本地 HTTP 地址
zig build test -- http://127.0.0.1:8765/article url-test
zig build test -- https://example.com/article example
```

参数格式：

```text
test_readability [<html-address>] [<output-prefix>]
```

- 不传参数：使用 `test/fixtures/daringfireball-1`
- 传目录：读取 `<dir>/source.html`，如果存在同目录的 `expected-metadata.json` / `expected.html` 就一起打印对比
- 传文件：读取该 HTML 文件；如果同目录有 `expected-*.json/html` 会自动对比
- 传 `http(s)://...`：通过 `core::HttpFetcher` 抓取，再依次做 `TextDecode`、Readability 提取
- 输出前缀默认：目录/文件名推导，URL 默认 `generated`

`zig build test` 的编译逻辑在 `build.zig` 的 `test` step 中：

- 编译 `test/test_readability.cpp`
- 编译 `src/core/Article.cpp`、`HttpFetcher.cpp`、`TextDecode.cpp`、`ReadabilityExtractor.cpp`
- 编译 embed 的 QuickJS C 源码
- 链接 libcurl（用于 URL 模式）
- 定义 `WTREAD_TEST_JS_DIR="readability_embed"`，直接使用仓库内 embed 的 JS 目录

测试会生成：

- `test/output/<prefix>-metadata.json`
- `test/output/<prefix>.html`

## 手动比对

默认 fixture 的对比命令：

```bash
diff -u test/fixtures/daringfireball-1/expected-metadata.json \
        test/output/daringfireball-1-metadata.json

diff -u test/fixtures/daringfireball-1/expected.html \
        test/output/daringfireball-1.html
```

测试不会自动断言两者完全一致，退出码只代表整条处理链路成功执行完毕；是否足够接近由人工判断。

### 可能看到的差异

- HTML 缩进、属性顺序、空白可能不同
- `expected.html` 里的相对链接被转换成了 `http://fakehost/...`；当前 QuickJS 环境没有提供 `URL` 全局对象，生成文档中的链接可能仍是相对路径
- 图片/链接等属性的序列化方式可能和 jsdom 略有不同

只要正文结构、标题、段落、列表、引用、代码块和大部分属性接近即可。

## 生成超大 `.wtrd` 测试文件

需要测试大文件打开、滚动、目录和进度保存时，可以运行：

```bash
# 默认在 test/output/large-test.wtrd 生成约 64 MiB 的测试文件
test/gen_large_wtrd.sh

# 指定大小（MiB）
test/gen_large_wtrd.sh --size-mb 32

# 指定输出路径和 chunk 大小
test/gen_large_wtrd.sh --size-mb 100 \
  --chunk-size 8192 \
  --output test/output/big.wtrd

# 直接用软件打开
./zig-out/bin/wtread test/output/large-test.wtrd

# 用完清理
rm -f test/output/large-test.wtrd
```

脚本默认把文件写在 `test/output/`（该目录已被 `.gitignore` 忽略），不会往 `/tmp` 里丢临时文件。生成的内容包含新版格式标识、标题、中英文长段落、列表、引用、图片占位、分隔线和代码块。
