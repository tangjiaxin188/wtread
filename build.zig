const std = @import("std");
const builtin = @import("builtin");

// ============================================================================
// wtread —— 基于 FTXUI + QuickJS + Readability 的 TUI 阅读器构建脚本
//
// 可选参数：
//   zig build -Doptimize=debug|safe|fast|small
//       标准优化模式，默认 debug。
//   zig build -Dtarget=<triple>
//       目标平台，默认本机。
//   zig build -Ddev-warnings=true|false
//       开启 FTXUI/应用 C++ 源码的严格警告集合并把警告当作错误（-Werror），
//       默认 false。该选项不影响 QuickJS 的 C 源码。
//
//   zig build -Dcurl=lib|cli
//       HTTP 抓取后端（默认 auto）：
//         lib  使用系统 libcurl（链接 -lcurl，需要 curl 开发库）；
//         cli  运行时调用命令行 curl，不链接 libcurl，适合 musl 静态/交叉构建。
//         auto 目标为 musl 且不是“原生 musl 宿主 + 未显式指定 target”时选 cli，
//         其余情况选 lib。
//
//   zig build -Dshared=true|false
//       是否使用系统共享 libc++ 动态链接（默认 false，使用 Zig 自带静态 libc++）。
//       shared=true 时必须提供绝对路径：
//         -Dcxx-include=/绝对路径/c++/include
//         -Dcxx-lib=/绝对路径/libc++.so [-Dcxx-lib=/绝对路径/libgcc_s.so.1]
//
//   zig build -Dftxui=embed|system
//       使用内嵌 FTXUI（FTXUI_embed，默认）或系统 FTXUI（链接
//       -lftxui-component/-lftxui-dom/-lftxui-screen，头文件用系统默认路径）。
//       可选：-Dftxui-include=<dir>  -Dftxui-lib-dir=<dir>
//
//   zig build -Dquickjs=embed|system
//       使用内嵌 QuickJS（quickjs_embed，默认）或系统 QuickJS。
//       可选：-Dquickjs-include=<dir>  -Dquickjs-lib-dir=<dir>
//             -Dquickjs-lib-name=<name>（默认 qjs，即 quickjs-ng 的库名；
//             Bellard 原版可用 quickjs）
//
//   zig build -Dreadability=embed|system
//       使用内嵌 JS（readability_embed，默认，随程序安装到 share/）或系统
//       readability（不安装 JS，并定义宏 WTREAD_READABILITY_DIR 供程序查找）。
//       可选：-Dreadability-dir=<dir>（system 模式默认 /usr/share/readability）
//
// 输出目录（使用 zig build -p <prefix> 可改前缀）：
//   <prefix>/bin/wtread
//   <prefix>/share/wtread/js/{JSDOMParser.js,Readability.js,LICENSE.md}
//   （仅 -Dreadability=embed 时安装 JS 资源）
//
// QuickJS 的 C 代码与应用 C++ 代码直接编译进同一个可执行文件，不再构建/安装
// 单独的 FTXUI 库或头文件。
//
// 目标平台限制：
//   - 从非 musl 宿主交叉编译到 musl target 会被阻止：系统 libcurl 通常是 glibc ABI；
//   - Alpine 等原生 musl 系统可以使用系统 musl libcurl（需安装 curl-dev）。
//
// 其他依赖：
//   - libcurl：仅使用系统库（链接 -lcurl，不内嵌源码）；
//   - nlohmann/json：内嵌于 nlohmann_json_embed/（仅头文件）；
//   - readability 的 JSDOMParser.js：已包含在 readability_embed/ 中。
// ============================================================================
const AppConfig = struct {
    const cxx_std = "c++17";
    const extra_cxx_flags = [_][]const u8{};
};

const DepSource = enum { embed, system };

const CxxConfig = struct {
    include_dir: []const u8,
    libs: []const []const u8,
};

