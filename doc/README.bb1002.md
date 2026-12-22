# AirMobi BB1002 (AR7161) 编译与刷机说明

本文说明 BB1002 的 U-Boot 与 OpenWrt 25.12.7 固件编译环境准备、编译步骤以及刷机方式。

## 1. 硬件与 Flash 布局

- SoC: Atheros AR7161 (MIPS 24Kc, big-endian)
- RAM: 64 MB
- SPI NOR: 16 MB (`S25FL128S` 兼容，64 KB 扇区，256 B 页)
- 无线: 2x AR9280/AR9220 (5 GHz + 2.4 GHz)
- 有线: 单网口 VSC8601 PHY

Flash 分区：

| 区域 | 起始地址 | 大小 | 说明 |
| --- | --- | --- | --- |
| u-boot | `0x000000` | 256 KB | U-Boot，保留 |
| kernel | `0x040000` | 4 MB | raw LZMA kernel + DTB |
| rootfs | `0x440000` | 11904 KB | SquashFS + JFFS2 overlay |
| fis | `0xFE0000` | 64 KB | RedBoot FIS/hwinfo，保留 |
| u-boot-env | `0xFF0000` | 64 KB | U-Boot 环境变量，保留 |

其中 SquashFS 结束位置约 `0x429B8C`，按 64 KB 对齐后 `rootfs_data` 从 `0x870000` 开始到 `0xFDFFFF`。

## 2. 主机环境

已测试环境：

- Debian GNU/Linux 13 (trixie)
- 4 核 ARM64 主机（Raspberry Pi），x86_64 主机同样可用
- MIPS 交叉编译器：`mips-linux-gnu-gcc (Debian 14.2.0-13) 14.2.0`
- Python 3 + pyserial 3.5（仅刷机脚本需要）

### 2.1 安装 Debian/Ubuntu 依赖

```bash
sudo apt-get update
sudo apt-get install -y \
    build-essential bison flex \
    gcc-mips-linux-gnu binutils-mips-linux-gnu \
    python3 python3-pyserial \
    gawk gettext libncurses-dev libssl-dev zlib1g-dev libelf-dev \
    python3-setuptools python3-pip unzip file rsync git \
    subversion wget curl bzip2
```

说明：

- U-Boot 使用系统交叉工具链，前缀为 `mips-linux-gnu-`。
- OpenWrt 构建所需的 host 工具在编译过程中自行生成到 `staging_dir/host`，不需要额外安装。
- 当前板级主机如使用 `/home/lu/local/env.sh` 提供的本地 host 工具环境，可在编译前执行
  `source /home/lu/local/env.sh`；迁移到其他主机时安装上面的 Debian 依赖即可。

检查工具链：

```bash
mips-linux-gnu-gcc --version
python3 -c 'import serial; print(serial.VERSION)'
```

## 3. 编译 U-Boot

源码目录：`u-boot-ap105`

```bash
cd u-boot-ap105

# 生成 bb1002 配置
make bb1002_config

# 编译
make -j$(nproc) CROSS_COMPILE=mips-linux-gnu-
```

生成文件：

- `u-boot.bin`：写入 Flash `0x000000` 的 256 KB 分区
- 当前版本大小约 242512 字节，CRC32 可用 `crc32 u-boot.bin` 校验

重新干净编译：

```bash
make mrproper
make bb1002_config
make -j$(nproc) CROSS_COMPILE=mips-linux-gnu-
```

注意事项：

- U-Boot 默认恢复地址为 `192.168.10.1`。
- 修改 `board/ar7100/common/ar7100_flash.c` 时注意保留擦除、页编程后的等待与回读校验逻辑，否则 S25FL128S 在部分时序下会出现擦除/写入误报失败。

## 4. 刷入 U-Boot / 固件

### 4.1 串口 YMODEM（推荐）

设备上电在 U-Boot 提示符 `ar7100>` 下执行主机脚本：

```bash
# 更新 U-Boot（不自动重启）
python3 tools/bb1002_sflash.py /dev/ttyS0 u-boot.bin uboot --noreboot

# 刷写完整固件（使用 factory.bin，支持 460800 高速传输）
python3 tools/bb1002_sflash.py /dev/ttyS0 \
  openwrt-ath79-generic-airmobi_bb1002-squashfs-factory.bin \
  firmware --baud 460800
```

说明：

- U-Boot 的 `sflash firmware` 只接受 `factory.bin`、raw LZMA kernel 或 uImage；`sysupgrade.bin` 是给 Linux 下 sysupgrade 使用的，不要用于 U-Boot 刷机。
- `factory.bin` 内的 rootfs 镜像尾部带 `0xdeadc0de` JFFS2 EOF 标记；U-Boot 会按 SquashFS 超级块中的 `bytes_used` 截断后写入并只擦到 SquashFS 末尾，不会覆盖 `rootfs_data`，已有 overlay 配置可以保留。
- `sflash uboot` 会先备份 256 KB U-Boot 扇区尾部数据，再整扇区擦除并写入，最后做 CRC32 校验。

### 4.2 网页恢复（Breed 风格）

启动失败时 U-Boot 会自动进入 HTTP 恢复模式，默认地址为：

- 设备地址：`192.168.10.1`
- 电脑可自动获取 `192.168.10.2`（由 U-Boot 极简 DHCP 提供）
- 浏览器访问：`http://192.168.10.1/`

在“固件更新”页面上传 `factory.bin` 即可，校验/写入/CRC 校验逻辑与串口 `sflash firmware` 相同。

常用串口命令：

```text
sflash firmware
sflash uboot
sflash firmware 460800 md5=<32位MD5>
bootopenwrt
webhttpd
```

