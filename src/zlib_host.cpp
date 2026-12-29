// zlib_host.cpp -- zlib for the game. The game's z_stream has the ARM64 (LP64) layout; we keep
// a host z_stream per game stream (pointer stored in the game's `state` field) and copy the
// public fields across on every call. The game's zalloc/zfree are not used (zlib's internal
// memory is private to the host side).
#include "host.h"

#include "zlib.h"

// guest z_stream offsets
enum { G_NEXT_IN = 0, G_AVAIL_IN = 8, G_TOTAL_IN = 16, G_NEXT_OUT = 24, G_AVAIL_OUT = 32, G_TOTAL_OUT = 40,
       G_MSG = 48, G_STATE = 56, G_DATA_TYPE = 88, G_ADLER = 96 };

static z_stream *HS(u64 g) { return (z_stream *)(uintptr_t)rd<u64>(g + G_STATE); }

static void to_host(u64 g, z_stream *h) {
    h->next_in = (Bytef *)(uintptr_t)rd<u64>(g + G_NEXT_IN);
    h->avail_in = rd<u32>(g + G_AVAIL_IN);
    h->next_out = (Bytef *)(uintptr_t)rd<u64>(g + G_NEXT_OUT);
    h->avail_out = rd<u32>(g + G_AVAIL_OUT);
}
static void to_guest(u64 g, z_stream *h) {
    wr<u64>(g + G_NEXT_IN, gptr(h->next_in));
    wr<u32>(g + G_AVAIL_IN, h->avail_in);
    wr<u64>(g + G_TOTAL_IN, h->total_in);
    wr<u64>(g + G_NEXT_OUT, gptr(h->next_out));
    wr<u32>(g + G_AVAIL_OUT, h->avail_out);
    wr<u64>(g + G_TOTAL_OUT, h->total_out);
    wr<u64>(g + G_MSG, gptr(h->msg));
    wr<i32>(g + G_DATA_TYPE, h->data_type);
    wr<u64>(g + G_ADLER, h->adler);
}
static z_stream *new_host(u64 g) {
    z_stream *h = new z_stream();
    h->zalloc = Z_NULL;
    h->zfree = Z_NULL;
    h->opaque = Z_NULL;
    to_host(g, h);
    wr<u64>(g + G_STATE, gptr(h));
    return h;
}

static int g_inflateInit2(u64 g, int wbits, const char *, int) { z_stream *h = new_host(g); int r = inflateInit2(h, wbits); to_guest(g, h); return r; }
static int g_inflateInit(u64 g, const char *v, int s) { return g_inflateInit2(g, 15, v, s); }
static int g_inflate(u64 g, int flush) { z_stream *h = HS(g); to_host(g, h); int r = inflate(h, flush); to_guest(g, h); return r; }
static int g_inflateReset(u64 g) { z_stream *h = HS(g); int r = inflateReset(h); to_guest(g, h); return r; }
static int g_inflateEnd(u64 g) {
    z_stream *h = HS(g);
    if (!h) return Z_STREAM_ERROR;
    int r = inflateEnd(h);
    delete h;
    wr<u64>(g + G_STATE, 0);
    return r;
}
static int g_deflateInit2(u64 g, int level, int method, int wbits, int mem, int strategy, const char *, int) {
    z_stream *h = new_host(g);
    int r = deflateInit2(h, level, method, wbits, mem, strategy);
    to_guest(g, h);
    return r;
}
static int g_deflateInit(u64 g, int level, const char *v, int s) { return g_deflateInit2(g, level, Z_DEFLATED, 15, 8, Z_DEFAULT_STRATEGY, v, s); }
static int g_deflate(u64 g, int flush) { z_stream *h = HS(g); to_host(g, h); int r = deflate(h, flush); to_guest(g, h); return r; }
static int g_deflateReset(u64 g) { z_stream *h = HS(g); int r = deflateReset(h); to_guest(g, h); return r; }
static int g_deflateEnd(u64 g) {
    z_stream *h = HS(g);
    if (!h) return Z_STREAM_ERROR;
    int r = deflateEnd(h);
    delete h;
    wr<u64>(g + G_STATE, 0);
    return r;
}
static u64 g_crc32(u64 crc, u64 buf, u32 len) { return crc32((uLong)crc, (const Bytef *)buf, len); }
static u64 g_zlibVersion() { return gptr(zlibVersion()); }

void register_zlib() {
    HOSTF("inflateInit2_", g_inflateInit2); HOSTF("inflateInit_", g_inflateInit); HOSTF("inflate", g_inflate);
    HOSTF("inflateReset", g_inflateReset); HOSTF("inflateEnd", g_inflateEnd);
    HOSTF("deflateInit2_", g_deflateInit2); HOSTF("deflateInit_", g_deflateInit); HOSTF("deflate", g_deflate);
    HOSTF("deflateReset", g_deflateReset); HOSTF("deflateEnd", g_deflateEnd);
    HOSTF("crc32", g_crc32); HOSTF("zlibVersion", g_zlibVersion);
}
