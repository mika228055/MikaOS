#ifndef TERM_H
#define TERM_H

#include "common.h"

void print(const char *text, ...);
void printc(char c);
void setcur(uint8_t X, uint8_t Y);
void _putchar(char character);
int term_init(const uint8_t *font_data, uint32_t font_size);
void term_get_size(uint32_t *rows, uint32_t *cols, uint32_t *xpix, uint32_t *ypix);
void term_batch_begin(void);
void term_batch_end(void);
void term_set_graphics(int on);

#endif