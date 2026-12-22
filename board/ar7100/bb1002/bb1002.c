/*
 * AirMobi BB1002 Board Support
 *
 * SoC: AR7161 (rev 2)
 * RAM: 64MB
 * SPI NOR: 16MB S25FL128S
 * Ethernet: GE0 RGMII + VSC8601 Rev.B (PHY addr 0)
 * Wi-Fi: two mini-PCI cards, 168c:0029 (AR9220/AR9223, onboard calibration ROM)
 * I/O expander: PCF8575 at I2C addr 0x20 on bit-banged GPIO0/GPIO1
 *
 * LED / key mapping (verified on hardware):
 *   POWER    : hardwired on
 *   RUN      : AR7161 GPIO6, active-low
 *   WAN      : driven by VSC8601 PHY LED output
 *   WLAN1/2  : driven by the two Wi-Fi cards' own LED GPIOs (ath9k)
 *   RESET sw4: PCF8575 input byte0 bit6, active-low
 *   MODE  sw5: PCF8575 input byte1 bit0, active-low
 */

#include <common.h>
#include <command.h>
#include <net.h>
#include <miiphy.h>
#include <pci.h>
#include <asm/mipsregs.h>
#include <asm/addrspace.h>
#include <config.h>
#include <version.h>

#include "ar7100_soc.h"

extern flash_info_t flash_info[];
extern int ar7100_ddr_find_size(void);
extern char version_string[];
extern int do_bootm(cmd_tbl_t *cmdtp, int flag, int argc, char *argv[]);

DECLARE_GLOBAL_DATA_PTR;

#define BB1002_GPIO_I2C_SCL     (1U << 0)
#define BB1002_GPIO_I2C_SDA     (1U << 1)
#define BB1002_GPIO_RUN_LED     (1U << 6)
#define BB1002_GPIO_UART        (1U << 10)

#define BB1002_GPIO_LED_MASK    BB1002_GPIO_RUN_LED
#define BB1002_PCF8575_ADDR     0x20
#define BB1002_PCF_RESET_BYTE   0
#define BB1002_PCF_RESET_MASK   0x40
#define BB1002_PCF_MODE_BYTE    1
#define BB1002_PCF_MODE_MASK    0x01

/*-----------------------------------------------------------------------
 * I2C bit-bang for PCF8575 on GPIO0 (SCL) / GPIO1 (SDA)
 *
 * GPIO0/1 outputs are open-drain: drive low by setting OE bit while
 * OUT bit is 0; release high by clearing OE bit (external pull-up).
 * GPIO10 output enable is preserved for the serial console.
 *-----------------------------------------------------------------------*/

static void bb1002_i2c_set_lines(int scl_low, int sda_low)
{
    unsigned int oe = ar7100_reg_rd(AR7100_GPIO_OE);

    oe &= ~(BB1002_GPIO_I2C_SCL | BB1002_GPIO_I2C_SDA);
    if (scl_low)
        oe |= BB1002_GPIO_I2C_SCL;
    if (sda_low)
        oe |= BB1002_GPIO_I2C_SDA;
    ar7100_reg_wr(AR7100_GPIO_OE, oe);
    udelay(5);
}

static int bb1002_i2c_sda_read(void)
{
    return (ar7100_reg_rd(AR7100_GPIO_IN) & BB1002_GPIO_I2C_SDA) ? 1 : 0;
}

static void bb1002_i2c_start(void)
{
    bb1002_i2c_set_lines(0, 0);
    bb1002_i2c_set_lines(0, 1);
    bb1002_i2c_set_lines(1, 1);
}

static void bb1002_i2c_stop(void)
{
    bb1002_i2c_set_lines(1, 1);
    bb1002_i2c_set_lines(0, 1);
    bb1002_i2c_set_lines(0, 0);
}

static void bb1002_i2c_send_bit(int bit)
{
    if (bit) {
        bb1002_i2c_set_lines(1, 0);
        bb1002_i2c_set_lines(0, 0);
        bb1002_i2c_set_lines(1, 0);
    } else {
        bb1002_i2c_set_lines(1, 1);
        bb1002_i2c_set_lines(0, 1);
        bb1002_i2c_set_lines(1, 1);
    }
}

/* Return 1 on ACK (SDA low during 9th clock), 0 on NACK */
static int bb1002_i2c_send_byte(unsigned int byte)
{
    int i;
    int ack;

    for (i = 7; i >= 0; i--)
        bb1002_i2c_send_bit((byte >> i) & 1);

    bb1002_i2c_set_lines(1, 0);
    bb1002_i2c_set_lines(0, 0);
    ack = (bb1002_i2c_sda_read() == 0);
    bb1002_i2c_set_lines(1, 0);
    return ack;
}

static unsigned int bb1002_i2c_recv_byte(int send_ack)
{
    int i;
    unsigned int val = 0;

    for (i = 0; i < 8; i++) {
        bb1002_i2c_set_lines(1, 0);
        bb1002_i2c_set_lines(0, 0);
        val = (val << 1) | bb1002_i2c_sda_read();
        bb1002_i2c_set_lines(1, 0);
    }

    if (send_ack) {
        bb1002_i2c_set_lines(1, 1);
        bb1002_i2c_set_lines(0, 1);
        bb1002_i2c_set_lines(1, 1);
    } else {
        bb1002_i2c_set_lines(1, 0);
        bb1002_i2c_set_lines(0, 0);
        bb1002_i2c_set_lines(1, 0);
    }
    return val;
}

