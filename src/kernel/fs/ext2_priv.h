#pragma once
#include "common.h"
struct ext2_inode;

struct ext2_fs {
    int mounted, writable;
    uint32_t block_size, inodes_count, blocks_count, first_data_block;
    uint32_t blocks_per_group, inodes_per_group, inode_size, ngroups, first_ino;
    uint8_t *gdt;                                            // raw group descriptors (32 bytes each)
    uint16_t *gfree_blocks, *gfree_inodes, *gused_dirs;      // per-group counters, kept in memory
    uint32_t free_blocks, free_inodes;
    int dirty_meta;
};
extern struct ext2_fs fs;
extern int (*ext2_in_use_hook)(uint32_t ino);                // "is this inode open anywhere?"
uint32_t ext2_bmap(const struct ext2_inode *in, uint32_t lb);