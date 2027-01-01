/* tables/iso6937.h: the accents of ISO 6937 (EN 300 468 annex A); included by dvb/text.c only */
/* accent byte -> {letters, composed Latin-1 code points} for the common cases; else letter + combining mark */
static const struct { uint8_t acc; uint16_t comb; const char *base; const uint8_t *comp; } iso6937_accents[] = {
    { 0xC1, 0x0300, "AEIOUaeiou",  (const uint8_t *)"\xC0\xC8\xCC\xD2\xD9\xE0\xE8\xEC\xF2\xF9" },
    { 0xC2, 0x0301, "AEIOUYaeiouy", (const uint8_t *)"\xC1\xC9\xCD\xD3\xDA\xDD\xE1\xE9\xED\xF3\xFA\xFD" },
    { 0xC3, 0x0302, "AEIOUaeiou",  (const uint8_t *)"\xC2\xCA\xCE\xD4\xDB\xE2\xEA\xEE\xF4\xFB" },
    { 0xC4, 0x0303, "ANOano",      (const uint8_t *)"\xC3\xD1\xD5\xE3\xF1\xF5" },
    { 0xC5, 0x0304, "",            (const uint8_t *)"" },
    { 0xC6, 0x0306, "",            (const uint8_t *)"" },
    { 0xC7, 0x0307, "",            (const uint8_t *)"" },
    { 0xC8, 0x0308, "AEIOUaeiouy", (const uint8_t *)"\xC4\xCB\xCF\xD6\xDC\xE4\xEB\xEF\xF6\xFC\xFF" },
    { 0xCA, 0x030A, "Aa",          (const uint8_t *)"\xC5\xE5" },
    { 0xCB, 0x0327, "Cc",          (const uint8_t *)"\xC7\xE7" },
    { 0xCD, 0x030B, "",            (const uint8_t *)"" },
    { 0xCE, 0x0328, "",            (const uint8_t *)"" },
    { 0xCF, 0x030C, "",            (const uint8_t *)"" },
};
