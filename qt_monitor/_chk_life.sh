# 板端起流之后**不接客户端**，光看着它自己活多久。
#
# 为什么要这么测：客户端日志里每次都是"连上 ~2 秒 -> 断 -> 4 秒后自己连回来"，
# 而"断"到底是谁断的？如果是客户端的问题，不接客户端就该一直活着；
# 如果板端自己会掉，那就是板端的事，和 Qt 端无关。**先把责任分清楚再查。**
for i in $(seq 1 10); do
    sleep 5
    printf 't=%2ds  ' "$((i * 5))"
    for p in apple_pipeline mediamtx gst-launch-1.0; do
        pgrep -x "$p" >/dev/null && printf '%-16s有   ' "$p" || printf '%-16s没了 ' "$p"
    done
    printf '8554:'
    ss -ltn 2>/dev/null | grep -q ':8554' && echo -n '听 ' || echo -n '没听 '
    printf '9000:'
    ss -ltn 2>/dev/null | grep -q ':9000' && echo '听' || echo '没听'
done
echo '---- mediamtx 尾部 ----'
tail -15 /tmp/mediamtx.log 2>/dev/null
echo '---- gst 日志 ----'
cat /tmp/gst.log 2>/dev/null | tail -10 || echo '(没有 gst.log)'
echo '---- pipeline 尾部 ----'
tail -12 /tmp/qt_video_test.log 2>/dev/null
