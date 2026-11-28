// input/input.h
#pragma once
#include "common.h"
#include "fs/file.h"

#define INPUT_KBD   0
#define INPUT_MOUSE 1

extern const struct file_ops input_ops;

void input_init(void);
void input_report(int dev, uint16_t type, uint16_t code, int32_t value);
void input_sync(int dev);                                   // SYN_REPORT + wake readers
void input_key(int ext, uint8_t scancode, int down);        // from the keyboard IRQ
void mouse_init(void);