static int bb1002_pcf8575_read(unsigned char *b0, unsigned char *b1)
{
    int ok = 0;

    /* Make sure the open-drain OUT latches are low before enabling OE. */
    ar7100_reg_rmw_clear(AR7100_GPIO_OUT,
                         BB1002_GPIO_I2C_SCL | BB1002_GPIO_I2C_SDA);
    bb1002_i2c_set_lines(0, 0);
    bb1002_i2c_start();
    if (bb1002_i2c_send_byte((BB1002_PCF8575_ADDR << 1) | 1)) {
        *b0 = (unsigned char)bb1002_i2c_recv_byte(1);
        *b1 = (unsigned char)bb1002_i2c_recv_byte(0);
        ok = 1;
    }
    bb1002_i2c_stop();
    /* Leave GPIO0/1 released (inputs). */
    bb1002_i2c_set_lines(0, 0);
    ar7100_reg_rmw_clear(AR7100_GPIO_OE,
                         BB1002_GPIO_I2C_SCL | BB1002_GPIO_I2C_SDA);
    return ok;
}

int bb1002_reset_button_pressed(void)
{
    unsigned char b0 = 0xff, b1 = 0xff;

    if (!bb1002_pcf8575_read(&b0, &b1))
        return 0;
    return ((b0 & BB1002_PCF_RESET_MASK) == 0);
}

int bb1002_mode_button_pressed(void)
{
    unsigned char b0 = 0xff, b1 = 0xff;

    if (!bb1002_pcf8575_read(&b0, &b1))
        return 0;
    return ((b1 & BB1002_PCF_MODE_MASK) == 0);
}

/*-----------------------------------------------------------------------
 * GPIO configuration
 *
 * GPIO0/1 : PCF8575 I2C SCL/SDA (inputs, open-drain when driven)
 * GPIO6   : RUN LED (output, active low)
 * GPIO9/10: UART (GPIO10 kept as output high)
 *-----------------------------------------------------------------------*/

int board_gpio_config(void)
{
    /* Enable UART function. */
    ar7100_reg_wr(AR7100_GPIO_FUNC, 1U << 8);

    /* RUN LED off (high), UART high, I2C latches low. */
    ar7100_reg_rmw_set(AR7100_GPIO_OUT,
                       BB1002_GPIO_RUN_LED | BB1002_GPIO_UART);
    ar7100_reg_rmw_clear(AR7100_GPIO_OUT,
                         BB1002_GPIO_I2C_SCL | BB1002_GPIO_I2C_SDA);

    /* Only RUN LED and UART TX are outputs; all other pins are inputs. */
    ar7100_reg_wr(AR7100_GPIO_OE,
                  BB1002_GPIO_RUN_LED | BB1002_GPIO_UART);

    return 0;
}

/*-----------------------------------------------------------------------
 * DDR initialization
 *-----------------------------------------------------------------------*/

int ar7100_mem_config(void)
{
    *(volatile unsigned int *)0xb8050004 = 0x50C0;
    udelay(10);
    *(volatile unsigned int *)0xb8050018 = 0x1313;
    udelay(10);
    *(volatile unsigned int *)0xb805001c = 0x67;
    udelay(10);
    *(volatile unsigned int *)0xb8050010 = 0x1099;
    udelay(10);

    return ar7100_ddr_find_size();
}

long int initdram(int board_type)
{
#ifdef DEBUG
    printf("BB1002 DDR register: 0x%08x\n",
           *(volatile unsigned long *)0xb8050000);
#endif
    return ar7100_mem_config();
}

/*-----------------------------------------------------------------------
 * Board identification
 *-----------------------------------------------------------------------*/

int checkboard(void)
{
    printf("AirMobi BB1002 (AR7161) U-Boot\n");
    return 0;
}

/*-----------------------------------------------------------------------
 * SPI NOR geometry
 *
 * 16MB / 64KB = 256 sectors
 *-----------------------------------------------------------------------*/

unsigned long flash_get_geom(flash_info_t *flash_info)
{
    int i;

    flash_info->flash_id = FLASH_S25FL128S;
    flash_info->size = CFG_FLASH_SIZE;
    flash_info->sector_count =
        flash_info->size / CFG_FLASH_SECTOR_SIZE;

    for (i = 0; i < flash_info->sector_count; i++) {
        flash_info->start[i] =
            CFG_FLASH_BASE + (i * CFG_FLASH_SECTOR_SIZE);
        flash_info->protect[i] = 0;
    }
    return flash_info->size;
}

/*-----------------------------------------------------------------------
 * OpenWrt firmware validation helpers
 *-----------------------------------------------------------------------*/

