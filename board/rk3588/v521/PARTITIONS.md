# V520 备份分区布局

来源：`F:\dc-a588\v520`，8 个镜像按文件名顺序拼接即整机 eMMC 布局。

| 序号 | 分区 | 大小 | 起始 | 起始 LBA(512B) |
|---|---|---|---|---|
| 0 | uboot | 4 MiB | 0 MiB | 0 |
| 1 | misc | 4 MiB | 4 MiB | 8192 |
| 2 | boot | 64 MiB | 8 MiB | 16384 |
| 3 | recovery | 128 MiB | 72 MiB | 147456 |
| 4 | backup | 32 MiB | 200 MiB | 409600 |
| 5 | rootfs | 14,336 MiB | 232 MiB | 475136 |
| 6 | oem | 128 MiB | 14,568 MiB | 29835264 |
| 7 | userdata | 206 MiB | 14,696 MiB | 30097408 |

合计约 14,902 MiB。

## 与 rkweb 的关系

- `0.uboot.img`（4 MiB FIT，配置名 `rk3588-evb`）是原厂 U-Boot；rkweb 用 16 MiB
  loader 区：0x0 写 idblock，0x800000 写 FIT。
- 刷写页面默认 `preserve=1`，会跳过 loader 区与两份 env，不会把正在运行的
  U-Boot 写掉；整盘覆盖需要设备树里的 `allow-full-write`（本板已开）。
- `rootfs.img` 体积过大不入库，只保留本表作为布局参考。