// quickjs-ng 是 C 代码，不能套用 C++ 的 -std=c++17/警告参数，
// 通过独立的编译参数传入。
const QuickJsConfig = struct {
    const root = "quickjs_embed";
    const c_std = "gnu11";
    const sources = [_][]const u8{
        "quickjs.c",
        "dtoa.c",
        "libregexp.c",
        "libunicode.c",
        "quickjs-libc.c",
    };
};

// 随程序分发的 readability JS 资源（可在 QuickJS 中直接全局求值）。
// 不包含：
//   - index.js：CommonJS require，QuickJS 无法直接加载；
//   - Readability-readerable.js：依赖 JSDOMParser 未实现的 querySelectorAll；
//   - index.d.ts：仅类型声明。
const JsAssets = struct {
    const root = "readability_embed";
    const files = [_][]const u8{
        "JSDOMParser.js",
        "Readability.js",
        "wtread_adapter.js",
    };
    const license = "LICENSE.md";
};

// App 名称直接从 build.zig.zon 的 .name 读取（Zig 枚举字面量会转成字符串）。
const app_name = @tagName(@import("build.zig.zon").name);
// 版本号唯一来源：build.zig.zon 的 .version，编译时注入 WTREAD_VERSION 宏。
const app_version = @import("build.zig.zon").version;

// App 源文件列表（相对于 src/），新增源文件直接在这里追加。
const app_sources = [_][]const u8{
    "main.cpp",
    "core/Article.cpp",
    "core/ArticleFile.cpp",
    "core/HttpFetcher.cpp",
    "core/TextDecode.cpp",
    "core/ReadabilityExtractor.cpp",
    "core/ReaderService.cpp",
    "ui/ReaderUi.cpp",
};

/// shared 模式：使用用户提供的系统 C++ 头文件目录和运行时库。
fn addCxxRuntime(mod: *std.Build.Module, cxx: CxxConfig) void {
    mod.addIncludePath(.{ .cwd_relative = cxx.include_dir });
    for (cxx.libs) |lib| {
        mod.addObjectFile(.{ .cwd_relative = lib });
    }
}

/// 把系统 C++ 运行时库所在目录加入 ELF RUNPATH。
fn addCxxRPaths(
    mod: *std.Build.Module,
    target: std.Build.ResolvedTarget,
    cxx: CxxConfig,
) void {
    if (target.result.os.tag != .linux) return;
    for (cxx.libs) |lib| {
        if (std.fs.path.dirname(lib)) |dir| {
            mod.addRPath(.{ .cwd_relative = dir });
        }
    }
}

/// 按目标平台链接所需的系统库。
/// - Windows / WASI / Android：系统 C 运行库已包含所需符号，不额外链接。
/// - macOS / iOS 等 Darwin：libSystem 已包含 m / dl / pthread。
/// - Linux（非 Android）：m、pthread、dl 通常需要显式链接。
/// - FreeBSD / OpenBSD / NetBSD / DragonFly：只需显式链接 libm，
///   dlopen 与 pthread 由 libc 提供。
fn linkPlatformLibraries(
    mod: *std.Build.Module,
    target: std.Build.ResolvedTarget,
) void {
    const result = target.result;
    const os_tag = result.os.tag;
    const abi = result.abi;

    if (os_tag == .windows or os_tag == .wasi or abi.isAndroid()) {
        return;
    }
    if (os_tag.isDarwin()) {
        return;
    }
    if (os_tag == .linux) {
        mod.linkSystemLibrary("m", .{});
        mod.linkSystemLibrary("pthread", .{});
        mod.linkSystemLibrary("dl", .{});
        return;
    }
    const is_bsd = switch (os_tag) {
        .freebsd, .openbsd, .netbsd, .dragonfly => true,
        else => false,
    };
    if (is_bsd) {
        mod.linkSystemLibrary("m", .{});
    }
}

