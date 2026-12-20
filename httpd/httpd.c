#include "uip.h"
#include "httpd.h"
#include "fs.h"
#include "fsdata.h"
#include <environment.h>

DECLARE_GLOBAL_DATA_PTR;

#define STATE_NONE				0		// empty state (waiting for request...)
#define STATE_FILE_REQUEST		1		// remote host sent GET request
#define STATE_UPLOAD_REQUEST	2		// remote host sent POST request
#define STATE_BACKUP_HDR		3		// sending full-flash HTTP header
#define STATE_BACKUP_DATA		4		// streaming full-flash contents
#define STATE_FORM_REQUEST		5		// small urlencoded POST body

#define POST_ACTION_UPLOAD		0
#define POST_ACTION_ENVSAVE		1
#define POST_ACTION_ENVRESET		2
#define UPLOAD_MODE_AUTO		0xff
#define HTTPD_FORM_MAX			4096

// ASCII characters
#define ISO_G					0x47	// GET
#define ISO_E					0x45
#define ISO_T					0x54
#define ISO_P					0x50	// POST
#define ISO_O					0x4f
#define ISO_S					0x53
#define ISO_T					0x54
#define ISO_slash				0x2f	// control and other characters
#define ISO_space				0x20
#define ISO_nl					0x0a
#define ISO_cr					0x0d
#define ISO_tab					0x09

// we use this so that we can do without the ctype library
#define is_digit(c)				((c) >= '0' && (c) <= '9')

// debug
//#define DEBUG_UIP

// html files
extern const struct fsdata_file file_404_html;
extern const struct fsdata_file file_upgrading_html;
extern const struct fsdata_file file_fail_html;

extern int webfailsafe_ready_for_upgrade;
extern int webfailsafe_upgrade_type;
extern ulong NetBootFileXferSize;
extern unsigned char *webfailsafe_data_pointer;
extern int bb1002_get_status_text(char *buf, int max);
extern int httpd_validate_firmware(unsigned long size, int upgrade_type);
extern void bb1002_md5(const unsigned char *data, unsigned long len,
		       unsigned char digest[16]);
extern uchar (*env_get_char)(int);
extern char version_string[];

extern flash_info_t flash_info[];

// http app state
struct httpd_state *hs;

static int webfailsafe_post_done = 0;
static int webfailsafe_upload_failed = 0;
static int data_start_found = 0;

static unsigned char post_packet_counter = 0;

static char status_body[2048];
static char status_resp[2304];
static char backup_hdr[256];
static char page_resp[4096];
static char form_body[HTTPD_FORM_MAX + 1];
static char env_body[6144];
static char env_resp[6500];
static char dyn_body[4096];
static char index_resp[4600];
static char about_resp[3600];
static char upload_filename[64];
static int webfailsafe_uploaded_pending = 0;
static int webfailsafe_upgrade_on_ack = 0;
ulong bb1002_reboot_at = 0;
ulong bb1002_upgrade_at = 0;
int bb1002_autoreboot = 1;

static void httpd_state_reset(void);
static void httpd_process_form(void);
static void httpd_finish_upload(void);
static void httpd_send_response(u8_t *ptr, int len);
static void httpd_send_redirect(const char *loc);

// 0x0D -> CR 0x0A -> LF
static char eol[3] = { 0x0d, 0x0a, 0x00 };
static char eol2[5] = { 0x0d, 0x0a, 0x0d, 0x0a, 0x00 };

static char *boundary_value;
int bb1002_backup_stream_active = 0;

static const char *httpd_upgrade_type_name(int upg)
{
	switch (upg) {
	case WEBFAILSAFE_UPGRADE_TYPE_UBOOT:
		return "Bootloader";
	case WEBFAILSAFE_UPGRADE_TYPE_RAWFW:
		return "通用固件(原样写入固件区)";
	case WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH:
		return "编程器固件(保留Bootloader/FIS/ENV)";
	case WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH_BOOT:
		return "编程器固件(保留Bootloader,覆盖FIS/ENV)";
	case WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH_FIS:
		return "编程器固件(保留Bootloader/FIS/ENV)";
	case WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH_ALL:
		return "编程器固件(完全覆盖含Bootloader)";
	default:
		return "固件";
	}
}

// print downloading progress
static void httpd_download_progress(void){
	if(post_packet_counter == 39){
		puts("\n         ");
		post_packet_counter = 0;
	}

	puts("#");
	post_packet_counter++;
}

// Build dynamic status response
static int httpd_build_status_response(void){
	int len = bb1002_get_status_text(status_body, sizeof(status_body));
	int hlen = sprintf(status_resp,
		"HTTP/1.0 200 OK\r\n"
		"Server: uIP/BB1002\r\n"
		"Content-Type: text/plain; charset=utf-8\r\n"
		"Cache-Control: no-store\r\n"
		"Content-Length: %d\r\n"
		"Connection: close\r\n\r\n", len);
	memcpy(status_resp + hlen, status_body, len);
	return hlen + len;
}

static int httpd_build_backup_header(const char *filename,
				      unsigned long size){
	return sprintf(backup_hdr,
		"HTTP/1.0 200 OK\r\n"
		"Server: uIP/BB1002\r\n"
		"Content-Type: application/octet-stream\r\n"
		"Content-Disposition: attachment; filename=\"%s\"\r\n"
		"Content-Length: %lu\r\n"
		"Connection: close\r\n\r\n",
		filename, size);
}

