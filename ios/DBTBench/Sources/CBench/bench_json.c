/* JSON parse: generate a deterministic ~512 KiB JSON document (array
 * of objects with nested arrays/objects, strings with escapes,
 * integers, scaled decimals, booleans, null), then fully parse it
 * JSON_REPS times with a validating recursive-descent parser.
 * Stresses: byte-at-a-time branchy scanning, string compare, number
 * parsing, recursion, data-dependent control flow — the shape of real
 * app/library code, unlike the synthetic loops.
 * Scratch: [0, JSON_BYTES) document. */
#include "realistic_common.h"

/* ---- document generation (deterministic) ---- */
typedef struct { char *buf; uint32_t cap, pos; } writer;
static void wch(writer *w, char c) { if (w->pos < w->cap) w->buf[w->pos++] = c; }
static void wstr(writer *w, const char *s) { while (*s) wch(w, *s++); }
static void wuint(writer *w, uint32_t v) {
    char tmp[12]; int n = 0;
    if (!v) { wch(w, '0'); return; }
    while (v) { tmp[n++] = (char)('0' + v % 10); v /= 10; }
    while (n) wch(w, tmp[--n]);
}

static uint32_t gen_json(char *buf, uint32_t cap) {
    static const char names[][8] = {
        "alpha", "bravo", "charlie", "delta", "echo", "foxtrot",
        "golf", "hotel", "india", "juliet", "kilo", "lima"
    };
    writer w = { buf, cap, 0 };
    uint32_t s = 0xC0FFEE11u;
    wstr(&w, "{\"version\":3,\"items\":[");
    uint32_t id = 0;
    for (;;) {
        /* one record is < 220 bytes; stop with room for the trailer */
        if (w.pos + 256 > cap) break;
        if (id) wch(&w, ',');
        uint32_t r1 = bench_lcg(&s), r2 = bench_lcg(&s), r3 = bench_lcg(&s);
        wstr(&w, "{\"id\":"); wuint(&w, id);
        wstr(&w, ",\"name\":\""); wstr(&w, names[r1 % 12]);
        wch(&w, '_'); wuint(&w, r1 >> 8 & 0xFFFF);
        wstr(&w, "\",\"score\":"); wuint(&w, r2 % 100000);
        wstr(&w, ",\"ratio\":"); wuint(&w, r2 % 10); wch(&w, '.');
        wuint(&w, 100 + r3 % 900);
        wstr(&w, ",\"active\":"); wstr(&w, (r3 & 1) ? "true" : "false");
        wstr(&w, ",\"tags\":[\""); wstr(&w, names[r3 % 12]);
        wstr(&w, "\",\"x\\u00e9y\",\""); wstr(&w, names[(r3 >> 4) % 12]);
        wstr(&w, "\"],\"meta\":{\"depth\":"); wuint(&w, r1 % 7);
        wstr(&w, ",\"note\":"); 
        if (r2 & 2) wstr(&w, "null"); else { wch(&w, '"'); wstr(&w, names[(r2 >> 5) % 12]); wch(&w, '"'); }
        wstr(&w, "}}");
        id++;
    }
    wstr(&w, "],\"count\":"); wuint(&w, id); wch(&w, '}');
    return w.pos;
}

/* ---- validating recursive-descent parser ---- */
typedef struct {
    const char *p, *end;
    int err;
    uint64_t numbers;      /* count of numeric literals          */
    uint64_t number_sum;   /* sum of integer parts + scaled frac */
    uint64_t strings;      /* count of strings (keys + values)   */
    uint64_t string_bytes; /* total decoded string length        */
    uint64_t objects, arrays, literals;
    uint64_t key_hash;     /* FNV over object keys               */
} parser;

