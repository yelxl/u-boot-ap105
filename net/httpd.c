/*
 *	Copyright 1994, 1995, 2000 Neil Russell.
 *	(See License)
 *	Copyright 2000, 2001 DENX Software Engineering, Wolfgang Denk, wd@denx.de
 */

#include <common.h>
#include <command.h>
#include <net.h>
#include <asm/byteorder.h>

#if defined(CONFIG_CMD_HTTPD)
#include "httpd.h"

#include "../httpd/uipopt.h"
#include "../httpd/uip.h"
#include "../httpd/uip_arp.h"

extern flash_info_t flash_info[];
extern void bb1002_md5(const unsigned char *data, unsigned long len,
		       unsigned char digest[16]);

static int arptimer = 0;

/*
 * OpenWrt PB4X/PB42 combined sysupgrade image:
 *   0x00000: "CI" + 8 ASCII hex kernel length + 8 ASCII hex rootfs
 *            length + 32 ASCII hex MD5 of payload
 *   0x10000: payload (kernel padded to 64 KB, then rootfs)
 *
 * The kernel is written at 0xbf040000 (4MB partition) and the rootfs
 * at 0xbf440000 (11904KB partition).
 */
#define BB1002_FIRMWARE_BASE        (CFG_FLASH_BASE + 0x40000)
#define BB1002_ROOTFS_BASE          (CFG_FLASH_BASE + 0x440000)
#define BB1002_FIRMWARE_END         (CFG_FLASH_BASE + 0xfe0000)
#define BB1002_COMBINED_HDR_SIZE    0x10000

static int hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static unsigned long parse_hex_ascii8(const unsigned char *p)
{
	unsigned long v = 0;
	int i;

	for (i = 0; i < 8; i++) {
		int n = hex_nibble((char)p[i]);
		if (n < 0)
			return 0;
		v = (v << 4) | (unsigned long)n;
	}
	return v;
}

static int is_valid_raw_lzma(const unsigned char *p, unsigned long size)
{
	unsigned int props = p[0];
	unsigned int dict;
	unsigned long long usz = 0;
	int i;

	if (size < 13 || props >= (9 * 5 * 5))
		return 0;

	dict = (unsigned int)p[1] |
	       ((unsigned int)p[2] << 8) |
	       ((unsigned int)p[3] << 16) |
	       ((unsigned int)p[4] << 24);
	if (dict < 4096 || dict > (64U << 20))
		return 0;

	for (i = 0; i < 8; i++)
		usz |= ((unsigned long long)p[5 + i]) << (8 * i);

	if (usz < 1024 || usz > (16U << 20))
		return 0;

	return 1;
}

static int is_valid_uimage(const unsigned char *p, unsigned long size)
{
	return size >= 64 &&
	       p[0] == 0x27 && p[1] == 0x05 &&
	       p[2] == 0x19 && p[3] == 0x56;
}

static unsigned long read_be32(const unsigned char *p)
{
	return ((unsigned long)p[0] << 24) |
	       ((unsigned long)p[1] << 16) |
	       ((unsigned long)p[2] << 8) |
	       (unsigned long)p[3];
}

static int is_rootfs_magic(const unsigned char *p)
{
	/* Only SquashFS "hsqs"; bare JFFS2 0x1985 bytes occur randomly
	 * inside compressed LZMA kernel data and cause false positives. */
	return (p[0] == 'h' && p[1] == 's' && p[2] == 'q' && p[3] == 's');
}

/* Return the SquashFS filesystem length from its superblock (bytes_used).
 * Do not write the trailing 0xdeadc0de JFFS2 EOF marker or fwtool metadata
 * into the rootfs_data area: the squashfs payload ends at bytes_used, while
 * the flash erase range is rounded up to the next 64 KB sector. */