static int bb1002_kernel_header_valid(const unsigned char *p)
{
    unsigned int props = p[0];
    unsigned int dict;

    /* uImage header is also accepted by bootm and web update. */
    if (p[0] == 0x27 && p[1] == 0x05 && p[2] == 0x19 && p[3] == 0x56)
        return 1;
    unsigned long long size = 0;
    int i;

    if (props >= (9 * 5 * 5))
        return 0;

    dict = (unsigned int)p[1] |
           ((unsigned int)p[2] << 8) |
           ((unsigned int)p[3] << 16) |
           ((unsigned int)p[4] << 24);
    if (dict < 4096 || dict > (64U << 20))
        return 0;

    for (i = 0; i < 8; i++)
        size |= ((unsigned long long)p[5 + i]) << (8 * i);
    if (size < 1024 || size > (32U << 20))
        return 0;

    return 1;
}

static char bb1002_last_boot_error[96];

void bb1002_set_boot_error(const char *msg)
{
    if (!msg)
        msg = "";
    strncpy(bb1002_last_boot_error, msg, sizeof(bb1002_last_boot_error) - 1);
    bb1002_last_boot_error[sizeof(bb1002_last_boot_error) - 1] = 0;
}

const char *bb1002_get_boot_error(void)
{
    return bb1002_last_boot_error;
}

int bb1002_rootfs_header_valid(const uchar *p)
{
    /* SquashFS little-endian magic "hsqs"; do not accept a bare
     * two-byte JFFS2 magic because 0x85 0x19 occurs randomly inside
     * compressed LZMA kernel data. */
    if (p[0] == 'h' && p[1] == 's' && p[2] == 'q' && p[3] == 's')
        return 1;
    return 0;
}

static int do_bootopenwrt(cmd_tbl_t *cmdtp, int flag, int argc, char *argv[])
{
    char *bootargv[3];
    int rc;

    bb1002_set_boot_error("");
    printf("BB1002: checking OpenWrt PB42 layout:\n");
    printf("  kernel @ 0x%08lX (0x%06X-0x%06X)\n",
           (ulong)BB1002_KERNEL_ADDR, BB1002_KERNEL_OFFSET,
           BB1002_KERNEL_OFFSET + BB1002_KERNEL_SIZE - 1);
    printf("  rootfs @ 0x%08lX (0x%06X-0x%06X)\n",
           (ulong)BB1002_ROOTFS_ADDR, BB1002_ROOTFS_OFFSET,
           BB1002_ROOTFS_OFFSET + BB1002_ROOTFS_SIZE - 1);

    if (!bb1002_kernel_header_valid((const unsigned char *)BB1002_KERNEL_ADDR)) {
        printf_err("No valid raw LZMA/uImage kernel at 0x%08lX\n",
                   (ulong)BB1002_KERNEL_ADDR);
        bb1002_set_boot_error("no valid kernel header at 0xbf040000");
        return 1;
    }
    if (!bb1002_rootfs_header_valid((const unsigned char *)BB1002_ROOTFS_ADDR)) {
        printf_err("No valid SquashFS/JFFS2 rootfs at 0x%08lX\n",
                   (ulong)BB1002_ROOTFS_ADDR);
        bb1002_set_boot_error("no valid rootfs at 0xbf440000");
        return 1;
    }

    printf("BB1002: OpenWrt firmware found, booting kernel...\n");
    bootargv[0] = "bootm";
    bootargv[1] = "0xbf040000";
    bootargv[2] = NULL;
    rc = do_bootm(cmdtp, flag, 2, bootargv);
    if (rc)
        bb1002_set_boot_error("kernel boot failed (bootm returned error)");
    return rc;
}

/*-----------------------------------------------------------------------
 * LEDs / reset button hooks
 *-----------------------------------------------------------------------*/

int reset_button_status(void)
{
    unsigned char b0 = 0xff, b1 = 0xff;

    if (!bb1002_pcf8575_read(&b0, &b1))
        return 0;
    if (b0 & BB1002_PCF_RESET_MASK)
        return 0;

    /* Simple debounce: require the key to remain pressed. */
    udelay(5000);
    if (!bb1002_pcf8575_read(&b0, &b1))
        return 0;
    return ((b0 & BB1002_PCF_RESET_MASK) == 0);
}

void all_led_on(void)
{
    ar7100_reg_rmw_clear(AR7100_GPIO_OUT, BB1002_GPIO_LED_MASK);
}

void all_led_off(void)
{
    ar7100_reg_rmw_set(AR7100_GPIO_OUT, BB1002_GPIO_LED_MASK);
}

int check_reset_button(void)
{
    return reset_button_status();
}

/*-----------------------------------------------------------------------
 * PCI debug info (two Atheros Wi-Fi cards)
 *-----------------------------------------------------------------------*/

static const char *bb1002_pci_wifi_name(u16 vendor, u16 device, u16 subdev)
{
    if (vendor != 0x168c)
        return NULL;

    if (device == 0x0029) {
        switch (subdev) {
        case 0x2096:
            return "AR9220/AR9223 (168c:0029/2096)";
        case 0x2093:
            return "AR9223/AR9220 (168c:0029/2093)";
        default:
            return "AR9220/AR9223 (168c:0029)";
        }
    }
    if (device == 0x002a)
        return "AR9280 (168c:002a)";
    if (device == 0x002b)
        return "AR9285 (168c:002b)";
    return "Atheros 802.11";
}

