/*
 * Copyright (c) 2009, Atheros Communications Inc.
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 * 
 */
#include <common.h>
#include <jffs2/jffs2.h>
#include <asm/addrspace.h>
#include <asm/types.h>
#include "ar7100_soc.h"
#include "ar7100_flash.h"

/*
 * globals
 */
flash_info_t flash_info[CFG_MAX_FLASH_BANKS];

#define display(x)  ;

#define AR7100_SPI_CMD_WRITE_SR     0x01

/*
 * statics
 */
static void ar7100_spi_write_enable(void);
static void ar7100_spi_poll(void);
static void ar7100_spi_write_page(uint32_t addr, uint8_t *data, int len);
static void ar7100_spi_sector_erase(uint32_t addr);
static void ar7100_spi_flash_unblock();

static void
ar7100_spi_flash_unblock()
{
    ar7100_spi_write_enable();
    ar7100_spi_bit_banger(AR7100_SPI_CMD_WRITE_SR);
    ar7100_spi_bit_banger(0x0);
    ar7100_spi_go();
    ar7100_spi_poll();
}

static void
read_id()
{
    u32 rd = 0x777777;

    ar7100_reg_wr_nf(AR7100_SPI_WRITE, AR7100_SPI_CS_DIS);
    ar7100_spi_bit_banger(0x9f);
    ar7100_spi_delay_8();
    ar7100_spi_delay_8();
    ar7100_spi_delay_8();
    ar7100_spi_done(); 
    /* rd = ar7100_reg_rd(AR7100_SPI_RD_STATUS); */
    rd = ar7100_reg_rd(AR7100_SPI_READ); 
#ifdef DEBUG
    printf("id read %#x\n", rd);
#endif
}

unsigned long 
flash_init (void)
{
    int i;
    u32 rd = 0x666666;

    ar7100_reg_wr_nf(AR7100_SPI_CLOCK, 0x43);
    ar7100_spi_flash_unblock();
    read_id();
/*
    rd = ar7100_reg_rd(AR7100_SPI_RD_STATUS);
    printf ("rd = %x\n", rd);
    if (rd & 0x80) {
    }
*/

    /*
     * hook into board specific code to fill flash_info
     */
    return (flash_get_geom(&flash_info[0]));
}


void flash_print_info (flash_info_t *info)
{
    printf("The hell do you want flinfo for??\n");
}

static int
ar7100_flash_sector_is_erased(uint32_t off, int len)
{
    volatile unsigned char *p = (volatile unsigned char *)(CFG_FLASH_BASE + off);
    int i;

    for (i = 0; i < len; i++) {
        if (p[i] != 0xff)
            return 0;
    }
    return 1;
}

int
flash_erase(flash_info_t *info, int s_first, int s_last)
{
    int i, retry, waited, sector_size = info->size/info->sector_count;
    uint32_t off;

#ifdef DEBUG
    printf("\nFirst %#x last %#x sector size %#x\n",
           s_first, s_last, sector_size);
#endif
    for (i = s_first; i <= s_last; i++) {
        off = (uint32_t)i * sector_size;
        for (retry = 0; retry < 3; retry++) {
            ar7100_spi_sector_erase(off);
            ar7100_spi_done();
            /* Some SPI NOR parts need up to several seconds for a sector
             * erase.  Wait before touching the memory-mapped read window and
             * then poll at 100 ms intervals (max 10 s). */
            udelay(800000);
            for (waited = 0; waited < 100; waited++) {
                if (ar7100_flash_sector_is_erased(off, sector_size))
                    break;
                udelay(100000);
            }
            if (waited < 100)
                break;
            printf("Flash erase retry sector %d\n", i);
        }
        if (retry == 3) {
            printf("Flash erase failed at sector %d\n", i);
            return 1;
        }
    }
    ar7100_spi_done();
#ifdef DEBUG
    printf("\n");
#endif
    return 0;
}

/*
 * Write a buffer from memory to flash:
 * 0. Assumption: Caller has already erased the appropriate sectors.
 * 1. call page programming for every 256 bytes
 */
int 
write_buff(flash_info_t *info, uchar *source, ulong addr, ulong len)
{
    int total = 0, len_this_lp, bytes_this_page;
    ulong dst;
    uchar *src;
#ifdef DEBUG
    printf ("write addr: %x\n", addr);
#endif
    addr = addr - CFG_FLASH_BASE;

    while(total < len) {
        src              = source + total;
        dst              = addr   + total;
        bytes_this_page  = AR7100_SPI_PAGE_SIZE - (dst % AR7100_SPI_PAGE_SIZE);
        len_this_lp      = ((len - total) > bytes_this_page) ? bytes_this_page
                                                             : (len - total);
        ar7100_spi_write_page(dst, src, len_this_lp);
        ar7100_spi_done();
        {
            volatile unsigned char *p =
                (volatile unsigned char *)(CFG_FLASH_BASE + dst);
            int i, ok = 0;
            /* Full-page programming can take several milliseconds on
             * some SPI NOR parts; allow up to 20 ms before failing. */
            for (i = 0; i < 200; i++) {
                int j;
                ok = 1;
                for (j = 0; j < len_this_lp; j++) {
                    if (p[j] != src[j]) {
                        ok = 0;
                        break;
                    }
                }
                if (ok)
                    break;
                udelay(100);
            }
            if (!ok) {
                printf("\nFlash write verify failed at offset 0x%lX\n",
                       (unsigned long)dst);
                return 1;
            }
        }
        total += len_this_lp;
    }

    ar7100_spi_done();

    return 0;
}

static void
ar7100_spi_write_enable()  
{
    ar7100_reg_wr_nf(AR7100_SPI_FS, 1);                  
    ar7100_reg_wr_nf(AR7100_SPI_WRITE, AR7100_SPI_CS_DIS);     
    ar7100_spi_bit_banger(AR7100_SPI_CMD_WREN);             
    ar7100_spi_go();
}

static void
ar7100_spi_poll()   
{
    int rd, timeout = 200000;

    do {
        ar7100_reg_wr_nf(AR7100_SPI_WRITE, AR7100_SPI_CS_DIS);     
        ar7100_spi_bit_banger(AR7100_SPI_CMD_RD_STATUS);        
        ar7100_spi_delay_8();
        rd = (ar7100_reg_rd(AR7100_SPI_RD_STATUS) & 1);               
    }while(rd && --timeout > 0);
}

static void
ar7100_spi_write_page(uint32_t addr, uint8_t *data, int len)
{
    int i;
    uint8_t ch;

    display(0x77);
    ar7100_spi_write_enable();
    ar7100_spi_bit_banger(AR7100_SPI_CMD_PAGE_PROG);
    ar7100_spi_send_addr(addr);

    for(i = 0; i < len; i++) {
        ch = *(data + i);
        ar7100_spi_bit_banger(ch);
    }

    ar7100_spi_go();
    display(0x66);
    /* Give the flash time to finish the 256-byte page program before
     * issuing memory-mapped reads for verification. */
    udelay(2000);
    ar7100_spi_poll();
    display(0x6d);
}

static void
ar7100_spi_sector_erase(uint32_t addr)
{
    ar7100_spi_write_enable();
    ar7100_spi_bit_banger(AR7100_SPI_CMD_SECTOR_ERASE);
    ar7100_spi_send_addr(addr);
    ar7100_spi_go();
    display(0x7d);
    ar7100_spi_poll();
}


