// zipread.cpp -- see zipread.h
#include "zipread.h"
#include "fsutil.h"

#include <cstring>
#include <zlib.h>

static uint16_t le16(const unsigned char *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const unsigned char *p) { return (uint32_t)le16(p) | (uint32_t)le16(p + 2) << 16; }

ZipReader::~ZipReader() { close(); }
void ZipReader::close() {
    if (f) fclose(f);
    f = nullptr;
    list.clear();
}

bool ZipReader::open(const std::string &path) {
    close();
    f = fs_fopen(path, "rb");
    if (!f) { error = "cannot open " + path; return false; }
    // the end-of-central-directory record is in the last 64 KB + 22 bytes
    fseek(f, 0, SEEK_END);
    long long size = ftell64(f);
    long long tail = size < 65557 ? size : 65557;
    std::vector<unsigned char> b((size_t)tail);
    fseek64(f, size - tail);
    if (fread(b.data(), 1, b.size(), f) != b.size()) { error = "read error"; return false; }
    long long eocd = -1;
    for (long long i = tail - 22; i >= 0; i--)
        if (le32(&b[(size_t)i]) == 0x06054b50) { eocd = i; break; }
    if (eocd < 0) { error = "not a zip file"; return false; }
    uint32_t cd_size = le32(&b[(size_t)eocd + 12]), cd_off = le32(&b[(size_t)eocd + 16]);
    uint16_t count = le16(&b[(size_t)eocd + 10]);
    std::vector<unsigned char> cd(cd_size);
    fseek64(f, cd_off);
    if (fread(cd.data(), 1, cd.size(), f) != cd.size()) { error = "read error"; return false; }
    size_t p = 0;
    for (unsigned i = 0; i < count && p + 46 <= cd.size(); i++) {
        if (le32(&cd[p]) != 0x02014b50) { error = "bad central directory"; return false; }
        ZipEntry e;
        e.method = le16(&cd[p + 10]);
        e.csize = le32(&cd[p + 20]);
        e.usize = le32(&cd[p + 24]);
        uint16_t nl = le16(&cd[p + 28]), xl = le16(&cd[p + 30]), cl = le16(&cd[p + 32]);
        e.local_offset = le32(&cd[p + 42]);
        if (p + 46 + nl > cd.size()) break;
        e.name.assign((const char *)&cd[p + 46], nl);
        list.push_back(e);
        p += 46 + nl + xl + cl;
    }
    return true;
}

const ZipEntry *ZipReader::find(const std::string &name) const {
    for (auto &e : list)
        if (e.name == name) return &e;
    return nullptr;
}

bool ZipReader::data_offset(const ZipEntry &e, uint64_t &off) {
    unsigned char h[30];
    fseek64(f, (long long)e.local_offset);
    if (fread(h, 1, 30, f) != 30 || le32(h) != 0x04034b50) { error = "bad local header: " + e.name; return false; }
    off = e.local_offset + 30 + le16(h + 26) + le16(h + 28);
    return true;
}

bool ZipReader::stream(const ZipEntry &e, const std::function<bool(const char *, size_t)> &sink) {
    uint64_t off;
    if (!f || !data_offset(e, off)) return false;
    fseek64(f, (long long)off);
    std::vector<char> in(1 << 16), out(1 << 17);
    uint64_t left = e.csize;
    if (e.method == 0) {
        while (left) {
            size_t n = (size_t)(left < in.size() ? left : in.size());
            if (fread(in.data(), 1, n, f) != n) { error = "read error: " + e.name; return false; }
            if (!sink(in.data(), n)) return false;
            left -= n;
        }
        return true;
    }
    if (e.method != 8) { error = "unsupported compression in " + e.name; return false; }
    z_stream z{};
    if (inflateInit2(&z, -MAX_WBITS) != Z_OK) { error = "zlib error"; return false; }
    int r = Z_OK;
    while (r != Z_STREAM_END) {
        if (z.avail_in == 0) {
            if (!left) break;
            size_t n = (size_t)(left < in.size() ? left : in.size());
            if (fread(in.data(), 1, n, f) != n) { r = Z_DATA_ERROR; break; }
            left -= n;
            z.next_in = (Bytef *)in.data();
            z.avail_in = (uInt)n;
        }
        z.next_out = (Bytef *)out.data();
        z.avail_out = (uInt)out.size();
        r = inflate(&z, Z_NO_FLUSH);
        if (r != Z_OK && r != Z_STREAM_END) break;
        size_t got = out.size() - z.avail_out;
        if (got && !sink(out.data(), got)) { inflateEnd(&z); return false; }
    }
    inflateEnd(&z);
    if (r != Z_STREAM_END) { error = "damaged data in " + e.name; return false; }
    return true;
}

bool ZipReader::read(const ZipEntry &e, std::string &out) {
    out.clear();
    out.reserve((size_t)e.usize);
    return stream(e, [&](const char *p, size_t n) { out.append(p, n); return true; });
}

bool ZipReader::extract(const ZipEntry &e, const std::string &path) {
    fs_mkdirs_for(path);
    std::string part = path + ".part";
    FILE *o = fs_fopen(part, "wb");
    if (!o) { error = "cannot write " + path; return false; }
    bool ok = stream(e, [&](const char *p, size_t n) {
        if (fwrite(p, 1, n, o) != n) { error = "disk full? writing " + path; return false; }
        return true;
    });
    if (fclose(o) != 0) ok = false;
    if (ok) ok = fs_replace(part, path);
    if (!ok) fs_remove(part);
    return ok;
}

bool zip_first_file_from_memory(const std::string &d, std::string &out) {
    const unsigned char *p = (const unsigned char *)d.data();
    if (d.size() < 30 || le32(p) != 0x04034b50) return false;
    uint16_t method = le16(p + 8);
    uint32_t csize = le32(p + 18), usize = le32(p + 22);
    size_t off = 30 + le16(p + 26) + le16(p + 28);
    if (le16(p + 6) & 8) {   // sizes in a trailing descriptor: take them from the central directory
        for (size_t i = d.size() >= 22 ? d.size() - 22 : 0; i > 0; i--) {
            if (le32(p + i) == 0x06054b50) {
                size_t cd = le32(p + i + 16);
                if (cd + 46 <= d.size()) { csize = le32(p + cd + 20); usize = le32(p + cd + 24); }
                break;
            }
        }
    }
    if (off + csize > d.size()) return false;
    if (method == 0) { out.assign(d, off, csize); return true; }
    if (method != 8) return false;
    out.assign(usize, '\0');
    z_stream z{};
    if (inflateInit2(&z, -MAX_WBITS) != Z_OK) return false;
    z.next_in = (Bytef *)(d.data() + off);
    z.avail_in = csize;
    z.next_out = (Bytef *)&out[0];
    z.avail_out = usize;
    int r = inflate(&z, Z_FINISH);
    inflateEnd(&z);
    return r == Z_STREAM_END;
}
