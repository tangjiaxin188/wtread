#!/bin/sh
set -eu

usage() {
  cat <<'EOF'
生成用于大文件阅读测试的 .wtrd 文件。

用法:
  test/gen_large_wtrd.sh [选项]

选项:
  --size-mb N       目标正文大小，单位 MB（默认 64）
  --chunk-size N    每个 chunk 的字节数，范围 256..1048576（默认 8192）
  --output PATH     输出 .wtrd 路径（默认 test/output/large-test.wtrd）
  -h, --help        显示帮助

示例:
  test/gen_large_wtrd.sh
  test/gen_large_wtrd.sh --size-mb 32
  test/gen_large_wtrd.sh --size-mb 100 --output test/output/big.wtrd
  ./zig-out/bin/wtread test/output/large-test.wtrd
EOF
}

SIZE_MB=64
CHUNK_SIZE=8192
OUTPUT=""

while [ $# -gt 0 ]; do
  case "$1" in
    --size-mb)
      [ $# -ge 2 ] || { echo "缺少 --size-mb 参数" >&2; exit 2; }
      SIZE_MB=$2
      shift 2
      ;;
    --size-mb=*)
      SIZE_MB=${1#*=}
      shift
      ;;
    --chunk-size)
      [ $# -ge 2 ] || { echo "缺少 --chunk-size 参数" >&2; exit 2; }
      CHUNK_SIZE=$2
      shift 2
      ;;
    --chunk-size=*)
      CHUNK_SIZE=${1#*=}
      shift
      ;;
    --output|-o)
      [ $# -ge 2 ] || { echo "缺少 --output 参数" >&2; exit 2; }
      OUTPUT=$2
      shift 2
      ;;
    --output=*)
      OUTPUT=${1#*=}
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "未知参数: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if [ -z "$OUTPUT" ]; then
  OUTPUT="$SCRIPT_DIR/output/large-test.wtrd"
fi
OUTPUT_DIR=$(dirname -- "$OUTPUT")
mkdir -p -- "$OUTPUT_DIR"

if ! command -v python3 >/dev/null 2>&1; then
  echo "错误：需要 python3 来生成 .wtrd 文件" >&2
  exit 1
fi

python3 - "$SIZE_MB" "$CHUNK_SIZE" "$OUTPUT" <<'PY'
import json
import os
import struct
import sys

try:
    size_mb = int(sys.argv[1])
    chunk_size = int(sys.argv[2])
except ValueError:
    raise SystemExit("错误：--size-mb 和 --chunk-size 必须是整数")
output_path = sys.argv[3]

if size_mb <= 0:
    raise SystemExit("错误：--size-mb 必须大于 0")
if chunk_size < 256 or chunk_size > 1024 * 1024:
    raise SystemExit("错误：--chunk-size 必须在 256..1048576 之间")

HEADER_SIZE = 256
DATA_ALIGNMENT = 4096
METADATA_OFFSET = HEADER_SIZE
target_bytes = size_mb * 1024 * 1024

metadata = {
    "url": "https://example.com/large-test",
    "title": f"超大文件性能测试（{size_mb} MB）",
    "byline": "wtread test generator",
    "dir": "",
    "lang": "zh",
    "siteName": "wtread test",
    "publishedTime": "2026-01-01",
    "excerpt": "用于测试大文件打开、滚动、目录和进度保存的生成文件。",
    "length": 0,
}
metadata_bytes = json.dumps(
    metadata, ensure_ascii=False, separators=(",", ":")
).encode("utf-8")
metadata_end = METADATA_OFFSET + len(metadata_bytes)
data_offset = (
    (metadata_end + DATA_ALIGNMENT - 1) // DATA_ALIGNMENT
) * DATA_ALIGNMENT

output_dir = os.path.dirname(os.path.abspath(output_path))
os.makedirs(output_dir, exist_ok=True)
tmp_path = output_path + ".tmp"

pending = bytearray()
chunk_count = 0
body_bytes = 0


def flush_chunk(data: bytes) -> None:
    global chunk_count
    slot = struct.pack("<I", len(data)) + data
    remaining = chunk_size + 4 - len(slot)
    if remaining > 0:
        slot += b"\0" * remaining
    out.write(slot)
    chunk_count += 1


def feed(data: bytes) -> None:
    global body_bytes
    body_bytes += len(data)
    pending.extend(data)
    while len(pending) >= chunk_size:
        cut = chunk_size
        # 保持 chunk 边界落在 UTF-8 字符边界上，与 ArticleFile::write 一致。
        while cut > 0 and cut < len(pending) and (pending[cut] & 0xC0) == 0x80:
            cut -= 1
        if cut == 0:
            cut = chunk_size
        flush_chunk(bytes(pending[:cut]))
        del pending[:cut]


# 一段约 2~4 KB 的长段落，用来触发大量自动折行。
sentence = (
    "这是一段用于测试大文件打开、滚动、目录和阅读进度保存的正文内容，"
    "包含中文和 English mixed text，以及标点符号、数字 0123456789。"
)
paragraph = (sentence * 18) + "\n\n"
section_target = 64 * 1024
section = 0

with open(tmp_path, "wb") as out:
    out.write(b"\0" * HEADER_SIZE)
    out.write(metadata_bytes)
    out.write(b"\0" * (data_offset - metadata_end))

    # 新版 .wtrd 格式标识；正文使用与 ArticleFile::write 相同的结构标记。
    feed(b"!wtread-fmt 2\n\n")

    while body_bytes < target_bytes:
        section += 1
        parts = [f"## 第 {section} 节 大文件测试\n\n"]
        section_size = len(parts[0].encode("utf-8"))

        while section_size < section_target:
            parts.append(paragraph)
            section_size += len(paragraph.encode("utf-8"))

        parts.append(
            f"• 列表项 {section}：用于测试无序列表和折行\n"
            f"  \\续行 {section}：用于测试列表续行解析\n\n"
            f"1. 有序列表项 {section}：用于测试编号列表\n\n"
            f"│ 引用段落 {section}：用于测试引用样式和自动折行。\n\n"
            f"[图片: 测试图片 {section}] (https://example.com/image-{section}.png)\n\n"
            "────────────────\n\n"
        )
        if section % 4 == 0:
            parts.append(
                "```\n"
                f"printf(\"large file test section {section}\\n\");\n"
                "```\n\n"
            )

        feed("".join(parts).encode("utf-8"))

    if pending:
        flush_chunk(bytes(pending))

    # Header 最后写回，progressChunk/progressOffset 保持 0。
    header = bytearray(HEADER_SIZE)
    header[0:4] = b"WTRD"
    struct.pack_into("<I", header, 4, 1)                 # version
    struct.pack_into("<I", header, 8, HEADER_SIZE)       # headerSize
    struct.pack_into("<I", header, 12, chunk_size)       # chunkSize
    struct.pack_into("<I", header, 16, chunk_size + 4)   # slotSize
    struct.pack_into("<I", header, 20, 0)                # flags
    struct.pack_into("<Q", header, 24, chunk_count)      # chunkCount
    struct.pack_into("<Q", header, 32, METADATA_OFFSET)  # metadataOffset
    struct.pack_into("<Q", header, 40, len(metadata_bytes))
    struct.pack_into("<Q", header, 48, data_offset)      # dataOffset
    # 当前阅读器不校验 contentHash，测试文件写 0。
    struct.pack_into("<Q", header, 56, 0)
    # 64..75: 阅读进度，保持 0
    out.seek(0)
    out.write(header)

try:
    os.replace(tmp_path, output_path)
except BaseException:
    try:
        os.unlink(tmp_path)
    except OSError:
        pass
    raise

print(
    f"已生成: {output_path}\n"
    f"  请求大小: {size_mb} MiB\n"
    f"  正文大小: {body_bytes / (1024 * 1024):.1f} MiB\n"
    f"  文件大小: {os.path.getsize(output_path) / (1024 * 1024):.1f} MiB\n"
    f"  段落节数: {section}\n"
    f"  chunk 数: {chunk_count}（chunkSize={chunk_size}）"
)
PY