static void bb1002_pci_report(void)
{
    int devnum;

    printf("PCI devices:\n");
    for (devnum = 0; devnum < (32 - AR7100_PCI_IDSEL_ADLINE_START); devnum++) {
        pci_dev_t dev = PCI_BDF(0, devnum, 0);
        u16 vendor = 0xffff, device = 0, classdev = 0;
        u16 subven = 0, subdev = 0;
        u8 rev = 0, irq = 0;
        u32 bar0 = 0, bar1 = 0, rom = 0;
        const char *name;

        if (pci_read_config_word(dev, PCI_VENDOR_ID, &vendor))
            continue;
        if (vendor == 0xffff || vendor == 0x0000)
            continue;

        pci_read_config_word(dev, PCI_DEVICE_ID, &device);
        pci_read_config_word(dev, PCI_CLASS_DEVICE, &classdev);
        pci_read_config_byte(dev, PCI_REVISION_ID, &rev);
        pci_read_config_word(dev, PCI_SUBSYSTEM_VENDOR_ID, &subven);
        pci_read_config_word(dev, PCI_SUBSYSTEM_ID, &subdev);
        pci_read_config_byte(dev, PCI_INTERRUPT_LINE, &irq);
        pci_read_config_dword(dev, PCI_BASE_ADDRESS_0, &bar0);
        pci_read_config_dword(dev, PCI_BASE_ADDRESS_1, &bar1);
        pci_read_config_dword(dev, PCI_ROM_ADDRESS, &rom);

        printf("  PCI 00:%02X.0 %04x:%04x class=%04x rev=%02x "
               "SS=%04x:%04x BAR0=%08x BAR1=%08x ROM=%08x IRQ=%u\n",
               devnum + AR7100_PCI_IDSEL_ADLINE_START,
               vendor, device, classdev, rev,
               subven, subdev, bar0, bar1, rom, irq);

        name = bb1002_pci_wifi_name(vendor, device, subdev);
        if (name)
            printf("    -> Wi-Fi: %s, onboard calibration ROM/EEPROM\n", name);
    }
}

int bb1002_get_phy_status_text(char *buf, int max)
{
    unsigned short bmsr = 0, aux = 0, id1 = 0, id2 = 0;
    const char *speed = "?";
    int sp;

    if (miiphy_read("eth0", CFG_PHY_ADDR, 1, &bmsr) ||
        miiphy_read("eth0", CFG_PHY_ADDR, 28, &aux)) {
        return sprintf(buf, "PHY0: MDIO read failed (eth0 not ready)\n");
    }
    miiphy_read("eth0", CFG_PHY_ADDR, 2, &id1);
    miiphy_read("eth0", CFG_PHY_ADDR, 3, &id2);
    sp = (aux >> 3) & 3;
    if (sp == 0)
        speed = "10M";
    else if (sp == 1)
        speed = "100M";
    else if (sp == 2)
        speed = "1000M";
    return sprintf(buf, "PHY0@%d: ID=%04X%04X link=%s speed=%s duplex=%s "
                        "BMSR=%04X AUX=%04X\n",
                   CFG_PHY_ADDR, id1, id2,
                   (bmsr & (1 << 2)) ? "UP" : "DOWN",
                   speed, (aux & (1 << 5)) ? "full" : "half",
                   bmsr, aux);
}

