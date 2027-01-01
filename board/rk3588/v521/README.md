# V521（Kenexs，RK3588）

RK3588 + LPDDR4 板，硬件特征：**2 个板载 GMAC + 5 个 PCIe = 6 网口 + NGFF/M.2**。

## DTS 方案：源码模板重建（2026-12-09 定稿）

主 DTS 采用**源码形式**（`#include "rk3588.dtsi"` + label/宏），而不是把可用 DTB
反编译后直接使用。原因是反编译 DTS 里的 clock/reset ID 是 Linux 内核那套编号
（如 GMAC `stmmaceth=0x136`、eMMC `0x12c`），与 U-Boot 的
`dt-bindings/clock/rockchip,rk3588-cru.h` 编号不是一回事，逐个改 ID 是死路。

源码形式下，SoC 节点/时钟/复位都由 `rk3588.dtsi` 用 label 提供，例如
`clocks = <&cru CLK_GMAC_125M>, <&cru PCLK_GMAC0>`，编译期由 U-Boot 头文件
展开成正确数值，天然匹配时钟驱动。

### 硬件资料来源

以用户提供的三个 DTS/DTB 交叉确认（都在 `reference/` 与 `backup-decompiled/`）：

- `kenexs-v521.dts`（用户称"所有设备正常"的完整 DTB 反编译）
  —— **硬件参数的权威来源**：model/compatible、tx_delay、供电 GPIO、PCIe 布局。
- `rk3588-v521-working.dts`（早前提供的可用 DTB 反编译）——交叉验证。
- 备份 `boot.dtb`（`Kenexs V520 V10 Board`）——分区与板型旁证。

从这三份反编译 DTS 提取硬件清单（脚本 `v521_extract/hw_inventory.py`），
再用 label 写法落到源码 DTS：

| 项 | label | 硬件参数（来自可用 DTB） |
|---|---|---|
| GMAC0 | `&gmac0` | phy@1, reset gpio3 PC0 低有效, `rgmii-rxid`, tx_delay `0x43` |
| GMAC1 | `&gmac1` | phy@1, reset gpio3 PB7 低有效, `rgmii-rxid`, tx_delay `0x30` |
| PCIe x4 | `&pcie3x4` (fe150000) | GEN3, reset gpio4 PB6, domain0 |
| PCIe 3x2 | 新建 `pcie@fe160000` | GEN3, reset gpio4 PB0, domain1, **NGFF/M.2** |
| PCIe 2x1l0 | 新建 `pcie@fe170000` | GEN2, reset gpio4 PA5, domain2 |
| PCIe 2x1l1 | 新建 `pcie@fe180000` | GEN2, reset gpio4 PA2, domain3 |
| PCIe 2x1l2 | 新建 `pcie@fe190000` | GEN2, reset gpio4 PC1, domain4 |
| PCIe3 PHY | `&pcie30phy` | `rockchip,pcie30-phymode=3`(NABIBI) + `data-lanes=<1 3 2 4>` |
| PCIe 3V3 | `vcc3v3_pcie30` | gpio3 PC4 高有效, 2ms, 供全部 PCIe |
| eMMC | `&sdhci` | 8bit, HS400+ES, non-removable |
| SD | `&sdmmc` | 4bit, 149MHz, vqmmc=vccio_sd_s0(PMIC) |
| PMIC | RK806 on `&spi2` | vcc_3v3_s3 / vccio_sd_s0 / vcc_1v8_s3 |
| 调试串口 | `&uart2` | serial2, 1500000 8N1 |
| 刷机 | `rkdev-web` | self=mmc0, targets=mmc0/nvme0/scsi0/usb0, port 80 |

> GPIO bank 映射确认与主线一致：`gpio0=fd8a0000, gpio1=fec20000,
> gpio2=fec30000, gpio3=fec40000, gpio4=fec50000`，可直接使用主线 label。

> V520 曾借用过 AIoT-3588A 的 recovery 代码，但那是另一块板子；
> `reference/aiot-3588a-net.dtb.bin` 只作资料留存，不是板型依据。

## 本目录内容

