# rkweb — U-Boot 内置的 Web 刷机(代码均由AI编写)

在 U-Boot 里直接跑一个 HTTP 服务：浏览器选盘、选固件、流式写盘，不需要 Linux recovery、不需要内核、不需要 initramfs。

支持引导安卓15、安卓17、armbian、飞牛等

整包仍然是 U-Boot 的量级（DC-A588 现在 `u-boot.itb` 1.68 MB，加上 lwIP 与页面预计 1.9 MB 左右），不再受 16 MB 分区限制。

## 功能说明图片：
支持在电脑客户端通过网络发送中断命令实现进入web刷机、和启动任意设备。（需要其它功能可叫AI定制）win客户端源码路径：/rkweb/tools/MagicBootSender.cs （可以叫ai定制一个安卓的，这样手机发送魔术包就能控制设备从USB或者nvme启动了）

<img width="586" height="682" alt="image" src="https://github.com/user-attachments/assets/9e3fb38a-24d3-4eb6-82a9-e40175f37c07" />
<img width="899" height="517" alt="image" src="https://github.com/user-attachments/assets/16b30b0e-d24b-4935-9e44-673be03edfaa" />
<img width="875" height="916" alt="image" src="https://github.com/user-attachments/assets/29ee23ef-ad3f-4cb8-885c-485f1c1329cb" />
<img width="961" height="302" alt="image" src="https://github.com/user-attachments/assets/453d523c-f8e5-4a1d-8716-fe086ca8d029" />

<img width="888" height="326" alt="image" src="https://github.com/user-attachments/assets/30402531-5de8-402c-9c7f-f068f30365d6" />

<img width="900" height="722" alt="image" src="https://github.com/user-attachments/assets/e97598f2-e3af-4ac3-a42b-e8abb3ec537b" />

<img width="920" height="595" alt="image" src="https://github.com/user-attachments/assets/bc6191b2-fd1b-4f21-9739-1a33794fc326" />

<img width="911" height="495" alt="image" src="https://github.com/user-attachments/assets/d5fcfbf8-1adf-45ad-9faf-54afeed12d60" />


## 为什么不是 Linux recovery

| 项目 | Linux recovery 方案 | rkweb |
| --- | --- | --- |
| 需要分区 | 96 MB recovery | 无（复用 U-Boot 自己） |
| 组成 | 内核 8.7 MB(lzma) + initramfs 22.9 MB + rootfs 59 MB | U-Boot + ~200 KB |
| 维护面 | 内核驱动、initramfs、Go 程序、systemd/脚本 | 一份 U-Boot dts + 4 个 C 文件 |
| 换板成本 | 重编内核、换 rootfs | 换 dts 节点 |

## 运行流程

1. 上电，U-Boot 启动（`rkdevboot`）。
2. 3 秒窗口内按任意键，或按住电源键 2 秒 → 进入 `rkweb`。
3. `rkweb` 起网：dts 里有 `address` 就用静态地址，否则执行 `dhcp`。
4. 串口打印 `rkweb: ready at http://192.168.x.x/`，浏览器打开。
5. 页面列出当前可写块设备（eMMC / SD / USB / SATA / NVMe），默认选中"当前设备"。
6. 选固件 → 开始刷写：XHR 直接 POST `application/octet-stream`，U-Boot 边收边写。
7. 写盘时跳过受保护区（`preserve=1`），所以不会把正在运行的 U-Boot 写掉。

## 目录结构

```
build.sh            编译 + 打包入口（板名 -> board/<SoC>/<板子>/）
board/
  README.md         板级目录约定
  <SoC>/<板子>/     board.conf + files/（按 U-Boot 树内路径摆）
ui/                 单页前端，打包时内联成一个 HTML
tools/
  pack_page.py      ui -> rkweb_page.h
  get-toolchain.sh  解包、校验交叉工具链
scripts/save.sh     git add -A + commit 的薄封装
docs/API.md         HTTP 接口约定
deps.lock           上游 base、rkbin、工具链的版本锁定
work/               U-Boot 树与 rkbin（入库）；prebuilts/、dist/（不入库）
out/                镜像产物（不入库）
```

