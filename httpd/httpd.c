#include "uip.h"
#include "httpd.h"
#include "fs.h"
#include "fsdata.h"

#define STATE_NONE				0		// empty state (waiting for request...)
#define STATE_FILE_REQUEST		1		// remote host sent GET request
#define STATE_UPLOAD_REQUEST	2		// remote host sent POST request
#define STATE_BACKUP_HDR		3		// sending full-flash HTTP header
#define STATE_BACKUP_DATA		4		// streaming full-flash contents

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
extern const struct fsdata_file file_index_html;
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
static char upload_filename[64];
static unsigned long backup_flash_base = CFG_FLASH_BASE;
static int webfailsafe_uploaded_pending = 0;
static int webfailsafe_upgrade_on_ack = 0;
ulong bb1002_reboot_at = 0;

// 0x0D -> CR 0x0A -> LF
static char eol[3] = { 0x0d, 0x0a, 0x00 };
static char eol2[5] = { 0x0d, 0x0a, 0x0d, 0x0a, 0x00 };

static char *boundary_value;
int bb1002_backup_stream_active = 0;

// str to int
static int atoi(const char *s){
	int i = 0;

	while(is_digit(*s)){
		i = i * 10 + *(s++) - '0';
	}

	return(i);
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

// http server init
void httpd_init(void){
	fs_init();
	webfailsafe_post_done = 0;
	webfailsafe_upload_failed = 0;
	webfailsafe_uploaded_pending = 0;
	webfailsafe_upgrade_on_ack = 0;
	bb1002_reboot_at = 0;
	uip_listen(HTONS(80));
}

// reset app state
static void httpd_state_reset(void){
	bb1002_backup_stream_active = 0;
	hs->state = STATE_NONE;
	hs->count = 0;
	hs->dataptr = 0;
	hs->upload = 0;
	hs->upload_total = 0;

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

		end = (char *)strstr((char *)start, "name=\"firmware\"");

		if(end){

			printf("Upgrade type: firmware\n");
			webfailsafe_upgrade_type = WEBFAILSAFE_UPGRADE_TYPE_FIRMWARE;

		} else {

			end = (char *)strstr((char *)start, "name=\"uboot\"");

			if(end){
#if defined(WEBFAILSAFE_DISABLE_UBOOT_UPGRADE)
				printf_err("U-Boot upgrade is not allowed on this board!\n");
				webfailsafe_upload_failed = 1;
#else
				webfailsafe_upgrade_type = WEBFAILSAFE_UPGRADE_TYPE_UBOOT;
				printf("Upgrade type: U-Boot\n");
#endif /* if defined(WEBFAILSAFE_DISABLE_UBOOT_UPGRADE) */
			} else {

				end = (char *)strstr((char *)start, "name=\"art\"");

				if(end){
#if defined(WEBFAILSAFE_DISABLE_ART_UPGRADE)
					printf_err("ART upgrade is not allowed on this board!\n");
					webfailsafe_upload_failed = 1;
#else
					printf("Upgrade type: ART\n");
					webfailsafe_upgrade_type = WEBFAILSAFE_UPGRADE_TYPE_ART;

					// if we don't have ART partition offset, it means that it should be
					// stored on the last 64 KiB block -> in most supported board
					// the ART partition occupies last 64 KiB block
#if !defined(WEBFAILSAFE_UPLOAD_ART_ADDRESS)
					// if we don't know the flash type, we won't allow to update ART,
					// because we don't know flash size
					if(info->flash_id == FLASH_CUSTOM){
						printf_err("unknown FLASH type, can't update ART!\n");
						webfailsafe_upload_failed = 1;
					}
#endif
#endif /* if defined(WEBFAILSAFE_DISABLE_ART_UPGRADE) */
				} else {

					printf_err("input name not found!\n");
					return(0);

				}

			}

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
				strcpy(upload_filename,
				       webfailsafe_upgrade_type == WEBFAILSAFE_UPGRADE_TYPE_UBOOT ?
				       "uboot.bin" : "firmware.bin");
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

				// U-Boot
				if((webfailsafe_upgrade_type == WEBFAILSAFE_UPGRADE_TYPE_UBOOT) && (hs->upload_total > CONFIG_MAX_UBOOT_SIZE)){

					printf_err("file too big!\n");
					webfailsafe_upload_failed = 1;

				// ART
				} else if((webfailsafe_upgrade_type == WEBFAILSAFE_UPGRADE_TYPE_ART) && (hs->upload_total != WEBFAILSAFE_UPLOAD_ART_SIZE_IN_BYTES)){

					printf_err("wrong file size, should be: %d bytes!\n", WEBFAILSAFE_UPLOAD_ART_SIZE_IN_BYTES);
					webfailsafe_upload_failed = 1;

				// firmware can't exceed: (FLASH_SIZE -  WEBFAILSAFE_UPLOAD_LIMITED_AREA_IN_BYTES)
				} else if(hs->upload_total > (info->size - WEBFAILSAFE_UPLOAD_LIMITED_AREA_IN_BYTES)){

					printf_err("file too big!\n");
					webfailsafe_upload_failed = 1;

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
						if(uip_appdata[i] == ISO_space || uip_appdata[i] == ISO_cr || uip_appdata[i] == ISO_nl || uip_appdata[i] == ISO_tab){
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
							backup_flash_base = bbase;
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
						} else if (uip_appdata[4] == ISO_slash && uip_appdata[5] == 0) {
							fs_open(file_index_html.name, &fsfile);
						} else {
							if(!fs_open(path, &fsfile)){
								printf_err("file not found!\n");
								fs_open(file_404_html.name, &fsfile);
							}
							if (strcmp(path, "/rebooting.html") == 0)
								bb1002_reboot_at = get_timer(0) + CFG_HZ / 2;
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

					// end bufor data with NULL
					uip_appdata[uip_len] = '\0';

					/*
					 * We got first packet with POST request
					 *
					 * Some browsers don't include first chunk of data in the first
					 * POST request packet (like Google Chrome, IE and Safari)!
					 * So we must now find two values:
					 * - Content-Length
					 * - boundary
					 * Headers with these values can be in any order!
					 * If we don't find these values in first packet, connection will be aborted!
					 *
					 */

					// Content-Length pos
					start = (char *)strstr((char*)uip_appdata, "Content-Length:");

					if(start){

						start += sizeof("Content-Length:");

						// find end of the line with "Content-Length:"
						end = (char *)strstr(start, eol);

						if(end){

							hs->upload_total = atoi(start);
#ifdef DEBUG_UIP
							printf("Expecting %d bytes in body request message\n", hs->upload_total);
#endif

						} else {
							printf_err("couldn't find 'Content-Length'!\n");
							httpd_state_reset();
							uip_abort();
							return;
						}

					} else {
						printf_err("couldn't find 'Content-Length'!\n");
						httpd_state_reset();
						uip_abort();
						return;
					}

					// we don't support very small files (< 10 KB)
					if(hs->upload_total < 10240){
						printf_err("request for upload < 10 KB data!\n");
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

					return;

				} /* else if(hs->state == STATE_UPLOAD_REQUEST) */

			} /* uip_newdata() && hs->state == STATE_NONE */

			// if we got ACK from remote host
			if(uip_acked()){

				if(hs->state == STATE_BACKUP_HDR){
					if(hs->upload <= uip_mss()){
						hs->state = STATE_BACKUP_DATA;
						hs->dataptr = (u8_t *)backup_flash_base;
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
								webfailsafe_ready_for_upgrade = 1;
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

					hs->upload += (unsigned int)uip_len;

					if(!webfailsafe_upload_failed){
						memcpy((void *)webfailsafe_data_pointer, (void *)uip_appdata, uip_len);
						webfailsafe_data_pointer += uip_len;
					}

					httpd_download_progress();

					// if we have collected all data
					if(hs->upload >= hs->upload_total){

						printf("\n\n");

						// end of post upload
						webfailsafe_post_done = 1;
						webfailsafe_upgrade_on_ack = 0;
						NetBootFileXferSize = (ulong)hs->upload_total;

						if(!webfailsafe_upload_failed){
							if(!httpd_validate_firmware(NetBootFileXferSize,
										   webfailsafe_upgrade_type)){
								webfailsafe_upload_failed = 1;
							}
						}

						if(!webfailsafe_upload_failed){
							unsigned char digest[16];
							char md5hex[33];
							static const char hexc[] = "0123456789abcdef";
							int k, len;

							bb1002_md5((const unsigned char *)CONFIG_LOADADDR,
								  NetBootFileXferSize, digest);
							for(k = 0; k < 16; k++){
								md5hex[k * 2] = hexc[digest[k] >> 4];
								md5hex[k * 2 + 1] = hexc[digest[k] & 0x0f];
							}
							md5hex[32] = 0;

							len = httpd_build_upload_confirm_page(
								webfailsafe_upgrade_type == WEBFAILSAFE_UPGRADE_TYPE_UBOOT ?
									"Bootloader" : "固件",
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
