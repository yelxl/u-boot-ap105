/*
 * AirMobi BB1002
 *
 * SoC:       Atheros AR7161
 * RAM:       64MB
 * SPI NOR:   16MB
 * Ethernet:  GE0 / RGMII
 * PHY:       Vitesse VSC8601 Rev.B
 * PHY Addr:  0
 */

#ifndef __CONFIG_H
#define __CONFIG_H

#include <configs/ar7100.h>

/*-----------------------------------------------------------------------
 * Serial
 *-----------------------------------------------------------------------*/

#undef CONFIG_BOOTDELAY
#define CONFIG_BOOTDELAY        3

#undef CONFIG_BAUDRATE
#define CONFIG_BAUDRATE         115200


/*-----------------------------------------------------------------------
 * SPI NOR Flash
 *
 * 16MB = 256 sectors * 64KB
 *
 * Recommended PB42/OpenWrt-compatible layout (matches RedBoot FIS
 * partition table parsed by the PB42 kernel):
 * 0x000000 - 0x03ffff : u-boot       256KB
 * 0x040000 - 0x14ffff : kernel      1088KB (vmlinux, raw LZMA)
 * 0x150000 - 0xfdffff : rootfs     14912KB (SquashFS + JFFS2 overlay)
 * 0xfe0000 - 0xfeffff : FIS/hwinfo    64KB (RedBoot FIS, preserve)
 * 0xff0000 - 0xffffff : u-boot-env    64KB
 *-----------------------------------------------------------------------*/

#define CFG_MAX_FLASH_BANKS     1
#define CFG_MAX_FLASH_SECT      256
#define CFG_FLASH_SECTOR_SIZE   (64 * 1024)
#define CFG_FLASH_SIZE          0x01000000

#define CFG_FLASH_WORD_SIZE     unsigned short
#define CFG_FLASH_ADDR0         0x5555
#define CFG_FLASH_ADDR1         0x2AAA

#define CFG_FLASH_BASE          0xbf000000

#define BB1002_UBOOT_OFFSET     0x000000
#define BB1002_UBOOT_SIZE       0x040000
#define BB1002_KERNEL_OFFSET    0x040000
#define BB1002_KERNEL_SIZE      0x110000
#define BB1002_ROOTFS_OFFSET    0x150000
#define BB1002_ROOTFS_SIZE      0xE90000
#define BB1002_FIS_OFFSET       0xFE0000
#define BB1002_FIS_SIZE         0x010000
#define BB1002_ENV_OFFSET       0xFF0000
#define BB1002_ENV_SIZE         0x010000
#define BB1002_KERNEL_ADDR      (CFG_FLASH_BASE + BB1002_KERNEL_OFFSET)
#define BB1002_ROOTFS_ADDR      (CFG_FLASH_BASE + BB1002_ROOTFS_OFFSET)


/*-----------------------------------------------------------------------
 * Kernel boot arguments
 *-----------------------------------------------------------------------*/

#undef CONFIG_ROOTFS_RD
#undef CONFIG_ROOTFS_FLASH

#undef CONFIG_BOOTARGS_FL
#undef CONFIG_BOOTARGS_RD
#undef CONFIG_BOOTARGS

#undef MTDPARTS_DEFAULT
#undef MTDIDS_DEFAULT

#define CONFIG_ROOTFS_FLASH

#define CONFIG_BOOTARGS_FL \
    "console=ttyS0,115200 " \
    "mtdparts=ar7100-nor0:256k(uboot),16000k(firmware),64k(hwinfo),64k(u-boot-env)"

#define CONFIG_BOOTARGS       CONFIG_BOOTARGS_FL

#define MTDPARTS_DEFAULT \
    "mtdparts=ar7100-nor0:256k(uboot),16000k(firmware),64k(hwinfo),64k(u-boot-env)"

#define MTDIDS_DEFAULT        "nor0=ar7100-nor0"


/*-----------------------------------------------------------------------
 * U-Boot Flash area and environment
 *-----------------------------------------------------------------------*/

#define CFG_MONITOR_BASE      TEXT_BASE
#define CFG_MONITOR_LEN       (256 << 10)

