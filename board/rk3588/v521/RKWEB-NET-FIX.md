# V521 rkweb 多网口排障总结（2026-12-09 ～ 12-10）

> 本文件是 rkweb 阶段网口问题的专题总结。完整项目归档见工作区根目录 `ARCHIVE.md`，
> 逐日时间线见 `.workbuddy/memory/2026-12-09.md`、`2026-12-10.md`。

## 目标与背景

V521（RK3588）共 6 个网口：**2 个板载 GMAC**（fe1b0000 / fe1c0000）+
**4 个 PCIe RTL8125/8169 网卡** + NGFF/M.2。目标是 rkweb（U-Boot 内置 Web 刷机页面）
阶段**插任意一口网线都能进刷机页面**。

关键事实：**Linux 下 6 口全部正常**（逐个插线都能拿到 `192.168.99.x`），
问题只在 U-Boot/rkweb 这一层——因此硬件、网线、DTS 的 GPIO/PHY 参数都不是根因。

主要证据来自串口日志 `G:/ttl打印/[Com COM12] (2026-12-09_190723).log`，
里面有同一天三次启动、三个编译版本的镜像。

## 时间线与三轮修复

### 第 0 阶段：只有板载 GMAC，PCIe 卡不进 U-Boot

最初 rkweb 只识别 2 个板载 GMAC。为让 PCIe 网卡进入 U-Boot，在
`rkdev-v521_defconfig` 开启 `CONFIG_RTL8169=y`（U-Boot 自带驱动，PCI ID
`10ec:8125/8169/8168/8167/8161` 覆盖本板 4 张卡），并让 `eth_init()` 逐个
`start()`、无 link 返回 `-EAGAIN` 轮换到下一口（提交 `7e70fd41`）。

### 第 1 阶段：开启 RTL8169 后崩溃（提交 `4d5817a1` 修复）

**现象**（19:30 那次启动，19:22 编译镜像）：

```
Error: eth_rtl8169 No valid MAC address found.
dm_pci_bus_to_phys: invalid physical address
Synchronous Abort ... Please RESET the board
```

**根因链**：`do_dhcp → eth_init → eth_try_another → device_probe → rtl8169_eth_probe`。

- 部分 RTL8125 卡保留了前一台 x86 主机的**残留 BAR**（如 `0xfeb50000`），
  落在 DTS 的 PCI ranges 窗口之外；
- `dm_pci_map_bar()` 转换失败返回 0 → `iobase=0`；
- 驱动用 0 地址访问芯片寄存器 → data abort（`rtl8169_init_board():415`）；
- 另外空 EEPROM 的卡 `MAC0` 寄存器读到全 0 → `No valid MAC address found`。

**修复**（`work/uboot-bsp-v5/drivers/net/rtl8169.c` 的 `rtl8169_eth_probe()`）：

1. BAR 映射失败时调用 `dm_pciauto_config_device()` 重新分配，仍失败则返回
   `-ENODEV` 干净跳过——即使某张卡资源异常，也只跳过该卡，不拖垮整机。
2. MAC 无效时按 `dev_seq` 生成稳定的本地管理单播 MAC（`02:15:01:00:41:4x`）。

**验证**：19:50 那次启动（19:41 编译、含修复）不再 Abort/RESET，日志里可见
`using generated MAC 02:15:01:00:41:42`、`stale BAR, reassigning`、
`no valid MMIO base, skipping` 三处防护生效，走完 DHCP 5 次正常进 Linux。

### 第 2 阶段：不崩了，但所有口 link 不上（提交 `fa09e97e` 修复）

**现象**（19:50 那次）：

- 板载 GMAC：`Waiting for PHY auto negotiation ... TIMEOUT` +
  `phy_startup() failed: -110`，并夹杂 `MDIO read didn't complete`；
- PCIe RTL8125：全部 `rtl8169: eth_rtl8169 no link`；
- 结果 DHCP 5/5 全失败，进不了刷机页面，直接启动系统。

用户确认测试时**网线插着、插在 PCIe 口**。

#### 根因 2a：PCIe 卡的 link 检测读错寄存器

`rtl8169_eth_start()`（由 `7e70fd41` 引入）读 OCP `PHYstatus`(0x6C) 的
`LinkStatus`(bit1) 判断有无载波。该位在 **RTL8125（2.5G）上不刷新**，
插着线的口也被误判 no link → 返回 `-EAGAIN` → 六张卡全被轮换跳过。

修复：link 主源改读 **MDIO BMSR 的 bit2**（`PHY_STAT_REG=1`）作为 link 状态，
兼容原 OCP 位，任一为 link up 即放行，并打印两寄存器实际值。依据：
`rtl8169_common_start()` 已经跑过 MDIO autoneg（等 `PHY_Auto_Nego_Comp`），
说明 MDIO 对 RTL8125 是可读的；Linux 的 r8169 驱动也是用标准方式读 link。

#### 根因 2b：板载 GMAC 的 PHY compatible 写错（参考 dc-a588 定位）

用户提示「参考 dc-a588 的代码，dc 也是有两个网口」。对比两个板子的 GMAC 配置，
发现唯一但关键的差异：