/// 所有 C++ 翻译单元共用的编译参数。
fn cxxSourceFlags(b: *std.Build, dev_warnings: bool, is_musl: bool) []const []const u8 {
    const allocator = b.allocator;
    var flags: std.ArrayList([]const u8) = .empty;
    const cxx_flag = b.fmt("-std={s}", .{AppConfig.cxx_std});
    flags.appendSlice(allocator, &.{cxx_flag}) catch @panic("OOM");
    flags.appendSlice(allocator, &AppConfig.extra_cxx_flags) catch @panic("OOM");
    if (dev_warnings) {
        flags.appendSlice(allocator, &.{
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wcast-align",
            "-Wdeprecated",
            "-Wmissing-declarations",
            "-Wnon-virtual-dtor",
            "-Wnull-dereference",
            "-Woverloaded-virtual",
            "-Wpedantic",
            "-Wshadow",
            "-Wunused",
        }) catch @panic("OOM");
        if (is_musl) {
            // musl 的 sys/poll.h 兼容头会触发 FTXUI 的 #warning；不改上游源码，
            // musl 目标下保留警告但不因该兼容提示中断 -Werror 构建。
            flags.append(allocator, "-Wno-error=cpp") catch @panic("OOM");
        }
    }
    return flags.toOwnedSlice(allocator) catch @panic("OOM");
}

/// 内嵌 FTXUI 全部源码（screen + dom + component）。
const ftxui_sources = [_][]const u8{
    // screen
    "ftxui/screen/box.cpp",
    "ftxui/screen/color.cpp",
    "ftxui/screen/color_info.cpp",
    "ftxui/screen/surface.cpp",
    "ftxui/screen/screen.cpp",
    "ftxui/screen/string.cpp",
    "ftxui/screen/terminal.cpp",
    "ftxui/util/ref.cpp",
    // dom
    "ftxui/dom/automerge.cpp",
    "ftxui/dom/blink.cpp",
    "ftxui/dom/bold.cpp",
    "ftxui/dom/border.cpp",
    "ftxui/dom/box_helper.cpp",
    "ftxui/dom/canvas.cpp",
    "ftxui/dom/clear_under.cpp",
    "ftxui/dom/color.cpp",
    "ftxui/dom/composite_decorator.cpp",
    "ftxui/dom/dbox.cpp",
    "ftxui/dom/dim.cpp",
    "ftxui/dom/flex.cpp",
    "ftxui/dom/flexbox.cpp",
    "ftxui/dom/flexbox_config.cpp",
    "ftxui/dom/flexbox_helper.cpp",
    "ftxui/dom/focus.cpp",
    "ftxui/dom/frame.cpp",
    "ftxui/dom/gauge.cpp",
    "ftxui/dom/graph.cpp",
    "ftxui/dom/gridbox.cpp",
    "ftxui/dom/hbox.cpp",
    "ftxui/dom/hyperlink.cpp",
    "ftxui/dom/inverted.cpp",
    "ftxui/dom/italic.cpp",
    "ftxui/dom/linear_gradient.cpp",
    "ftxui/dom/node.cpp",
    "ftxui/dom/node_decorator.cpp",
    "ftxui/dom/paragraph.cpp",
    "ftxui/dom/reflect.cpp",
    "ftxui/dom/scroll_indicator.cpp",
    "ftxui/dom/selection.cpp",
    "ftxui/dom/selection_style.cpp",
    "ftxui/dom/separator.cpp",
    "ftxui/dom/size.cpp",
    "ftxui/dom/spinner.cpp",
    "ftxui/dom/strikethrough.cpp",
    "ftxui/dom/table.cpp",
    "ftxui/dom/text.cpp",
    "ftxui/dom/underlined.cpp",
    "ftxui/dom/underlined_double.cpp",
    "ftxui/dom/util.cpp",
    "ftxui/dom/vbox.cpp",
    // component
    // 注：ftxui/component/loop.cpp 不属于上游库构建，Loop 实现位于 app.cpp。
    "ftxui/component/animation.cpp",
    "ftxui/component/button.cpp",
    "ftxui/component/catch_event.cpp",
    "ftxui/component/checkbox.cpp",
    "ftxui/component/collapsible.cpp",
    "ftxui/component/component.cpp",
    "ftxui/component/component_options.cpp",
    "ftxui/component/container.cpp",
    "ftxui/component/dropdown.cpp",
    "ftxui/component/event.cpp",
    "ftxui/component/hoverable.cpp",
    "ftxui/component/input.cpp",
    "ftxui/component/maybe.cpp",
    "ftxui/component/menu.cpp",
    "ftxui/component/modal.cpp",
    "ftxui/component/radiobox.cpp",
    "ftxui/component/renderer.cpp",
    "ftxui/component/resizable_split.cpp",
    "ftxui/component/app.cpp",
    "ftxui/component/slider.cpp",
    "ftxui/component/task.cpp",
    "ftxui/component/task_queue.cpp",
    "ftxui/component/task_runner.cpp",
    "ftxui/component/terminal_input_parser.cpp",
    "ftxui/component/util.cpp",
    "ftxui/component/window.cpp",
};