### 4.3 外部 SPI 编程器烧录整片镜像

需要将 16 MB 镜像完整写入 Flash 时，可使用 Raspberry Pi 的 SPI0 和 `flashrom`（断电接线，确保 Flash 3.3V 供电、板子主电源完全断开）：

```bash
flashrom -p linux_spi:dev=/dev/spidev0.0,spispeed=16500 \
  -c "S25FL128S......0" \
  -w bb1002_final.bin
```

- 必须显式指定 `-c "S25FL128S......0"`（64 KB 扇区定义）。
- 整片镜像保留原始 U-Boot/FIS/env，包含最终 kernel + SquashFS rootfs + JFFS2 空种子。

## 5. 编译 OpenWrt 25.12.7 固件

固件源码工作目录：`/home/lu/openwrt-25.12.7`（非 git 仓库，需自行备份修改文件）。

### 5.1 获取源码和 feeds

```bash
# 以 OpenWrt 25.12.7 源码为例
git clone https://git.openwrt.org/openwrt/openwrt.git openwrt-25.12.7
cd openwrt-25.12.7
git checkout v25.12.7

./scripts/feeds update -a
./scripts/feeds install -a
```

### 5.2 BB1002 板级定制文件

确保以下文件/目录来自本项目的工作树（如从已有环境复制）：

- `target/linux/ath79/dts/ar7161_airmobi_bb1002.dts`
- `target/linux/ath79/image/generic.mk`（`Device/airmobi_bb1002`）
- `target/linux/ath79/generic/base-files/` 下的 BB1002 脚本：
  - `etc/init.d/bb1002-netmode`
  - `etc/uci-defaults/99-bb1002`
  - `usr/sbin/bb1002-netmode`
  - `etc/board.d/01_leds`、`etc/board.d/02_network` 等中的 BB1002 分支
  - `lib/preinit/10_fix_eth_mac.sh`、`lib/upgrade/platform.sh`
- `target/linux/ath79/patches-6.12/` 下的补丁：
  - `995-spi-ath79-bytewise-mapped-read.patch`
  - `996-spi-nor-verify-write-erase.patch`
  - `997-spi-nor-spansion-sr-ready-retry.patch`
- `package/luci-app-bb1002/`
- 配置文件 `.config`

### 5.3 配置目标

```bash
make menuconfig
```

选择：

- Target System: `Atheros ATH79 (D-Link)`
- Subtarget: `Generic`
- Target Profile: `AirMobi BB1002`
- Target Images: 启用 `SquashFS`，不要启用 `initramfs`
- LuCI:
  - `LuCI -> Applications -> luci-app-bb1002`
  - `LuCI -> Translations -> Chinese (Simplified)`: 选中 `luci-i18n-base-zh-cn`、`luci-i18n-firewall-zh-cn`

也可以直接复制已配置好的 `.config` 后执行：

```bash
cp /path/to/bb1002.config .config
make defconfig
```

### 5.4 编译

完整编译：

```bash
source /home/lu/local/env.sh    # 仅本机需要；普通主机可跳过
make -j$(nproc) V=s
```

只编译/更新内核与固件：

```bash
cd openwrt-25.12.7
source /home/lu/local/env.sh

# 增量编译内核
make -j$(nproc) target/linux/compile V=s
# 生成内核镜像与 rootfs/factory/sysupgrade 镜像
make -j$(nproc) target/linux/install V=s
```

修改了 `target/linux/ath79/generic/base-files/` 之类的 base-files 内容后，需要重新编译 base-files 包并重新组装 rootfs：

```bash
make -j$(nproc) package/base-files/compile V=s
make -j$(nproc) package/install V=s
make -j$(nproc) target/linux/install V=s
```

说明：

- 修改 `target/linux/ath79/patches-6.12/` 内核补丁后，OpenWrt 可能重新解压/打补丁并全量编译内核，耗时约 30 分钟以上属正常。
- 不要在后台并发执行 `make target/linux/install` 和读取 `bin/` 下相同内核文件的串口上传脚本，避免读写冲突。

### 5.5 产物位置

`bin/targets/ath79/generic/`：

- `openwrt-ath79-generic-airmobi_bb1002-squashfs-kernel.bin`：kernel raw LZMA（4 MB 分区内使用）
- `openwrt-ath79-generic-airmobi_bb1002-squashfs-rootfs.bin`：SquashFS rootfs（含 64 KB 对齐标记）
- `openwrt-ath79-generic-airmobi_bb1002-squashfs-factory.bin`：U-Boot 网页/串口刷机用
- `openwrt-ath79-generic-airmobi_bb1002-squashfs-sysupgrade.bin`：Linux 系统内 sysupgrade 用
- `openwrt-ath79-generic-airmobi_bb1002.manifest`：软件包清单

## 6. 快速检查清单

U-Boot：

```bash
cd u-boot-ap105
make mrproper
make bb1002_config
make -j$(nproc) CROSS_COMPILE=mips-linux-gnu-
ls -l u-boot.bin
```

OpenWrt：

```bash
cd openwrt-25.12.7
source /home/lu/local/env.sh
make -j$(nproc) V=s
ls -l bin/targets/ath79/generic/openwrt-ath79-generic-airmobi_bb1002-*
```

刷机后串口确认：

```text
U-Boot 启动时按 Ctrl+C 进入 ar7100>
sflash firmware / factory.bin 上传
启动进入 OpenWrt 后检查：
  mount | grep overlay
  dmesg | grep -i jffs2
  iw dev / iwinfo
  ip addr show br-lan   # 默认 192.168.10.1
```
