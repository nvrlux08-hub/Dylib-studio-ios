/* Regex-ish pattern scanning over 2 MiB of generated log text,
 * REGEX_REPS full scans. Three hand-written matchers standing in for
 * common regex shapes:
 *   email:  [A-Za-z][A-Za-z0-9._]*@[A-Za-z]+\.(com|org|net|io)
 *   date:   [0-9]{4}-[0-9]{2}-[0-9]{2}  (with range validation)
 *   hex:    0x[0-9a-fA-F]+
 * plus a substring search (Boyer-Moore-Horspool) for a needle.
 * Stresses: per-byte classification branches, backtracking-lite
 * rescans, table lookups — text-processing library shape.
 * Scratch: [0, REGEX_BYTES) text. */
#include "realistic_common.h"

static int is_alpha(uint8_t c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static int is_digit(uint8_t c) { return c >= '0' && c <= '9'; }
static int is_alnum(uint8_t c) { return is_alpha(c) || is_digit(c); }
static int is_hexd(uint8_t c) {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/* Try email match at p; return match length or 0. */
static uint32_t match_email(const uint8_t *p, const uint8_t *end) {
    const uint8_t *q = p;
    if (q >= end || !is_alpha(*q)) return 0;
    q++;
    while (q < end && (is_alnum(*q) || *q == '.' || *q == '_' || *q == '-')) q++;
    if (q >= end || *q != '@') return 0;
    q++;
    const uint8_t *dom = q;
    while (q < end && is_alpha(*q)) q++;
    if (q == dom || q >= end || *q != '.') return 0;
    q++;
    static const char tlds[][4] = { "com", "org", "net", "io" };
    for (int t = 0; t < 4; t++) {
        const char *s = tlds[t];
        const uint8_t *r = q;
        while (*s && r < end && *r == (uint8_t)*s) { r++; s++; }
        if (!*s && (r >= end || !is_alpha(*r))) return (uint32_t)(r - p);
    }
    return 0;
}
static uint32_t match_date(const uint8_t *p, const uint8_t *end) {
    if (end - p < 10) return 0;
    for (int i = 0; i < 4; i++) if (!is_digit(p[i])) return 0;
    if (p[4] != '-' || !is_digit(p[5]) || !is_digit(p[6]) ||
        p[7] != '-' || !is_digit(p[8]) || !is_digit(p[9])) return 0;
    int month = (p[5] - '0') * 10 + (p[6] - '0');
    int day = (p[8] - '0') * 10 + (p[9] - '0');
    if (month < 1 || month > 12 || day < 1 || day > 31) return 0;
    return 10; /* caller ensures preceding byte is not a digit */
}
static uint32_t match_hex(const uint8_t *p, const uint8_t *end) {
    if (end - p < 3 || p[0] != '0' || p[1] != 'x') return 0;
    const uint8_t *q = p + 2;
    if (!is_hexd(*q)) return 0;
    while (q < end && is_hexd(*q)) q++;
    return (uint32_t)(q - p);
}

static void gen_text(uint8_t *buf, uint32_t n) {
    static const char frag[][72] = {
        "2026-12-22T23:59:01 INFO worker-7 request handled in 12ms ",
        "user alice.smith@example.com logged in from 0x7f3a9c10 ",
        "WARN cache miss ratio=0.42 shard=17 key=user:88123 ",
        "bob_jones@test.org uploaded report-2025-01-31.pdf size=9182 ",
        "ERROR connection reset by peer fd=0x2a retry=3 backoff=250ms ",
        "carol@sub.domain.net GET /api/v2/items?id=4471 status=200 ",
        "DEBUG gc pause 4ms heap=0xdeadbeef young=128M old=512M ",
        "dave-99@x.io scheduled job at 2027-06-15T08:30:00Z ",
        "plain log line with no interesting tokens at all here ",
        "mallory@evil.example.com attempted 0xZZZ invalid hex token ",
        "date-like 2026-13-45 invalid month and 99-01-01 short year ",
        "erin@corp.io and frank@corp.com both acked 2026-02-28 ",
    };
    uint32_t s = 0xFEEDFACEu, pos = 0;
    while (pos < n) {
        uint32_t r = bench_lcg(&s);
        const char *f = frag[r % 12];
        while (*f && pos < n) buf[pos++] = (uint8_t)*f++;
        /* sprinkle a pseudo-random token */
        if ((r & 3) == 0) {
            uint32_t v = bench_lcg(&s);
            const char *hexd = "0123456789abcdef";
            if (pos + 11 < n) {
                buf[pos++] = '0'; buf[pos++] = 'x';
                for (int i = 0; i < 8; i++) buf[pos++] = (uint8_t)hexd[(v >> (i * 4)) & 15];
                buf[pos++] = ' ';
            }
        }
        if (pos < n) buf[pos++] = '\n';
    }
}

uint64_t bench_run_regex(uint8_t *scratch, uint64_t scratch_size) {
    if (scratch_size < REGEX_BYTES + 4096) return 0xBAD1ull;
    uint8_t *text = scratch;
    gen_text(text, REGEX_BYTES);
    const uint8_t *end = text + REGEX_BYTES;

    /* Horspool skip table for needle "example.com" */
    static const char needle[] = "example.com";
    const uint32_t nlen = 11;
    uint8_t skip[256];
    for (int i = 0; i < 256; i++) skip[i] = (uint8_t)nlen;
    for (uint32_t i = 0; i + 1 < nlen; i++) skip[(uint8_t)needle[i]] = (uint8_t)(nlen - 1 - i);

    uint64_t acc = 0;
    for (int rep = 0; rep < REGEX_REPS; rep++) {
        uint64_t emails = 0, dates = 0, hexes = 0, needles = 0;
        uint64_t pos_hash = 0xcbf29ce484222325ull;
        const uint8_t *p = text;
        while (p < end) {
            uint32_t m = 0;
            uint8_t c = *p;
            if (is_alpha(c)) m = match_email(p, end);
            if (m) { emails++; pos_hash = bench_mix(pos_hash, (uint64_t)(p - text)); p += m; continue; }
            if (is_digit(c)) {
                if (p > text && !is_digit(p[-1])) m = match_date(p, end);
                if (m) { dates++; pos_hash = bench_mix(pos_hash, (uint64_t)(p - text) ^ 0xDA7Eull); p += m; continue; }
                m = match_hex(p, end);
                if (m) { hexes++; pos_hash = bench_mix(pos_hash, (uint64_t)(p - text) ^ 0xBEEFull); p += m; continue; }
            }
            p++;
        }
        /* Horspool substring search */
        const uint8_t *q = text;
        while (q + nlen <= end) {
            uint32_t i = nlen;
            while (i > 0 && q[i - 1] == (uint8_t)needle[i - 1]) i--;
            if (i == 0) { needles++; q += 1; }
            else q += skip[q[nlen - 1]];
        }
        acc = bench_mix(acc, emails + (dates << 20) + (hexes << 40));
        acc = bench_mix(acc, needles);
        acc = bench_mix(acc, pos_hash);
        text[rep * 4099] ^= 1; /* perturb: may create/destroy a token */
    }
    return acc;
}
