# RK3588 苹果损伤检测

本工程用 YOLOv8n 定位苹果并判断损伤类别。在 PC 上训练并导出 ONNX 模型后，可以用 ONNX Runtime 检查推理结果，也可以将模型转为 RKNN，部署到 RK3588 开发板。板端从 V4L2 摄像头采集画面，输出视频和检测框。Qt 监控端支持查看画面、叠加检测框和调整置信度阈值。

类别编号按训练配置固定为 `0 healthy`（健康）、`1 wound_bite`（伤口或咬痕）、`2 rotten`（腐烂）、`3 burn_other`（灼伤或其他损伤）。

## 工程入口

- [train.py](train.py) 负责训练、验证和导出 ONNX。[apple_yolo_v1](apple_yolo_v1/) 保存数据集配置和类别名称。
- [rknn_convert](rknn_convert/) 包含 RKNN 转换、校准样本选择、量化和精度对比脚本。
- [apple_board](apple_board/) 是 C++17 推理程序。`apple_bench` 用于离线比对，`apple_pipeline` 用于采集、推理和输出。[cpp](cpp/) 提供基于 OpenCV 的 C++ 检测实现。
- [qt_monitor](qt_monitor/) 是基于 Qt 6 和 FFmpeg 的桌面监控程序。[tools](tools/) 提供数据集整理、标签预览等工具。

仓库收录源码、配置、脚本和单元测试所需的小型样例。训练图片、完整标注、预训练权重和导出的模型需在本地准备。以下命令默认在仓库根目录执行。

## 训练与模型转换

1. 在 Python 环境中安装 PyTorch、Ultralytics 和 ONNX 导出依赖，准备 `yolov8n.pt`。将训练集和验证集分别放在数据集根目录的 `images/train`、`images/val` 下。对应的 YOLO 标注使用相同文件名，分别放在 `labels/train`、`labels/val` 下。
2. 将 [apple.yaml](apple_yolo_v1/apple.yaml) 的 `path` 改为数据集的绝对路径。在 `train.py` 顶部设置 `DATASET_YAML`、`PRETRAINED` 和 `OUTPUT_DIR`。默认使用第一块 CUDA GPU，使用 CPU 时将 `DEVICE` 改为 `"cpu"`。
3. 运行 `python train.py`。脚本依次训练、验证并导出固定输入尺寸 640 × 640、opset 12 的 ONNX 模型。已有本工程训练权重时，可以用 `python train.py --export-only --weights /path/to/best.pt` 单独导出。
4. 在安装了 RKNN-Toolkit2 的 Linux 环境中运行下面的命令，将输入路径替换为上一步导出的 ONNX 文件。先用 FP16 建立比对基线。

```bash
python rknn_convert/scripts/convert_rknn.py --dtype fp16 --onnx /path/to/best.onnx
```

默认输出为 `rknn_convert/models/best_fp16.rknn`。将它复制到开发板，在下一步通过 `--model` 指定其位置。

## 在 RK3588 上查看检测结果

在板端准备 CMake 3.16 或以上版本、C++17 编译器、libjpeg 开发文件和与板端驱动匹配的 RKNN Runtime，接入 V4L2 摄像头后执行以下命令。

```bash
cmake -S apple_board -B build/board -DAPPLE_BACKEND=rknn -DAPPLE_NATIVE=ON
cmake --build build/board -j
./build/board/apple_pipeline --list-cameras
./build/board/apple_pipeline --model /path/to/best_fp16.rknn \
  --source v4l2 --device auto --sink mjpeg --mjpeg-port 8080 --meta-port 9000
```

同一局域网的浏览器打开 `http://板子IP:8080/` 即可查看 MJPEG 画面。TCP 端口 9000 提供检测结果。需要 RTSP 视频时，可使用 [rtsp.sh](apple_board/tools/rtsp.sh)，并按脚本要求准备 GStreamer 和 MediaMTX。

## 构建 Qt 监控端

在 Linux 桌面安装 CMake、Ninja、pkg-config、Qt 6 Core/Widgets/Network 和 FFmpeg 的 libavformat、libavcodec、libavutil、libswscale 开发包。执行下列命令构建程序并运行协议测试。

```bash
bash qt_monitor/build.sh
./qt_monitor/build/qt_monitor --host <板子IP> --port 9000
```

运行前将 `<板子IP>` 替换为实际地址。监控端默认从 `rtsp://板子IP:8554/live` 拉取视频，需先启动板端 RTSP 推流。只检查检测结果和阈值控制时，可添加 `--no-video`。