static void skip_ws(parser *ps) {
    while (ps->p < ps->end &&
           (*ps->p == ' ' || *ps->p == '\n' || *ps->p == '\t' || *ps->p == '\r'))
        ps->p++;
}
static int expect(parser *ps, char c) {
    skip_ws(ps);
    if (ps->p < ps->end && *ps->p == c) { ps->p++; return 1; }
    ps->err = 1; return 0;
}
/* Parse a string; if hash_out != NULL, FNV-1a the decoded bytes. */
static void parse_string(parser *ps, uint64_t *hash_out) {
    if (!expect(ps, '"')) return;
    uint64_t h = 0xcbf29ce484222325ull, len = 0;
    while (ps->p < ps->end) {
        char c = *ps->p++;
        if (c == '"') break;
        if (c == '\\') {
            if (ps->p >= ps->end) { ps->err = 1; return; }
            char e = *ps->p++;
            if (e == 'u') {
                uint32_t cp = 0;
                for (int i = 0; i < 4; i++) {
                    if (ps->p >= ps->end) { ps->err = 1; return; }
                    char d = *ps->p++;
                    cp <<= 4;
                    if (d >= '0' && d <= '9') cp |= (uint32_t)(d - '0');
                    else if (d >= 'a' && d <= 'f') cp |= (uint32_t)(d - 'a' + 10);
                    else if (d >= 'A' && d <= 'F') cp |= (uint32_t)(d - 'A' + 10);
                    else { ps->err = 1; return; }
                }
                c = (char)(cp & 0x7F);
            } else if (e == 'n') c = '\n';
            else if (e == 't') c = '\t';
            else c = e; /* \" \\ \/ \b \f \r approximated: value only feeds hash/len */
        }
        h = (h ^ (uint8_t)c) * 0x100000001b3ull;
        len++;
    }
    ps->strings++;
    ps->string_bytes += len;
    if (hash_out) *hash_out = h;
}
static void parse_number(parser *ps) {
    skip_ws(ps);
    int neg = 0;
    if (ps->p < ps->end && *ps->p == '-') { neg = 1; ps->p++; }
    uint64_t v = 0; int digits = 0;
    while (ps->p < ps->end && *ps->p >= '0' && *ps->p <= '9') {
        v = v * 10 + (uint64_t)(*ps->p++ - '0'); digits++;
    }
    uint64_t scaled = v * 1000;
    if (ps->p < ps->end && *ps->p == '.') {
        ps->p++;
        uint64_t frac = 0, place = 100;
        while (ps->p < ps->end && *ps->p >= '0' && *ps->p <= '9') {
            if (place) { frac += (uint64_t)(*ps->p - '0') * place; place /= 10; }
            ps->p++; digits++;
        }
        scaled += frac;
    }
    if (ps->p < ps->end && (*ps->p == 'e' || *ps->p == 'E')) {
        ps->p++;
        if (ps->p < ps->end && (*ps->p == '+' || *ps->p == '-')) ps->p++;
        int exp = 0;
        while (ps->p < ps->end && *ps->p >= '0' && *ps->p <= '9')
            exp = exp * 10 + (*ps->p++ - '0');
        while (exp-- > 0) scaled *= 10;
    }
    if (!digits) { ps->err = 1; return; }
    ps->numbers++;
    ps->number_sum += neg ? (uint64_t)(-(int64_t)scaled) : scaled;
}
static void parse_value(parser *ps, int depth);
static void parse_object(parser *ps, int depth) {
    if (!expect(ps, '{')) return;
    ps->objects++;
    skip_ws(ps);
    if (ps->p < ps->end && *ps->p == '}') { ps->p++; return; }
    for (;;) {
        uint64_t kh = 0;
        parse_string(ps, &kh);
        ps->key_hash = bench_mix(ps->key_hash, kh);
        if (ps->err || !expect(ps, ':')) return;
        parse_value(ps, depth + 1);
        if (ps->err) return;
        skip_ws(ps);
        if (ps->p < ps->end && *ps->p == ',') { ps->p++; continue; }
        if (ps->p < ps->end && *ps->p == '}') { ps->p++; return; }
        ps->err = 1; return;
    }
}
static void parse_array(parser *ps, int depth) {
    if (!expect(ps, '[')) return;
    ps->arrays++;
    skip_ws(ps);
    if (ps->p < ps->end && *ps->p == ']') { ps->p++; return; }
    for (;;) {
        parse_value(ps, depth + 1);
        if (ps->err) return;
        skip_ws(ps);
        if (ps->p < ps->end && *ps->p == ',') { ps->p++; continue; }
        if (ps->p < ps->end && *ps->p == ']') { ps->p++; return; }
        ps->err = 1; return;
    }
}
static int match_lit(parser *ps, const char *lit) {
    const char *p = ps->p;
    while (*lit) {
        if (p >= ps->end || *p != *lit) return 0;
        p++; lit++;
    }
    ps->p = p;
    return 1;
}
static void parse_value(parser *ps, int depth) {
    if (depth > 64) { ps->err = 1; return; }
    skip_ws(ps);
    if (ps->p >= ps->end) { ps->err = 1; return; }
    char c = *ps->p;
    if (c == '{') parse_object(ps, depth);
    else if (c == '[') parse_array(ps, depth);
    else if (c == '"') parse_string(ps, NULL);
    else if (c == 't') { if (match_lit(ps, "true")) ps->literals++; else ps->err = 1; }
    else if (c == 'f') { if (match_lit(ps, "false")) ps->literals++; else ps->err = 1; }
    else if (c == 'n') { if (match_lit(ps, "null")) ps->literals++; else ps->err = 1; }
    else parse_number(ps);
}

uint64_t bench_run_json(uint8_t *scratch, uint64_t scratch_size) {
    if (scratch_size < JSON_BYTES + 4096) return 0xBAD1ull;
    char *doc = (char *)scratch;
    uint32_t len = gen_json(doc, JSON_BYTES);
    uint64_t acc = bench_mix(0, len);
    for (int rep = 0; rep < JSON_REPS; rep++) {
        parser ps = { doc, doc + len, 0, 0, 0, 0, 0, 0, 0, 0, 0x1234567ull };
        parse_value(&ps, 0);
        skip_ws(&ps);
        if (ps.err || ps.p != ps.end) return 0xBAD2ull;
        acc = bench_mix(acc, ps.numbers);
        acc = bench_mix(acc, ps.number_sum);
        acc = bench_mix(acc, ps.strings + (ps.string_bytes << 20));
        acc = bench_mix(acc, ps.objects + (ps.arrays << 16) + (ps.literals << 32));
        acc = bench_mix(acc, ps.key_hash);
        /* perturb one digit deterministically so reps are not identical
         * work: flip the first digit at/after a rep-dependent offset */
        for (uint32_t i = 1024 + (uint32_t)rep * 7919; i < len; i++) {
            if (doc[i] >= '0' && doc[i] <= '9') {
                doc[i] = (char)('0' + ((doc[i] - '0' + 1) % 10));
                break;
            }
        }
    }
    return acc;
}
