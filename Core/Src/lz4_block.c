/* LZ4 block decoder for the blocks saves_mario.c packs (no frame, no stored
 * size): no checks beyond the bounds of the output. */
#include "lz4_block.h"
#include <string.h>

uint32_t lz4_block_unpack(const uint8_t *src, uint32_t src_len, uint8_t *dst, uint32_t dst_len){
    const uint8_t *end = src + src_len;
    uint8_t *out = dst, *limit = dst + dst_len;
    while(src < end && out < limit){
        uint32_t token = *src++, n = token >> 4;
        if(n == 15){
            uint32_t b;
            do { b = *src++; n += b; } while(b == 255);
        }
        if(n > (uint32_t)(limit - out)) n = (uint32_t)(limit - out);
        memcpy(out, src, n);
        out += n;
        src += n;
        if(src >= end) break;
        uint32_t offset = src[0] | (uint32_t)src[1] << 8;
        src += 2;
        n = token & 15;
        if(n == 15){
            uint32_t b;
            do { b = *src++; n += b; } while(b == 255);
        }
        n += 4;
        if(n > (uint32_t)(limit - out)) n = (uint32_t)(limit - out);
        const uint8_t *from = out - offset;
        while(n--) *out++ = *from++;
    }
    return (uint32_t)(out - dst);
}
