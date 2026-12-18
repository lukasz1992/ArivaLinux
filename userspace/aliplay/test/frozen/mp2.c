/* mp2.c: MPEG audio Layer I and II decoding (ISO 11172-3 and 13818-3's low sampling frequencies), integers
   only: the frame's bit allocation, scale factors and samples requantised (Q28), then per channel the
   standard's polyphase synthesis (matrixing into the 1024-sample V buffer, the 512-tap window D) for 32
   samples at a time.  See mp2.h. */
#include "mp2.h"

#include "mips_asm.h"
#include "mp2_tab.h"

/* ---- state ---- */
static s32 window[512];                 /* D[i] x 65536 */
static s32 inv_levels[18];              /* 2^30 / levels */
static s32 inv_l1[16];                  /* Layer I: 2^30 / (2^nb - 1), nb = 2..15 */
static s32 v[2][1024];                  /* the synthesis's V history per channel (Q24), a ring */
static int v_at, ready;

static void setup(void)
{
    for (int i = 0; i <= 256; i++) {
        window[i] = window_half[i];
        if (i && i < 256)
            window[512 - i] = (i & 63) ? -window_half[i] : window_half[i];
    }
    for (int c = 1; c < 18; c++)
        inv_levels[c] = (s32)((1u << 30) / classes[c].levels);
    for (int nb = 2; nb < 16; nb++)
        inv_l1[nb] = (s32)((1u << 30) / ((1u << nb) - 1));
    ready = 1;
}

void mp2_reset(void)
{
    for (int i = 0; i < 1024; i++)
        v[0][i] = v[1][i] = 0;
    v_at = 0;
}

int mp2_header(const u8 *h, struct mp2_header *hd)
{
    /* sync (12 bits; MPEG-2.5 not taken), Layer II (layer bits 10) or Layer I (11) */
    if (h[0] != 0xFF || ((h[1] & 0xF6) != 0xF4 && (h[1] & 0xF6) != 0xF6))
        return 0;
    int lsf = !(h[1] & 0x08), br = h[2] >> 4, fr = (h[2] >> 2) & 3, l1 = (h[1] & 0x06) == 0x06;
    if (br == 0 || br == 15 || fr == 3)                 /* (free format, not taken) */
        return 0;
    hd->lsf = lsf;
    hd->layer = l1 ? 1 : 2;
    hd->rate = lsf ? freqs[fr] / 2 : freqs[fr];
    hd->channels = (h[3] >> 6) == 3 ? 1 : 2;
    if (l1) {
        hd->bitrate = lsf ? rates_l1_lsf[br] : rates_l1[br];
        hd->samples = 384;
        hd->bytes = (12000u * hd->bitrate / hd->rate + ((h[2] >> 1) & 1)) * 4;   /* 4-byte slots */
    } else {
        hd->bitrate = lsf ? rates_lsf[br] : rates_mpeg1[br];
        hd->samples = 1152;
        hd->bytes = 144000u * hd->bitrate / hd->rate + ((h[2] >> 1) & 1);
    }
    return 1;
}

/* ---- the bit reader ---- */
struct bits {
    const u8 *p;
    u32 at, end;                        /* bits */
};

static u32 get(struct bits *b, int n)   /* n <= 16 */
{
    /* the three bytes from the current one (zero past the frame: lim) cover any field of n <= 16 bits */
    u32 byte = b->at >> 3, lim = b->end >> 3, w;
    if (byte + 2 < lim)
        w = ((u32)b->p[byte] << 16) | ((u32)b->p[byte + 1] << 8) | b->p[byte + 2];
    else
        w = (byte < lim ? (u32)b->p[byte] << 16 : 0) | (byte + 1 < lim ? (u32)b->p[byte + 1] << 8 : 0) |
            (byte + 2 < lim ? (u32)b->p[byte + 2] : 0);
    u32 r = (w >> (24 - (b->at & 7) - (u32)n)) & ((1u << n) - 1);
    b->at += (u32)n;
    return r;
}

