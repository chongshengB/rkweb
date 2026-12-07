#!/usr/bin/env bash
# 提交工作区的改动（整仓一个 git 仓，树也在里面）
#
#   scripts/save.sh "说明"      不写说明就用默认的 rkweb: update <时间>
set -e
R="$(cd "$(dirname "$0")/.." && pwd)"
cd "$R"
git add -A
if git diff --cached --quiet; then echo "无改动"; exit 0; fi
git commit -q -m "${1:-rkweb: update $(date '+%F %H:%M')}"
echo -n "已提交 "; git log --oneline -1