int bb1002_get_status_text(char *buf, int max)
{
    int n = 0;
    int devnum;
    unsigned char b0 = 0, b1 = 0;
    int have_pcf;

    if (!buf || max < 512)
        return 0;
    buf[0] = 0;

    have_pcf = bb1002_pcf8575_read(&b0, &b1);

    n += sprintf(buf + n, "AirMobi BB1002 (AR7161 rev2) U-Boot recovery\n");
    n += sprintf(buf + n, "U-Boot: %s\n", version_string);
    n += sprintf(buf + n, "RAM: %lu MB  Flash: %lu MB S25FL128S\n",
                 (unsigned long)(gd->ram_size >> 20),
                 (unsigned long)(flash_info[0].size >> 20));
    n += sprintf(buf + n, "MAC: %s  IP: %s/%s\n",
                 getenv("ethaddr") ? getenv("ethaddr") : "(null)",
                 getenv("ipaddr") ? getenv("ipaddr") : "192.168.10.1",
                 getenv("netmask") ? getenv("netmask") : "255.255.255.0");
    n += sprintf(buf + n, "Partitions:\n");
    n += sprintf(buf + n, "  u-boot 0x%06x-0x%06x (%uK)\n",
                 BB1002_UBOOT_OFFSET, BB1002_UBOOT_OFFSET + BB1002_UBOOT_SIZE - 1,
                 BB1002_UBOOT_SIZE >> 10);
    n += sprintf(buf + n, "  kernel 0x%06x-0x%06x (%uK raw LZMA)\n",
                 BB1002_KERNEL_OFFSET, BB1002_KERNEL_OFFSET + BB1002_KERNEL_SIZE - 1,
                 BB1002_KERNEL_SIZE >> 10);
    n += sprintf(buf + n, "  rootfs 0x%06x-0x%06x (%uK SquashFS/JFFS2)\n",
                 BB1002_ROOTFS_OFFSET, BB1002_ROOTFS_OFFSET + BB1002_ROOTFS_SIZE - 1,
                 BB1002_ROOTFS_SIZE >> 10);
    n += sprintf(buf + n, "  fis    0x%06x-0x%06x (%uK preserve)\n",
                 BB1002_FIS_OFFSET, BB1002_FIS_OFFSET + BB1002_FIS_SIZE - 1,
                 BB1002_FIS_SIZE >> 10);
    n += sprintf(buf + n, "  env    0x%06x-0x%06x (%uK)\n",
                 BB1002_ENV_OFFSET, BB1002_ENV_OFFSET + BB1002_ENV_SIZE - 1,
                 BB1002_ENV_SIZE >> 10);
    n += sprintf(buf + n, "Firmware: kernel=%s rootfs=%s\n",
                 bb1002_kernel_header_valid((const unsigned char *)BB1002_KERNEL_ADDR) ?
                     "OK" : "BAD",
                 bb1002_rootfs_header_valid((const unsigned char *)BB1002_ROOTFS_ADDR) ?
                     "OK" : "BAD");
    n += sprintf(buf + n, "bootcmd: %s\nbootargs: %s\n",
                 getenv("bootcmd") ? getenv("bootcmd") : "(null)",
                 getenv("bootargs") ? getenv("bootargs") : "(null)");
    n += sprintf(buf + n, "recovery_dhcp: %s (default=1; set 0 to disable)\n",
                 getenv("recovery_dhcp") ? getenv("recovery_dhcp") : "(unset, enabled)");
    if (bb1002_last_boot_error[0])
        n += sprintf(buf + n, "Last boot error: %s\n", bb1002_last_boot_error);
    n += sprintf(buf + n, "LEDs: POWER=on RUN=GPIO6(low=on) WAN=VSC8601 PHY WLAN1/2=Wi-Fi card LEDs\n");
    if (have_pcf)
        n += sprintf(buf + n, "PCF8575: byte0=%02X byte1=%02X RESET=%s MODE=%s\n",
                     b0, b1,
                     (b0 & BB1002_PCF_RESET_MASK) ? "up" : "DOWN",
                     (b1 & BB1002_PCF_MODE_MASK) ? "up" : "DOWN");
    else
        n += sprintf(buf + n, "PCF8575: not responding\n");

    if (n + 160 < max) {
        char phy[160];
        bb1002_get_phy_status_text(phy, sizeof(phy));
        n += sprintf(buf + n, "%s", phy);
    }

    n += sprintf(buf + n, "PCI:\n");
    for (devnum = 0; devnum < (32 - AR7100_PCI_IDSEL_ADLINE_START); devnum++) {
        pci_dev_t dev = PCI_BDF(0, devnum, 0);
        u16 vendor = 0xffff, device = 0, subdev = 0, subven = 0;
        u32 bar0 = 0, rom = 0;
        const char *name;

        if (pci_read_config_word(dev, PCI_VENDOR_ID, &vendor))
            continue;
        if (vendor == 0xffff || vendor == 0x0000)
            continue;
        pci_read_config_word(dev, PCI_DEVICE_ID, &device);
        pci_read_config_word(dev, PCI_SUBSYSTEM_VENDOR_ID, &subven);
        pci_read_config_word(dev, PCI_SUBSYSTEM_ID, &subdev);
        pci_read_config_dword(dev, PCI_BASE_ADDRESS_0, &bar0);
        pci_read_config_dword(dev, PCI_ROM_ADDRESS, &rom);
        name = bb1002_pci_wifi_name(vendor, device, subdev);
        n += sprintf(buf + n, "  00:%02X.0 %04x:%04x SS=%04x:%04x BAR0=%08x ROM=%08x %s\n",
                     devnum + AR7100_PCI_IDSEL_ADLINE_START,
                     vendor, device, subven, subdev, bar0, rom,
                     name ? name : "");
    }
    return n;
}

/*-----------------------------------------------------------------------
 * Boot-time diagnostics
 *-----------------------------------------------------------------------*/

