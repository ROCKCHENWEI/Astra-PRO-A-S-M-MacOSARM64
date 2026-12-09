# Astra macOS ARM64

C++17、libusb、AVFoundation 和 ImageIO。支持已验证的两台 Astra 的用户态采集。

- `astra.h` 声明枚举、按标定身份打开、深度与彩色采集的 C 接口。
- `astra.cpp` 负责 USB 会话、深度档位初始化、组帧和毫米转换。
- `color.mm` 通过 AVFoundation 读取独立的 UVC 彩色流。
- `capture.mm` 提供枚举、深度录制、重连监测和 UVC 短测。
- `CMakeLists.txt` 构建 ARM64 命令行和动态库。
- `tests/` 验证监测入口对模拟断线及换口的处理。
- `docs/` 记录实机数据、标定格式与验证边界。
- `README.md` 记录获取、运行和重建的方法。
- `THIRD_PARTY_NOTICES.md` 说明 libusb 源码与随附许可证。

[PROTOCOL]: Update this header on change, then check AGENTS.md
