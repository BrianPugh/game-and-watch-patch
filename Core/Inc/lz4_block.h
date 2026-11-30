#pragma once
#include <stdint.h>

/* Unpacks an LZ4 block; returns the bytes written (at most dst_len). */
uint32_t lz4_block_unpack(const uint8_t *src, uint32_t src_len, uint8_t *dst, uint32_t dst_len);
