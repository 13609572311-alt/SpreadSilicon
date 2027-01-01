# SpreadSilicon

将 XNU 内核移植到展锐芯片，包含内核补丁、硬件驱动、用户态组件和构建脚本。

## 支持设备

| 设备 | 芯片 | 系统版本 | 架构 | 内核版本 | 状态 |
| --- | --- | --- | --- | --- | --- |
| [Divo DW99](device/divo/dw99/README.md) | SC9832E | watchOS 8.8.1 | armv7k | XNU 8020.140.41 | 正常启动 |
| [Divo DW99](device/divo/dw99/README.md) | SC9832E | iOS 12.1 | arm64 | XNU 4903.221.2 | 早期版本，已弃用 |
| [Chaodai CD12](device/chaodai/cd12/README.md) | W377E (SC9832E) | watchOS 8.8.1 | armv7k | XNU 8020.140.41 | 移植中（未实机验证） |

## 构建命令

脚本会自动下载 XNU、Mesa、libdrm 等源码和苹果官方固件，打包镜像时使用了 sudo 保留系统文件权限，请使用可使用 sudo 的用户执行构建，并提前留出足够的磁盘空间。

```bash
git submodule update --init --recursive

./build.sh --list

./build.sh -d dw99 -v watchos-8.8.1-19U512 -r DEBUG # 设备与版本根据实际情况选择
```

## 构建产物

上面的命令编译完成后，文件生成在 `out/<vendor>/<device>/<version>/<variant>/` 下：

| 路径 | 内容 |
| --- | --- |
| `kernel/kernel.macho` | 设备内核 |
| `device-tree/device-tree.adt` | 设备树 |
| `kernel/kernel.macho.trustcache` | trustcache |
| `images/*.apfs` | 系统镜像 |
| `ipsw/kernelcache` | ipsw 中的原厂内核 |
| `userland/` | 用户态产物 |

## 上游项目与致谢

本项目的部分基础驱动、工具和图形前端基于以下开源项目改写或构建：

| 项目 | 对应模块与说明 |
| --- | --- |
| [UniXNU](https://github.com/UniXNU) | [ArmCpu](https://github.com/UniXNU/ArmCpu)、[ArmDTPlatform](https://github.com/UniXNU/ArmDTPlatform) 驱动基础，[XnuPrelink](https://github.com/UniXNU/XnuPrelink) 预链接方案，以及 [DarwinBoot](https://github.com/UniXNU/DarwinBoot) 引导协议 |
| [GiaSen/Chlorophyll](https://github.com/GiaSen/Chlorophyll) 与 hackios / OOSEX GANG | `userland/air2nir` 与 `userland/mali-metal` 的 AIR 前端和 Metal 插件框架 |
| [Mesa](https://gitlab.freedesktop.org/mesa/mesa) 与 [libdrm](https://gitlab.freedesktop.org/mesa/drm) | Midgard 编译器与 Panfrost 用户态图形栈 |
| [Linux](https://github.com/torvalds/linux)、[android_kernel_sprd_sc9832e](https://github.com/kanadenadi/android_kernel_sprd_sc9832e)、U-Boot 与 edk2-sprd | 展锐 SC9832E 及板级硬件驱动实现参考 |
| [Apple OSS Distributions](https://github.com/apple-oss-distributions) | XNU 及相关系统开源组件 |
| [dtc](https://git.kernel.org/pub/scm/utils/dtc/dtc.git)、[yyjson](https://github.com/ibireme/yyjson)、PowerVR PVRTC | `tools/xdtc` 设备树编译器基础、配置解析库与纹理压缩解码 |

## 许可证

仓库里不同组件使用各自的开源协议，具体以各文件头的标识和对应许可证文件为准：

| 协议 | 主要内容 |
| --- | --- |
| `BSD-2-Clause-Patent` | 构建脚本、预链接工具、通用 ARM 平台与 CPU 驱动、加密和串口等软件层驱动 |
| `BSD-2-Clause` | 扩展链接工具和部分接口头文件 |
| `MIT` | 图形转换工具和 MaliMetal 相关代码 |
| `GPL-2.0` / `GPL-2.0-only` | 展锐硬件驱动及对应平台补丁 |

XNU、Mesa、libdrm 等第三方源码在构建时才拉取，保留各自原来的协议。