int misc_init_r(void)
{
    unsigned char b0 = 0, b1 = 0;
    int have_pcf;

    have_pcf = bb1002_pcf8575_read(&b0, &b1);

    printf("\n=== AirMobi BB1002 / AR7161 debug info ===\n");
    printf("U-Boot: %s\n", version_string);
    printf("RAM: %lu MB, SPI NOR: %lu MB (S25FL128S, 64KB sectors)\n",
           (unsigned long)(gd->ram_size >> 20),
           (unsigned long)(flash_info[0].size >> 20));
    printf("Partitions:\n");
    printf("  u-boot  0x%06x-0x%06x  %uKB\n",
           BB1002_UBOOT_OFFSET, BB1002_UBOOT_OFFSET + BB1002_UBOOT_SIZE - 1,
           BB1002_UBOOT_SIZE >> 10);
    printf("  kernel  0x%06x-0x%06x  %uKB (raw LZMA, vmlinux)\n",
           BB1002_KERNEL_OFFSET, BB1002_KERNEL_OFFSET + BB1002_KERNEL_SIZE - 1,
           BB1002_KERNEL_SIZE >> 10);
    printf("  rootfs  0x%06x-0x%06x  %uKB (SquashFS + JFFS2 overlay)\n",
           BB1002_ROOTFS_OFFSET, BB1002_ROOTFS_OFFSET + BB1002_ROOTFS_SIZE - 1,
           BB1002_ROOTFS_SIZE >> 10);
    printf("  fis     0x%06x-0x%06x  %uKB (RedBoot FIS, preserve)\n",
           BB1002_FIS_OFFSET, BB1002_FIS_OFFSET + BB1002_FIS_SIZE - 1,
           BB1002_FIS_SIZE >> 10);
    printf("  env     0x%06x-0x%06x  %uKB\n",
           BB1002_ENV_OFFSET, BB1002_ENV_OFFSET + BB1002_ENV_SIZE - 1,
           BB1002_ENV_SIZE >> 10);
    printf("Firmware: kernel:%s rootfs:%s\n",
           bb1002_kernel_header_valid((const unsigned char *)BB1002_KERNEL_ADDR) ?
               "OK" : "BAD",
           bb1002_rootfs_header_valid((const unsigned char *)BB1002_ROOTFS_ADDR) ?
               "OK" : "BAD");
    printf("LEDs: POWER=hardwired RUN=GPIO6(low=on) WAN=VSC8601 PHY "
           "WLAN1/2=Wi-Fi card LEDs\n");
    if (have_pcf)
        printf("PCF8575@0x20: byte0=%02X byte1=%02X "
               "(RESET sw4=bit6 low, MODE sw5=bit0 low)\n", b0, b1);
    else
        printf("PCF8575@0x20: not responding\n");

    bb1002_pci_report();

    /* RUN LED on (active low) during normal operation. */
    all_led_on();

    printf("==========================================\n\n");
    return 0;
}

/*-----------------------------------------------------------------------
 * BB1002 hardware debugging commands
 *-----------------------------------------------------------------------*/

static void bb_dump_changed_bits(unsigned int diff, unsigned int value)
{
    int bit;

    for (bit = 0; bit < 16; bit++) {
        if (diff & (1U << bit))
            printf(" GPIO%d=%d", bit, (value >> bit) & 1);
    }
}

static int do_gpiomon(cmd_tbl_t *cmdtp, int flag, int argc, char *argv[])
{
    unsigned int old_oe;
    unsigned int prev;
    unsigned int cur;
    unsigned int diff;
    unsigned int uart_tx = BB1002_GPIO_UART;
    unsigned long seconds = 30;
    unsigned long loops;
    unsigned long i;

    if (argc > 1)
        seconds = simple_strtoul(argv[1], NULL, 10);
    if (seconds == 0)
        seconds = 1;

    old_oe = ar7100_reg_rd(AR7100_GPIO_OE);

    /* Keep UART as output, make every other GPIO an input. */
    ar7100_reg_rmw_set(AR7100_GPIO_OUT, uart_tx);
    ar7100_reg_wr(AR7100_GPIO_OE, uart_tx);

    prev = ar7100_reg_rd(AR7100_GPIO_IN);
    printf("gpiomon start: %lu sec, OE=%08X OUT=%08X IN=%08X\n",
           seconds,
           ar7100_reg_rd(AR7100_GPIO_OE),
           ar7100_reg_rd(AR7100_GPIO_OUT),
           prev);

    loops = seconds * 100;
    for (i = 0; i < loops; i++) {
        cur = ar7100_reg_rd(AR7100_GPIO_IN);
        if (cur != prev) {
            diff = cur ^ prev;
            printf("GPIO_CHG: %08X -> %08X diff=%08X bits:",
                   prev, cur, diff);
            bb_dump_changed_bits(diff, cur);
            printf("\n");
            printf("GPIO_CHG_REG: OE=%08X OUT=%08X IN=%08X\n",
                   ar7100_reg_rd(AR7100_GPIO_OE),
                   ar7100_reg_rd(AR7100_GPIO_OUT),
                   cur);
            prev = cur;
        }
        if (ctrlc()) {
            printf("\ngpiomon aborted\n");
            break;
        }
        udelay(10000);
    }

    ar7100_reg_wr(AR7100_GPIO_OE, old_oe);
    printf("gpiomon done: OE=%08X OUT=%08X IN=%08X\n",
           ar7100_reg_rd(AR7100_GPIO_OE),
           ar7100_reg_rd(AR7100_GPIO_OUT),
           ar7100_reg_rd(AR7100_GPIO_IN));
    return 0;
}

static int do_gpioinfo(cmd_tbl_t *cmdtp, int flag, int argc, char *argv[])
{
    unsigned int oe;
    unsigned int in;
    unsigned int out;
    int bit;

    oe = ar7100_reg_rd(AR7100_GPIO_OE);
    in = ar7100_reg_rd(AR7100_GPIO_IN);
    out = ar7100_reg_rd(AR7100_GPIO_OUT);

    printf("GPIO_OE  = %08X\n", oe);
    printf("GPIO_IN  = %08X\n", in);
    printf("GPIO_OUT = %08X\n", out);
    printf("GPIO_FUNC= %08X\n", ar7100_reg_rd(AR7100_GPIO_FUNC));
    printf("GPIO_INT_ENABLE  = %08X\n", ar7100_reg_rd(AR7100_GPIO_INT_ENABLE));
    printf("GPIO_INT_TYPE    = %08X\n", ar7100_reg_rd(AR7100_GPIO_INT_TYPE));
    printf("GPIO_INT_POLARITY= %08X\n", ar7100_reg_rd(AR7100_GPIO_INT_POLARITY));
    printf("GPIO_INT_PENDING = %08X\n", ar7100_reg_rd(AR7100_GPIO_INT_PENDING));
    printf("GPIO_INT_MASK    = %08X\n", ar7100_reg_rd(AR7100_GPIO_INT_MASK));

    for (bit = 0; bit < 16; bit++) {
        printf("GPIO%d: dir=%s level=%d out=%d\n", bit,
               (oe & (1U << bit)) ? "out" : "in",
               (in >> bit) & 1,
               (out >> bit) & 1);
    }
    return 0;
}