static unsigned long squashfs_image_len(const unsigned char *p,
					unsigned long max_len)
{
	uint32_t len;
	int i;

	if (!is_rootfs_magic(p) || max_len < 48)
		return 0;
	for (i = 4; i < 8; i++) {
		if (p[40 + i])
			return 0;
	}
	len = (uint32_t)p[40] | ((uint32_t)p[41] << 8) |
	      ((uint32_t)p[42] << 16) | ((uint32_t)p[43] << 24);
	if (len < 4096 || len > max_len)
		return 0;
	return (unsigned long)len;
}

static int image_contains(const unsigned char *p, unsigned long size,
			  const char *needle)
{
	unsigned long nlen = strlen(needle);
	unsigned long i;

	if (!nlen || size < nlen)
		return 0;
	for (i = 0; i <= size - nlen; i++) {
		if (p[i] == (unsigned char)needle[0] &&
		    !memcmp(p + i, needle, nlen))
			return 1;
	}
	return 0;
}

/* Find an appended rootfs (SquashFS/JFFS2) after a uImage kernel. */
static int parse_uimage_rootfs(const unsigned char *p, unsigned long size,
			       unsigned long *prefix_len,
			       unsigned long *root_len)
{
	unsigned long ih_size, end, scan, limit;

	if (!is_valid_uimage(p, size))
		return 0;
	ih_size = read_be32(p + 12);
	end = 64 + ih_size;
	if (ih_size == 0 || end > size)
		return 0;
	scan = (end + 0xffff) & ~0xffffUL;
	limit = BB1002_ROOTFS_BASE - BB1002_FIRMWARE_BASE;
	if (limit > size - 4)
		limit = size - 4;
	for (; scan <= limit; scan += 0x10000) {
		if (is_rootfs_magic(p + scan)) {
			unsigned long rlen = squashfs_image_len(p + scan,
							       size - scan);
			if (scan <= (BB1002_ROOTFS_BASE - BB1002_FIRMWARE_BASE) &&
			    rlen >= 4096 &&
			    rlen <= (BB1002_FIRMWARE_END - BB1002_ROOTFS_BASE)) {
				*prefix_len = scan;
				*root_len = rlen;
				return 1;
			}
		}
	}
	return 0;
}

/*
 * Raw split image without a CI header: a raw LZMA kernel at the start of
 * the image, padded to a 64 KB boundary up to the PB42 kernel partition
 * size (4MB kernel partition), followed by a SquashFS/JFFS2 rootfs.
 */
static int parse_raw_split_image(const unsigned char *p, unsigned long size,
				 unsigned long *kern_len,
				 unsigned long *root_len)
{
	unsigned long off, max_off, rlen;

	if (!is_valid_raw_lzma(p, size) || size < 0x11000)
		return 0;
	max_off = BB1002_ROOTFS_BASE - BB1002_FIRMWARE_BASE;
	/* Kernels are padded to the flash erase block size (64 KB). */
	for (off = 0x10000; off <= max_off && off + 4 <= size; off += 0x10000) {
		if (!is_rootfs_magic(p + off))
			continue;
		rlen = squashfs_image_len(p + off, size - off);
		if (rlen >= 4096 &&
		    rlen <= (BB1002_FIRMWARE_END - BB1002_ROOTFS_BASE)) {
			*kern_len = off;
			*root_len = rlen;
			return 1;
		}
	}
	return 0;
}