rkweb 自己的 C 代码在 U-Boot 树里（`work/uboot-bsp-v5/board/rockchip/rkdev/`），
跟树一起在本仓：

```
rkweb.c           DT 解析、起网、命令与主循环
rkweb_http.c      lwIP raw API 上的极简 HTTP/1.1
rkweb_target.c    块设备枚举与保护区
rkweb_write.c     流式写盘（窗口 + 读改写）
rkweb_fb.c        开机画面与进度显示
rkandroid.c       Android 分区表与整包处理
rkweb_page.h      由 tools/pack_page.py 从 ui/ 生成（gzip 页面）
```

整仓一个 git 仓：脚本、板级文件、页面文档，加上 `work/uboot-bsp-v5` 和 `work/rkbin`
都在里面，改完直接 `git add -A && git commit`，或者 `scripts/save.sh "说明"`。只有
工具链（`work/prebuilts/` 解包结果、`work/dist/` 的 tar 包）和镜像（`out/`）不入库。

## 构建

```bash
./build.sh -l                        # 列出板子（按 SoC 分组）
./build.sh dc-a588                   # 编 + 打包
./build.sh rk3588/dc-a588 --tag v2   # 板名重名时带 SoC；产物名加 -v2
./build.sh x10 --no-build            # 不编，只把已有 uboot.img 重新打包
```

| 产物 | 大小 | 烧写位置 |
| --- | --- | --- |
| `out/<DIST>-rkweb-16m.img` | 16 MiB | maskrom，写 0x0 |
| `out/<DIST>-uboot.img` | 4 MiB | 写 0x800000（只换 U-Boot） |

板级差异全在 `board/<SoC>/<板子>/`：`board.conf` 写 defconfig、loader ini、DDR bin、
产物名和默认目标盘；`files/` 按 U-Boot 树内路径摆，每次编译前整目录覆盖进树。
所以改板子就改 `board/` 里的文件，树里那份是同步过去的副本。

## 设备树绑定

```dts
/ {
	rkdev-web {
		compatible = "rkdev,web";
		self = "mmc0";                       /* 自己所在的设备 */
		targets = "mmc0", "nvme0", "scsi0", "usb0";
		port = <80>;
		window = <0x100000>;                 /* 1 MiB 写窗口 */
		/* address = "192.168.1.88"; netmask = "255.255.255.0"; gateway = "192.168.1.1"; */
		idle-timeout-ms = <0>;               /* 0 = 一直等服务 */
		allow-full-write;                    /* 允许 preserve=0 整盘覆盖 */
		/* protect = <0x8000 0xff8000  0x1000000 0x20000>;  /* 覆盖默认保护区 */
	};
};
```

节点缺失时用编译进去的默认值（`rkweb_layout.h`），所以最小可用形态是「只改 dts 的 `self`」。

`targets` 写的是接口类型，不是具体设备：`mmc` 会枚举 mmc0..N，`usb` 会先 `usb start`，`scsi` 会 `scsi scan`，`nvme` 会 `pci enum; nvme scan`。

## 保护区与"不把自己写掉"

保护区默认等于 `board.json` 里该 profile 的 loader 段 + 两份 environment：

```
loader 0x00008000 + 0x00ff8000     (16 MB 预留区，含 idbloader + u-boot.itb)
env0   0x01000000 + 0x00020000
env1   0x01020000 + 0x00020000
```

写盘时只要当前 1 MiB 窗口和任一保护区相交，就走「读回 → 把非保护区字节覆盖 → 整块写回」，保护区内的字节原样保留。窗口完全落在保护区外时直接 `blk_dwrite`，没有额外开销。

- `preserve=1`（页面默认勾选）：整盘镜像也可以刷，U-Boot 与环境保留。
- `preserve=0`：真正整盘覆盖，需要 dts 打开 `allow-full-write`，页面上还要二次确认。

