// apk.cpp -- see apk.h. Android's binary XML (AXML) and resource table (resources.arsc) are
// read here just far enough to list the manifest's <meta-data> and resolve @string values.
#include "apk.h"
#include "fsutil.h"
#include "zipread.h"

#include <cmath>
#include <cstring>
#include <map>
#include <vector>

const char *APK_EXPECTED_VERSION = "4.69.5";

static uint16_t u16at(const std::string &d, size_t o) { return o + 2 <= d.size() ? (uint16_t)((unsigned char)d[o] | (unsigned char)d[o + 1] << 8) : 0; }
static uint32_t u32at(const std::string &d, size_t o) { return o + 4 <= d.size() ? (uint32_t)u16at(d, o) | (uint32_t)u16at(d, o + 2) << 16 : 0; }

// ---- string pool (ResStringPool) -----------------------------------------------------------------
static void utf16_to_utf8(std::string &out, uint32_t c) {
    if (c < 0x80) out += (char)c;
    else if (c < 0x800) { out += (char)(0xC0 | c >> 6); out += (char)(0x80 | (c & 63)); }
    else if (c < 0x10000) { out += (char)(0xE0 | c >> 12); out += (char)(0x80 | (c >> 6 & 63)); out += (char)(0x80 | (c & 63)); }
    else { out += (char)(0xF0 | c >> 18); out += (char)(0x80 | (c >> 12 & 63)); out += (char)(0x80 | (c >> 6 & 63)); out += (char)(0x80 | (c & 63)); }
}
static std::vector<std::string> string_pool(const std::string &d, size_t at) {
    std::vector<std::string> r;
    uint32_t count = u32at(d, at + 8), flags = u32at(d, at + 16), start = u32at(d, at + 20);
    uint16_t hsize = u16at(d, at + 2);
    bool utf8 = flags & 0x100;
    for (uint32_t i = 0; i < count; i++) {
        size_t p = at + start + u32at(d, at + hsize + 4 * i);
        std::string s;
        if (utf8) {
            unsigned char a = (unsigned char)d[p++];
            if (a & 0x80) p++;                       // utf-16 length, unused
            size_t n = (unsigned char)d[p++];
            if (n & 0x80) n = (n & 0x7F) << 8 | (unsigned char)d[p++];
            if (p + n <= d.size()) s.assign(d, p, n);
        } else {
            size_t n = u16at(d, p); p += 2;
            if (n & 0x8000) { n = (n & 0x7FFF) << 16 | u16at(d, p); p += 2; }
            for (size_t k = 0; k < n; k++) {
                uint32_t c = u16at(d, p + 2 * k);
                if (c >= 0xD800 && c < 0xDC00 && k + 1 < n) { c = 0x10000 + ((c - 0xD800) << 10) + (u16at(d, p + 2 * k + 2) - 0xDC00); k++; }
                utf16_to_utf8(s, c);
            }
        }
        r.push_back(s);
    }
    return r;
}

// ---- resources.arsc: resource id -> value text --------------------------------------------------
struct ResTable {
    std::vector<std::string> values;                                  // global string pool
    std::map<uint32_t, std::pair<uint8_t, uint32_t>> res;             // id -> (dataType, data), default config preferred
    std::map<uint32_t, std::string> names;                            // id -> "type/key"
};
static void parse_arsc(const std::string &d, ResTable &t) {
    if (u16at(d, 0) != 0x0002) return;
    size_t p = u16at(d, 2);
    while (p + 8 <= d.size()) {
        uint16_t type = u16at(d, p);
        uint32_t size = u32at(d, p + 4);
        if (size < 8) break;
        if (type == 0x0001 && t.values.empty()) t.values = string_pool(d, p);
        if (type == 0x0200) {   // package
            uint32_t pkg = u32at(d, p + 8);
            std::vector<std::string> types = string_pool(d, p + u32at(d, p + 268));
            std::vector<std::string> keys = string_pool(d, p + u32at(d, p + 276));
            size_t q = p + u16at(d, p + 2), end = p + size;
            while (q + 8 <= end) {
                uint16_t ct = u16at(d, q);
                uint32_t cs = u32at(d, q + 4);
                if (cs < 8) break;
                if (ct == 0x0201) {   // type chunk: one configuration of one resource type
                    uint8_t tid = (uint8_t)d[q + 8], flags = (uint8_t)d[q + 9];
                    uint32_t count = u32at(d, q + 12), estart = u32at(d, q + 16);
                    uint32_t csize = u32at(d, q + 20);
                    bool deflt = true;
                    for (uint32_t k = 4; k < csize; k++) if (d[q + 20 + k]) { deflt = false; break; }
                    size_t offs = q + u16at(d, q + 2);
                    for (uint32_t i = 0; i < count; i++) {
                        uint32_t idx, off;
                        if (flags & 1) { idx = u16at(d, offs + 4 * i); off = u16at(d, offs + 4 * i + 2) * 4u; }    // sparse
                        else if (flags & 2) { idx = i; uint16_t o16 = u16at(d, offs + 2 * i); if (o16 == 0xFFFF) continue; off = o16 * 4u; }
                        else { idx = i; off = u32at(d, offs + 4 * i); if (off == 0xFFFFFFFF) continue; }
                        size_t e = q + estart + off;
                        uint16_t eflags = u16at(d, e + 2);
                        uint32_t key = u32at(d, e + 4);
                        uint32_t id = pkg << 24 | (uint32_t)tid << 16 | idx;
                        if (tid - 1u < types.size() && key < keys.size()) t.names[id] = types[tid - 1] + "/" + keys[key];
                        if (eflags & 1) continue;   // complex (bag) values are not needed
                        size_t v = e + u16at(d, e);
                        auto val = std::make_pair((uint8_t)d[v + 3], u32at(d, v + 4));
                        if (deflt || !t.res.count(id)) t.res[id] = val;
                    }
                }
                q += cs;
            }
        }
        p += size;
    }
}

