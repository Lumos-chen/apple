# 摸清板子上这个摄像头：内核认没认、/dev/video* 有几个、程序自己挑哪个、支持什么格式。
#
# 为什么要分开看这三样：RK3588 有 **46 个 /dev/video***，其中绝大多数是 ISP /
# 编解码节点，不是摄像头。只看 "ls /dev/video*" 会以为插进去了好多摄像头；
# 只看程序输出又不知道它凭什么是挑中那个。两边摆一起才分得清。
echo '==== 1) 内核认出来的 USB 摄像头 ===='
dmesg 2>/dev/null | grep -iE 'uvcvideo|usb.*(camera|webcam|video)' | tail -12
echo "(没有输出 = 内核没枚举到，先查供电/线/接口)"

echo
echo '==== 2) /dev/video* 有几个 ===='
ls /dev/video* 2>/dev/null | wc -l
ls -l /dev/video* 2>/dev/null | head -8

echo
echo '==== 3) 程序自己挑的那个（--list-cameras）===='
cd /opt/apple_board || { echo '[FAIL] 没有 /opt/apple_board'; exit 1; }
./apple_pipeline --list-cameras 2>&1 | head -40

echo
echo '==== 4) 谁在占用摄像头 ===='
# 板子上如果已经有 apple_pipeline 在跑，它可能正握着设备，
# 这时候再起一个会报 EBUSY —— 那不是"摄像头坏了"，是有一个旧的没停。
for p in apple_pipeline mediamtx gst-launch-1.0; do
    printf '%-18s' "$p"
    pgrep -x "$p" >/dev/null && echo '还在跑(要先停)' || echo '没跑'
done
fuser -v /dev/video* 2>&1 | head -10