| 文件 | 说明 |
|---|---|
| `board.conf` | 板名、defconfig、DDR bin、可刷目标 |
| `files/dts/upstream/src/arm64/rockchip/rk3588-v521.dts` | 主 DTS：源码形式，板级身份 + chosen + aliases |
| `files/arch/arm/dts/rk3588-v521-u-boot.dtsi` | include `rk3588-u-boot.dtsi`（SPL bootph 由标准链提供）+ boot order + 删 optee |
| `files/arch/arm/dts/rk3588-v521-over.dtsi` | 板级外设配置（GMAC/PCIe/MMC/PMIC/电源/rkdev-web），最后追加 |
| `files/configs/rkdev-v521_defconfig` | 指向 `rockchip/rk3588-v521` 设备树 |
| `backup-decompiled/` | 前版反编译 DTS 备份（仅供追溯） |
| `reference/` | 用户可用 DTS、备份 DTB、分区布局、recovery/Web 代码；不参与编译 |

`over.dtsi` 由 `v521_extract/gen_over.py` 从主线 `rk3588-extra.dtsi` /
`rk3588-base.dtsi` 的 PCIe 节点模板自动生成，避免手工抄错。

## 编译

```bash
./build.sh rk3588/v521
```

产物：

- `out/v521-rkweb-16m.img` —— maskrom 写 0x0
- `out/v521-uboot.img` —— 写 0x800000，只换 U-Boot

## 单独烧录 SPL（从 0x40 扇区）

用 revtool 只更新 SPL/FIT、不动整包时，用下面的镜像从扇区 **0x40** 写入：

- `out/v521-uboot-0x8000烧录.img` —— 由整包切掉前 0x8000 字节得到，文件开头
  即 idblock（RKNS），FIT 在文件内 0x7F8000。
- 从 0x40 扇区（字节 0x8000）写入后：idblock 落在 eMMC 0x8000，FIT 落在
  0x800000（扇区 0x4000），与 SPL 的 `Trying fit image at 0x4000 sector` 一致。
- revtool 地址填 `0x00000040`（单位扇区，1 扇区 = 512 B）。
- 整包方式则写 `v521-rkweb-16m.img` 到 maskrom 0x0。

## 验证记录（2026-12-09）

新源码 DTS 编译通过，最终 U-Boot DTB 约 101KB，验证：

- `model = "Kenexs V521 Board"`，`compatible = "rockchip,kenexs-v521"`
- 两个 GMAC clocks 均为正确的 `CLK_GMAC_*`/`PCLK_GMAC*`/`ACLK_GMAC*`/`PTP_REF`
  label 值（`0x144/0x145/0x167-168/0x16c-16d/0x142-143`）
- GMAC tx_delay `0x43`/`0x30`，各有 phy-handle 与 reset-gpio
- 2 GMAC + 5 PCIe 控制器 + `rkdev-web` + `pcie30-phymode=3` 齐全
- SPL DTB 含 5 个 MMC 节点（bootph 生效，不再是空壳）
- 整包与 uboot 镜像 SHA256 校验 OK

### 历史问题与根因（反编译方案时期的排查记录）

- **NGFF 不识别**：`pcie@fe160000` 的 PCIe3 PHY 在 U-Boot 缺省按 phymode=4
  （x4 聚合）初始化，缺少 `rockchip,pcie30-phymode=3`（NABIBI）。现源码 DTS
  显式写了 phymode=3 + data-lanes。
- **6 网口灯全灭**：反编译 DTS 的 GMAC clock ID 落到了 NPU/PCIe 时钟上。
  源码 DTS 用 label 后彻底解决。
- **SPL `mmc_init -19`**：反编译 DTS 无 bootph 标记，SPL DTB 空壳。
  源码 DTS 由 `rk3588-u-boot.dtsi` 标准链自动补齐 bootph。
- **SPL 跳到 U-Boot 后卡死（无 banner）**：FIT 里漏了 ATF。根因是
  `arch/arm/mach-rockchip/decode_elf.py` 的 shebang 为 `#!/usr/bin/env python`，
  而构建机（含 GitHub Actions ubuntu-22.04）只装 `python3`，导致 bl31.elf
  解码失败、FIT 无 `atf-1` 节点；但 `fit_nodes.sh` 仍声明 `firmware = "atf-1"`，
  SPL 报 `cannot find image node 'atf-1'` 后走直跳，U-Boot proper 缺 PSCI/EL2
  环境即挂死。已将 shebang 改为 `python3`，重编后 FIT 含 atf-1/2/3，
  U-Boot 正常启动。排查要点：`build.log` 里的
  `/usr/bin/env: 'python': No such file or directory` 不可忽略。

## 刷机网口：6 口任选（插任意口都能进 rkweb）

V521 的 6 个网口 = 2 个板载 GMAC + 4 个 PCIe RTL8125/8169 网卡。刷机阶段
**插任意一根网线到任意一口都能进 rkweb**，实现依赖三点：

