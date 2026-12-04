# 停不掉的进程到底剩几个、什么状态、在等什么。
echo '==== 还剩谁 ===='
ps -eo pid,ppid,stat,etime,args | grep -E 'apple_pipeline|mediamtx|gst-launch' | grep -v grep

echo
echo '==== 逐个看状态 ===='
# STAT 里的字母：Z = 僵尸（已经死了只是没人收尸）
#                 S = 可中断睡眠   D = 不可中断睡眠（卡在驱动里）
#                 R = 在跑
for p in $(pgrep -x apple_pipeline); do
    echo "--- pid $p ---"
    ps -o pid,ppid,stat,etime,wchan:24,args -p "$p" 2>/dev/null
    echo -n "  它开的 fd（看是不是还攥着摄像头）: "
    ls -l /proc/$p/fd 2>/dev/null | grep -c video || echo 0
done

echo
echo '==== 刚才是怎么停的 ===='
echo '（pkill 发的是 SIGTERM=15；这个程序要排空流水线才退，慢是正常的，'
echo '  但慢到十几秒就不正常了）'
