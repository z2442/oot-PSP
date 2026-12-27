#ifndef OOT_VITA_TEXTURE_CONVERT_H
#define OOT_VITA_TEXTURE_CONVERT_H

#include <arm_neon.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "port/pc/gfx/gfx_pc_gu_constants.h"

/* Expand high-aligned five-bit channels by repeating the top three bits. */
static inline uint8x8_t OotVita_Expand5(uint8x8_t high) {
    return vsri_n_u8(high, high, 5);
}

static inline void OotVita_ConvertTexture(uint32_t* dst, const uint8_t* src, size_t count, unsigned int type) {
    if (type == GU_PSM_5551) {
        while (count >= 8) {
            uint16x8_t p = vreinterpretq_u16_u8(vld1q_u8(src));
            uint8x8x4_t rgba;
            rgba.val[0] = OotVita_Expand5(vshl_n_u8(vmovn_u16(p), 3));
            rgba.val[1] = OotVita_Expand5(vshrn_n_u16(p, 2));
            rgba.val[2] = OotVita_Expand5(vshrn_n_u16(p, 7));
            rgba.val[3] = vmovn_u16(vtstq_u16(p, vdupq_n_u16(0x8000)));
            vst4_u8((uint8_t*)dst, rgba);
            src += 16;
            dst += 8;
            count -= 8;
        }
    } else if (type == GU_PSM_4444) {
        while (count >= 8) {
            uint8x8x2_t p = vld2_u8(src);
            uint8x8x4_t rgba;
            for (int i = 0; i < 2; i++) {
                uint8x8_t lo = vshl_n_u8(p.val[i], 4);
                rgba.val[2 * i] = vsri_n_u8(lo, lo, 4);
                rgba.val[2 * i + 1] = vsri_n_u8(p.val[i], p.val[i], 4);
            }
            vst4_u8((uint8_t*)dst, rgba);
            src += 16;
            dst += 8;
            count -= 8;
        }
    } else if (type == GU_PSM_T8) {
        while (count >= 8) {
            uint8x8_t p = vld1_u8(src);
            uint8x8x4_t rgba = { { p, p, p, p } };
            vst4_u8((uint8_t*)dst, rgba);
            src += 8;
            dst += 8;
            count -= 8;
        }
        while (count--) {
            *dst++ = *src++ * 0x01010101U;
        }
        return;
    }

    /* Preserve the original integer rounding for RGB565 and short tails. */
    for (size_t i = 0; i < count; i++) {
        uint16_t p;
        memcpy(&p, src + 2 * i, sizeof(p));
        if (type == GU_PSM_5551) {
            uint32_t rgb = (p & 31U) | ((p & 0x3E0U) << 3) | ((p & 0x7C00U) << 6);
            dst[i] = (rgb << 3) | ((rgb >> 2) & 0x070707U) | ((p & 0x8000U) ? 0xFF000000U : 0);
        } else if (type == GU_PSM_4444) {
            dst[i] = ((p & 15) | ((p & 240) << 4) | ((p & 3840) << 8) | ((uint32_t)(p & 61440) << 12)) * 17U;
        } else {
            dst[i] = 0xff000000U | (p & 31) * 255 / 31 |
                     (((p >> 5) & 63) * 255 / 63 << 8) | ((p >> 11) * 255 / 31 << 16);
        }
    }
}

#endif