static std::string format_value(uint8_t type, uint32_t data, const std::vector<std::string> &pool, const ResTable &t, int depth = 0) {
    char b[64];
    switch (type) {
    case 0x03: return data < pool.size() ? pool[data] : "";
    case 0x01: {   // reference
        auto it = t.res.find(data);
        if (it != t.res.end() && it->second.first == 0x03 && depth == 0) return format_value(0x03, it->second.second, t.values, t, 1);
        auto n = t.names.find(data);
        return n != t.names.end() ? "@" + n->second : "";
    }
    case 0x04: {   // as apktool prints it: whole numbers with ".0"
        float f;
        memcpy(&f, &data, 4);
        if (f == (float)(long long)f && fabsf(f) < 1e15f) snprintf(b, sizeof b, "%.1f", (double)f);
        else
            for (int prec = 1; prec <= 9; prec++) {   // the shortest text that reads back as the same float
                snprintf(b, sizeof b, "%.*g", prec, (double)f);
                if (strtof(b, nullptr) == f) break;
            }
        return b;
    }
    case 0x10: snprintf(b, sizeof b, "%d", (int32_t)data); return b;
    case 0x11: snprintf(b, sizeof b, "0x%x", data); return b;
    case 0x12: return data ? "true" : "false";
    default: snprintf(b, sizeof b, "%u", data); return b;
    }
}

// ---- AndroidManifest.xml -------------------------------------------------------------------------
struct Manifest {
    std::string version;
    std::vector<std::pair<std::string, std::string>> meta;
};
static bool parse_manifest(const std::string &d, const ResTable &t, Manifest &m) {
    if (u16at(d, 0) != 0x0003) return false;
    std::vector<std::string> pool;
    std::vector<uint32_t> resmap;
    size_t p = u16at(d, 2);
    while (p + 8 <= d.size()) {
        uint16_t type = u16at(d, p);
        uint32_t size = u32at(d, p + 4);
        if (size < 8) break;
        if (type == 0x0001) pool = string_pool(d, p);
        else if (type == 0x0180) for (size_t i = 8; i + 4 <= size; i += 4) resmap.push_back(u32at(d, p + i));
        else if (type == 0x0102) {   // start element
            size_t x = p + u16at(d, p + 2);
            uint32_t name = u32at(d, x + 4);
            uint16_t astart = u16at(d, x + 8), asize = u16at(d, x + 10), acount = u16at(d, x + 12);
            std::string el = name < pool.size() ? pool[name] : "";
            std::map<uint32_t, std::string> attrs;   // by android attribute id
            for (unsigned i = 0; i < acount; i++) {
                size_t a = x + astart + (size_t)i * asize;
                uint32_t an = u32at(d, a + 4), raw = u32at(d, a + 8);
                uint8_t dt = (uint8_t)d[a + 15];
                uint32_t data = u32at(d, a + 16);
                uint32_t id = an < resmap.size() ? resmap[an] : 0;
                attrs[id] = (dt == 0x03 && raw != 0xFFFFFFFF) ? (raw < pool.size() ? pool[raw] : "") : format_value(dt, data, pool, t);
            }
            if (el == "manifest") m.version = attrs[0x0101021c];
            if (el == "meta-data") {
                std::string v = attrs.count(0x01010024) ? attrs[0x01010024] : attrs[0x01010025];
                m.meta.push_back({attrs[0x01010003], v});
            }
        }
        p += size;
    }
    return true;
}

// ---- import --------------------------------------------------------------------------------------
ApkInfo apk_installed(const std::string &data) {
    ApkInfo i;
    std::string s;
    if (!fs_read(fs_join(data, "apk_info.txt"), s)) return i;
    size_t v = s.find("version=");
    if (v != std::string::npos) i.version = s.substr(v + 8, s.find('\n', v) - v - 8);
    i.installed = !i.version.empty() && fs_exists(fs_join(data, "lib/libscorpio-neon.so")) && fs_exists(fs_join(data, "manifest_meta.txt")) &&
                  fs_isdir(fs_join(data, "files/core"));
    return i;
}