static int do_phydump(cmd_tbl_t *cmdtp, int flag, int argc, char *argv[])
{
    unsigned short value;
    int reg;

    printf("PHY addr %d registers (via eth0):\n", CFG_PHY_ADDR);
    for (reg = 0; reg < 32; reg++) {
        if (miiphy_read("eth0", CFG_PHY_ADDR, reg, &value) == 0)
            printf("  reg 0x%02X = 0x%04X\n", reg, value);
        else
            printf("  reg 0x%02X = <read error>\n", reg);
    }
    return 0;
}

static int do_hwdiag(cmd_tbl_t *cmdtp, int flag, int argc, char *argv[])
{
    unsigned int oe;
    unsigned int in;
    unsigned int out;
    unsigned char b0 = 0, b1 = 0;
    int have_pcf;

    oe = ar7100_reg_rd(AR7100_GPIO_OE);
    in = ar7100_reg_rd(AR7100_GPIO_IN);
    out = ar7100_reg_rd(AR7100_GPIO_OUT);
    have_pcf = bb1002_pcf8575_read(&b0, &b1);

    printf("=== BB1002 hardware diagnostics ===\n");
    printf("U-Boot version: %s\n", version_string);
    printf("RAM size: %lu bytes\n", (unsigned long)gd->ram_size);
    printf("Flash size: %lu bytes, id=0x%08lX, sectors=%d\n",
           (unsigned long)flash_info[0].size,
           (unsigned long)flash_info[0].flash_id,
           flash_info[0].sector_count);
    printf("ethaddr: %s\n", getenv("ethaddr") ? getenv("ethaddr") : "(null)");
    printf("ipaddr: %s, netmask: %s, gatewayip: %s\n",
           getenv("ipaddr") ? getenv("ipaddr") : "(null)",
           getenv("netmask") ? getenv("netmask") : "(null)",
           getenv("gatewayip") ? getenv("gatewayip") : "(null)");
    printf("GPIO_OE=%08X GPIO_IN=%08X GPIO_OUT=%08X GPIO_FUNC=%08X\n",
           oe, in, out, ar7100_reg_rd(AR7100_GPIO_FUNC));
    printf("Kernel: %s, Rootfs: %s\n",
           bb1002_kernel_header_valid((const unsigned char *)BB1002_KERNEL_ADDR) ?
               "OK" : "BAD",
           bb1002_rootfs_header_valid((const unsigned char *)BB1002_ROOTFS_ADDR) ?
               "OK" : "BAD");
    if (have_pcf)
        printf("PCF8575@0x20: byte0=%02X byte1=%02X "
               "(RESET=%s, MODE=%s)\n",
               b0, b1,
               (b0 & BB1002_PCF_RESET_MASK) ? "released" : "PRESSED",
               (b1 & BB1002_PCF_MODE_MASK) ? "released" : "PRESSED");
    else
        printf("PCF8575@0x20: not responding\n");

    {
        char phy[160];
        bb1002_get_phy_status_text(phy, sizeof(phy));
        printf("%s", phy);
    }

    bb1002_pci_report();
    return 0;
}

static int do_phystat(cmd_tbl_t *cmdtp, int flag, int argc, char *argv[])
{
    char phy[160];
    bb1002_get_phy_status_text(phy, sizeof(phy));
    printf("%s", phy);
    return 0;
}

static int do_pciscan(cmd_tbl_t *cmdtp, int flag, int argc, char *argv[])
{
    bb1002_pci_report();
    return 0;
}

#if defined(CONFIG_CMD_HTTPD)
extern int httpd_validate_firmware(const ulong size, const int upgrade_type);
extern int do_http_upgrade(const ulong size, const int upgrade_type);
extern void bb1002_md5(const unsigned char *data, unsigned long len,
                       unsigned char digest[16]);
extern int do_reset(cmd_tbl_t *cmdtp, int flag, int argc, char *argv[]);

static int bb1002_parse_flash_mode(const char *s)
{
    if (!s || !strcmp(s, "auto") || !strcmp(s, "firmware"))
        return WEBFAILSAFE_UPGRADE_TYPE_FIRMWARE;
    if (!strcmp(s, "uboot") || !strcmp(s, "boot"))
        return WEBFAILSAFE_UPGRADE_TYPE_UBOOT;
    if (!strcmp(s, "rawfw"))
        return WEBFAILSAFE_UPGRADE_TYPE_RAWFW;
    if (!strcmp(s, "fullflash"))
        return WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH;
    if (!strcmp(s, "fullflash_boot"))
        return WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH_BOOT;
    if (!strcmp(s, "fullflash_fis"))
        return WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH_FIS;
    if (!strcmp(s, "fullflash_all"))
        return WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH_ALL;
    return -1;
}

