#pragma once
#include "common.h"
#include "fs/uaccess.h"

struct ktermios {                       // Linux i386 kernel struct termios (36 bytes)
    uint32_t c_iflag, c_oflag, c_cflag, c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[19];
};
#define MAX_PTYS 8

void tty_emergency_reset(void);
void tty_set_gfx_owner(int pid);
int  pty_active(int idx);
void tty_init(void);
void tty_input_char(char c);            // from the keyboard IRQ
void tty_input_seq(const char *s);      // escape sequences (delivered in raw mode only)
int  tty_read(char *buf, uint32_t n);   // blocks until data is available
void tty_get_termios(struct ktermios *t);
void tty_set_termios(const struct ktermios *t);
void kbd_init(void);
void tty_write(const char *s, uint32_t n);
int  tty_ioctl(uint32_t cmd, uint32_t arg);
void tty_release_owner(int pid);
uint32_t tty_poll(void);