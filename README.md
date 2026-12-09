# Astra Pro A / S M · macOS ARM64 原生采集

面向 **ORBBEC Pro A** 与 **Astra Pro S M** 的 Apple Silicon 用户态驱动和采集命令。v0.2.0-rc.1 在 macOS 27.2.1 上验证，预编译产物的最低系统版本为 macOS 27.2。候选包尚未完成 Apple 公证或其他 Mac 的安装验收。

| 能力 | 说明 |
| --- | --- |
| 深度 | 640×480 Packed11，输出每像素 16 位毫米值。保留设备时钟与主机单调时间。 |
| 彩色 | AVFoundation 读取独立的 UVC 彩色流，SDK 输出 BGRA8。 |
| 设备识别 | 固件序列号匹配逐台标定。串流异常后，`watch` 重新枚举并尝试恢复。 |
| 长时间实测 | 两台同时采集深度超过 30 分钟，均约 29.68 fps，驱动丢弃计数均为 0。 |

物理拔插自动恢复、RGB-D 同步与空间配准尚待实测。本版为命令行和 C 接口候选版。[完整验收范围](docs/validation.md)

## 下载与运行

从 Releases 下载 `Astra-macOS-ARM64-v0.2.0-rc.1.zip`。解压后从包根目录执行。源码构建的用户可使用安装目录下的同名命令。

```sh
./bin/astra-capture list
./bin/astra-capture color 5
```

`list` 打印检测到的 Astra 深度 USB 路径。颜色采集需要授予终端或宿主相机访问权限。彩色短测依次打开两路相机。

深度采集需要与设备配套的标定文件，把下例中的路径换成实际路径。公开归档不含逐机标定文件。

```sh
./bin/astra-capture watch /path/to/device-lut.bin
./bin/astra-capture depth USB_PORT /path/to/device-lut.bin 3 sample-output
```

`watch` 根据标定身份找相机，按 Ctrl-C 结束。可在末尾加秒数做定时监测。分别启动两个监测命令时，等第一台出现 `streaming` 后再启动第二台。运行同一设备的定时录制前先结束该设备的监测。录制输出包含 `depth.u16le`、`timestamps.csv` 和末帧 `last-depth.png`。原始文件每帧 614400 字节，0 表示无效深度。

### 逐机标定

使用现有的设备专属标定副本。格式为 11 字节固件序列号、2048 个小端 `uint16` 毫米查表值，以及可选的 4 个小端 `float32` 投影参数 `fx, fy, cx, cy`。设备序列号必须与文件匹配。本版的标定提取在开发阶段使用旧版 OpenNI，原生标定提取工具尚未交付。拥有匹配文件后，原生运行只需要包内的命令行、动态库与系统框架。

## 从源码重建

使用 ARM64 终端、Xcode 命令行工具和 CMake。应用包随带 libusb 对应源码。在源码仓库运行时，下列命令从上游下载固定版本并校验。

```sh
astra_source="$PWD"
astra_build="$(mktemp -d "${TMPDIR:-/tmp}/astra-native.XXXXXX")"
(
  set -e
  cd "$astra_build"
  if [ -f "$astra_source/third_party/libusb-1.0.30.tar.bz2" ]; then
    cp "$astra_source/third_party/libusb-1.0.30.tar.bz2" .
  else
    curl -fL https://github.com/libusb/libusb/releases/download/v1.0.30/libusb-1.0.30.tar.bz2 -o libusb-1.0.30.tar.bz2
  fi
  printf '%s  %s\n' fea36f34f9156400209595e300840767ab1a385ede1dc7ee893015aea9c6dbaf libusb-1.0.30.tar.bz2 | shasum -a 256 -c
  tar -xf libusb-1.0.30.tar.bz2
  cd libusb-1.0.30
  ./configure --disable-shared --enable-static
  make -j4
  cmake -S "$astra_source" -B "$astra_build/build" -DCMAKE_BUILD_TYPE=Release \
    -DLIBUSB_INCLUDE_DIR="$PWD/libusb" -DLIBUSB_LIBRARY="$PWD/libusb/.libs/libusb-1.0.a"
  cmake --build "$astra_build/build" --parallel
  cmake --install "$astra_build/build" --prefix "$astra_build/install"
)
python3 -B tests/watch_cli.py "$astra_build/install/bin/astra-capture"
```

自定义 libusb 时可自行构建，并通过 `LIBUSB_INCLUDE_DIR` 和 `LIBUSB_LIBRARY` 传入该版本的头文件与库。C 接口见 [astra.h](astra.h)。许可证见 [LICENSE](LICENSE) 和 [第三方组件说明](THIRD_PARTY_NOTICES.md)。