static int httpd_build_upload_confirm_page(const char *type_name,
					    const char *filename,
					    unsigned long size,
					    const char *md5hex){
	return sprintf(page_resp,
		"HTTP/1.0 200 OK\r\n"
		"Server: uIP/BB1002\r\n"
		"Content-Type: text/html; charset=UTF-8\r\n"
		"Connection: close\r\n\r\n"
		"<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
		"<title>Breed Web 恢复控制台</title>"
		"<link rel=\"stylesheet\" href=\"/style.css\" type=\"text/css\" /></head><body>"
		"<div id=\"container\"><div id=\"breed_console\">Breed Web 恢复控制台</div>"
		"<div id=\"upgrade_confirm\"><h2>更新确认</h2><div id=\"upgrade_list\">"
		"<p class=\"prompt\">文件已上传，请确认下方列出的信息</p>"
		"<table class=\"file_info\" id=\"confirm_fw\">"
		"<tr><td class=\"th\">类型</td><td>%s</td></tr>"
		"<tr class=\"g\"><td class=\"th\">文件名</td><td>%s</td></tr>"
		"<tr><td class=\"th\">大小</td><td>%lu 字节</td></tr>"
		"<tr class=\"g ed\"><td class=\"th\">MD5 校验</td><td>%s</td></tr>"
		"</table><div class=\"operate\">"
		"<button type=\"button\" onclick=\"location='/upgrading.html'\">更新</button>"
		"</div></div></div><div class=\"clearfloat\"> </div></div></body></html>",
		type_name, filename, size, md5hex);
}

static char env_key_tmp[64];
static char env_val_tmp[2048];

static void httpd_send_response(u8_t *ptr, int len)
{
	httpd_state_reset();
	hs->state = STATE_FILE_REQUEST;
	hs->dataptr = ptr;
	hs->upload = len;
	uip_send(hs->dataptr,
		(hs->upload > uip_mss() ? uip_mss() : hs->upload));
}

static void httpd_send_redirect(const char *loc)
{
	int len = sprintf(page_resp,
		"HTTP/1.0 302 Found\r\n"
		"Location: %s\r\n"
		"Content-Length: 0\r\n"
		"Connection: close\r\n\r\n", loc);
	httpd_send_response((u8_t *)page_resp, len);
}

static int httpd_get_content_length(const char *buf, unsigned int *out)
{
	const char *p = strstr(buf, "Content-Length:");
	unsigned int v = 0;
	int digits = 0;

	if (!p)
		return 0;
	p += sizeof("Content-Length:") - 1;
	while (*p == ' ' || *p == '\t')
		p++;
	while (*p >= '0' && *p <= '9') {
		v = v * 10 + (unsigned int)(*p - '0');
		if (v > 0x02000000U)
			return 0;
		p++;
		digits++;
	}
	if (!digits)
		return 0;
	*out = v;
	return 1;
}

static int httpd_query_get(const char *q, const char *key, char *out, int outmax)
{
	int klen = strlen(key);

	while (q && *q) {
		const char *end = strchr(q, '&');
		int seglen = end ? (int)(end - q) : (int)strlen(q);

		if (seglen > klen && !strncmp(q, key, klen) && q[klen] == '=') {
			int n = seglen - klen - 1;
			if (n >= outmax)
				n = outmax - 1;
			memcpy(out, q + klen + 1, n);
			out[n] = 0;
			return 1;
		}
		if (!end)
			break;
		q = end + 1;
	}
	return 0;
}

static void httpd_parse_target(const char *src, char *path, int plen,
			       char *query, int qlen)
{
	int n = 0;

	path[0] = 0;
	query[0] = 0;
	while (*src && *src != ' ' && *src != '\t' && *src != '\r' && *src != '\n') {
		if (*src == '?') {
			src++;
			break;
		}
		if (n < plen - 1)
			path[n++] = *src;
		src++;
	}
	path[n] = 0;
	n = 0;
	while (*src && *src != ' ' && *src != '\t' && *src != '\r' && *src != '\n') {
		if (n < qlen - 1)
			query[n++] = *src;
		src++;
	}
	query[n] = 0;
}

static void httpd_apply_post_action(struct httpd_state *st,
				    const char *path, const char *query)
{
	char val[40];

	st->post_action = POST_ACTION_UPLOAD;
	st->upload_mode = UPLOAD_MODE_AUTO;
	st->autoreboot = 1;
	if (!strcmp(path, "/envsave.html")) {
		st->post_action = POST_ACTION_ENVSAVE;
		return;
	}
	if (!strcmp(path, "/envreset.html")) {
		st->post_action = POST_ACTION_ENVRESET;
		return;
	}
	if (!strcmp(path, "/upload.html")) {
		if (httpd_query_get(query, "mode", val, sizeof(val))) {
			if (!strcmp(val, "firmware") || !strcmp(val, "auto"))
				st->upload_mode = WEBFAILSAFE_UPGRADE_TYPE_FIRMWARE;
			else if (!strcmp(val, "uboot"))
				st->upload_mode = WEBFAILSAFE_UPGRADE_TYPE_UBOOT;
			else if (!strcmp(val, "rawfw"))
				st->upload_mode = WEBFAILSAFE_UPGRADE_TYPE_RAWFW;
			else if (!strcmp(val, "fullflash"))
				st->upload_mode = WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH;
			else if (!strcmp(val, "fullflash_boot"))
				st->upload_mode = WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH_BOOT;
			else if (!strcmp(val, "fullflash_fis"))
				st->upload_mode = WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH;
			else if (!strcmp(val, "fullflash_all"))
				st->upload_mode = WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH_ALL;
		}
		if (httpd_query_get(query, "reboot", val, sizeof(val)) &&
		    !strcmp(val, "0"))
			st->autoreboot = 0;
	}
}