「U-Boot 升级」页走另一条路：固定写 `self` 设备的偏移 0，只跳过这一版 U-Boot
编译时用的环境区（`CONFIG_ENV_OFFSET` / `CONFIG_ENV_SIZE`，默认 0x3f0000 + 64 KB），
其余整片重写，所以升级 loader 不会冲掉已保存的启动参数。取消勾选「保留环境参数」
就按整片覆盖处理，镜像自带的 env 会取代现在的参数（这一档同样受
`allow-full-write` 约束）。

## HTTP 接口

见 `docs/API.md`。要点：一次请求一条连接，无 keep-alive、无 chunked；固件体就是裸 `application/octet-stream`，参数全在 query 里，这样 U-Boot 侧不需要 multipart 解析。

## 体积

DC-A588（`./build.sh dc-a588`，gcc 10.3-2021.07）：

| 产物 / 中间件 | 大小 |
| --- | --- |
| `idblock.bin`（ddr bin + SPL） | 389,120 B |
| `u-boot.bin` | 1,775,672 B |
| `u-boot.img`（FIT，补到 4 MiB 区） | 4,194,304 B |

各模块自己的开销：

| 目标文件 | text（含 rodata） | data | bss |
| --- | --- | --- | --- |
| `rkweb.o` | 7,831 B | 56 B | 3,352 B |
| `rkweb_http.o`（含内嵌页面） | 32,678 B | 4 B | 74,257 B |
| `rkweb_target.o` | 4,863 B | — | 64 B |
| `rkweb_write.o` | 6,779 B | — | — |
| `rkweb_fb.o` | 1,859 B | 4,096 B | 20 B |
| **合计** | **54,010 B** | 4,156 B | 77,693 B |

也就是说，整机刷写能力从「96 MB recovery + 内核 + initramfs」压到了五十几 KB 的代码，
16 MiB 的 loader 区用掉不到三成。

### 工具链

`work/prebuilts/gcc/linux-x86/aarch64/` 下是 ARM 官方 GNU-A **10.3-2021.07**
（`aarch64-none-linux-gnu-gcc 10.3.1 20210621`），与瑞芯微 SDK 同版。tar 包随项目
放在 `work/dist/`，所以正常构建不需要联网。

```
./tools/get-toolchain.sh          # 已就位就跳过，否则解包 work/dist 里的 tar
./tools/get-toolchain.sh --check  # 只看现在用的是哪个 gcc
./tools/get-toolchain.sh --force  # 已就位也重解一遍
./tools/get-toolchain.sh --from /path/to/gcc-*.tar.xz   # 用别的包
./tools/get-toolchain.sh --offline                      # 禁止联网
```

`build.sh` 开编前会跑一次 `--check`，没就位就自动解包。版本、URL、sha256 都写在
`deps.lock` 的 `[toolchain]` 段，换版本只改那一处。

注意工具链不入库：`git clone` 之后跑一次 `tools/get-toolchain.sh`，本地 `work/dist/`
没有 tar 包就按 `deps.lock` 里的 url 下（111 MB，下完校验 sha256），有网一次就够；
没网就用 `--from /path/to/xxx.tar.xz` 指本地包。`build.sh` 开编前会自动做这一步。
曾经这里的 `bin/` 是一堆指向系统
gcc 的软链（`/usr/bin/aarch64-linux-gnu-gcc`），`--check` 会把它认成"不合格"并
提示，不要再那么将就。

### idblock 必须用本树的 SPL（重要）

`build.sh` 里 idblock 由 `tools/mkimage -T rksd -d <ddr bin>:spl/u-boot-spl.bin` 生成，
**不能用 `./make.sh --idblock`**：那条路按 `RK3588MINIALL_V5.ini` 塞的是 rkbin 里官方
预编译的 `rk3588_spl_v5_v1.00.bin`，它加载不了我们这套 16M 布局，刷完直接掉 maskrom。

同样**不要复用旧的 idblock.bin**：树重编后 SPL 变了，旧 idblock 里的 SPL 就和新 FIT 对不上。
所以 build.sh 每次打包都重新生成 idblock，保证 SPL 与 FIT 同批。

## 来源与致谢

- 灵感和参考来自：[RKdev](https://github.com/dqsq2e2/RKdev)
- U-Boot 源码采用：[rockchip-linux/u-boot](https://github.com/rockchip-linux/u-boot)
