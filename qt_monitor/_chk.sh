echo '---- pipeline 日志：关键行 ----'
grep -nE 'ERROR|WARN|FAIL|退出|停止|结束|帧来源|帧去处' /tmp/qt_video_test.log | tail -25
echo '---- pipeline 日志尾部 ----'
tail -6 /tmp/qt_video_test.log
echo '---- mediamtx 尾部 ----'
tail -12 /tmp/mediamtx.log
echo '---- gst 日志 ----'
tail -8 /tmp/gst.log 2>/dev/null || echo '(没有 /tmp/gst.log)'
echo '---- 进程/端口 ----'
for p in apple_pipeline mediamtx gst-launch-1.0; do printf '%-18s' "$p"; pgrep -x "$p" >/dev/null && echo 有 || echo '没有!'; done
ss -ltn | grep -E ':(8554|9000)' || echo '8554/9000 都没在听'