static int bb1002_hexval(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static int do_sflash(cmd_tbl_t *cmdtp, int flag, int argc, char *argv[])
{
    int type = WEBFAILSAFE_UPGRADE_TYPE_FIRMWARE;
    int do_reboot = 1;
    int baud = 0;
    char *fs;
    char *expect_md5 = NULL;
    ulong size;
    unsigned char digest[16];
    char md5hex[33];
    char loadcmd[64];
    static const char hexc[] = "0123456789abcdef";
    int i;

    if (argc > 1) {
        type = bb1002_parse_flash_mode(argv[1]);
        if (type < 0) {
            printf_err("unknown sflash mode: %s\n", argv[1]);
            return 1;
        }
    }
    for (i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "noreboot") || !strcmp(argv[i], "0")) {
            do_reboot = 0;
        } else if (!strncmp(argv[i], "md5=", 4)) {
            expect_md5 = argv[i] + 4;
            if (strlen(expect_md5) != 32) {
                printf_err("md5= requires 32 hex characters!\n");
                return 1;
            }
        } else if (argv[i][0] >= '0' && argv[i][0] <= '9') {
            baud = (int)simple_strtoul(argv[i], NULL, 10);
            if (baud < 1200 || baud > 3000000) {
                printf_err("invalid baudrate: %d\n", baud);
                return 1;
            }
        } else {
            printf_err("unknown sflash argument: %s\n", argv[i]);
            return 1;
        }
    }

    printf("BB1002 serial flash: mode=%s, RAM=0x%X%s\n",
           argc > 1 ? argv[1] : "firmware", CONFIG_LOADADDR,
           baud ? ", YMODEM baud switching enabled" : "");
    printf("Start YMODEM transfer now (e.g. Tera Term / sx / custom sender)...\n");
    setenv("filesize", "0");
    if (baud)
        sprintf(loadcmd, "loady 0x81000000 %d", baud);
    else
        strcpy(loadcmd, "loady 0x81000000");
    if (run_command(loadcmd, 0) < 0) {
        printf_err("loady command failed!\n");
        return 1;
    }
    fs = getenv("filesize");
    if (!fs) {
        printf_err("filesize was not set by loady!\n");
        return 1;
    }
    size = simple_strtoul(fs, NULL, 16);
    if (size == 0) {
        printf_err("YMODEM transfer aborted or empty image!\n");
        return 1;
    }
    printf("Downloaded %lu (0x%lX) bytes to 0x%X\n",
           size, size, CONFIG_LOADADDR);

    bb1002_md5((const unsigned char *)CONFIG_LOADADDR, size, digest);
    for (i = 0; i < 16; i++) {
        md5hex[i * 2] = hexc[digest[i] >> 4];
        md5hex[i * 2 + 1] = hexc[digest[i] & 0x0f];
    }
    md5hex[32] = 0;
    printf("MD5: %s\n", md5hex);
    if (expect_md5) {
        for (i = 0; i < 32; i++) {
            int hi = bb1002_hexval(expect_md5[i]);
            int lo = bb1002_hexval(md5hex[i]);
            if (hi < 0 || hi != lo) {
                printf_err("MD5 mismatch! Expected %s\n", expect_md5);
                printf_err("Flash NOT modified!\n");
                return 1;
            }
        }
        printf("MD5 matches expected value.\n");
    }

    if (!httpd_validate_firmware(size, type)) {
        printf_err("firmware validation failed, Flash NOT modified!\n");
        return 1;
    }
    printf("Validation OK, writing Flash...\n");
    if (do_http_upgrade(size, type) < 0) {
        printf_err("Flash write/verify failed!\n");
        return 1;
    }
    printf("Serial firmware flash completed (verified).\n");
    if (do_reboot) {
        printf("Rebooting in 500ms...\n");
        milisecdelay(500);
        do_reset(NULL, 0, 0, NULL);
    }
    return 0;
}
#endif /* CONFIG_CMD_HTTPD */

static int do_webhttpd(cmd_tbl_t *cmdtp, int flag, int argc, char *argv[])
{
    printf("Starting HTTP web recovery on current network settings...\n");
    NetLoopHttpd();
    return 0;
}

#if defined(CONFIG_CMD_HTTPD)
U_BOOT_CMD(
    sflash, 6, 0, do_sflash,
    "sflash  - download and flash firmware over serial (YMODEM)\n",
    "[mode] [baud] [md5=<32hex>] [noreboot]\n"
    "    mode: auto|firmware, uboot, rawfw, fullflash[_boot]\n"
    "    Loads image to 0x81000000 via YMODEM, validates, writes+verifies Flash\n"
);

#endif
U_BOOT_CMD(
    webhttpd, 1, 1, do_webhttpd,
    "webhttpd - start web failsafe HTTP server\n",
    "\n    Enter the web recovery server loop (Ctrl+C to abort)\n"
);

U_BOOT_CMD(
    bootopenwrt, 1, 1, do_bootopenwrt,
    "bootopenwrt - validate and boot OpenWrt PB42 kernel/rootfs\n",
    "\n    Check kernel at 0xbf040000 and rootfs at 0xbf440000, then boot\n"
);
