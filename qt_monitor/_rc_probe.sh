#!/usr/bin/env bash
# 临时工具：把 run_selftest_cam_thr.sh 的退出码落到文件里再看。
#
# 为什么不直接 `bash x.sh; echo $?`：从 Git Bash 经 wsl.exe 传命令时，
# `$?` 会被**外层 Git Bash 先展开掉** —— 实测 `bash -c "exit 2"; echo "rc=$?"`
# 打出来的是 `rc=0`（外层那个 0），看着像"脚本没退 2"，其实是取值取错了。
# 把取值放进 WSL 自己读的文件，就没有这一层。
#
# 用法: bash _rc_probe.sh [秒数] [第几秒下发] [目标conf]
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
bash "$HERE/run_selftest_cam_thr.sh" "${1:-14}" "${2:-4}" "${3:-0.50}" >"$HERE/build/.rc_run.log" 2>&1
printf '%s\n' "$?" >"$HERE/build/.rc"
