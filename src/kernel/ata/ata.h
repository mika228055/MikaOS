#pragma once
#include "common.h"
int ata_init(void);
int ata_read(uint32_t lba, uint32_t count, void *buf);
int ata_write(uint32_t lba, uint32_t count, const void *buf);
int ata_flush(void);
uint32_t ata_sector_count(void);