/* ---- synthesis: 32 subband samples (Q28) of one channel into 32 PCM samples, every second one of out
   (interleaved stereo); the caller moves v_at back by 64 first ---- */

/* the 32-point DCT-II of mp2.c's synthesis, generated from Lee's recursion (gen_dct32.py): c[k] =
   sum_n x[n] cos((2n + 1) k pi / 64), x[n] = (s[n] + 32) >> 6 (Q28 -> Q22) */
static void dct32(const s32 *s, s32 *c)
{
    s32 x0 = (s[0] + 32) >> 6;
    s32 x1 = (s[1] + 32) >> 6;
    s32 x2 = (s[2] + 32) >> 6;
    s32 x3 = (s[3] + 32) >> 6;
    s32 x4 = (s[4] + 32) >> 6;
    s32 x5 = (s[5] + 32) >> 6;
    s32 x6 = (s[6] + 32) >> 6;
    s32 x7 = (s[7] + 32) >> 6;
    s32 x8 = (s[8] + 32) >> 6;
    s32 x9 = (s[9] + 32) >> 6;
    s32 x10 = (s[10] + 32) >> 6;
    s32 x11 = (s[11] + 32) >> 6;
    s32 x12 = (s[12] + 32) >> 6;
    s32 x13 = (s[13] + 32) >> 6;
    s32 x14 = (s[14] + 32) >> 6;
    s32 x15 = (s[15] + 32) >> 6;
    s32 x16 = (s[16] + 32) >> 6;
    s32 x17 = (s[17] + 32) >> 6;
    s32 x18 = (s[18] + 32) >> 6;
    s32 x19 = (s[19] + 32) >> 6;
    s32 x20 = (s[20] + 32) >> 6;
    s32 x21 = (s[21] + 32) >> 6;
    s32 x22 = (s[22] + 32) >> 6;
    s32 x23 = (s[23] + 32) >> 6;
    s32 x24 = (s[24] + 32) >> 6;
    s32 x25 = (s[25] + 32) >> 6;
    s32 x26 = (s[26] + 32) >> 6;
    s32 x27 = (s[27] + 32) >> 6;
    s32 x28 = (s[28] + 32) >> 6;
    s32 x29 = (s[29] + 32) >> 6;
    s32 x30 = (s[30] + 32) >> 6;
    s32 x31 = (s[31] + 32) >> 6;
    s32 t1 = x0 + x31;
    s32 t2 = (s32)((((long long)(x0 - x31)) * 8398725 + (1 << 23)) >> 24);
    s32 t3 = x1 + x30;
    s32 t4 = (s32)((((long long)(x1 - x30)) * 8480395 + (1 << 23)) >> 24);
    s32 t5 = x2 + x29;
    s32 t6 = (s32)((((long long)(x2 - x29)) * 8647771 + (1 << 23)) >> 24);
    s32 t7 = x3 + x28;
    s32 t8 = (s32)((((long long)(x3 - x28)) * 8909416 + (1 << 23)) >> 24);
    s32 t9 = x4 + x27;
    s32 t10 = (s32)((((long long)(x4 - x27)) * 9279544 + (1 << 23)) >> 24);
    s32 t11 = x5 + x26;
    s32 t12 = (s32)((((long long)(x5 - x26)) * 9780026 + (1 << 23)) >> 24);
    s32 t13 = x6 + x25;
    s32 t14 = (s32)((((long long)(x6 - x25)) * 10443886 + (1 << 23)) >> 24);
    s32 t15 = x7 + x24;
    s32 t16 = (s32)((((long long)(x7 - x24)) * 11321405 + (1 << 23)) >> 24);
    s32 t17 = x8 + x23;
    s32 t18 = (s32)((((long long)(x8 - x23)) * 12491246 + (1 << 23)) >> 24);
    s32 t19 = x9 + x22;
    s32 t20 = (s32)((((long long)(x9 - x22)) * 14081950 + (1 << 23)) >> 24);
    s32 t21 = x10 + x21;
    s32 t22 = (s32)((((long long)(x10 - x21)) * 16316987 + (1 << 23)) >> 24);
    s32 t23 = x11 + x20;
    s32 t24 = (s32)((((long long)(x11 - x20)) * 19619946 + (1 << 23)) >> 24);
    s32 t25 = x12 + x19;
    s32 t26 = (s32)((((long long)(x12 - x19)) * 24900150 + (1 << 23)) >> 24);
    s32 t27 = x13 + x18;
    s32 t28 = (s32)((((long long)(x13 - x18)) * 34523836 + (1 << 23)) >> 24);
    s32 t29 = x14 + x17;
    s32 t30 = (s32)((((long long)(x14 - x17)) * 57170182 + (1 << 23)) >> 24);
    s32 t31 = x15 + x16;
    s32 t32 = (s32)((((long long)(x15 - x16)) * 170959967 + (1 << 23)) >> 24);
    s32 t33 = t1 + t31;
    s32 t34 = (s32)((((long long)(t1 - t31)) * 8429197 + (1 << 23)) >> 24);
    s32 t35 = t3 + t29;
    s32 t36 = (s32)((((long long)(t3 - t29)) * 8766072 + (1 << 23)) >> 24);
    s32 t37 = t5 + t27;
    s32 t38 = (s32)((((long long)(t5 - t27)) * 9511743 + (1 << 23)) >> 24);
    s32 t39 = t7 + t25;
    s32 t40 = (s32)((((long long)(t7 - t25)) * 10851869 + (1 << 23)) >> 24);
    s32 t41 = t9 + t23;
    s32 t42 = (s32)((((long long)(t9 - t23)) * 13223040 + (1 << 23)) >> 24);
    s32 t43 = t11 + t21;
    s32 t44 = (s32)((((long long)(t11 - t21)) * 17795219 + (1 << 23)) >> 24);
    s32 t45 = t13 + t19;
    s32 t46 = (s32)((((long long)(t13 - t19)) * 28897867 + (1 << 23)) >> 24);
    s32 t47 = t15 + t17;
    s32 t48 = (s32)((((long long)(t15 - t17)) * 85583072 + (1 << 23)) >> 24);
    s32 t49 = t33 + t47;
    s32 t50 = (s32)((((long long)(t33 - t47)) * 8552951 + (1 << 23)) >> 24);
    s32 t51 = t35 + t45;
    s32 t52 = (s32)((((long long)(t35 - t45)) * 10088893 + (1 << 23)) >> 24);
    s32 t53 = t37 + t43;
    s32 t54 = (s32)((((long long)(t37 - t43)) * 15099095 + (1 << 23)) >> 24);
    s32 t55 = t39 + t41;
    s32 t56 = (s32)((((long long)(t39 - t41)) * 42998586 + (1 << 23)) >> 24);
    s32 t57 = t49 + t55;
    s32 t58 = (s32)((((long long)(t49 - t55)) * 9079764 + (1 << 23)) >> 24);
    s32 t59 = t51 + t53;
    s32 t60 = (s32)((((long long)(t51 - t53)) * 21920489 + (1 << 23)) >> 24);
    s32 t61 = t57 + t59;
    s32 t62 = (s32)((((long long)(t57 - t59)) * 11863283 + (1 << 23)) >> 24);
    s32 t63 = t58 + t60;
    s32 t64 = (s32)((((long long)(t58 - t60)) * 11863283 + (1 << 23)) >> 24);
    s32 t65 = t63 + t64;
    s32 t66 = t50 + t56;
    s32 t67 = (s32)((((long long)(t50 - t56)) * 9079764 + (1 << 23)) >> 24);
    s32 t68 = t52 + t54;
    s32 t69 = (s32)((((long long)(t52 - t54)) * 21920489 + (1 << 23)) >> 24);
    s32 t70 = t66 + t68;
    s32 t71 = (s32)((((long long)(t66 - t68)) * 11863283 + (1 << 23)) >> 24);
    s32 t72 = t67 + t69;
    s32 t73 = (s32)((((long long)(t67 - t69)) * 11863283 + (1 << 23)) >> 24);
    s32 t74 = t72 + t73;
    s32 t75 = t70 + t74;
    s32 t76 = t74 + t71;
    s32 t77 = t71 + t73;
    s32 t78 = t34 + t48;
    s32 t79 = (s32)((((long long)(t34 - t48)) * 8552951 + (1 << 23)) >> 24);
    s32 t80 = t36 + t46;
    s32 t81 = (s32)((((long long)(t36 - t46)) * 10088893 + (1 << 23)) >> 24);
    s32 t82 = t38 + t44;
    s32 t83 = (s32)((((long long)(t38 - t44)) * 15099095 + (1 << 23)) >> 24);
    s32 t84 = t40 + t42;
    s32 t85 = (s32)((((long long)(t40 - t42)) * 42998586 + (1 << 23)) >> 24);
    s32 t86 = t78 + t84;
    s32 t87 = (s32)((((long long)(t78 - t84)) * 9079764 + (1 << 23)) >> 24);
    s32 t88 = t80 + t82;
    s32 t89 = (s32)((((long long)(t80 - t82)) * 21920489 + (1 << 23)) >> 24);
    s32 t90 = t86 + t88;
    s32 t91 = (s32)((((long long)(t86 - t88)) * 11863283 + (1 << 23)) >> 24);
    s32 t92 = t87 + t89;
    s32 t93 = (s32)((((long long)(t87 - t89)) * 11863283 + (1 << 23)) >> 24);
    s32 t94 = t92 + t93;
    s32 t95 = t79 + t85;
    s32 t96 = (s32)((((long long)(t79 - t85)) * 9079764 + (1 << 23)) >> 24);
    s32 t97 = t81 + t83;
    s32 t98 = (s32)((((long long)(t81 - t83)) * 21920489 + (1 << 23)) >> 24);
    s32 t99 = t95 + t97;
    s32 t100 = (s32)((((long long)(t95 - t97)) * 11863283 + (1 << 23)) >> 24);
    s32 t101 = t96 + t98;
    s32 t102 = (s32)((((long long)(t96 - t98)) * 11863283 + (1 << 23)) >> 24);
    s32 t103 = t101 + t102;
    s32 t104 = t99 + t103;
    s32 t105 = t103 + t100;
    s32 t106 = t100 + t102;
    s32 t107 = t90 + t104;
    s32 t108 = t104 + t94;
    s32 t109 = t94 + t105;
    s32 t110 = t105 + t91;
    s32 t111 = t91 + t106;
    s32 t112 = t106 + t93;
    s32 t113 = t93 + t102;
    s32 t114 = t2 + t32;
    s32 t115 = (s32)((((long long)(t2 - t32)) * 8429197 + (1 << 23)) >> 24);
    s32 t116 = t4 + t30;
    s32 t117 = (s32)((((long long)(t4 - t30)) * 8766072 + (1 << 23)) >> 24);
    s32 t118 = t6 + t28;
    s32 t119 = (s32)((((long long)(t6 - t28)) * 9511743 + (1 << 23)) >> 24);
    s32 t120 = t8 + t26;
    s32 t121 = (s32)((((long long)(t8 - t26)) * 10851869 + (1 << 23)) >> 24);
    s32 t122 = t10 + t24;
    s32 t123 = (s32)((((long long)(t10 - t24)) * 13223040 + (1 << 23)) >> 24);
    s32 t124 = t12 + t22;
    s32 t125 = (s32)((((long long)(t12 - t22)) * 17795219 + (1 << 23)) >> 24);
    s32 t126 = t14 + t20;
    s32 t127 = (s32)((((long long)(t14 - t20)) * 28897867 + (1 << 23)) >> 24);
    s32 t128 = t16 + t18;
    s32 t129 = (s32)((((long long)(t16 - t18)) * 85583072 + (1 << 23)) >> 24);
    s32 t130 = t114 + t128;
    s32 t131 = (s32)((((long long)(t114 - t128)) * 8552951 + (1 << 23)) >> 24);
    s32 t132 = t116 + t126;
    s32 t133 = (s32)((((long long)(t116 - t126)) * 10088893 + (1 << 23)) >> 24);
    s32 t134 = t118 + t124;
    s32 t135 = (s32)((((long long)(t118 - t124)) * 15099095 + (1 << 23)) >> 24);
    s32 t136 = t120 + t122;
    s32 t137 = (s32)((((long long)(t120 - t122)) * 42998586 + (1 << 23)) >> 24);
    s32 t138 = t130 + t136;
    s32 t139 = (s32)((((long long)(t130 - t136)) * 9079764 + (1 << 23)) >> 24);
    s32 t140 = t132 + t134;
    s32 t141 = (s32)((((long long)(t132 - t134)) * 21920489 + (1 << 23)) >> 24);
    s32 t142 = t138 + t140;
    s32 t143 = (s32)((((long long)(t138 - t140)) * 11863283 + (1 << 23)) >> 24);
    s32 t144 = t139 + t141;
    s32 t145 = (s32)((((long long)(t139 - t141)) * 11863283 + (1 << 23)) >> 24);
    s32 t146 = t144 + t145;
    s32 t147 = t131 + t137;
    s32 t148 = (s32)((((long long)(t131 - t137)) * 9079764 + (1 << 23)) >> 24);
    s32 t149 = t133 + t135;
    s32 t150 = (s32)((((long long)(t133 - t135)) * 21920489 + (1 << 23)) >> 24);
    s32 t151 = t147 + t149;
    s32 t152 = (s32)((((long long)(t147 - t149)) * 11863283 + (1 << 23)) >> 24);
    s32 t153 = t148 + t150;
    s32 t154 = (s32)((((long long)(t148 - t150)) * 11863283 + (1 << 23)) >> 24);
    s32 t155 = t153 + t154;
    s32 t156 = t151 + t155;
    s32 t157 = t155 + t152;
    s32 t158 = t152 + t154;
    s32 t159 = t115 + t129;
    s32 t160 = (s32)((((long long)(t115 - t129)) * 8552951 + (1 << 23)) >> 24);
    s32 t161 = t117 + t127;
    s32 t162 = (s32)((((long long)(t117 - t127)) * 10088893 + (1 << 23)) >> 24);
    s32 t163 = t119 + t125;
    s32 t164 = (s32)((((long long)(t119 - t125)) * 15099095 + (1 << 23)) >> 24);
    s32 t165 = t121 + t123;
    s32 t166 = (s32)((((long long)(t121 - t123)) * 42998586 + (1 << 23)) >> 24);
    s32 t167 = t159 + t165;
    s32 t168 = (s32)((((long long)(t159 - t165)) * 9079764 + (1 << 23)) >> 24);
    s32 t169 = t161 + t163;
    s32 t170 = (s32)((((long long)(t161 - t163)) * 21920489 + (1 << 23)) >> 24);
    s32 t171 = t167 + t169;
    s32 t172 = (s32)((((long long)(t167 - t169)) * 11863283 + (1 << 23)) >> 24);
    s32 t173 = t168 + t170;
    s32 t174 = (s32)((((long long)(t168 - t170)) * 11863283 + (1 << 23)) >> 24);
    s32 t175 = t173 + t174;
    s32 t176 = t160 + t166;
    s32 t177 = (s32)((((long long)(t160 - t166)) * 9079764 + (1 << 23)) >> 24);
    s32 t178 = t162 + t164;
    s32 t179 = (s32)((((long long)(t162 - t164)) * 21920489 + (1 << 23)) >> 24);
    s32 t180 = t176 + t178;
    s32 t181 = (s32)((((long long)(t176 - t178)) * 11863283 + (1 << 23)) >> 24);
    s32 t182 = t177 + t179;
    s32 t183 = (s32)((((long long)(t177 - t179)) * 11863283 + (1 << 23)) >> 24);
    s32 t184 = t182 + t183;
    s32 t185 = t180 + t184;
    s32 t186 = t184 + t181;
    s32 t187 = t181 + t183;
    s32 t188 = t171 + t185;
    s32 t189 = t185 + t175;
    s32 t190 = t175 + t186;
    s32 t191 = t186 + t172;
    s32 t192 = t172 + t187;
    s32 t193 = t187 + t174;
    s32 t194 = t174 + t183;
    s32 t195 = t142 + t188;
    s32 t196 = t188 + t156;
    s32 t197 = t156 + t189;
    s32 t198 = t189 + t146;
    s32 t199 = t146 + t190;
    s32 t200 = t190 + t157;
    s32 t201 = t157 + t191;
    s32 t202 = t191 + t143;
    s32 t203 = t143 + t192;
    s32 t204 = t192 + t158;
    s32 t205 = t158 + t193;
    s32 t206 = t193 + t145;
    s32 t207 = t145 + t194;
    s32 t208 = t194 + t154;
    s32 t209 = t154 + t183;
    c[0] = t61;
    c[1] = t195;
    c[2] = t107;
    c[3] = t196;
    c[4] = t75;
    c[5] = t197;
    c[6] = t108;
    c[7] = t198;
    c[8] = t65;
    c[9] = t199;
    c[10] = t109;
    c[11] = t200;
    c[12] = t76;
    c[13] = t201;
    c[14] = t110;
    c[15] = t202;
    c[16] = t62;
    c[17] = t203;
    c[18] = t111;
    c[19] = t204;
    c[20] = t77;
    c[21] = t205;
    c[22] = t112;
    c[23] = t206;
    c[24] = t64;
    c[25] = t207;
    c[26] = t113;
    c[27] = t208;
    c[28] = t73;
    c[29] = t209;
    c[30] = t102;
    c[31] = t183;
}

