# Chaodai CD12

芯片：紫光展锐 W377E（与 SC9832E 同平台：原厂 vendor `ro.board.platform = sp9832e`，固件平台代号 `uws6137_1h10_64b`）

> **状态：移植中（bring-up），尚未实机验证。**
> 本目录基于 [Divo DW99](../dw99/README.md) 的设备仓库派生：平台层（`platform/sc9832e`）与平台驱动原样复用，只做设备级改名和参数替换。
> 设备级硬件参数已用 CD12 原厂固件（`XNM_377E_EWD15JBA_V30_BDZ_S28_J0_GB_CN_ZX_W4.0_44_258X32B_20250113_1623.pac`，Android 8.1，Linux 4.4.83）中 `boot.img` 内嵌的设备树核对并填实，详见下方「原厂固件核对结果」。

## watchOS 8.8.1

架构：armv7k，内核版本：XNU 8020.140.41（目标 IPSW：Watch3,4 8.8.1 19U512）

设备身份（`model = "Watch3,4"`、`product-id`、`boot-uuid`、`boot-manifest-hash` 等）**保持不变**：这些字段用于匹配所运行的 watchOS IPSW，不随实际硬件改名；只改了 `compatible` 里的本机标识 `chaodai,cd12`、平台兼容串 `sprd,uws6137` 和 USB 字符串。

## 原厂固件核对结果

原厂设备树（`/soc/ap-apb/i2c@70800000` 等）与 ADT `configs/adt.xdts` 的对应关系：

| 项 | CD12 原厂固件值 | DW99 | ADT 处理 |
|---|---|---|---|
| SoC / 平台 | `cpuinfo_hardware = Spreadtrum UWS6137`，compatible `sprd,uws6137-1h10-64b`；vendor `ro.board.platform=sp9832e`，SoC 代号 sharkle | SC9832E | `compatible` 增加 `sprd,uws6137`，平台驱动不变 |
| 内存 | `/memory@80000000` 2GB（`reg=<0x80000000 0x80000000>`） | 3GB（`dram-size=0xc0000000`） | `dram-size=0x80000000` |
| `pram` | `0x8845a800` 紧随 `gnss-mem@88300000`（0x15a800）之后，无冲突 | 同地址 | 不改 |
| 面板 | `lcd_co5300_mipi_410x502_qc_hd`（CO5300 驱动 IC，410×502，1-lane MIPI DSI，hactive=412/vactive=502，65Hz）；`hw_config.cfg: lcds:CO5300:410X502` | 368×448 | `dot-pitch` 沿用 326（≈2.0" 的 410×502 约 324 PPI，保持 UI 缩放） |
| 触摸 | Hynitron **CST9217** @ i2c3 **0x1a**（`hynitron,hyn_ts`，`display-coords=<410 502>`，`max-touch-number=5`）；vendor 内核内建 `hyn_ts`/`cst9217_cof` 驱动；`hw_config.cfg: touch_panel:CST9217` | CST9217 @ 0x5a，368×448 | 改 `reg=0x1a`、`hynitron@1a`、坐标 `410×502` |
| 触摸 i2c 时钟 | 400 kHz（`clock-frequency=0x61a80`） | 100 kHz | `bus-frequency=0x61a80` |
| 触摸复位/中断脚 | ap-gpio pin 145 / 144（`<0x0d 0x91 0x0>` / `<0x0d 0x90 0x0>`） | 145 / 144（phandle 0x10） | 值相同，保留（ADT 内 ap-gpio phandle=0x10，驱动只要求两处一致） |
| 触摸 `pin-config` | 原厂 dtb 未公开 i2c3 pinmux（由 LK 预置） | 8 组三元组 | 沿用 DW99（TODO 级） |
| 触摸供电 | 原厂 dtb 无 `vdd_name`；vendor 内核按 `vddsdcore` 供电 | `vddsdcore` / `voltage-selector=0xaa` | 保留（TODO 级） |
| 按键 | `key_ai` = ap-eic pin 2（gpios `<0x0f 0x02 0x01>`，低有效，code 0x43）；`key_power` = pmic-eic pin 1（`<0x1b 0x01 0x01>`，低有效，code 0x74） | home-pin=2 / power-pin=1 低有效 | 一致，不改 |
| 电容滑动按键 | `/touch_keys_gpio`（`tct,tct1003`，ap-eic pin 11/12，up 0x67 / down 0x6c / longp 0x3f） | 无 | **未支持**（需新驱动） |
| 电池 | `cnom=1228` mAh、`rint=326` mΩ、`rsense-real/spec=200`、`chg-end-cur=120` mA、`relax-current=50` mA、`alm-vol=3450` mV、`soft-vbat-uvlo=3050` mV、`ocv-tab-vol` 21 点（4373…3668, 3400） | 780 mAh / 360 mΩ / 60 mA / 原 OCV 表 | 按原厂 dtb 更新（销售参数表标称 1380 mAh，以电量计 `cnom` 为准） |
| GPU | `gpu@60000000` mali-midgard，interrupt hwirq 39（+32=0x47），最高 680 MHz / 950 mV | 同 | 一致，不改 |
| 显示控制器 / GIC / eMMC / USB / PMIC | dispc@20800000（irq 0x4e）、GIC@12001000、sdio@20600000（irq 0x5c）、usb@20200000（irq 0x57）、PMIC sc2721（rtc 0x200/fgu 0xa00/efuse 0x300/wdt 0x40，gpio@0x280） | 同 | 一致，不改（平台层 `platform/sc9832e` 复用） |

