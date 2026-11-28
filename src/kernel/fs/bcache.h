#pragma once
#include "common.h"

void bcache_init(uint32_t block_size);
int blk_read(uint32_t block, uint32_t off, void *dst, uint32_t len);
int  blk_write(uint32_t block, uint32_t off, const void *src, uint32_t len);    // write-through
int  blk_zero(uint32_t block);