static int parse_combined_image(const unsigned char *p, unsigned long size,
				unsigned long *kern_len,
				unsigned long *root_len)
{
	unsigned long klen, rlen;
	unsigned char digest[16];
	const unsigned char *pay = p + BB1002_COMBINED_HDR_SIZE;
	const unsigned char *rsrc;
	int i, md5_ok = 1;

	if (size < BB1002_COMBINED_HDR_SIZE || p[0] != 'C' || p[1] != 'I') {
		printf_err("not an OpenWrt combined image (missing CI header)\n");
		return 0;
	}

	klen = parse_hex_ascii8(p + 2);
	rlen = parse_hex_ascii8(p + 10);
	if (klen == 0 || rlen < 4) {
		printf_err("invalid combined image sizes: kernel=0x%lX rootfs=0x%lX\n",
			   klen, rlen);
		return 0;
	}
	if (klen > (BB1002_ROOTFS_BASE - BB1002_FIRMWARE_BASE)) {
		printf_err("kernel too big for partition: 0x%lX\n", klen);
		return 0;
	}
	if (rlen > (BB1002_FIRMWARE_END - BB1002_ROOTFS_BASE)) {
		printf_err("rootfs too big for partition: 0x%lX\n", rlen);
		return 0;
	}
	if (klen + rlen > size - BB1002_COMBINED_HDR_SIZE) {
		printf_err("combined image smaller than sizes in CI header\n");
		return 0;
	}

	if (!is_valid_raw_lzma(pay, klen)) {
		printf_err("combined image kernel is not raw LZMA\n");
		return 0;
	}
	rsrc = pay + klen;
	if (!(rsrc[0] == 'h' && rsrc[1] == 's' && rsrc[2] == 'q' && rsrc[3] == 's') &&
	    !(rsrc[0] == 0x85 && rsrc[1] == 0x19)) {
		printf_err("combined image rootfs has no SquashFS/JFFS2 header\n");
		return 0;
	}

	bb1002_md5(pay, size - BB1002_COMBINED_HDR_SIZE, digest);
	for (i = 0; i < 16; i++) {
		int hi = hex_nibble((char)p[18 + i * 2]);
		int lo = hex_nibble((char)p[19 + i * 2]);
		if (hi < 0 || lo < 0 || digest[i] != (unsigned char)((hi << 4) | lo)) {
			md5_ok = 0;
			break;
		}
	}
	if (!md5_ok) {
		printf_err("combined image MD5 mismatch! refusing to flash\n");
		return 0;
	}
	printf("Combined image MD5 verified OK (payload %lu bytes)\n",
	       size - BB1002_COMBINED_HDR_SIZE);

	*kern_len = klen;
	*root_len = rlen;
	return 1;
}


int httpd_validate_firmware(const ulong size, const int upgrade_type)
{
	unsigned char *image = (unsigned char *)CONFIG_LOADADDR;
	unsigned long klen = 0, rlen = 0;

	if (upgrade_type == WEBFAILSAFE_UPGRADE_TYPE_UBOOT) {
		if (size < 4096 || size > CONFIG_MAX_UBOOT_SIZE) {
			printf_err("invalid U-Boot image size 0x%lX!\n", size);
			return 0;
		}
		if (!image_contains(image, size, "BB1002")) {
			printf_err("U-Boot image does not contain BB1002 signature!\n");
			printf_err("Refusing to overwrite bootloader with unknown image.\n");
			return 0;
		}
		return 1;
	}
	if (upgrade_type == WEBFAILSAFE_UPGRADE_TYPE_RAWFW) {
		if (size == 0 ||
		    size > (BB1002_FIRMWARE_END - BB1002_FIRMWARE_BASE)) {
			printf_err("raw firmware size 0x%lX exceeds firmware area!\n",
				   size);
			return 0;
		}
		return 1;
	}
	if (upgrade_type >= WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH &&
	    upgrade_type <= WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH_ALL) {
		if (size != CFG_FLASH_SIZE) {
			printf_err("programmer image must be exactly 16MB (0x%X), got 0x%lX\n",
				   CFG_FLASH_SIZE, size);
			return 0;
		}
		return 1;
	}
	if (upgrade_type == WEBFAILSAFE_UPGRADE_TYPE_FIRMWARE) {
		if (size >= BB1002_COMBINED_HDR_SIZE &&
		    image[0] == 'C' && image[1] == 'I') {
			return parse_combined_image(image, size, &klen, &rlen);
		}
		if (parse_raw_split_image(image, size, &klen, &rlen))
			return 1;
		if (is_valid_raw_lzma(image, size)) {
			if (size > BB1002_KERNEL_SIZE) {
				printf_err("kernel image 0x%lX exceeds kernel partition 0x%X!\n",
					   size, BB1002_KERNEL_SIZE);
				return 0;
			}
			return 1;
		}
		if (is_valid_uimage(image, size)) {
			unsigned long ih_size = read_be32(image + 12);
			unsigned long plen = 0, rlen = 0;
			if (ih_size == 0 || 64 + ih_size > size) {
				printf_err("invalid uImage size!\n");
				return 0;
			}
			if (parse_uimage_rootfs(image, size, &plen, &rlen))
				return 1;
			if (size > BB1002_KERNEL_SIZE) {
				printf_err("uImage 0x%lX exceeds kernel partition 0x%X!\n",
					   size, BB1002_KERNEL_SIZE);
				return 0;
			}
			return 1;
		}
		printf_err("unrecognised firmware image header!\n");
		return 0;
	}
	return 0;
}