原厂 dtb 中另有两处与 DW99 的 `adt.xdts` 不同、但 XNU 侧不使用，无需同步：`/sprd-panel-if` 的 `panel-drivers` 面板表（`lcd5300`/`lcd7801`/`lcdffff`，量产包只编入 lcd5300+lcdffff，TWRP 版多一个 lcd7801）和 `sprd-wlan` compatible 仍写 `sprd,sp9832e`。

**实机仍需确认（固件里查不到）：**

- 实际内存容量：dtb 为 2GB，销售参数表写 4+64 —— 若实机 `MemTotal` 更大，按 `/proc/meminfo` 调 `dram-size`（并视需要改 `darwinboot-memory-size`）；当前取 2GB 更保守。
- i2c3 `pin-config` 与 `voltage-selector`（沿用 DW99），触摸不响应时先查这两项。
- `dot-pitch`（UI 缩放）：沿用 326。
- 滑动电容按键（`tct,tct1003`）的驱动实现。

**功能状态：** 全部未验证。

- 驱动：`drivers/CD12Touch`、`drivers/CD12Buttons` 由 DW99 同名驱动重命名而来，代码逻辑未改；原厂触摸 IC 同为 Hynitron CST9217 系（`cst9217_cof`），`hynitron,hyn_ts` 寄存器协议应兼容，主要差异是 i2c 地址 0x1a、400 kHz 与 410×502 坐标。
- 构建：`./build.sh -d cd12 -v watchos-8.8.1-19U512 -r DEBUG`（需 macOS，与 DW99 相同）。

## 刷机与回退（首次实机 bring-up 前必读）

原厂 pac 的分区表（`uws6137_1h10_64b.xml`，块单位 128KB）：`prodnv`(5) `miscdata`(1) `recovery`(35) `misc`(1) `trustos`(6) `trustos_bak`(6) `sml`(1) `sml_bak`(1) `uboot`(1) `uboot_bak`(1) `uboot_log`(4) `logo`(1) `fbootlogo`(1) `l_fixnv1`(1) `l_fixnv2`(1) `l_runtimenv1`(1) `l_runtimenv2`(1) `gpsgl`(1) `gpsbd`(1) `wcnmodem`(10) `persist`(2) `l_modem`(25) `l_deltanv`(1) `l_gdsp`(10) `l_ldsp`(20) `pm_sys`(1) `boot`(35) `system`(3200) `cache`(150) `vendor`(400) `vbmeta`(1) `vbmeta_bak`(1) `userdata`(剩余)。**没有独立 `dtb` 分区**：设备树在 `boot.img` 里（`DHTB` 头 + Android boot 头，内核之后紧跟 FDT）。

1. **先全量备份**：4 点数据线进深度刷机模式，用 `spd_dump` 备份所有分区（尤其 `boot`、`recovery`、`vbmeta`/`vbmeta_bak`、`uboot`/`uboot_bak`、`prodnv`、`persist`、`misc`、`miscdata`）。
2. **确认能刷自签 boot**：改 `vbmeta` 中的 `boot_key.bin` 为自签 key 并重签 `boot`（9832E 平台社区通用做法），验证能正常开机再继续。
3. 将本仓库产出的 boot 镜像（内核 + ADT + trustcache + userdata）刷入 `boot` 分区。
4. 失败时用步骤 1 的备份或原厂 pac（`uws6137_1h10_64b` 方案，内含 FDL1/FDL2/UBOOTLoader）整包回写。

## 移植记录

- 从 DW99 派生：平台 `platform/sc9832e`、`prelink` 段、平台驱动 imports 均原样复制；`CD12Touch`/`CD12Buttons` 的 imports 表（IOHIDDevice 框架符号地址）与 DW99 相同，因为运行的是同一份 Watch3,4 IPSW / 同一 `kernelcache`。
- 用原厂 pac 内 `boot.img` 的 dtb 与 TWRP `DeviceTree.7z` 里的 `dt.img` 交叉核对过：两者硬件节点一致（TWRP 版仅多一个未编进量产镜像的 lcd7801 面板节点），ADT 取值以量产版为准。
- 尚未在本设备上构建内核并生成该设备的 `build-config.json`（`imports` 会在首次 macOS 构建时按链接布局重新生成）。
- iOS 12.1 (arm64, XNU 4903.221.2) 旧目标未包含；如有需要可照 DW99 的 `4903.221.2` 目录补一份。