| | dc-a588（rkweb 能进） | v521（全口 no-link） |
|---|---|---|
| PHY compatible | `ethernet-phy-id001c.c916` | `ethernet-phy-ieee802.3-c22` |

v521 实板 PHY 经 Linux dmesg 确认就是 **RTL8211F**：
`PHY [stmmac-1:01] driver [RTL8211F Gigabit Ethernet]`（见
`G:/ttl打印/[ssh hn@192.168.99.8] (2026-12-09_194033).log:1330`），
恰好对应 `001c.c916`。

**根因链**：U-Boot 遇到通用 `ethernet-phy-ieee802.3-c22` 时靠 MDIO 探测 PHY ID
→ 日志中 `MDIO read didn't complete` → 探测失败退回 generic PHY →
generic 只读 BMSR，而 RTL8211F 的 link 状态位在**特殊寄存器 0x1a**（
`MIIM_RTL8211F_PHY_STATUS`）→ 永远读不到 link → 自协商 TIMEOUT `-110`。

而 dc-a588 写明确 ID 时，U-Boot 的 `phy_connect_phy_id()`
（`drivers/net/phy/ethernet_id.c`）从 DTS 直接解析出 vendor/device，
创建 PHY 设备并绑定 RTL8211F 专用驱动（uid `0x1cc916`，startup 读 0x1a），
绕过失败的 MDIO 探测——这正是它能工作的原因。

修复：两路 GMAC 的 PHY compatible 都改为 `ethernet-phy-id001c.c916`。

## 最终改动清单（提交 `fa09e97e`，已推送 origin/master）

| 文件 | 改动 |
|---|---|
| `board/rk3588/v521/files/arch/arm/dts/rk3588-v521-over.dtsi` | `rgmii_phy0` / `rgmii_phy1` 的 compatible：`ethernet-phy-ieee802.3-c22` → `ethernet-phy-id001c.c916`（附原因注释）。`tx_delay` 保持 `0x43`/`0x30`，与完美 DTS 一致，未照抄 dc-a588 的 `0x44` |
| `work/uboot-bsp-v5/drivers/net/rtl8169.c` | `rtl8169_eth_start()` link 检测：主源读 MDIO BMSR bit2（`RTL8169_BMSR_LSTATUS=0x0004`），兼容 OCP PHYstatus；加 `BMSR=0x%04x PHYstatus=0x%02x` 诊断打印 |

## 编译与交付

- 本地 `/e/toolchain10` 是指向 WSL 的软链，当前执行环境跑不了，走远程编译机
  `192.168.99.17:/vol2/rkweb-v521-build`。
- 用 paramiko 把两个改动文件上传到远程对应路径，触发 `remote-build-v521.sh`，
  编译日志 `build2.log`。
- 远程 `u-boot.bin` 已验证含新 BMSR 诊断字符串、2 处 `ethernet-phy-id001c.c916`。
- 交付镜像位于 `rkweb/out/`：

| 文件 | 用途 | SHA256 |
|---|---|---|
| `v521-rkweb-16m.img` | 整包，maskrom `0x0` | `2cf11cec6b177da399ce0521012f89a212bf2d8ce9d5f4b5a1f305224242f18c` |
| `v521-uboot.img` | 只换 U-Boot，写 `0x800000` | `18fa13527ef6cc2eec7a68f7cf6441c5f2dc9b7c5e0d12f3dfd7ba844d1ce02b` |
| `v521-uboot-0x8000烧录.img` | revtool 扇区 `0x00000040` | `d337daf463e15bc543c432a39d786bd5025a6fc2455fdb3fbcf504b62a04e63a` |

## 待验证与下一步

用户 12-10 表示当天无条件实机验证。新镜像已交付，待验证项：

1. 刷入 `v521-uboot-0x8000烧录.img`（revtool 填 `0x00000040`）后，rkweb 阶段
   插任意一口网线能否进刷机页面。
2. 若**板载 GMAC 口恢复、PCIe 口仍 no-link**：看新串口诊断打印的
   `BMSR=.../PHYstatus=...` 实际值。BMSR bit2 为 1 即物理层已 link，若仍被跳过
   则是驱动 probe/BAR 分配问题（回到 `dm_pciauto_config_device()` / PCI ranges）。
3. 若**全部仍 no-link 且 BMSR=0x0000**：MDIO 完全读不到卡，需查 PCIe 枚举与
   BAR 重分配；注意其中一张卡曾报 `no valid MMIO base, skipping`。

## 约束与注意事项

- rtl8169 驱动是全局单实例（`static tpc`），同一时刻只有一个网口 active。
  方案是「插一根线用一个口」，不支持 6 口同时在线刷机。
- MAC 来源：板载 GMAC 由 `rkweb_seed_mac()` 按 eMMC CID 派生；PCIe 卡空 EEPROM
  兜底生成稳定 MAC（`02:15:01:00:41:4x`）。
- ATF 打包依赖 `decode_elf.py` 的 shebang 为 `python3`（提交 `a9577f8b`），
  否则 FIT 漏 ATF 导致 SPL 跳 U-Boot 后卡死，勿改回 `python`。