1. defconfig 开启 `CONFIG_RTL8169=y`（U-Boot 自带 `rtl8169.c` 驱动，支持
   PCI ID `10ec:8125/8169/8168/8167/8161`，覆盖本板 PCIe 网卡）。PCIe 网卡
   因此进入 UCLASS_ETH，出现在 eth 列表里。
2. `drivers/net/rtl8169.c` 的 `rtl8169_eth_start()` 增加 PHY link 检测：无网线
   返回 `-EAGAIN`，让 U-Boot 轮换到下一口。否则 `start()` 恒返回 0，轮换会停在
   第一张 PCIe 卡上。link 位**主源读 MDIO BMSR 的 bit2**（`PHY_STAT_REG=1`），
   兼容原 OCP `PHYstatus`(0x6C bit1)；诊断打印 `BMSR=.../PHYstatus=...`。
   原因：OCP PHYstatus 位在 RTL8125（2.5G）上不刷新，插着线也误报 no link，
   导致六张卡全被跳过（`fa09e97e` 修正；此前的只读 PHYstatus 版本是 `7e70fd41`）。
3. U-Boot 的 `eth_init()` 本身会遍历所有 eth 设备，逐个 `start()`，成功
   （link up）即绑定，失败则 `eth_try_another()` 换下一个——这是轮换的基础，
   无需改 rkweb。GMAC 侧没插线时 PHY 协商超时返回 `-110`，同样会被跳过。
4. **板载 GMAC 的 PHY compatible 必须写明确 ID**（参考 `board/rk3588/dc-a588`）：
   `rk3588-v521-over.dtsi` 两路 PHY 均用 `ethernet-phy-id001c.c916`（实板 PHY 是
   RTL8211F，Linux dmesg 确认）。若写通用 `ethernet-phy-ieee802.3-c22`，U-Boot
   靠 MDIO 探测 ID 会失败（`MDIO read didn't complete`）并退回 generic PHY，
   而 RTL8211F 的 link 位在特殊寄存器 0x1a，generic 读 BMSR 看不到 → 自协商
   TIMEOUT `-110`。写明确 ID 后 `phy_connect_phy_id()` 直接绑定 RTL8211F 专用
   驱动（`fa09e97e` 修正）。

注意：rtl8169 驱动是全局单实例（`static tpc`），**同一时刻只有一个网口 active**。
本方案是"插一根线用一个口"，符合该约束；不支持 6 口同时在线刷机。

MAC 来源：板载 GMAC 由 `rkweb_seed_mac()` 按 eMMC CID 派生。PCIe 卡优先由
`rtl_init()` 从芯片 `MAC0` 寄存器读；但不少 RTL8125 卡 EEPROM 为空、读到全 0，
会被 `eth_post_probe()` 以 `No valid MAC address found` 拒绝。驱动已加兜底：
MAC 无效时按 `dev_seq` 生成稳定的本地管理单播 MAC（`02:15:01:00:41:4x`）。

### 崩溃修复（2026-12-09，重要）

首版开启 RTL8169 后实机崩溃重启。串口反解定位到
`rtl8169_init_board():415` 的数据终止，调用链
`do_dhcp → eth_init → eth_try_another → device_probe → rtl8169_eth_probe`。
根因：部分 RTL8125 卡保留了前一台 x86 主机的残留 BAR（如 `0xfeb50000`），
落在 PCI ranges 窗口之外，`dm_pci_map_bar()` 转换失败返回 0 → `iobase=0` →
驱动用 0 地址访问芯片寄存器触发 data abort。驱动已在 `rtl8169_eth_probe()` 加
双重保护：①BAR 映射失败时调用 `dm_pciauto_config_device()` 重新分配，仍失败则
返回 `-ENODEV` 干净跳过（不崩溃）；②空 EEPROM 的卡生成稳定 MAC。这样即使某张
PCIe 卡资源异常，也只跳过该卡，不影响其余网口和整机启动。

## 注意

- 备份里 `0.uboot.img` 是 Rockchip 通用 FIT；本板用本树重编的 16 MiB 布局。
- 备份的 `5.rootfs.img` 有 15 GB，不入库；分区布局见 `PARTITIONS.md`。
- 远端 recovery 方案（Linux + initramfs + CGI）与本仓 rkweb（U-Boot 内置 HTTP）
  是两套不同实现，`reference/recovery/` 只作资料留存。
