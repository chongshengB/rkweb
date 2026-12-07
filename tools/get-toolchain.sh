#!/usr/bin/env bash
# 交叉工具链准备 —— 先解包项目自带的 tar，实在没有才联网下载
#
#   ./tools/get-toolchain.sh                   已就位就跳过；否则解包 work/dist 里的 tar
#   ./tools/get-toolchain.sh --offline         只认本地 tar，不联网
#   ./tools/get-toolchain.sh --from X.tar.xz   用指定的包（先拷进 work/dist/）
#   ./tools/get-toolchain.sh --force           已就位也重解一遍
#   ./tools/get-toolchain.sh --check           只报告状态，不动手
#
# 工具链落在 work/prebuilts/gcc/linux-x86/aarch64/ —— 正是 U-Boot 树里 make.sh
# 的第一搜索路径（../prebuilts/gcc/...），所以树不用改。
# url / sha256 / 包名全从 deps.lock 的 [toolchain] 段读，换版本只改那一处。

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
LOCK="$ROOT/deps.lock"
OFFLINE=0; FORCE=0; CHECK=0; QUIET=0; FROM=""

die() { echo "错误: $*" >&2; exit 1; }
say() { [ "$QUIET" = 1 ] || echo "==> $*"; }
usage() { sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'; }

while [ $# -gt 0 ]; do
	case "$1" in
	--offline)  OFFLINE=1 ;;
	--force)    FORCE=1 ;;
	--check)    CHECK=1 ;;
	--quiet|-q) QUIET=1 ;;
	--from)     shift; FROM="${1:-}"; [ -n "$FROM" ] || die "--from 需要给个路径" ;;
	-h|--help)  usage; exit 0 ;;
	*)          usage; die "未知参数: $1" ;;
	esac
	shift
done

[ -f "$LOCK" ] || die "找不到 $LOCK"

# 取 deps.lock 里 [toolchain] 段的某个键
lock() {
	awk -v k="$1" '
		/^\[.*\]$/ { sec=$0; gsub(/[\[\]]/, "", sec); next }
		sec == "toolchain" && $0 ~ ("^[ \t]*" k "[ \t]*=") {
			sub(/^[^=]*=[ \t]*/, ""); sub(/[ \t]+$/, ""); print; exit
		}' "$LOCK"
}

URL="$(lock url)"
SHA="$(lock sha256)"
TARREL="$(lock tar)"
UNPACKREL="$(lock unpack)"
PREFIX="$(lock prefix)"
BINREL="$(lock bin)"
[ -n "$TARREL" ] && [ -n "$BINREL" ] && [ -n "$PREFIX" ] || die "deps.lock 的 [toolchain] 缺 tar / prefix / bin"

TAR="$ROOT/$TARREL"
UNPACK="$ROOT/$UNPACKREL"
GCC="$ROOT/$BINREL"

# 可执行、不是指向系统 gcc 的软链、版本对得上，才算就位
ready() {
	[ -x "$GCC" ] || return 1
	[ -L "$GCC" ] && return 1
	"$GCC" --version 2>/dev/null | head -1 | grep -q '10\.3' || return 1
	return 0
}

if [ "$CHECK" = 1 ]; then
	if ready; then
		echo "工具链就位: $("$GCC" --version | head -1)"
		echo "路径: $BINREL"
		exit 0
	fi
	if [ -L "$GCC" ]; then
		echo "工具链是软链 shim（不是真工具链）: $(readlink -f "$GCC")"
	elif [ -x "$GCC" ]; then
		echo "工具链版本不对: $("$GCC" --version 2>&1 | head -1)"
	else
		echo "工具链缺失: $BINREL"
	fi
	if [ -f "$TAR" ]; then
		echo "本地 tar: 有（$(du -h "$TAR" | cut -f1)）$TARREL"
	else
		echo "本地 tar: 无（需要联网下载，或用 --from 指本地包）"
	fi
	exit 1
fi

if ready && [ "$FORCE" = 0 ]; then
	say "工具链已就位: $("$GCC" --version | head -1)"
	exit 0
fi

if [ -n "$FROM" ]; then
	[ -f "$FROM" ] || die "没有这个文件: $FROM"
	mkdir -p "$(dirname "$TAR")"
	src="$(cd "$(dirname "$FROM")" && pwd)/$(basename "$FROM")"
	if [ "$src" != "$TAR" ]; then
		say "拷入 $TARREL（$(du -h "$FROM" | cut -f1)）"
		cp -f "$FROM" "$TAR"
	fi
fi

if [ ! -f "$TAR" ]; then
	[ "$OFFLINE" = 1 ] && die "本地没有 $TARREL 且指定了 --offline。把 $PREFIX.tar.xz 放到 $TARREL 再来，或用 --from 指路径。"
	[ -n "$URL" ] || die "deps.lock 没写 url，没法下载"
	say "下载 $(basename "$TAR")（约 111 MB）"
	mkdir -p "$(dirname "$TAR")"
	curl -fL --retry 3 -C - -o "$TAR.part" "$URL" || die "下载失败，可手动下好再 --from"
	mv -f "$TAR.part" "$TAR"
fi

if [ -n "$SHA" ]; then
	say "校验 sha256"
	GOT="$(sha256sum "$TAR" | cut -d' ' -f1)"
	[ "$GOT" = "$SHA" ] || die "sha256 不符，包坏了或版本不对
  实际 $GOT
  预期 $SHA"
fi

say "解包到 $UNPACKREL/"
mkdir -p "$UNPACK"
# 原来那套指向系统 gcc 的软链 shim 先挪开，解完再删
if [ -e "$UNPACK/$PREFIX" ] || [ -L "$UNPACK/$PREFIX" ]; then
	mv "$UNPACK/$PREFIX" "$UNPACK/$PREFIX.shim.$$" || rm -rf "$UNPACK/$PREFIX"
fi
tar -xf "$TAR" -C "$UNPACK"

ready || die "解包后仍不可用: $("$GCC" --version 2>&1 | head -1)"

for d in "$UNPACK/$PREFIX".shim.*; do
	[ -e "$d" ] && rm -rf "$d"
done

say "工具链就位: $("$GCC" --version | head -1)"
say "路径: $BINREL"