static int httpd_hexval(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static int httpd_url_decode(const char *src, char *dst, int max)
{
	int n = 0;
	unsigned char c;

	while (*src) {
		if (*src == '+') {
			c = ' ';
			src++;
		} else if (*src == '%' && src[1] && src[2]) {
			int hi = httpd_hexval(src[1]);
			int lo = httpd_hexval(src[2]);
			if (hi < 0 || lo < 0)
				return -1;
			c = (unsigned char)((hi << 4) | lo);
			src += 3;
		} else {
			c = (unsigned char)*src++;
		}
		if (n >= max - 1)
			return -1;
		dst[n++] = (char)c;
	}
	dst[n] = 0;
	return n;
}

/*
 * Format used by envedit.js: name=value|name=value|
 * Backslash escapes '\\' and '|'.
 */
static int env_walk_next(char **pp, char *key, int keymax,
			 char *val, int valmax)
{
	char *p = *pp;
	int k = 0, v = 0, c;

	while (*p == '|')
		p++;
	if (!*p) {
		*pp = p;
		return 0;
	}
	while (*p) {
		if (*p == '\\' && p[1]) {
			p++;
			c = (unsigned char)*p++;
		} else if (*p == '|' || *p == '=') {
			break;
		} else {
			c = (unsigned char)*p++;
		}
		if (k >= keymax - 1)
			return -1;
		key[k++] = (char)c;
	}
	key[k] = 0;
	if (*p == '=') {
		p++;
		while (*p) {
			if (*p == '\\' && p[1]) {
				p++;
				c = (unsigned char)*p++;
			} else if (*p == '|') {
				break;
			} else {
				c = (unsigned char)*p++;
			}
			if (v >= valmax - 1)
				return -1;
			val[v++] = (char)c;
		}
	}
	val[v] = 0;
	if (*p == '|')
		p++;
	*pp = p;
	return 1;
}

static int env_key_ok(const char *k)
{
	if (!k || !k[0])
		return 0;
	for (; *k; k++) {
		char c = *k;
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')
			continue;
		return 0;
	}
	return 1;
}

static int env_validate_data(const char *data)
{
	char *p = (char *)data;
	int count = 0, total = 0;

	if (!data[0])
		return 0;
	while (*p) {
		char *v;
		int rc = env_walk_next(&p, env_key_tmp, sizeof(env_key_tmp),
				       env_val_tmp, sizeof(env_val_tmp));
		if (rc <= 0)
			return 0;
		if (!env_key_ok(env_key_tmp))
			return 0;
		for (v = env_val_tmp; *v; v++) {
			if ((unsigned char)*v < 0x20 || (unsigned char)*v == 0x7f)
				return 0;
		}
		count++;
		total += strlen(env_key_tmp) + strlen(env_val_tmp) + 2;
		if (count > 64 || total >= ENV_SIZE - 16)
			return 0;
	}
	return count > 0;
}

static int env_data_has_key(const char *data, const char *key)
{
	char *p = (char *)data;
	while (*p) {
		int rc = env_walk_next(&p, env_key_tmp, sizeof(env_key_tmp),
				       env_val_tmp, sizeof(env_val_tmp));
		if (rc <= 0)
			return 0;
		if (!strcmp(env_key_tmp, key))
			return 1;
	}
	return 0;
}

static void env_prune_unlisted(const char *data)
{
	int i = 0;

	while (env_get_char(i) != '\0') {
		char name[64];
		int j = 0, c, idx = i;

		while ((c = env_get_char(idx)) != '\0' && c != '=') {
			if (j < 63)
				name[j++] = (char)c;
			idx++;
		}
		name[j] = 0;
		while (env_get_char(idx) != '\0')
			idx++;
		if (!env_data_has_key(data, name)) {
			setenv(name, NULL);
			/* Deleting shifts the next entry to the same index. */
		} else {
			i = idx + 1;
		}
	}
}

static void env_apply_data(const char *data)
{
	char *p = (char *)data;
	while (*p) {
		if (env_walk_next(&p, env_key_tmp, sizeof(env_key_tmp),
				  env_val_tmp, sizeof(env_val_tmp)) <= 0)
			break;
		setenv(env_key_tmp, env_val_tmp);
	}
}

static void httpd_finish_upload(void)
{
	struct fs_file fsfile;

	printf("\n\n");

	// end of post upload
	webfailsafe_post_done = 1;
	webfailsafe_upgrade_on_ack = 0;
	NetBootFileXferSize = (ulong)hs->upload_total;

	if (!webfailsafe_upload_failed) {
		if (!httpd_validate_firmware(NetBootFileXferSize,
					     webfailsafe_upgrade_type)) {
			webfailsafe_upload_failed = 1;
		}
	}

	if (!webfailsafe_upload_failed) {
		unsigned char digest[16];
		char md5hex[33];
		static const char hexc[] = "0123456789abcdef";
		int k, len;

		bb1002_md5((const unsigned char *)CONFIG_LOADADDR,
			   NetBootFileXferSize, digest);
		for (k = 0; k < 16; k++) {
			md5hex[k * 2] = hexc[digest[k] >> 4];
			md5hex[k * 2 + 1] = hexc[digest[k] & 0x0f];
		}
		md5hex[32] = 0;

		len = httpd_build_upload_confirm_page(
			httpd_upgrade_type_name(webfailsafe_upgrade_type),
			upload_filename, NetBootFileXferSize, md5hex);
		webfailsafe_uploaded_pending = 1;
		httpd_state_reset();
		hs->state = STATE_FILE_REQUEST;
		hs->dataptr = (u8_t *)page_resp;
		hs->upload = len;
		uip_send(hs->dataptr,
			(hs->upload > uip_mss() ? uip_mss() : hs->upload));
	} else {
		webfailsafe_uploaded_pending = 0;
		fs_open(file_fail_html.name, &fsfile);
		httpd_state_reset();
		hs->state = STATE_FILE_REQUEST;
		hs->dataptr = (u8_t *)fsfile.data;
		hs->upload = fsfile.len;
		uip_send(hs->dataptr,
			(hs->upload > uip_mss() ? uip_mss() : hs->upload));
	}
}

static void httpd_process_form(void)
{
	int action = hs->post_action;
	int err = 0;

	form_body[hs->upload] = 0;
	if (action == POST_ACTION_ENVRESET) {
		if (run_command("erase 0xbfff0000 +0x10000", 0) < 0) {
			err = 1;
		} else {
			bb1002_reboot_at = get_timer(0) + CFG_HZ * 2;
			httpd_send_redirect("/rebooting.html");
			return;
		}
	} else if (action == POST_ACTION_ENVSAVE) {
		unsigned int len = strlen(form_body);
		if (len >= 5 && !strncmp(form_body, "data=", 5)) {
			if (httpd_url_decode(form_body + 5, form_body,
					     sizeof(form_body)) < 0)
				err = 1;
		} else {
			err = 1;
		}
		if (!err) {
			if (!env_validate_data(form_body)) {
				err = 1;
			} else {
				env_prune_unlisted(form_body);
				env_apply_data(form_body);
				if (saveenv() != 0)
					err = 1;
				else {
					httpd_send_redirect("/env.html?saved=1");
					return;
				}
			}
		}
	} else {
		err = 1;
	}
	printf_err(err ? "Web form action failed!\n" : "");
	httpd_send_redirect("/env.html?err=1");
}

static int httpd_wrap_html_response(char *dest, int destmax, int blen)
{
	int hlen = sprintf(dest,
		"HTTP/1.0 200 OK\r\n"
		"Server: uIP/BB1002\r\n"
		"Content-Type: text/html; charset=UTF-8\r\n"
		"Cache-Control: no-store\r\n"
		"Content-Length: %d\r\n"
		"Connection: close\r\n\r\n", blen);
	if (hlen <= 0 || hlen + blen >= destmax)
		return 0;
	memcpy(dest + hlen, dyn_body, blen);
	return hlen + blen;
}

static int httpd_build_index_response(void)
{
	int blen = sprintf(dyn_body,
		"<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
		"<title>Breed Web 恢复控制台</title>"
		"<link rel=\"stylesheet\" href=\"/style.css\" type=\"text/css\" /></head><body>"
		"<div id=\"container\"><div id=\"breed_console\">Breed Web 恢复控制台</div>"
		"<div id=\"nav\"><ul id=\"navbar\">"
		"<li class=\"current_nav\">系统信息</li>"
		"<li><a href=\"/upgrade.html\">固件更新</a></li>"
		"<li><a href=\"/backup.html\">固件备份</a></li>"
		"<li><a href=\"/reboot.html\">重启</a></li>"
		"<li><a href=\"/env.html\">环境变量</a></li>"
		"<li><a href=\"/reset.html\">恢复出厂</a></li>"
		"<li><a href=\"/diag.html\">系统诊断</a></li>"
		"<li><a href=\"/about.html\">关于</a></li></ul></div>"
		"<div id=\"page\"><table class=\"system_info\">"
		"<tr><td class=\"th\">CPU</td><td>Atheros AR7161 rev 2 (MIPS 24K) @ 680MHz</td></tr>"
		"<tr class=\"g\"><td class=\"th\">内存</td><td>%luMB DDR</td></tr>"
		"<tr><td class=\"th\">Flash</td><td>Spansion S25FL128S @ 20MHz (%luMB)</td></tr>"
		"<tr class=\"g\"><td class=\"th\">以太网</td><td>Vitesse VSC8601 Rev.B (千兆 RGMII)</td></tr>"
		"<tr><td class=\"th\">时钟频率</td><td>680MHz / 340MHz / 170MHz</td></tr>"
		"<tr class=\"g\"><td class=\"th\">编译日期</td><td>%s %s</td></tr>"
		"<tr class=\"ed\"><td class=\"th\">版本</td><td>%s</td></tr>"
		"</table></div><div class=\"clearfloat\"> </div></div></body></html>",
		(unsigned long)(gd->ram_size >> 20),
		(unsigned long)(flash_info[0].size >> 20),
		__DATE__, __TIME__, version_string);
	if (blen <= 0 || blen >= (int)sizeof(dyn_body))
		return 0;
	return httpd_wrap_html_response(index_resp, (int)sizeof(index_resp), blen);
}

static int httpd_build_about_response(void)
{
	int blen = sprintf(dyn_body,
		"<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
		"<title>Breed Web 恢复控制台</title>"
		"<link rel=\"stylesheet\" href=\"/style.css\" type=\"text/css\" /></head><body>"
		"<div id=\"container\"><div id=\"breed_console\">Breed Web 恢复控制台</div>"
		"<div id=\"nav\"><ul id=\"navbar\">"
		"<li><a href=\"/\">系统信息</a></li>"
		"<li><a href=\"/upgrade.html\">固件更新</a></li>"
		"<li><a href=\"/backup.html\">固件备份</a></li>"
		"<li><a href=\"/reboot.html\">重启</a></li>"
		"<li><a href=\"/env.html\">环境变量</a></li>"
		"<li><a href=\"/reset.html\">恢复出厂</a></li>"
		"<li><a href=\"/diag.html\">系统诊断</a></li>"
		"<li class=\"current_nav\">关于</li></ul></div>"
		"<div id=\"page\"><div id=\"about\">"
		"Breed Web 恢复控制台<br />"
		"AirMobi BB1002 / AR7161 rev 2 / 16MB SPI NOR<br />"
		"U-Boot 1.1.4 (BB1002 U-Boot Recovery)<br />"
		"版本: %s<br />编译时间: %s %s<br /><br />"
		"Breed 原版作者: hackpascal<br />"
		"更新：<a href=\"http://breed.hackpascal.net/\">http://breed.hackpascal.net/</a><br />"
		"诊断：<a href=\"/diag.html\">系统诊断</a> | "
		"<a href=\"/status.txt\" target=\"_blank\">/status.txt</a><br /><br />"
		"<div id=\"breed_copyright\">本页面仅用于 AirMobi BB1002 固件恢复与维护</div>"
		"</div></div><div class=\"clearfloat\"> </div></div></body></html>",
		version_string, __DATE__, __TIME__);
	if (blen <= 0 || blen >= (int)sizeof(dyn_body))
		return 0;
	return httpd_wrap_html_response(about_resp, (int)sizeof(about_resp), blen);
}

static int httpd_build_env_text_response(void)
{
	int i = 0, nxt, k, blen = 0, hlen;

	while (env_get_char(i) != '\0') {
		for (nxt = i; env_get_char(nxt) != '\0'; ++nxt)
			;
		if (blen + (nxt - i) + 1 >= (int)sizeof(env_body))
			break;
		for (k = i; k < nxt; ++k)
			env_body[blen++] = (char)env_get_char(k);
		env_body[blen++] = '\n';
		i = nxt + 1;
	}
	env_body[blen] = 0;
	hlen = sprintf(env_resp,
		"HTTP/1.0 200 OK\r\n"
		"Server: uIP/BB1002\r\n"
		"Content-Type: text/plain; charset=utf-8\r\n"
		"Cache-Control: no-store\r\n"
		"Content-Length: %d\r\n"
		"Connection: close\r\n\r\n", blen);
	memcpy(env_resp + hlen, env_body, blen);
	return hlen + blen;
}

// http server init
void httpd_init(void){
	fs_init();
	webfailsafe_post_done = 0;
	webfailsafe_upload_failed = 0;
	webfailsafe_uploaded_pending = 0;
	webfailsafe_upgrade_on_ack = 0;
	bb1002_reboot_at = 0;
	bb1002_upgrade_at = 0;
	bb1002_backup_stream_active = 0;
	bb1002_autoreboot = 1;
	uip_listen(HTONS(80));
}

// reset app state
static void httpd_state_reset(void){
	hs->state = STATE_NONE;
	hs->count = 0;
	hs->dataptr = 0;
	hs->upload = 0;
	hs->upload_total = 0;
	hs->flash_base = 0;
	hs->post_action = POST_ACTION_UPLOAD;
	hs->upload_mode = UPLOAD_MODE_AUTO;
	hs->autoreboot = 1;

	data_start_found = 0;
	post_packet_counter = 0;

	if(boundary_value){
		free(boundary_value);
		boundary_value = NULL;
	}
}

// find and get first chunk of data
static int httpd_findandstore_firstchunk(void){
	char *start = NULL;
	char *end = NULL;
	flash_info_t *info = &flash_info[0];

	if(!boundary_value){
		return(0);
	}

	// chek if we have data in packet
	start = (char *)strstr((char *)uip_appdata, (char *)boundary_value);

	if(start){

		// ok, we have data in this packet!
		// find upgrade type

		webfailsafe_uploaded_pending = 0;
		upload_filename[0] = 0;

		if (hs->upload_mode != UPLOAD_MODE_AUTO) {
			webfailsafe_upgrade_type = hs->upload_mode;
			printf("Upgrade type: mode %d\n", webfailsafe_upgrade_type);
		} else if (strstr((char *)start, "name=\"firmware\"")) {
			printf("Upgrade type: firmware\n");
			webfailsafe_upgrade_type = WEBFAILSAFE_UPGRADE_TYPE_FIRMWARE;
		} else if (strstr((char *)start, "name=\"uboot\"")) {
			webfailsafe_upgrade_type = WEBFAILSAFE_UPGRADE_TYPE_UBOOT;
			printf("Upgrade type: U-Boot\n");
		} else if (strstr((char *)start, "name=\"rawfw\"")) {
			webfailsafe_upgrade_type = WEBFAILSAFE_UPGRADE_TYPE_RAWFW;
			printf("Upgrade type: raw firmware\n");
		} else if (strstr((char *)start, "name=\"fullflash_n\"")) {
			webfailsafe_upgrade_type = WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH_ALL;
			printf("Upgrade type: fullflash all\n");
		} else if (strstr((char *)start, "name=\"fullflash_b\"")) {
			webfailsafe_upgrade_type = WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH_BOOT;
			printf("Upgrade type: fullflash keep boot\n");
		} else if (strstr((char *)start, "name=\"fullflash_f\"")) {
			webfailsafe_upgrade_type = WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH_FIS;
			printf("Upgrade type: fullflash keep fis\n");
		} else if (strstr((char *)start, "name=\"fullflash\"")) {
			webfailsafe_upgrade_type = WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH;
			printf("Upgrade type: fullflash keep boot+fis\n");
		} else if (strstr((char *)start, "name=\"art\"")) {
			printf_err("ART upgrade is not allowed on this board!\n");
			webfailsafe_upload_failed = 1;
		} else {
			printf_err("input name not found!\n");
			return(0);
		}

		{
			char *fn = (char *)strstr((char *)start, "filename=\"");
			if(fn){
				int j = 0;
				fn += 10;
				while(*fn && *fn != '"' && j < (int)sizeof(upload_filename) - 1){
					char c = *fn++;
					if((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
					   (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'){
						upload_filename[j++] = c;
					} else {
						upload_filename[j++] = '_';
					}
				}
				upload_filename[j] = 0;
			}
			if(!upload_filename[0]){
				const char *dn = "firmware.bin";
				if (webfailsafe_upgrade_type == WEBFAILSAFE_UPGRADE_TYPE_UBOOT)
					dn = "uboot.bin";
				else if (webfailsafe_upgrade_type == WEBFAILSAFE_UPGRADE_TYPE_RAWFW)
					dn = "rawfw.bin";
				else if (webfailsafe_upgrade_type >= WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH)
					dn = "fullflash.bin";
				strcpy(upload_filename, dn);
			}
		}

		end = NULL;

		// find start position of the data!
		end = (char *)strstr((char *)start, eol2);

		if(end){

			if((end - (char *)uip_appdata) < uip_len){

				// move pointer over CR LF CR LF
				end += 4;

				// how much data we expect?
				// last part (magic value 6): [CR][LF](boundary length)[-][-][CR][LF]
				hs->upload_total = hs->upload_total - (int)(end - start) - strlen(boundary_value) - 6;

				printf("Upload file size: %d bytes\n", hs->upload_total);

				// We need to check if file which we are going to download
				// has correct size (for every type of upgrade)

				if (webfailsafe_upgrade_type == WEBFAILSAFE_UPGRADE_TYPE_UBOOT &&
				    hs->upload_total > CONFIG_MAX_UBOOT_SIZE) {
					printf_err("file too big!\n");
					webfailsafe_upload_failed = 1;
				} else if (webfailsafe_upgrade_type >= WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH &&
					   webfailsafe_upgrade_type <= WEBFAILSAFE_UPGRADE_TYPE_FULLFLASH_ALL) {
					if (hs->upload_total != info->size) {
						printf_err("programmer image must be exactly %lu bytes!\n",
							   (unsigned long)info->size);
						webfailsafe_upload_failed = 1;
					}
				} else if (webfailsafe_upgrade_type == WEBFAILSAFE_UPGRADE_TYPE_RAWFW ||
					   webfailsafe_upgrade_type == WEBFAILSAFE_UPGRADE_TYPE_FIRMWARE) {
					if (hs->upload_total > (info->size - WEBFAILSAFE_UPLOAD_LIMITED_AREA_IN_BYTES)) {
						printf_err("file too big!\n");
						webfailsafe_upload_failed = 1;
					}
				}

				printf("Loading: ");

				// how much data we are storing now?
				hs->upload = (unsigned int)(uip_len - (end - (char *)uip_appdata));

				memcpy((void *)webfailsafe_data_pointer, (void *)end, hs->upload);
				webfailsafe_data_pointer += hs->upload;

				httpd_download_progress();

				return(1);

			}

		} else {
			printf_err("couldn't find start of data!\n");
		}

	}

	return(0);
}

// called for http server app
void httpd_appcall(void){
	struct fs_file fsfile;
	unsigned int i;

	switch(uip_conn->lport){

		case HTONS(80):

			// app state
			hs = (struct httpd_state *)(uip_conn->appstate);

			// closed connection
			if(uip_closed()){
				httpd_state_reset();
				uip_close();
				return;
			}

			// aborted connection or time out occured
			if(uip_aborted() || uip_timedout()){
				httpd_state_reset();
				uip_abort();
				return;
			}

			if (uip_newdata() || uip_acked() || uip_rexmit())
				hs->count = 0;

			// if we are pooled
			if(uip_poll()){
				unsigned int limit =
					(hs->state == STATE_BACKUP_HDR ||
					 hs->state == STATE_BACKUP_DATA) ? 3000 : 100;
				if(hs->count++ >= limit){
					httpd_state_reset();
					uip_abort();
				}
				return;
			}

			// new connection
			if(uip_connected()){
				httpd_state_reset();
				return;
			}

			// new data in STATE_NONE
			if(uip_newdata() && hs->state == STATE_NONE){

				// GET or POST request?
				if(uip_appdata[0] == ISO_G && uip_appdata[1] == ISO_E && uip_appdata[2] == ISO_T && (uip_appdata[3] == ISO_space || uip_appdata[3] == ISO_tab)){
					hs->state = STATE_FILE_REQUEST;
				} else if(uip_appdata[0] == ISO_P && uip_appdata[1] == ISO_O && uip_appdata[2] == ISO_S && uip_appdata[3] == ISO_T && (uip_appdata[4] == ISO_space || uip_appdata[4] == ISO_tab)){
					hs->state = STATE_UPLOAD_REQUEST;
				}

				// anything else -> abort the connection!
				if(hs->state == STATE_NONE){
					httpd_state_reset();
					uip_abort();
					return;
				}

				// get file or firmware upload?
				if(hs->state == STATE_FILE_REQUEST){

					// we are looking for GET file name
					for(i = 4; i < 30; i++){
						if(uip_appdata[i] == ISO_space || uip_appdata[i] == ISO_cr ||
						   uip_appdata[i] == ISO_nl || uip_appdata[i] == ISO_tab ||
						   uip_appdata[i] == '?'){
							uip_appdata[i] = 0;
							i = 0;
							break;
						}
					}

					if(i != 0){
						printf_err("request file name too long!\n");
						httpd_state_reset();
						uip_abort();
						return;
					}

					printf("Request for: ");
					printf("%s\n", &uip_appdata[4]);

					if (strcmp((const char *)&uip_appdata[4], "/status.txt") == 0) {
						int len = httpd_build_status_response();
						hs->state = STATE_FILE_REQUEST;
						hs->dataptr = (u8_t *)status_resp;
						hs->upload = len;
						uip_send(hs->dataptr,
							(hs->upload > uip_mss() ? uip_mss() : hs->upload));
						return;
					}
					if (strcmp((const char *)&uip_appdata[4], "/env.txt") == 0) {
						int len = httpd_build_env_text_response();
						httpd_send_response((u8_t *)env_resp, len);
						return;
					}
					if (strcmp((const char *)&uip_appdata[4], "/") == 0 ||
					    strcmp((const char *)&uip_appdata[4], "/index.html") == 0) {
						int len = httpd_build_index_response();
						if (len > 0) {
							httpd_send_response((u8_t *)index_resp, len);
							return;
						}
					}
					if (strcmp((const char *)&uip_appdata[4], "/about.html") == 0) {
						int len = httpd_build_about_response();
						if (len > 0) {
							httpd_send_response((u8_t *)about_resp, len);
							return;
						}
					}
					{
						const char *path = (const char *)&uip_appdata[4];
						const char *bname = NULL;
						unsigned long bsize = 0, bbase = CFG_FLASH_BASE;

						if (strcmp(path, "/backup.bin") == 0) {
							bname = "bb1002-fullflash.bin";
							bsize = CFG_FLASH_SIZE;
						} else if (strcmp(path, "/backup_fw.bin") == 0) {
							bname = "bb1002-firmware.bin";
							bbase = CFG_FLASH_BASE + 0x40000;
							bsize = CFG_FLASH_SIZE - 0x60000;
						} else if (strcmp(path, "/backup_uboot.bin") == 0) {
							bname = "bb1002-uboot.bin";
							bsize = 0x40000;
						}
						if (bname) {
							int len = httpd_build_backup_header(bname, bsize);
							hs->flash_base = bbase;
							bb1002_backup_stream_active = 1;
							hs->state = STATE_BACKUP_HDR;
							hs->dataptr = (u8_t *)backup_hdr;
							hs->upload = len;
							hs->upload_total = bsize;
							uip_send(hs->dataptr,
								(hs->upload > uip_mss() ? uip_mss() : hs->upload));
							return;
						}
						if (strcmp(path, "/upgrading.html") == 0 &&
						    webfailsafe_uploaded_pending) {
							fs_open(file_upgrading_html.name, &fsfile);
							webfailsafe_uploaded_pending = 0;
							webfailsafe_post_done = 1;
							webfailsafe_upgrade_on_ack = 1;
							webfailsafe_upload_failed = 0;
						} else if (strcmp(path, "/upgrading.html") == 0) {
							fs_open(file_fail_html.name, &fsfile);
						} else {
							if(!fs_open(path, &fsfile)){
								printf_err("file not found!\n");
								fs_open(file_404_html.name, &fsfile);
							}
							if (strcmp(path, "/rebooting.html") == 0)
								bb1002_reboot_at = get_timer(0) + CFG_HZ * 2;
						}
					}

					hs->state = STATE_FILE_REQUEST;
					hs->dataptr = (u8_t *)fsfile.data;
					hs->upload = fsfile.len;

					// send first (and maybe the last) chunk of data
					uip_send(hs->dataptr, (hs->upload > uip_mss() ? uip_mss() : hs->upload));
					return;

				} else if(hs->state == STATE_UPLOAD_REQUEST){

					char *start = NULL;
					char *end = NULL;
					char path[48];
					char query[128];

					// end bufor data with NULL
					uip_appdata[uip_len] = '\0';

					httpd_parse_target((const char *)(uip_appdata + 5),
							   path, sizeof(path), query, sizeof(query));
					httpd_apply_post_action(hs, path, query);

					if (hs->post_action != POST_ACTION_UPLOAD) {
						char *hdr_end;
						unsigned int clen = 0, avail;

						if (!httpd_get_content_length((const char *)uip_appdata, &clen) ||
						    clen > HTTPD_FORM_MAX) {
							printf_err("invalid form Content-Length!\n");
							httpd_state_reset();
							uip_abort();
							return;
						}
						hdr_end = (char *)strstr((char *)uip_appdata, "\r\n\r\n");
						if (!hdr_end) {
							printf_err("form header not complete!\n");
							httpd_state_reset();
							uip_abort();
							return;
						}
						hdr_end += 4;
						avail = (unsigned int)((char *)uip_appdata + uip_len - hdr_end);
						if (avail > clen)
							avail = clen;
						if (avail)
							memcpy(form_body, hdr_end, avail);
						hs->upload = avail;
						hs->upload_total = clen;
						hs->state = STATE_FORM_REQUEST;
						if (avail >= clen)
							httpd_process_form();
						return;
					}

					webfailsafe_upload_failed = 0;
					bb1002_autoreboot = hs->autoreboot;

					if (!httpd_get_content_length((const char *)uip_appdata,
								      &hs->upload_total)) {
						printf_err("couldn't find 'Content-Length'!\n");
						httpd_state_reset();
						uip_abort();
						return;
					}
#ifdef DEBUG_UIP
					printf("Expecting %d bytes in body request message\n", hs->upload_total);
#endif
					if (hs->upload_total < 1) {
						printf_err("empty upload request!\n");
						httpd_state_reset();
						uip_abort();
						return;
					}

					// boundary value
					start = NULL;
					end = NULL;

					start = (char *)strstr((char *)uip_appdata, "boundary=");

					if(start){

						// move pointer over "boundary="
						start += 9;

						// find end of line with boundary value
						end = (char *)strstr((char *)start, eol);

						if(end){

							// malloc space for boundary value + '--' and '\0'
							boundary_value = (char*)malloc(end - start + 3);

							if(boundary_value){

								memcpy(&boundary_value[2], start, end - start);

								// add -- at the begin and 0 at the end
								boundary_value[0] = '-';
								boundary_value[1] = '-';
								boundary_value[end - start + 2] = 0;

#ifdef DEBUG_UIP
								printf("Found boundary value: \"%s\"\n", boundary_value);
#endif

							} else {
								printf_err("couldn't allocate memory for boundary!\n");
								httpd_state_reset();
								uip_abort();
								return;
							}

						} else {
							printf_err("couldn't find boundary!\n");
							httpd_state_reset();
							uip_abort();
							return;
						}

					} else {
						printf_err("couldn't find boundary!\n");
						httpd_state_reset();
						uip_abort();
						return;
					}

					/*
					 * OK, if we are here, it means that we found
					 * Content-Length and boundary values in headers
					 *
					 * We can now try to 'allocate memory' and
					 * find beginning of the data in first packet
					 */

					webfailsafe_data_pointer = (u8_t *)CONFIG_LOADADDR;

					if(!webfailsafe_data_pointer){
						printf_err("couldn't allocate RAM for data!\n");
						httpd_state_reset();
						uip_abort();
						return;
					} else {
						printf("Data will be downloaded at 0x%X in RAM\n", CONFIG_LOADADDR);
					}

					memset((void *)webfailsafe_data_pointer, 0xFF, CONFIG_MAX_UBOOT_SIZE);

					if(httpd_findandstore_firstchunk()){
						data_start_found = 1;
					} else {
						data_start_found = 0;
					}

					if (data_start_found &&
					    hs->upload >= hs->upload_total)
						httpd_finish_upload();

					return;

				} /* else if(hs->state == STATE_UPLOAD_REQUEST) */

			} /* uip_newdata() && hs->state == STATE_NONE */

			// if we got ACK from remote host
			if(uip_acked()){

				if(hs->state == STATE_BACKUP_HDR){
					if(hs->upload <= uip_mss()){
						hs->state = STATE_BACKUP_DATA;
						hs->dataptr = (u8_t *)hs->flash_base;
						hs->upload = hs->upload_total;
					} else {
						hs->dataptr += uip_conn->len;
						hs->upload -= uip_conn->len;
					}
					uip_send(hs->dataptr,
						(hs->upload > uip_mss() ? uip_mss() : hs->upload));
					return;
				}
				if(hs->state == STATE_BACKUP_DATA){
					if(hs->upload <= uip_mss()){
						httpd_state_reset();
						uip_close();
						return;
					}
					hs->dataptr += uip_conn->len;
					hs->upload -= uip_conn->len;
					uip_send(hs->dataptr,
						(hs->upload > uip_mss() ? uip_mss() : hs->upload));
					return;
				}

				// if we are in STATE_FILE_REQUEST state
				if(hs->state == STATE_FILE_REQUEST){

					// data which we send last time was received (we got ACK)
					// if we send everything last time -> gently close the connection
					if(hs->upload <= uip_mss()){

						// post upload completed?
						if(webfailsafe_post_done){

							if(webfailsafe_upgrade_on_ack &&
							   !webfailsafe_upload_failed){
								bb1002_upgrade_at = get_timer(0) + CFG_HZ * 2;
							}

							webfailsafe_post_done = 0;
							webfailsafe_upgrade_on_ack = 0;
							webfailsafe_upload_failed = 0;
						}

						httpd_state_reset();
						uip_close();
						return;
					}

					// otherwise, send another chunk of data
					// last time we sent uip_conn->len size of data
					hs->dataptr += uip_conn->len;
					hs->upload -= uip_conn->len;

					uip_send(hs->dataptr, (hs->upload > uip_mss() ? uip_mss() : hs->upload));
				}

				return;

			}

			// if we need to retransmit
			if(uip_rexmit()){
				if(hs->state == STATE_FILE_REQUEST ||
				   hs->state == STATE_BACKUP_HDR ||
				   hs->state == STATE_BACKUP_DATA){
					uip_send(hs->dataptr, (hs->upload > uip_mss() ? uip_mss() : hs->upload));
				}

				return;

			}

			// if we got new data frome remote host
			if(uip_newdata()){

				if(hs->state == STATE_FORM_REQUEST){
					unsigned int remain = hs->upload_total - hs->upload;
					unsigned int chunk = (unsigned int)uip_len;

					if (chunk > remain)
						chunk = remain;
					if (hs->upload + chunk > HTTPD_FORM_MAX) {
						httpd_state_reset();
						uip_abort();
						return;
					}
					if (chunk)
						memcpy(form_body + hs->upload, (void *)uip_appdata, chunk);
					hs->upload += chunk;
					if (hs->upload >= hs->upload_total)
						httpd_process_form();
					return;
				}

				// if we are in STATE_UPLOAD_REQUEST state
				if(hs->state == STATE_UPLOAD_REQUEST){

					// end bufor data with NULL
					uip_appdata[uip_len] = '\0';

					// do we have to find start of data?
					if(!data_start_found){

						if(!httpd_findandstore_firstchunk()){
							printf_err("couldn't find start of data in next packet!\n");
							httpd_state_reset();
							uip_abort();
							return;
						} else {
							data_start_found = 1;
						}

						return;
					}

					if (hs->upload < hs->upload_total) {
						unsigned int remain = hs->upload_total - hs->upload;
						unsigned int chunk = (unsigned int)uip_len;

						if (chunk > remain)
							chunk = remain;
						if (!webfailsafe_upload_failed) {
							memcpy((void *)webfailsafe_data_pointer,
							       (void *)uip_appdata, chunk);
							webfailsafe_data_pointer += chunk;
						}
						hs->upload += chunk;
					}

					httpd_download_progress();

					// if we have collected all data
					if (hs->upload >= hs->upload_total)
						httpd_finish_upload();

				}

				return;
			}

			break;

		default:
			// we shouldn't get here... we are listening only on port 80
			uip_abort();
			break;
	}
}