bool apk_import(const std::string &apk_path, const std::string &data, const std::function<void(double, const std::string &)> &progress,
                std::atomic<bool> &cancel, std::string &error) {
    ZipReader outer;
    if (!outer.open(apk_path)) { error = outer.error; return false; }
    // a bundle (.xapk/.apkm) holds split APKs: unpack them next to the data folder first
    std::vector<std::string> parts;
    std::string tmp = fs_join(data, "import-tmp");
    if (outer.find("AndroidManifest.xml")) parts.push_back(apk_path);
    else {
        for (auto &e : outer.entries()) {
            size_t n = e.name.size();
            if (n > 4 && e.name.compare(n - 4, 4, ".apk") == 0 && e.name.find('/') == std::string::npos) {
                std::string out = fs_join(tmp, e.name);
                progress(0, "Unpacking " + e.name);
                if (!outer.extract(e, out)) { error = outer.error; fs_remove_all(tmp); return false; }
                if (e.name == "base.apk" || e.name.find("simpsons") != std::string::npos) parts.insert(parts.begin(), out);
                else parts.push_back(out);
            }
        }
    }
    outer.close();
    auto fail = [&](const std::string &msg) { error = msg; fs_remove_all(tmp); return false; };
    if (parts.empty()) return fail("This file is not an Android APK.");

    // find the pieces: manifest + resources (base APK), the 64-bit ARM libraries, the assets
    struct Item { std::string apk; ZipEntry e; std::string dest; };
    std::vector<Item> items;
    std::string manifest, arsc, base_apk;
    for (auto &part : parts) {
        ZipReader z;
        if (!z.open(part)) return fail(z.error);
        if (const ZipEntry *m = z.find("AndroidManifest.xml"); m && z.find("resources.arsc") && manifest.empty() && z.find("classes.dex")) {
            if (!z.read(*m, manifest) || !z.read(*z.find("resources.arsc"), arsc)) return fail(z.error);
            base_apk = part;
        }
        for (auto &e : z.entries()) {
            if (e.name.rfind("lib/arm64-v8a/", 0) == 0 && e.name.size() > 17 && e.name.compare(e.name.size() - 3, 3, ".so") == 0)
                items.push_back({part, e, fs_join(data, "lib/" + e.name.substr(14))});
            else if (e.name.rfind("assets/", 0) == 0 && e.name.back() != '/' && e.name.find("..") == std::string::npos)
                items.push_back({part, e, fs_join(data, "files/" + e.name.substr(7))});
        }
    }
    if (manifest.empty()) return fail("No AndroidManifest.xml found: is this the Tapped Out APK?");
    ResTable rt;
    parse_arsc(arsc, rt);
    Manifest m;
    if (!parse_manifest(manifest, rt, m)) return fail("The APK's manifest could not be read.");
    bool have_meta = false;
    for (auto &kv : m.meta) have_meta |= kv.first == "MayhemServerURL";
    if (!have_meta) return fail("This APK is not The Simpsons: Tapped Out.");
    bool have_lib = false;
    for (auto &it : items) have_lib |= fs_basename(it.dest) == "libscorpio-neon.so";
    if (!have_lib) return fail("This APK has no 64-bit ARM game library (lib/arm64-v8a). Please use the arm64 version.");

    // write everything; the old game files are replaced, the profiles and DLC are not touched.
    // apk_info.txt is written last: without it the game files count as not imported.
    fs_remove(fs_join(data, "apk_info.txt"));
    fs_remove_all(fs_join(data, "lib"));
    for (const char *d : {"core", "audio", "dexopt"}) fs_remove_all(fs_join(data, std::string("files/") + d));
    unsigned long long total = 0, done = 0;
    for (auto &it : items) total += it.e.usize;
    total += (unsigned long long)(fs_size(base_apk) > 0 ? fs_size(base_apk) : 0);
    std::string cur_apk;
    ZipReader z;
    for (auto &it : items) {
        if (cancel) return fail("Cancelled.");
        if (it.apk != cur_apk) { if (!z.open(it.apk)) return fail(z.error); cur_apk = it.apk; }
        progress(total ? (double)done / total : 0, "Copying " + it.e.name);
        if (!z.extract(it.e, it.dest)) return fail(z.error);
        done += it.e.usize;
    }
    z.close();
    progress(total ? (double)done / total : 1, "Copying the APK");
    if (!fs_copy_file(base_apk, fs_join(data, "base.apk"))) return fail("Could not copy the APK into the data folder.");

    std::string meta;
    for (auto &kv : m.meta) {
        std::string v = kv.second;
        if (kv.first == "MayhemServerURL") v = "http://game.tsto.local";   // the port's built-in server
        if (kv.first == "DLCLocation") v = "http://dlc.tsto.local/";
        meta += kv.first + "=" + v + "\n";
    }
    if (!fs_write(fs_join(data, "manifest_meta.txt"), meta)) return fail("Could not write to the data folder.");
    fs_mkdirs(fs_join(data, "cache"));
    fs_write(fs_join(data, "apk_info.txt"), "version=" + m.version + "\nsource=" + fs_basename(apk_path) + "\n");
    fs_remove_all(tmp);
    progress(1, "Done");
    return true;
}