void HttpdHandler(void){
	int i;

	for(i = 0; i < UIP_CONNS; i++){
		uip_periodic(i);

		if(uip_len > 0){
			uip_arp_out();
			NetSendHttpd();
		}
	}

	if(++arptimer == 20){
		uip_arp_timer();
		arptimer = 0;
	}
}

// start http daemon
void HttpdStart(void){
	uip_init();
	httpd_init();
}

int do_http_upgrade(const ulong size, const int upgrade_type){
	char buf[224];
	flash_info_t *info = &flash_info[0];
	unsigned int sector_size = CFG_FLASH_SECTOR_SIZE;
	unsigned int backup_size = 0;
	unsigned long vsrc1 = 0, vdst1 = 0, vlen1 = 0;
	unsigned long vsrc2 = 0, vdst2 = 0, vlen2 = 0;
	ulong crc_src, crc_dst;
	int rc;

	(void)info;

	if(upgrade_type == WEBFAILSAFE_UPGRADE_TYPE_UBOOT){

		while(size > backup_size){
			backup_size += sector_size;
		}

		// Backup data from FLASH just before U-Boot image upgrade
		// if uploaded image size is not a multiple of FLASH erase sector size (by default 64 KB)
		if(size % sector_size != 0){
			printf("Backup: copying %d bytes of data from FLASH at address 0x%X to RAM at address 0x%X...\n",
					backup_size - size,
					CFG_FLASH_BASE + size,
					CONFIG_LOADADDR + size);

			sprintf(buf,
					"cp.b 0x%lX 0x%lX 0x%lX",
					CFG_FLASH_BASE + size,
					CONFIG_LOADADDR + size,
					backup_size - size);

			if(run_command(buf, 0) < 0){
				printf_err("couldn't backup FLASH data before U-Boot image upgrade!\n");
				return(-1);
			}
		}

		printf("\n\n****************************\n*     U-BOOT UPGRADING     *\n* DO NOT POWER OFF DEVICE! *\n****************************\n\n");
		sprintf(buf,
				"erase 0x%lX +0x%lX; cp.b 0x%lX 0x%lX 0x%lX",
				CFG_FLASH_BASE,
				backup_size,
				CONFIG_LOADADDR,
				CFG_FLASH_BASE,
				backup_size);
		vsrc1 = CONFIG_LOADADDR;
		vdst1 = CFG_FLASH_BASE;
		vlen1 = backup_size;

	} else if(upgrade_type == WEBFAILSAFE_UPGRADE_TYPE_FIRMWARE){
		unsigned char *image = (unsigned char *)CONFIG_LOADADDR;
		unsigned long klen = 0, rlen = 0, k_erase, r_erase;

		printf("\n\n****************************\n*    FIRMWARE UPGRADING    *\n* DO NOT POWER OFF DEVICE! *\n****************************\n\n");

		if (parse_combined_image(image, size, &klen, &rlen)) {
			k_erase = (klen + 0xFFFFUL) & ~0xFFFFUL;
			r_erase = (rlen + 0xFFFFUL) & ~0xFFFFUL;
			printf("Detected OpenWrt PB42 combined sysupgrade image: "
			       "kernel 0x%lX, rootfs 0x%lX\n", klen, rlen);
			sprintf(buf,
				"erase 0x%lX +0x%lX; cp.b 0x%lX 0x%lX 0x%lX; "
				"erase 0x%lX +0x%lX; cp.b 0x%lX 0x%lX 0x%lX",
				BB1002_FIRMWARE_BASE, k_erase,
				CONFIG_LOADADDR + BB1002_COMBINED_HDR_SIZE,
				BB1002_FIRMWARE_BASE, klen,
				BB1002_ROOTFS_BASE, r_erase,
				CONFIG_LOADADDR + BB1002_COMBINED_HDR_SIZE + klen,
				BB1002_ROOTFS_BASE, rlen);
			vsrc1 = CONFIG_LOADADDR + BB1002_COMBINED_HDR_SIZE;
			vdst1 = BB1002_FIRMWARE_BASE;
			vlen1 = klen;
			vsrc2 = CONFIG_LOADADDR + BB1002_COMBINED_HDR_SIZE + klen;
			vdst2 = BB1002_ROOTFS_BASE;
			vlen2 = rlen;
		} else if (parse_raw_split_image(image, size, &klen, &rlen)) {
			k_erase = (klen + 0xFFFFUL) & ~0xFFFFUL;
			r_erase = (rlen + 0xFFFFUL) & ~0xFFFFUL;
			printf("Detected raw split firmware image: kernel 0x%lX, rootfs 0x%lX\n",
			       klen, rlen);
			sprintf(buf,
				"erase 0x%lX +0x%lX; cp.b 0x%lX 0x%lX 0x%lX; "
				"erase 0x%lX +0x%lX; cp.b 0x%lX 0x%lX 0x%lX",
				BB1002_FIRMWARE_BASE, k_erase,
				CONFIG_LOADADDR, BB1002_FIRMWARE_BASE, klen,
				BB1002_ROOTFS_BASE, r_erase,
				CONFIG_LOADADDR + klen, BB1002_ROOTFS_BASE, rlen);
			vsrc1 = CONFIG_LOADADDR;
			vdst1 = BB1002_FIRMWARE_BASE;
			vlen1 = klen;
			vsrc2 = CONFIG_LOADADDR + klen;
			vdst2 = BB1002_ROOTFS_BASE;
			vlen2 = rlen;
		} else if (parse_uimage_rootfs(image, size, &klen, &rlen)) {
			k_erase = (klen + 0xFFFFUL) & ~0xFFFFUL;
			r_erase = (rlen + 0xFFFFUL) & ~0xFFFFUL;
			printf("Detected uImage + rootfs image: kernel 0x%lX, rootfs 0x%lX\n",
			       klen, rlen);
			sprintf(buf,
				"erase 0x%lX +0x%lX; cp.b 0x%lX 0x%lX 0x%lX; "
				"erase 0x%lX +0x%lX; cp.b 0x%lX 0x%lX 0x%lX",
				BB1002_FIRMWARE_BASE, k_erase,
				CONFIG_LOADADDR, BB1002_FIRMWARE_BASE, klen,
				BB1002_ROOTFS_BASE, r_erase,
				CONFIG_LOADADDR + klen, BB1002_ROOTFS_BASE, rlen);
			vsrc1 = CONFIG_LOADADDR;
			vdst1 = BB1002_FIRMWARE_BASE;
			vlen1 = klen;
			vsrc2 = CONFIG_LOADADDR + klen;
			vdst2 = BB1002_ROOTFS_BASE;
			vlen2 = rlen;
		} else if (is_valid_raw_lzma(image, size) ||
			   is_valid_uimage(image, size)) {
			if (size > BB1002_KERNEL_SIZE) {
				printf_err("kernel image 0x%lX exceeds kernel partition 0x%X!\n",
					   size, BB1002_KERNEL_SIZE);
				return(-1);
			}
			printf("Detected raw %s firmware image (%lu bytes)\n",
			       is_valid_uimage(image, size) ? "uImage" : "LZMA",
			       size);
			sprintf(buf,
				"erase 0x%lX +0x%lX; cp.b 0x%lX 0x%lX 0x%lX",
				WEBFAILSAFE_UPLOAD_KERNEL_ADDRESS,
				size,
				CONFIG_LOADADDR,
				WEBFAILSAFE_UPLOAD_KERNEL_ADDRESS,
				size);
			vsrc1 = CONFIG_LOADADDR;
			vdst1 = WEBFAILSAFE_UPLOAD_KERNEL_ADDRESS;
			vlen1 = size;
		} else {
			printf_err("unrecognised firmware image header!\n");
			printf("Expected an OpenWrt PB42 sysupgrade.bin, "
			       "a raw LZMA kernel, or an uImage.\n");
			return(-1);
		}

	} else if(upgrade_type == WEBFAILSAFE_UPGRADE_TYPE_RAWFW){
		unsigned long fwsz = BB1002_FIRMWARE_END - BB1002_FIRMWARE_BASE;
		printf("\n\n****************************\n*  RAW FIRMWARE UPGRADING  *\n* DO NOT POWER OFF DEVICE! *\n****************************\n\n");
		sprintf(buf,
				"erase 0x%lX +0x%lX; cp.b 0x%lX 0x%lX 0x%lX",
				BB1002_FIRMWARE_BASE, fwsz,
				CONFIG_LOADADDR, BB1002_FIRMWARE_BASE, size);
		vsrc1 = CONFIG_LOADADDR;
		vdst1 = BB1002_FIRMWARE_BASE;
		vlen1 = size;

	} else if(upgrade_type >= WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH &&
		  upgrade_type <= WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH_ALL){
		/*
		 * Auto-trim the uploaded programmer image: NEVER write the
		 * bootloader region 0x000000-0x03ffff from an arbitrary
		 * full-flash image. Bootloader updates must go through the
		 * validated UBOOT upgrade path instead.
		 */
		unsigned long start = BB1002_UBOOT_OFFSET + BB1002_UBOOT_SIZE;
		unsigned long end = CFG_FLASH_SIZE;
		if (upgrade_type == WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH ||
		    upgrade_type == WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH_FIS) {
			end = 0xFE0000;
		} else if (upgrade_type == WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH_ALL) {
			start = 0;
			end = CFG_FLASH_SIZE;
		}
		printf("\n\n****************************\n* PROGRAMMER IMAGE UPGRADE *\n");
		if (start == 0)
			printf("* FULL 16MB OVERWRITE (including Bootloader!) *\n");
		else
			printf("* Bootloader region auto-trimmed (preserved) *\n");
		printf("****************************\n\n");
		sprintf(buf,
				"erase 0x%lX +0x%lX; cp.b 0x%lX 0x%lX 0x%lX",
				CFG_FLASH_BASE + start, end - start,
				CONFIG_LOADADDR + start,
				CFG_FLASH_BASE + start, end - start);
		vsrc1 = CONFIG_LOADADDR + start;
		vdst1 = CFG_FLASH_BASE + start;
		vlen1 = end - start;

	} else if(upgrade_type == WEBFAILSAFE_UPGRADE_TYPE_ART){

		// TODO: add option to change ART partition offset,
		// for those who want to use OFW on router with replaced/bigger FLASH
		printf("\n\n****************************\n*      ART  UPGRADING      *\n* DO NOT POWER OFF DEVICE! *\n****************************\n\n");
#if defined(WEBFAILSAFE_UPLOAD_ART_ADDRESS)
		sprintf(buf,
				"erase 0x%lX +0x%lX; cp.b 0x%lX 0x%lX 0x%lX",
				WEBFAILSAFE_UPLOAD_ART_ADDRESS,
				WEBFAILSAFE_UPLOAD_ART_SIZE_IN_BYTES,
				CONFIG_LOADADDR,
				WEBFAILSAFE_UPLOAD_ART_ADDRESS,
				WEBFAILSAFE_UPLOAD_ART_SIZE_IN_BYTES);
#else
		sprintf(buf,
				"erase 0x%lX +0x%lX; cp.b 0x%lX 0x%lX 0x%lX",
				CFG_FLASH_BASE + (info->size - WEBFAILSAFE_UPLOAD_ART_SIZE_IN_BYTES),
				WEBFAILSAFE_UPLOAD_ART_SIZE_IN_BYTES,
				CONFIG_LOADADDR,
				CFG_FLASH_BASE + (info->size - WEBFAILSAFE_UPLOAD_ART_SIZE_IN_BYTES),
				WEBFAILSAFE_UPLOAD_ART_SIZE_IN_BYTES);
#endif

	} else {
		return(-1);
	}

	printf("Executing: %s\n\n", buf);
	rc = run_command(buf, 0);
	if (rc < 0) {
		printf_err("Flash command failed (rc=%d)!\n", rc);
		return(-1);
	}

	if (vlen1) {
		crc_src = crc32(0, (const unsigned char *)vsrc1, (uint)vlen1);
		crc_dst = crc32(0, (const unsigned char *)vdst1, (uint)vlen1);
		if (crc_src != crc_dst) {
			printf_err("Flash verify failed: 0x%lX..0x%lX CRC %08lX != %08lX\n",
				   vdst1, vdst1 + vlen1 - 1, crc_dst, crc_src);
			return(-1);
		}
		printf("Verify OK: 0x%lX..0x%lX CRC32=%08lX\n",
		       vdst1, vdst1 + vlen1 - 1, crc_src);
	}
	if (vlen2) {
		crc_src = crc32(0, (const unsigned char *)vsrc2, (uint)vlen2);
		crc_dst = crc32(0, (const unsigned char *)vdst2, (uint)vlen2);
		if (crc_src != crc_dst) {
			printf_err("Flash verify failed: 0x%lX..0x%lX CRC %08lX != %08lX\n",
				   vdst2, vdst2 + vlen2 - 1, crc_dst, crc_src);
			return(-1);
		}
		printf("Verify OK: 0x%lX..0x%lX CRC32=%08lX\n",
		       vdst2, vdst2 + vlen2 - 1, crc_src);
	}
	return(0);
}

