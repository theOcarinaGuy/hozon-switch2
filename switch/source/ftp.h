/* ftp — a small FTP server inside Hozon.
 *
 * Serves sdmc:/ read/write so a PC can move files without Ounceshell. One
 * client at a time, passive mode only: that is all FileZilla, Explorer and
 * WinSCP need. It runs on its own thread; the UI just reads the status line.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

/* Start listening on port; the password is the hozon.ini token (empty = any).
 * Returns 0 on success. */
int ftp_start(uint16_t port, const char *password);
void ftp_stop(void);
int ftp_running(void);

/* One short line for the settings screen, e.g. "192.168.178.164:5000 - idle". */
void ftp_status(char *buf, size_t n);
