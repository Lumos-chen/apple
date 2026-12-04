@echo off
REM ============================================================
REM  Apple damage detection - YOLOv8n training
REM
REM  Usage : double-click this file, or run  train_apple.bat  in cmd
REM  %~dp0 = folder this .bat lives in (resolves the Chinese path)
REM
REM  Outputs -> D:\apple_runs\apple_yolov8n\
REM      weights\best.pt    best checkpoint
REM      weights\last.pt    last checkpoint
REM      results.csv        per-epoch metrics
REM      confusion_matrix.png / PR_curve.png / F1_curve.png ...
REM
REM  NOTE: this file is deliberately ASCII-only with CRLF line
REM  endings. cmd.exe reads .bat in the OEM codepage (GBK/936 here),
REM  so UTF-8 Chinese comments corrupt the parser and the window
REM  flashes shut. Do not "fix" this by adding Chinese text.
REM ============================================================

REM  Call the env's yolo.exe directly - no conda activation needed,
REM  which also removes one more thing that could fail at startup.
set "YOLO=D:\softwarepackage\Anaconda3\envs\yoloapple\Scripts\yolo.exe"
if not exist "%YOLO%" set "YOLO=yolo"
if not exist "%~dp0yolov8n.pt" (
    echo [ERROR] yolov8n.pt not found next to this script.
    pause
    exit /b 1
)

cd /d "%~dp0"

%YOLO% detect train ^
  model="%~dp0yolov8n.pt" ^
  data="%~dp0apple_yolo_v1\apple.yaml" ^
  epochs=100 ^
  imgsz=640 ^
  batch=16 ^
  device=0 ^
  workers=4 ^
  project="D:\apple_runs" ^
  name=apple_yolov8n ^
  seed=0 ^
  patience=30 ^
  plots=True

echo.
echo ============================================================
echo  Training finished.
echo  Checkpoints + plots : D:\apple_runs\apple_yolov8n\
echo ============================================================
pause