// info about current progress of failsafe mode
int do_http_progress(const int state){
	unsigned char i = 0;

	/* toggle LED's here */
	switch(state){
		case WEBFAILSAFE_PROGRESS_START:

			// blink LED fast 10 times
			for(i = 0; i < 10; ++i){
				all_led_on();
				milisecdelay(25);
				all_led_off();
				milisecdelay(25);
			}

			printf("HTTP server is ready!\n\n");
			break;

		case WEBFAILSAFE_PROGRESS_TIMEOUT:
			//printf("Waiting for request...\n");
			break;

		case WEBFAILSAFE_PROGRESS_UPLOAD_READY:
			printf("HTTP upload is done! Upgrading...\n");
			break;

		case WEBFAILSAFE_PROGRESS_UPGRADE_READY:
			printf("HTTP ugrade is done! Rebooting...\n\n");
			break;

		case WEBFAILSAFE_PROGRESS_UPGRADE_FAILED:
			printf_err("HTTP ugrade failed!\n\n");

			// blink LED fast for 4 sec
			for(i = 0; i < 80; ++i){
				all_led_on();
				milisecdelay(25);
				all_led_off();
				milisecdelay(25);
			}

			// wait 1 sec
			milisecdelay(1000);

			break;
	}

	return(0);
}
#endif /* CONFIG_CMD_HTTPD */