#undef CFG_HZ
#define CFG_HZ                (680000000 / 2)

#define CFG_FLASH_ERASE_TOUT  (2 * CFG_HZ)
#define CFG_FLASH_WRITE_TOUT  (2 * CFG_HZ)

#define CFG_INIT_SP_OFFSET    0x1000

#define CFG_ENV_IS_IN_FLASH   1
#undef CFG_ENV_IS_NOWHERE

#define CFG_ENV_ADDR          0xbfff0000
#define CFG_ENV_SIZE          0x10000

/*
 * Allow ethaddr to be changed with setenv and persisted with saveenv.
 * Without this, ethaddr can only be written once (and the built-in
 * default ethaddr would make it impossible to set a real board MAC).
 */
#define CONFIG_ENV_OVERWRITE


/*-----------------------------------------------------------------------
 * Boot command
 *
 * 不采用 AP175 的 bootap 自动 TFTP 循环。
 * 正常启动只从 Firmware 分区启动。
 *-----------------------------------------------------------------------*/

#define CONFIG_BOOTCOMMAND    "bootopenwrt"

/*
 * Default MAC address used when no valid ethaddr is stored in the
 * environment / board data.  02:bb:10:02:00:01 is a locally
 * administered unicast address, so it cannot clash with vendor ranges.
 */
#define CONFIG_EXTRA_ENV_SETTINGS \
    "autoload=n\0" \
    "ethaddr=02:bb:10:02:00:01\0" \
    "bootcmd=bootopenwrt\0" \
    "recovery_dhcp=1\0"


/*-----------------------------------------------------------------------
 * DDR / PLL
 *
 * 暂时沿用 AP175 的 AR7161 初始化参数作为编译和首轮调试基线。
 * 这些数值必须再与 BB1002 原厂 RedBoot 的 DDR/PLL 初始化结果核对。
 *-----------------------------------------------------------------------*/

#define CONFIG_NR_DRAM_BANKS            2
#define CFG_PLL_FREQ                    CFG_PLL_680_340_170

#define CFG_DDR_REFRESH_VAL             0x461b
#define CFG_DDR_CONFIG_VAL              0x77b8884e
#define CFG_DDR_CONFIG2_VAL             0x812cd6a8

#define CFG_DDR_MODE_VAL_INIT           0x131
#define CFG_DDR_EXT_MODE_VAL            0x0
#define CFG_DDR_MODE_VAL                0x33

#define CFG_DDR_TRTW_VAL                0x1f
#define CFG_DDR_TWTR_VAL                0x1e
#define CFG_DDR_RD_DATA_THIS_CYCLE_VAL  0xff

#define CONFIG_MEMSIZE_IN_BYTES


/*-----------------------------------------------------------------------
 * BB1002 board identifier
 *-----------------------------------------------------------------------*/

#define CFG_BOARD_BB1002                1


/*
 * 可选：如果已经从 RedBoot FIS 中确认了 Board data 分区的物理偏移，
 * 可以在此配置中定义：
 *
 * #define CFG_BB1002_BOARD_DATA_OFFSET  0x??????
 *
 * 单位为字节，起点相对于 Flash 基地址。
 *
 * OpenWrt 的 BSAP 系列代码从 Board data 分区偏移 2 读取 MAC。
 * 所以 BOARDCAL = Flash base + Board data offset + 2。
 *
 * 未确认实际 FIS 地址前不要填写猜测值。
 */

#ifdef CFG_BB1002_BOARD_DATA_OFFSET
#define BOARDCAL \
    (CFG_FLASH_BASE + CFG_BB1002_BOARD_DATA_OFFSET + 2)
#endif


/*-----------------------------------------------------------------------
 * Network commands
 *-----------------------------------------------------------------------*/

#define CONFIG_NET_MULTI
#define CONFIG_PCI              1
#define CONFIG_MISC_INIT_R      1

