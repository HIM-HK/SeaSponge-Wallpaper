# 海绵动态壁纸

一个轻量的 Windows 原生 C++ 动态壁纸软件。使用 DirectShow 播放本地 MP4，并将播放器窗口嵌入桌面图标层后方。

## 功能

- 导入并循环播放本地 MP4
- 桌面壁纸窗口嵌入
- 系统托盘常驻
- 暂停/继续、静音、音量调节
- 填充、拉伸、居中三种画面模式
- 开机自启动开关
- 记住上次播放的文件和设置
- 日志最小化设计，播放界面内存占用以桌面播放器为基础，应用本体约占用 10-20 MB
- 优先使用 Windows Media Foundation 播放；兼容环境会回退到 DirectShow
- 播放失败时显示具体提示，不再静默
- 壁纸窗口为桌面底层、无激活、无命中目标，不会遮挡桌面图标或抢占应用焦点
- 桌面画布采用全虚拟屏幕底层窗口，避免误绑到图标所在 WorkerW；桌面窗口仍可正常使用
- 启动时限制为单实例，恢复保存的 MP4 后自动重新渲染
- 未导入视频时按需不加载媒体解码模块，空闲进程约 12 MB
- 添加 Per-Monitor V2 DPI 清单，多显示器、4K 与缩放桌面可保持原始画面比例
- 支持填充、拉伸、居中三种分辨率模式，并在分辨率变化后重新定位视频窗口
- 使用 FFmpeg 管道解码 MP4，壁纸画布直接绘制 BGRA 帧，不再依赖易黑屏的独立视频窗口
- 壁纸应用私有内存已验证约 9 MB；解码由独立子进程执行
- 支持 Win+D 桌面切换：按下 Win+D 后桌面画布自动重绑、重绘并恢复显示
- 桌面嵌入参考已验证的 WorkerW 子窗口架构；画布会定时检查 Explorer 重建并重新嵌入

> 实际内存占用取决于视频解码器、显卡与视频分辨率。建议使用已优化的 H.264/H.265 MP4，并关闭不必要的高分辨率视频。

## 编译

需要 Windows 10/11、CMake 3.20+ 和 Visual Studio 2022（桌面 C++ 工作负载）或支持 Windows SDK 的 LLVM/Clang。

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

LLVM/MinGW 示例：

```powershell
cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++
cmake --build build --config Release
```

可执行文件位于 `build/Release/海绵动态壁纸.exe`（Visual Studio）或 `build/海绵动态壁纸.exe`（Ninja）。

## 使用

1. 启动软件。
2. 右键托盘图标，选择“导入 MP4”。
3. 选择文件后壁纸立即播放。
4. 在“设置”中调整音量、画面、静音、循环和开机启动。

程序退出后桌面壁纸窗口会随进程结束而消失。