static void synth(const s32 *s, s32 *vc, s16 *out)
{
    /* matrixing: V[i] = sum_k cos((16 + i)(2k + 1) pi / 64) s[k] (Q24) for i = 0..63, from the DCT C of s:
       V[i] = C[16 + i] for i < 16, 0 for i = 16, -C[48 - i] for 17 <= i < 48, -C[i - 48] for i >= 48 */
    s32 c[32];
    dct32(s, c);                        /* the DCT in Q22 */
    s32 *vv = vc + v_at;                /* (64 entries from v_at: never wraps, v_at is a multiple of 64) */
    for (int i = 0; i < 16; i++)
        vv[i] = c[16 + i] * 4;          /* Q22 -> Q24 */
    vv[16] = 0;
    for (int i = 17; i < 48; i++)
        vv[i] = -c[48 - i] * 4;
    for (int i = 48; i < 64; i++)
        vv[i] = -c[i - 48] * 4;
    /* window: out[j] = sum over 16 taps of V x D (Q24 x Q16 -> Q15, 64-bit sums) */
    for (int j = 0; j < 32; j++) {
        dsp_mac_set(vc[(v_at + j) & 1023], window[j]);
        dsp_mac_add(vc[(v_at + 96 + j) & 1023], window[32 + j]);
        for (int i = 1; i < 8; i++) {
            dsp_mac_add(vc[(v_at + i * 128 + j) & 1023], window[i * 64 + j]);
            dsp_mac_add(vc[(v_at + i * 128 + 96 + j) & 1023], window[i * 64 + 32 + j]);
        }
        s32 o = dsp_mac_shift25();
        out[2 * j] = (s16)(o > 32767 ? 32767 : o < -32768 ? -32768 : o);
    }
}