#define CONFIG_COMMANDS ( \
    CFG_CMD_FLASH        | \
    CFG_CMD_MEMORY       | \
    CFG_CMD_ENV          | \
    CFG_CMD_RUN          | \
    CFG_CMD_NET          | \
    CFG_CMD_PING         | \
    CFG_CMD_DHCP         | \
    CFG_CMD_MII          | \
    CFG_CMD_PCI          | \
    CFG_CMD_LOADB        | \
    CFG_CMD_BOOTD          \
)

/* Default IP configuration
 *
 * Use the same recovery address as Breed (192.168.1.1) so the web
 * recovery page is easy to reach after a failed boot.
 */

#define CONFIG_IPADDR      192.168.1.1
#define CONFIG_SERVERIP    192.168.1.2
#define CONFIG_GATEWAYIP   192.168.1.1
#define CONFIG_NETMASK     255.255.255.0
#define CONFIG_BOOTFILE    firmware.bin


/*-----------------------------------------------------------------------
 * Web failsafe (HTTPD) / Breed-like recovery support
 *-----------------------------------------------------------------------*/

#define CONFIG_CMD_HTTPD                        1

#define CONFIG_LOADADDR                         CFG_LOAD_ADDR
#define CONFIG_MAX_UBOOT_SIZE                   CFG_MONITOR_LEN

/*
 * The firmware image is written at the beginning of the firmware
 * partition.  PB4X/PB42 images are a raw LZMA kernel padded to 64 KB,
 * followed by the SquashFS rootfs.
 */
#define WEBFAILSAFE_UPLOAD_KERNEL_ADDRESS       (CFG_FLASH_BASE + 0x40000)

/*
 * Reserve the first 384 KB of the 16 MB flash for U-Boot, HWINFO and
 * environment; the rest (16000 KB) is the firmware area.
 */
#define WEBFAILSAFE_UPLOAD_LIMITED_AREA_IN_BYTES (384 * 1024)

#define WEBFAILSAFE_PROGRESS_START              0
#define WEBFAILSAFE_PROGRESS_TIMEOUT            1
#define WEBFAILSAFE_PROGRESS_UPLOAD_READY       2
#define WEBFAILSAFE_PROGRESS_UPGRADE_READY      3
#define WEBFAILSAFE_PROGRESS_UPGRADE_FAILED     4

#define WEBFAILSAFE_UPGRADE_TYPE_FIRMWARE       0
#define WEBFAILSAFE_UPGRADE_TYPE_UBOOT          1
#define WEBFAILSAFE_UPGRADE_TYPE_ART            2
#define WEBFAILSAFE_UPGRADE_TYPE_RAWFW          3
#define WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH      4
#define WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH_BOOT 5
#define WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH_FIS  6
#define WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH_ALL  7

/*
 * There is no ART partition on BB1002; the last flash area is the
 * RedBoot HWINFO/FIS block and must not be overwritten from the
 * generic ART upload path.
 */
#define WEBFAILSAFE_DISABLE_ART_UPGRADE
#define WEBFAILSAFE_UPLOAD_ART_SIZE_IN_BYTES    (64 * 1024)

/* Address where raw LZMA kernel images are decompressed and entered. */
#define CONFIG_BB1002_KERNEL_LOADADDR           0x80060000


/*-----------------------------------------------------------------------
 * Ethernet hardware
 *
 * BB1002:
 *   GE0
 *   RGMII
 *   VSC8601
 *   MDIO address 0
 *-----------------------------------------------------------------------*/

#define CFG_FAULT_ECHO_LINK_DOWN     1

#define CONFIG_PHY_GIGE              1

#define CFG_VSC8601_PHY              1

#define VERBOSE                      10

#define CFG_AG7100_NMACS             1
#define CFG_PHY_ADDR                 0

#define CFG_GMII                     0
#define CFG_MII0_RGMII               1
#define CFG_AG7100_GE0_RGMII         1


/*-----------------------------------------------------------------------
 * Boot image
 *-----------------------------------------------------------------------*/

#define CFG_BOOTM_LEN                (16 << 20)


/*-----------------------------------------------------------------------
 * Hush parser
 *-----------------------------------------------------------------------*/

#define CFG_HUSH_PARSER
#define CFG_PROMPT_HUSH_PS2           "hush>"

#include <cmd_confdefs.h>

#endif /* __CONFIG_H */