pub fn build(b: *std.Build) void {
    // 可选参数：见文件顶部说明。
    const shared = b.option(bool, "shared", "Use system shared libc++ instead of Zig's bundled libc++") orelse false;
    const dev_warnings = b.option(bool, "dev-warnings", "Enable extra C++ compiler warnings and -Werror") orelse false;
    const cxx_include = b.option([]const u8, "cxx-include", "Absolute path to system C++ include dir (required when shared)") orelse "";
    const cxx_libs = b.option([]const []const u8, "cxx-lib", "Absolute path to system C++ runtime library (required when shared, may be repeated)") orelse &.{};
    const ftxui_source = b.option(DepSource, "ftxui", "FTXUI source: embed (default) or system") orelse .embed;
    const quickjs_source = b.option(DepSource, "quickjs", "QuickJS source: embed (default) or system") orelse .embed;
    const readability_source = b.option(DepSource, "readability", "readability JS source: embed (default) or system") orelse .embed;
    const ftxui_include_dir = b.option([]const u8, "ftxui-include", "System FTXUI include directory") orelse "";
    const ftxui_lib_dir = b.option([]const u8, "ftxui-lib-dir", "System FTXUI library directory") orelse "";
    const quickjs_include_dir = b.option([]const u8, "quickjs-include", "System QuickJS include directory") orelse "";
    const quickjs_lib_dir = b.option([]const u8, "quickjs-lib-dir", "System QuickJS library directory") orelse "";
    const quickjs_lib_name = b.option([]const u8, "quickjs-lib-name", "System QuickJS library name") orelse "qjs";
    const readability_dir = b.option([]const u8, "readability-dir", "System readability JS directory") orelse "/usr/share/readability";
    const curl_option = b.option([]const u8, "curl", "HTTP backend: lib or cli (default: auto)") orelse "";

    var cxx_config: ?CxxConfig = null;
    if (shared) {
        if (cxx_include.len == 0 or !std.fs.path.isAbsolute(cxx_include)) {
            std.process.fatal("-Dshared=true requires -Dcxx-include=<absolute path to C++ include dir>", .{});
        }
        if (cxx_libs.len == 0) {
            std.process.fatal("-Dshared=true requires at least one -Dcxx-lib=<absolute path to C++ library>", .{});
        }
        for (cxx_libs) |lib| {
            if (!std.fs.path.isAbsolute(lib)) {
                std.process.fatal("-Dcxx-lib must be an absolute path, got: {s}", .{lib});
            }
        }
        cxx_config = .{ .include_dir = cxx_include, .libs = cxx_libs };
    }

    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});
    const explicit_target = b.user_input_options.get("target") != null;
    if (curl_option.len != 0 and
        !std.mem.eql(u8, curl_option, "lib") and
        !std.mem.eql(u8, curl_option, "cli")) {
        std.process.fatal(
            "invalid -Dcurl={s}; expected 'lib' or 'cli'",
            .{curl_option},
        );
    }

    const host_native_musl =
        builtin.os.tag == .linux and builtin.abi.isMusl();
    const target_musl = target.result.abi.isMusl();
    var use_cli_curl = false;
    if (std.mem.eql(u8, curl_option, "cli")) {
        use_cli_curl = true;
    } else if (std.mem.eql(u8, curl_option, "lib")) {
        use_cli_curl = false;
    } else if (target_musl) {
        // 原生 musl 宿主在没有显式指定 target 时继续用系统 musl libcurl；
        // 非 musl 宿主交叉到 musl，或用户显式指定 target 时使用 CLI 后端。
        use_cli_curl = !(host_native_musl and !explicit_target);
    }
    if (use_cli_curl and
        (target.result.os.tag == .windows or target.result.os.tag == .wasi)) {
        std.process.fatal(
            "-Dcurl=cli only supports POSIX targets, got {s}",
            .{@tagName(target.result.os.tag)},
        );
    }

    // 使用 libcurl 时，阻止从非 musl 宿主交叉编译到 musl target（系统 libcurl 是 glibc ABI）。
    // CLI curl 后端不链接 libcurl，可用于 musl 交叉/静态构建。
    if (!use_cli_curl and target_musl and
        !b.graph.host.result.abi.isMusl()) {
        std.process.fatal(
            \\wtread 使用 libcurl 后端时暂不支持从非 musl 宿主交叉编译到 musl target：
            \\  系统 libcurl 通常是宿主 glibc ABI，与 musl target 链接会发生 libc/ABI 冲突。
            \\  请改用 -Dcurl=cli 使用命令行 curl 后端；或使用 glibc target，
            \\  或在 Alpine 等原生 musl 系统上安装 curl-dev 后直接运行 zig build。
            ,
            .{},
        );
    }

    const cxx_flags = cxxSourceFlags(b, dev_warnings, target.result.abi.isMusl());

    // ------------------------------------------------------------------------
    // 唯一的编译目标：可执行文件 wtread
    // C++ 部分：src/*.cpp + FTXUI（内嵌或系统）
    // C 部分：QuickJS（内嵌或系统）
    // ------------------------------------------------------------------------
    const app_mod = b.createModule(.{
        .target = target,
        .optimize = optimize,
        .link_libc = true,
        // shared 时动态链接用户提供的 libc++；默认静态链接 Zig 自带 libc++。
        .link_libcpp = !shared,
    });
    if (shared) {
        addCxxRuntime(app_mod, cxx_config.?);
        addCxxRPaths(app_mod, target, cxx_config.?);
    }
    // 应用与 core 的头文件使用 "core/..." / "ui/..." 形式引用。
    app_mod.addIncludePath(b.path("src"));
    app_mod.addCMacro("WTREAD_VERSION", b.fmt("\"{s}\"", .{app_version}));

    // ---- 依赖来源：内嵌或系统 ----
    if (ftxui_source == .embed) {
        app_mod.addIncludePath(b.path("FTXUI_embed/include"));
        app_mod.addIncludePath(b.path("FTXUI_embed/src"));
    } else {
        if (ftxui_include_dir.len != 0) app_mod.addIncludePath(.{ .cwd_relative = ftxui_include_dir });
        if (ftxui_lib_dir.len != 0) app_mod.addLibraryPath(.{ .cwd_relative = ftxui_lib_dir });
        app_mod.linkSystemLibrary("ftxui-component", .{});
        app_mod.linkSystemLibrary("ftxui-dom", .{});
        app_mod.linkSystemLibrary("ftxui-screen", .{});
    }
    if (quickjs_source == .embed) {
        app_mod.addIncludePath(b.path(QuickJsConfig.root));
    } else {
        if (quickjs_include_dir.len != 0) app_mod.addIncludePath(.{ .cwd_relative = quickjs_include_dir });
        if (quickjs_lib_dir.len != 0) app_mod.addLibraryPath(.{ .cwd_relative = quickjs_lib_dir });
        app_mod.linkSystemLibrary(quickjs_lib_name, .{});
    }
    // nlohmann/json：内嵌单头文件。
    app_mod.addIncludePath(b.path("nlohmann_json_embed/include"));
    // HTTP 后端：libcurl 链接系统库；cli 后端不链接 libcurl。
    if (use_cli_curl) {
        app_mod.addCMacro("WTREAD_HTTP_BACKEND_CLI_CURL", "1");
    } else {
        app_mod.linkSystemLibrary("curl", .{});
    }
    if (readability_source == .system) {
        // 供应用在运行时定位系统 readability JS 文件。
        app_mod.addCMacro("WTREAD_READABILITY_DIR", b.fmt("\"{s}\"", .{readability_dir}));
    }

    // 宏。
    app_mod.addCMacro("_GNU_SOURCE", "1");
    if (target.result.os.tag == .windows) {
        app_mod.addCMacro("UNICODE", "1");
        app_mod.addCMacro("_UNICODE", "1");
        app_mod.addCMacro("_CRT_SECURE_NO_WARNINGS", "1");
        app_mod.addCMacro("WIN32_LEAN_AND_MEAN", "1");
        app_mod.addCMacro("_WIN32_WINNT", "0x0601");
    }

    // 按目标平台链接所需的系统库。
    linkPlatformLibraries(app_mod, target);

    // C++ 源文件：内嵌 FTXUI + 应用。
    if (ftxui_source == .embed) {
        app_mod.addCSourceFiles(.{
            .root = b.path("FTXUI_embed/src"),
            .files = &ftxui_sources,
            .flags = cxx_flags,
        });
    }
    app_mod.addCSourceFiles(.{
        .root = b.path("src"),
        .files = &app_sources,
        .flags = cxx_flags,
    });
    app_mod.addCSourceFile(.{
        .file = b.path(if (use_cli_curl)
            "src/core/HttpBackendCliCurl.cpp"
        else
            "src/core/HttpBackendLibcurl.cpp"),
        .flags = cxx_flags,
    });

    // C 源文件：内嵌 QuickJS（只应用 C 参数，不能带 -std=c++17）。
    if (quickjs_source == .embed) {
        // QuickJS 固定用 -O2 编译：Debug 构建下未优化的 C 栈帧过大，
        // 会显著降低 JS 可用递归深度，容易触发 Maximum call stack。
        const quickjs_flags = [_][]const u8{
            b.fmt("-std={s}", .{QuickJsConfig.c_std}),
            "-O2",
            // QuickJS 的 cutils.h 在 musl 下会 fallback 到空指针形式的
            // offsetof；用编译器内置 __builtin_offsetof 替代，避免 UBSan 报错。
            "-Doffsetof(type,field)=__builtin_offsetof(type,field)",
        };
        app_mod.addCSourceFiles(.{
            .root = b.path(QuickJsConfig.root),
            .files = &QuickJsConfig.sources,
            .flags = &quickjs_flags,
        });
    }

    const app = b.addExecutable(.{
        .name = app_name,
        .root_module = app_mod,
    });
    b.installArtifact(app);

    // ------------------------------------------------------------------------
    // 安装 readability JS 资源：<prefix>/share/<app>/js
    // 仅内嵌 readability 时安装；system 模式由系统提供 JS 文件。
    // ------------------------------------------------------------------------
    if (readability_source == .embed) {
        const js_install_dir = b.fmt("share/{s}/js", .{app_name});
        for (JsAssets.files) |file| {
            const install_js = b.addInstallFileWithDir(
                b.path(b.fmt("{s}/{s}", .{ JsAssets.root, file })),
                .{ .custom = js_install_dir },
                file,
            );
            b.getInstallStep().dependOn(&install_js.step);
        }
        const install_js_license = b.addInstallFileWithDir(
            b.path(b.fmt("{s}/{s}", .{ JsAssets.root, JsAssets.license })),
            .{ .custom = js_install_dir },
            JsAssets.license,
        );
        b.getInstallStep().dependOn(&install_js_license.step);
    }

    // ------------------------------------------------------------------------
    // zig build run
    // ------------------------------------------------------------------------
    const run_cmd = b.addRunArtifact(app);
    run_cmd.step.dependOn(b.getInstallStep());
    run_cmd.addPassthruArgs();
    const run_step = b.step("run", "Run the wtread application");
    run_step.dependOn(&run_cmd.step);

    // ------------------------------------------------------------------------
    // zig build test: 手动比对 readability 测试夹具
    // ------------------------------------------------------------------------
    const test_mod = b.createModule(.{
        .target = target,
        .optimize = optimize,
        .link_libc = true,
        .link_libcpp = !shared,
    });
    if (shared) {
        addCxxRuntime(test_mod, cxx_config.?);
        addCxxRPaths(test_mod, target, cxx_config.?);
    }

    test_mod.addIncludePath(b.path("src"));
    test_mod.addIncludePath(b.path("nlohmann_json_embed/include"));
    if (quickjs_source == .embed) {
        test_mod.addIncludePath(b.path(QuickJsConfig.root));
        const qjs_test_flags = [_][]const u8{
            b.fmt("-std={s}", .{QuickJsConfig.c_std}),
            "-O2",
            "-Doffsetof(type,field)=__builtin_offsetof(type,field)",
        };
        test_mod.addCSourceFiles(.{
            .root = b.path(QuickJsConfig.root),
            .files = &QuickJsConfig.sources,
            .flags = &qjs_test_flags,
        });
    } else {
        if (quickjs_include_dir.len != 0) test_mod.addIncludePath(.{ .cwd_relative = quickjs_include_dir });
        if (quickjs_lib_dir.len != 0) test_mod.addLibraryPath(.{ .cwd_relative = quickjs_lib_dir });
        test_mod.linkSystemLibrary(quickjs_lib_name, .{});
    }
    linkPlatformLibraries(test_mod, target);
    // 测试支持直接传入 http(s) 地址，后端与主程序保持一致。
    if (use_cli_curl) {
        test_mod.addCMacro("WTREAD_HTTP_BACKEND_CLI_CURL", "1");
    } else {
        test_mod.linkSystemLibrary("curl", .{});
    }
    test_mod.addCMacro("_GNU_SOURCE", "1");
    test_mod.addCMacro("WTREAD_VERSION", b.fmt("\"{s}\"", .{app_version}));
    // 测试直接使用仓库内 embed 的 JS 目录。
    test_mod.addCMacro("WTREAD_TEST_JS_DIR", "\"readability_embed\"");

    const test_core_sources = [_][]const u8{
        "core/Article.cpp",
        "core/HttpFetcher.cpp",
        "core/TextDecode.cpp",
        "core/ReadabilityExtractor.cpp",
    };
    test_mod.addCSourceFiles(.{
        .root = b.path("src"),
        .files = &test_core_sources,
        .flags = cxx_flags,
    });
    test_mod.addCSourceFile(.{
        .file = b.path(if (use_cli_curl)
            "src/core/HttpBackendCliCurl.cpp"
        else
            "src/core/HttpBackendLibcurl.cpp"),
        .flags = cxx_flags,
    });
    const test_sources = [_][]const u8{
        "test_readability.cpp",
    };
    test_mod.addCSourceFiles(.{
        .root = b.path("test"),
        .files = &test_sources,
        .flags = cxx_flags,
    });

    const test_exe = b.addExecutable(.{
        .name = "wtread-test-readability",
        .root_module = test_mod,
    });
    const test_run = b.addRunArtifact(test_exe);
    test_run.setCwd(b.path("."));
    test_run.addPassthruArgs();
    const test_step = b.step("test", "Run the manual readability comparison test");
    test_step.dependOn(&test_run.step);

    // ------------------------------------------------------------------------
    // zig build clean: 删除 .zig-cache 和 zig-out
    // ------------------------------------------------------------------------
    const clean_cmd = if (builtin.os.tag == .windows) blk: {
        const cmd = b.addSystemCommand(&.{ "cmd", "/C" });
        cmd.addArg("if exist .zig-cache rmdir /S /Q .zig-cache & if exist zig-out rmdir /S /Q zig-out");
        break :blk cmd;
    } else b.addSystemCommand(&.{ "rm", "-rf", ".zig-cache", "zig-out" });
    clean_cmd.setCwd(b.path("."));
    clean_cmd.has_side_effects = true;
    clean_cmd.stdio = .inherit;
    const clean_step = b.step("clean", "Remove .zig-cache and zig-out");
    clean_step.dependOn(&clean_cmd.step);
}
