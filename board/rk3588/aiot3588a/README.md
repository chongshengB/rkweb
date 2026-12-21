# board/rk3588/aiot3588a —— AIOT3588A U-Boot web 刷机板型

从内核 dts `rk3588-aiot3588a.dts` 与 `drivers/misc/smdt{io,-mcu}.c` 适配而来。

- define：`rkdev-aiot3588a`（`configs/rkdev-aiot3588a_defconfig`）
- 板级 dts：`arch/arm/dts/rk3588-aiot3588a-over.dtsi` + `-u-boot.dtsi`，
  板身份 `dts/upstream/src/arm64/rockchip/rk3588-aiot3588a.dts`
- 目标盘：`mmc0`（eMMC）、`usb0`；web 服务走 GMAC1 (`ethernet0 = &gmac1`)
- 串口：UART2 1.5Mbaud
- 显示：DSI1 21" 1920x1080@148.5MHz（4 lane RGB888），VOP2 vp3 -> DSI1

## 移植要点

1. **DTS 外设**：从内核 dts 抽出刷机所需的最小集合——GMAC1（RGMII PHY@1，
   `tx_delay=0x43`，复位 GPIO3_B7）、eMMC HS400 ES、USB2/3 host + OTG、
   i2c6 上的 PCA9555 与 STM8S00K3、`/smdtio` 板级 GPIO、`/rkdev-web`。
   PCIe/HDMI/按键等在内核 dts 里大多是 disabled 或与刷机无关，不带入。
   显示（DSI1）单独见下文，已打开。

2. **smdtio.c**（`compatible = "cai,gpio"`）：内核版依赖 misc 设备 / ioctl /
   sysfs / workqueue，U-Boot 都没有。只保留 dts 解析：按 `gpio_names` 找
   `<name>-gpio`，用 `gpio_request_by_name_nodev()` 申请，按
   `gpio_input_output` / `gpio_default_value` 定方向与初值；probe 和
   `misc_init_r()` 各拉一次，防 PHY/pinctrl 初始化改回去。PCA9555 由
   `CONFIG_DM_PCA953X` 驱动。

3. **smdt-mcu.c**（`compatible = "smdtmcu,STM8S00K3"`，i2c 0x62）：内核版用
   workqueue 每 5s 喂狗，否则 MCU 会切断 SoC 电源。U-Boot 无 workqueue：
   - probe 时装狗 + 喂一次；
   - 导出 `smdtmcu_feed()`，由 rkweb 主循环每秒调用一次，防止长时间刷写掉电；
   - rkweb.c 里是 `__weak` 空实现，其它板子不受影响。
   PWM/sysfs/IRQ/关机事件等 U-Boot 无对应框架的部分裁剪。

## DSI1 显示（21" 屏）

内核 dts 里原厂主屏是 eDP0，但实际接的是 DSI1 的 21 寸屏
（1920x1080@148.5MHz，4 lane RGB888）。U-Boot 侧已打开 DSI1 显示链路：

- `files/arch/arm/dts/rk3588-aiot3588a-dsi.dtsi`（SOC 级）：U-Boot 的
  `rk3588s.dtsi` 不含显示节点（要 rk3588j 才 include base），所以参照 dc-a588
  的 hdmi dtsi 把 VOP2 / vop_mmu / display_subsystem / vop_grf 搬过来，另外从
  内核 rk3588s.dtsi 移植 `mipidcphy1`(phy@fedb0000) 与 `dsi1`(dsi@fde30000)
  控制器节点。本树驱动 `dw_mipi_dsi2` / `samsung_mipi_dcphy` 认这两个 compatible，
  clock/reset 宏在 U-Boot cru 头文件里都有。
- `files/arch/arm/dts/rk3588-aiot3588a-over.dtsi`（板级）：`panel@0`
  （`simple-panel-dsi`，panel-init-sequence 逐字节照内核 dts，175 字节）、
  背光（PWM1 + GPIO2_PC1 使能）、屏电源 `vcc3v3_lcd_n`（GPIO1_PB3）、复位
  GPIO1_PC4、pinctrl、`route-dsi1`（VP3 -> DSI1，force-output 保证无 HPD 也点亮），
  dsi1_in_vp3 / vop / vop_mmu / pwm1 全部 `status = "okay"`。
- MIPI_DSI_* 宏在 U-Boot dtc 的 include 路径里取不到（`drm_mipi_dsi.h` 不在
  dt-bindings 下），故 `dsi,flags` 用数值 `0xa03`（VIDEO|VIDEO_BURST|NO_EOT|LPM），
  `dsi,format` 用 `0`（RGB888）。
- 显示相关 Kconfig（VIDEO / DRM_ROCKCHIP / DW_MIPI_DSI2 / SAMSUNG_MIPI_DCPHY /
  BACKLIGHT_PWM / ROCKCHIP_VIDCONSOLE）继承自 telpo defconfig，已开启。

验证：dtc dump 确认 DTB 含 `dsi@fde30000`(okay)、`phy@fedb0000`、
`simple-panel-dsi`、`route-dsi1`(okay)、`vop@fdd90000`(okay)、pwm-backlight，
timing 为 148500000 / 1920x1080。

## 编译

```bash
cd /mnt/bcache/rkweb
./build.sh -l                       # 应看到 rk3588/aiot3588a
./build.sh aiot3588a                # 编 + 打包
```
