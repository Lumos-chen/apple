# 把板端那条流停干净：三个进程 + FIFO。
#
# ⚠️ 用 pkill -x 不用 pkill -f：-f 会匹配到**远程 shell 自己的命令行**
#    （里面就有这些名字），shell 把自己杀了，ssh 返回 255 且一行输出都没有，
#    看起来像"板子掉线了"。这个坑 apple_board/README §7 记过。
pkill -x apple_pipeline 2>/dev/null
pkill -x mediamtx 2>/dev/null
pkill -x gst-launch-1.0 2>/dev/null

# ⚠️ **不能睡一觉就往下走。** 流水线收到 SIGTERM 是**优雅停机**：
#    要把在飞的帧排空、把 FIFO 那头关掉，实测要 **1 秒以上**（有时好几秒）。
#    原来这里写的是 `sleep 1`，结果打印的是"apple_pipeline 还在!" ——
#    再过一会儿去看它其实已经退了。**是脚本等得不够，不是进程停不掉**，
#    但报出来的样子像"停不干净"，会让人去查信号、查权限，全查错方向。
#    和起流那边"等 8554 真的监听"是同一个道理：等到确认，别睡。
for _ in $(seq 1 40); do
    pgrep -x apple_pipeline >/dev/null || break
    sleep 0.5
done
rm -f /tmp/apple_board.fifo

echo '---- 停完之后 ----'
for p in apple_pipeline mediamtx gst-launch-1.0; do
    printf '%-18s' "$p"
    pgrep -x "$p" >/dev/null && echo '还在!' || echo '已停'
done
echo -n '8554: '
ss -ltn | grep -q ':8554' && echo '还在听（没停干净）' || echo '已释放'
echo -n '/dev/video41 谁占着: '
# fuser 板子上没装，用 lsof 也不一定有，所以直接看有没有进程持有 ——
# 进程都停了设备自然就释放了，这一行只是把结论打出来。
pgrep -x apple_pipeline >/dev/null && echo '还有进程握着' || echo '没进程占用'
