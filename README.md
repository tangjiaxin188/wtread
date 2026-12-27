# wtread

[![Zig](https://img.shields.io/badge/Zig-0.17.1-F7A41D?style=flat-square&logo=zig&logoColor=white)](https://ziglang.org/) [![C++](https://img.shields.io/badge/C%2B%2B-17-00599C?style=flat-square&logo=cplusplus&logoColor=white)](https://isocpp.org/) [![FTXUI](https://img.shields.io/badge/FTXUI-UI-00A8E8?style=flat-square&logo=github&logoColor=white)](https://github.com/ArthurSonzogni/FTXUI) [![QuickJS-ng](https://img.shields.io/badge/QuickJS--ng-JS-4B8BBE?style=flat-square&logo=javascript&logoColor=white)](https://github.com/quickjs-ng/quickjs) [![Readability](https://img.shields.io/badge/Readability-Extractor-FF7139?style=flat-square&logo=firefox&logoColor=white)](https://github.com/mozilla/readability) [![nlohmann/json](https://img.shields.io/badge/nlohmann%2Fjson-JSON-009EE3?style=flat-square&logo=json&logoColor=white)](https://github.com/nlohmann/json) [![libcurl](https://img.shields.io/badge/libcurl-HTTP-073551?style=flat-square&logo=curl&logoColor=white)](https://curl.se/libcurl/)

![screenshot](screenshot.png)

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
