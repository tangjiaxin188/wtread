# wtread

<p align="center">
  <a href="https://github.com/ziglang/zig"><img alt="Zig 0.17.1 MIT" src="https://img.shields.io/badge/Zig-0.17.1_MIT-F7A41D?style=flat-square"></a>
  <a href="https://github.com/ArthurSonzogni/FTXUI"><img alt="FTXUI 7.0.3 MIT" src="https://img.shields.io/badge/FTXUI-7.0.3_MIT-00A8E8?style=flat-square"></a>
  <a href="https://github.com/quickjs-ng/quickjs"><img alt="QuickJS-ng 0.19.0 MIT" src="https://img.shields.io/badge/QuickJS--ng-0.19.0_MIT-4B8BBE?style=flat-square"></a>
  <a href="https://github.com/mozilla/readability"><img alt="Readability 0.6.0 Apache-2.0" src="https://img.shields.io/badge/Readability-0.6.0_Apache--2.0-FF7139?style=flat-square"></a>
  <a href="https://github.com/nlohmann/json"><img alt="nlohmann/json 3.12.0 MIT" src="https://img.shields.io/badge/nlohmann%2Fjson-3.12.0_MIT-009EE3?style=flat-square"></a>
  <a href="https://github.com/curl/curl"><img alt="libcurl 8.24.0 curl" src="https://img.shields.io/badge/libcurl-8.24.0_curl-073551?style=flat-square"></a>
</p>

<p align="center">
  <img alt="wtread screenshot" src="screenshot.png" width="720">
</p>

`wtread` 是一个运行在终端里的网页阅读器：抓取网页后用 Mozilla Readability 提取正文，以分块文件格式保存到本地，并在终端中提供标签页、目录跳转、排版样式、鼠标操作和自动翻页等阅读功能。

## 编译

### 环境要求

- Zig `0.17.1`
- 系统 `libcurl` 开发库

Debian / Ubuntu 可安装：

```bash
sudo apt install libcurl4-openssl-dev
```

默认使用仓库内嵌的 FTXUI、QuickJS、Readability JS 和 nlohmann/json，不需要额外安装这些库。

### 构建

```bash
zig build -Doptimize=ReleaseSafe
```

构建产物：

```text
zig-out/bin/wtread
zig-out/share/wtread/js/
```

### 运行

```bash
# 打开网页文章
./zig-out/bin/wtread https://example.com/article

# 打开本地 .wtrd 文档
./zig-out/bin/wtread article.wtrd

# 查看可用参数
./zig-out/bin/wtread --help
```

## 许可证

本项目使用 MIT License，详见 [LICENSE](LICENSE)。内嵌第三方组件的许可证位于各 `*_embed/` 目录中。