/* ---- a frame ---- */
int mp2_dual_second;                    /* dual channel (two languages): 0 = the first on both sides, 1 = the second */

/* 32 samples of each channel (Q28) out as 32 stereo frames at o; mono: one synthesis on both sides; dual
   channel (mode 2, two programmes): one of them on both */
static void out32(const s32 *s0, const s32 *s1, int nch, int mode, s16 *o)
{
    int one = nch == 1 ? 0 : mode == 2 ? (mp2_dual_second ? 1 : 0) : -1;
    v_at = (v_at - 64) & 1023;
    if (one >= 0) {
        synth(one ? s1 : s0, v[0], o);
        for (int j = 0; j < 32; j++)
            o[2 * j + 1] = o[2 * j];
    } else {
        synth(s0, v[0], o);
        synth(s1, v[1], o + 1);
    }
}

/* Layer I (11172-3 2.4.1.5, 2.4.3.2): 4-bit allocations (nb = a + 1 bits a sample), one scale factor a
   subband for the frame, 12 sample times of 32 subbands */
static int decode_l1(struct bits *b, const struct mp2_header *hd, int mode, int ext, s16 *out)
{
    int nch = hd->channels, bound = mode == 1 ? (ext + 1) * 4 : 32;
    u8 nb[2][32], sf[2][32];
    if (nch == 1)
        bound = 32;
    for (int sb = 0; sb < 32; sb++)
        for (int ch = 0; ch < nch; ch++) {
            u32 a = sb < bound || ch == 0 ? get(b, 4) : nb[0][sb] ? nb[0][sb] - 1u : 0;
            if (a == 15)
                return -1;              /* (forbidden) */
            nb[ch][sb] = (u8)(a ? a + 1 : 0);
        }
    for (int sb = 0; sb < 32; sb++)
        for (int ch = 0; ch < nch; ch++)
            sf[ch][sb] = nb[ch][sb] ? (u8)get(b, 6) : 63;
    if (b->at > b->end)
        return -1;
    for (int t = 0; t < 12; t++) {
        s32 sbs[2][32], frac[32];
        for (int sb = 0; sb < 32; sb++) {
            for (int ch = 0; ch < nch; ch++) {
                int n = nb[ch][sb];
                if (!n) {
                    sbs[ch][sb] = 0;
                    continue;
                }
                if (sb < bound || ch == 0) {
                    u32 code = get(b, n), levels = (1u << n) - 1;
                    frac[sb] = (s32)(2 * code - (levels - 1)) * inv_l1[n];        /* Q30 */
                }
                int idx = sf[ch][sb];
                sbs[ch][sb] = idx >= 63 ? 0 : (s32)(((long long)frac[sb] * (s32)(sf_base[idx % 3] >> (idx / 3))) >> 31);
            }
            if (nch == 1)
                sbs[1][sb] = 0;
        }
        out32(sbs[0], sbs[1], nch, mode, out + t * 64);
    }
    return b->at > b->end ? -1 : 0;
}

