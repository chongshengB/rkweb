# board/ —— 板级适配目录（按 SoC 分组）

一个子目录 = 一块板子，上一层是 SoC。`../build.sh <SoC>/<板子>` 就编这块板的固件；
板名不重名时也可以只写 `../build.sh <板子>`。

```
board/
  rk3588/
    dc-a588/
      board.conf        板子的元信息（build.sh 读）
      files/            要覆盖进 U-Boot 树的文件，按树内路径摆放
    telpo-v15b/
    x0/
    x10/
  rk3576/
    demo/               示范板：新 SoC 的起点，可直接编译
```

## board.conf

```sh
NAME="x10"                                  # 名字（打印用）
SOC="rk3588"                                # 所属 SoC，也是 mkimage -n 的值；不写就取上层目录名
DESC="Toybrick RK3588 X10（LP4）"            # 一句话说明
DEFCONFIG="rkdev-x10"                       # make.sh 的第一个参数（树里 configs/rkdev-x10_defconfig）
INI="RK3588TRUST-nontee.ini"                 # make.sh 的第二个参数
DIST="x10"                                  # 产物文件名前缀 -> out/x10-rkweb-16m.img
DDR_BIN="work/rkbin/bin/rk35/rk3588_ddr_lp4_2112MHz_lp5_2400MHz_v1.24.bin"
TARGETS="mmc0 nvme0 scsi0 usb0"             # 本板可刷的目标（页面用）
```

- `DDR_BIN` 相对主仓根目录，用于生成 idblock（DDR 初始化 + 本树 SPL）。**换 SoC 必须换这个**，
  名字跟 `work/rkbin/RKBOOT/<SoC>MINIALL_V5.ini` 里的 `Path1` 保持一致。
- `DDR_BIN` 环境变量可以临时覆盖：`DDR_BIN=xxx ./build.sh x10`。
- `DIST` 决定产物名：`out/<DIST>-rkweb-16m[-tag].img` 和 `out/<DIST>-uboot[-tag].img`。

## files/

扁平地按**树内相对路径**摆，build.sh 每次编译前用 `cp -a board/<SoC>/<板子>/files/. work/uboot-bsp-v5/` 覆盖过去。
也就是说：板级文件以 `board/` 为准，树里那份是同步出来的副本；改板子改这里。

现有各板的文件：

| 板子 | defconfig | dts 覆盖文件 |
|---|---|---|
| rk3588/dc-a588 | `rkdev_defconfig` | `rk3588-dc-a588-over.dtsi`、`-hdmi.dtsi`、`-u-boot.dtsi`、`rk3588-dc-a588.dts` |
| rk3588/x10 | `rkdev-x10_defconfig` | `rk3588-toybrick-x10-over.dtsi`、`-u-boot.dtsi`、`rk3588-toybrick-x10.dts` |
| rk3588/x0 | `rkdev-x0_defconfig` | `rk3588-toybrick-x0-over.dtsi`、`-u-boot.dtsi`、`rk3588-toybrick-x0.dts` |
| rk3588/telpo-v15b | `rkdev-telpo-v15b_defconfig` | `rk3588-telpo-v15b-*.dtsi`、`rk3588-telpo-v15b.dts`、`-u-boot.dtsi` |
| rk3576/demo | `rk3576`（厂商 EVB） | `RK3576TRUST-nontee.ini`（非 TEE 的 TRUST ini）；dts 直接用树里的 `rk3576-evb.dts` |

## 加一块新板（同 SoC）

1. `cp -a board/rk3588/x10 board/rk3588/rk3588-xxx`
2. 改 `board.conf`：`DEFCONFIG` 指向新 defconfig，`DIST` 换成新名字
3. 把新 defconfig 放进 `files/configs/`，板级 dts/dtsi 放进 `files/arch/arm/dts/`（板级 dts 若放 upstream 目录，就放 `files/dts/upstream/src/arm64/rockchip/`）
4. `../build.sh -l` 应该能看到它，`../build.sh rk3588-xxx` 直接出固件

新 defconfig 最省事的做法是抄一份 `rkdev-x10_defconfig`，只改这两行：

```
CONFIG_DEFAULT_DEVICE_TREE="rockchip/rk3588-xxx"
CONFIG_DEVICE_TREE_INCLUDES="rk3588-xxx-over.dtsi"
```

## 加一个新 SoC

照 `board/rk3576/demo` 抄：新建 `board/<SoC>/<板子>/board.conf`，把 `SOC`、`INI`、`DDR_BIN` 换成新 SoC 的，
defconfig 先用树里厂商自带的（编译能过，先把链路跑通），再逐步把 `board/rockchip/rkdev` 的 rkweb 代码
抽象过来。`board/rk3576/demo/README.md` 里列了 rkweb 移植到 rk3576 需要改的点。
