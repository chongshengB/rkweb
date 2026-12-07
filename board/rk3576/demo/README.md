# rk3576/demo —— RK3576 示范板

新 SoC 的起点。**当前用树里厂商自带的 `rk3576` defconfig（target `evb_rk3576`、dts
`rockchip/rk3576-evb`），能编、能出 16M 整包，但还没有 rkweb。** 把它当"链路验证 +
移植清单"，不要当成品。

```sh
./build.sh rk3576/demo          # -> out/rk3576-demo-rkweb-16m.img / -uboot.img
./build.sh -l                   # 应能看到 rk3576/rk3576-demo
```

## 用到的 SoC 参数

| 项 | rk3576（本 demo） | rk3588（对照） |
|---|---|---|
| defconfig | `rk3576`（→ `evb_rk3576`） | `rkdev` |
| TRUST ini | `RK3576TRUST-nontee.ini`（本目录 `files/` 里带一份） | `RK3588TRUST-nontee.ini` |
| loader ini | 由 defconfig 的 `CONFIG_LOADER_INI="RK3576MINIALL_V5.ini"` 决定 | `RK3588MINIALL_V5.ini` |
| DDR bin | `rk3576_ddr_lp4_2112MHz_lp5_2736MHz_v1.13.bin` | `rk3588_ddr_lp4_2112MHz_lp5_2400MHz_v1.24.bin` |
| TEXT_BASE | `0x40200000` | `0x00200000` |
| SPL TEXT_BASE | `0x40000000` | 低位 |
| 调试串口 | `0x2ad40000`（uart0） | `0xfeb50000`（uart2） |
| 栈 / BSS | `0x43fe0000` | `0x03fe0000` |

`idblock` 的 `-n` 参数由 `board.conf` 的 `SOC` 自动带上（`mkimage -n rk3576 -T rksd`），
`DDR_BIN` 也来自 `board.conf`，两者都不用改 build.sh。

> `RK3576TRUST-nontee.ini` 是在 `rkbin/RKTRUST/RK3576TRUST.ini` 基础上把 `BL32_OPTION`
> 关掉（非 TEE）——跟 rk3588 那套 `RK3588TRUST-nontee.ini` 保持一致。要上 OP-TEE 就把
> `SEC=1` 打开，同时确认 `rk3576_bl32_v1.12.bin` 落在 `0x08400000` 不跟 U-Boot 打架。

## 顺手修掉的树内问题

厂商 `rk3576_defconfig` 原先在这棵树里**编不过**：`tools/fdtgrep` 初始只给 100 个
region，而 `rk3576.dtsi` 自带 40 多条 `/aliases`，第一遍计数就超过 100，返回
`FDT_ERR_NOSPACE` 后直接 `Error: FDT_ERR_BADMAGIC` 退出。已改成空间不够就翻倍重试
（`tools/fdtgrep.c`，12 行）。任何 aliases 多的 SoC 都会踩这个坑。

## 要把 rkweb 搬过来，需要处理的点

`board/rockchip/rkdev/` 目前是按 RK3588 写的，直接 `CONFIG_TARGET_RKDEV=y` 编 rk3576 会错。
按下面顺序做，每一步都能单独验证：

1. **配置头**：`include/configs/rkdev.h` 现在 include 的是 `rk3588_common.h`。为新 SoC 加
   一份 `rkdev-rk3576.h`，include `rk3576_common.h`，Kconfig 里加 `TARGET_RKDEV_RK3576`
   （`SYS_CONFIG_NAME` 指过去、`SYS_BOARD` 仍用 `rkdev`）。
2. **DDR 容量探测**：`rkweb_target.c` 里 `RK3588_PMU1GRF_BASE = 0xfd58a000` 和
   `os_reg[2]/[4]` 偏移是 RK3588 的，rk3576 的 PMU1GRF 基址和排布不同，要按 TRM 改
   （否则页面显示的容量是错的）。
3. **PCIe 识别**：`rkweb_target.c` 靠 `"rockchip,rk3588-pcie"` compatible 判断 NVMe 通路，
   rk3576 要补一条。
4. **分区/参数表**：`rkandroid.c` 里的 parameter 表、`root=PARTUUID=614e0000-0000`、
   16 分区 GUID 规则都是 RK3588 安卓包的事实，rk3576 的包结构要重新摸一遍再改。
5. **DTS**：本板 dts 放 `files/dts/upstream/src/arm64/rockchip/`，同时要在
   `files/configs/` 里放一份自己的 defconfig（抄 `rkdev_defconfig`，改
   `CONFIG_DEFAULT_DEVICE_TREE` / `CONFIG_DEFAULT_FDT_FILE` 两行指向新 dts）。
6. **defconfig**：以 `configs/rkdev_defconfig` 为底稿，把上表里 SoC 相关的
   `CONFIG_ROCKCHIP_RK3576`、`CONFIG_LOADER_INI`、`TEXT_BASE`、`DEBUG_UART_BASE`、
   `SPL_*_ADDR` 换掉，放 `files/configs/rkdev-rk3576_defconfig`。

改完把 `board.conf` 的 `DEFCONFIG` 指到 `rkdev-rk3576`，就是一块真正的 rkweb 板了。