int mp2_decode(const u8 *frame, const struct mp2_header *hd, s16 *out)
{
    if (!ready) {
        setup();
        mp2_reset();
    }
    struct bits b = {frame, 32, hd->bytes * 8};
    if (!(frame[1] & 1))
        b.at += 16;                     /* (the CRC: not checked) */
    int mode = frame[3] >> 6, ext = (frame[3] >> 4) & 3, nch = hd->channels;
    if (hd->layer == 1)
        return decode_l1(&b, hd, mode, ext, out);
    const u8 *table;
    int sblimit;
    if (hd->lsf) {
        table = alloc_lsf;
        sblimit = 30;
    } else {
        u32 per = hd->bitrate / (u32)nch;
        if (per <= 48) {
            table = alloc_low;
            sblimit = hd->rate == 32000 ? 12 : 8;
        } else {
            table = alloc_high;
            sblimit = per <= 80 || hd->rate == 48000 ? 27 : 30;
        }
    }
    int bound = mode == 1 ? (ext + 1) * 4 : sblimit;
    if (nch == 1 || bound > sblimit)
        bound = sblimit;
    u8 cls[2][32], scfsi[2][32], sf[2][32][3];
    for (int sb = 0; sb < sblimit; sb++) {
        int nbal = table[sb] >> 4, row = table[sb] & 15;
        for (int ch = 0; ch < nch; ch++) {
            if (sb < bound || ch == 0)
                cls[ch][sb] = classes_of[row][get(&b, nbal)];
            else
                cls[ch][sb] = cls[0][sb];
        }
    }
    for (int sb = 0; sb < sblimit; sb++)
        for (int ch = 0; ch < nch; ch++)
            scfsi[ch][sb] = cls[ch][sb] ? (u8)get(&b, 2) : 0;
    for (int sb = 0; sb < sblimit; sb++)
        for (int ch = 0; ch < nch; ch++) {
            if (!cls[ch][sb])
                continue;
            u8 *f = sf[ch][sb];
            switch (scfsi[ch][sb]) {
            case 0: f[0] = (u8)get(&b, 6); f[1] = (u8)get(&b, 6); f[2] = (u8)get(&b, 6); break;
            case 1: f[0] = f[1] = (u8)get(&b, 6); f[2] = (u8)get(&b, 6); break;
            case 2: f[0] = f[1] = f[2] = (u8)get(&b, 6); break;
            default: f[0] = (u8)get(&b, 6); f[1] = f[2] = (u8)get(&b, 6); break;
            }
        }
    if (b.at > b.end)
        return -1;
    s32 sbs[2][3][32];                  /* the three samples of each subband, per channel (Q28) */
    for (int ch = 0; ch < nch; ch++)    /* (the subbands from sblimit up stay 0: never written below) */
        for (int i = 0; i < 3; i++)
            for (int sb = sblimit; sb < 32; sb++)
                sbs[ch][i][sb] = 0;
    for (int gr = 0; gr < 12; gr++) {
        int part = gr >> 2;
        for (int sb = 0; sb < sblimit; sb++) {
            s32 frac[2][3];             /* each channel's three samples before their scale factor (Q30) */
            for (int ch = 0; ch < nch; ch++) {
                int c = cls[ch][sb];
                if (!c) {
                    frac[ch][0] = frac[ch][1] = frac[ch][2] = 0;
                    continue;
                }
                if (sb >= bound && ch == 1) {           /* (joint stereo: the samples are the first channel's) */
                    frac[1][0] = frac[0][0], frac[1][1] = frac[0][1], frac[1][2] = frac[0][2];
                    continue;
                }
                u32 levels = classes[c].levels, code[3];
                if (classes[c].grouped) {
                    u32 w = get(&b, classes[c].bits);
                    code[0] = w % levels, w /= levels;
                    code[1] = w % levels;
                    code[2] = w / levels;
                } else {
                    code[0] = get(&b, classes[c].bits);
                    code[1] = get(&b, classes[c].bits);
                    code[2] = get(&b, classes[c].bits);
                }
                for (int i = 0; i < 3; i++)
                    frac[ch][i] = (s32)(2 * code[i] - (levels - 1)) * inv_levels[c];
            }
            for (int ch = 0; ch < nch; ch++) {
                int idx = cls[ch][sb] ? sf[ch][sb][part] : 63;
                s32 scale = idx >= 63 ? 0 : (s32)(sf_base[idx % 3] >> (idx / 3));      /* Q29 */
                for (int i = 0; i < 3; i++)
                    sbs[ch][i][sb] = (s32)(((long long)frac[ch][i] * scale) >> 31);    /* Q28 */
            }
        }
        for (int i = 0; i < 3; i++)
            out32(sbs[0][i], sbs[1][i], nch, mode, out + (gr * 3 + i) * 64);
    }
    return b.at > b.end ? -1 : 0;
}

/* ---- linear resampling to 48 kHz, interleaved stereo ---- */
int mp2_resample(const s16 *in, int n, u32 rate, s16 *out)
{
    static u32 phase;                   /* Q16 position between `last` (0) and in[0] (1.0) */
    static s16 last[2];
    u32 step = (rate << 16) / 48000u;   /* (rate <= 48000: no overflow) */
    int k = 0;
    for (;;) {
        u32 at = phase >> 16;           /* 0: between last and in[0]; i: between in[i - 1] and in[i] */
        if ((int)at >= n)
            break;
        u32 f = phase & 0xFFFF;
        for (int c = 0; c < 2; c++) {
            s32 a = at ? in[2 * (at - 1) + c] : last[c], b = in[2 * at + c];
            out[2 * k + c] = (s16)(a + (((b - a) * (s32)(f >> 1)) >> 15));    /* (15 bits of f: 65535 x 65535
                                                                                   would not fit in 32) */
        }
        k++;
        phase += step;
    }
    phase -= (u32)n << 16;
    if (n) {
        last[0] = in[2 * (n - 1)];
        last[1] = in[2 * (n - 1) + 1];
    }
    return k;
}
