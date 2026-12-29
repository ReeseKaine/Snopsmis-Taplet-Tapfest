// loading_screen.cpp -- the loading screen of the town's date (content calendar).
//
// The live game showed an event's own loading screen while the event ran. Those pictures are not
// in the DLC; a player can collect them (fan wiki copies, screenshots) and prepare them as PNGs in
// data/loading_screens/, listed in data/loading_screens/list.txt:
//     <start YYYY-MM-DD> <end YYYY-MM-DD or -> <file.png>    # comment
// An entry with an end is an event: shown from its start until its end. One without ("-") is the
// regular screen from its start on (until a later regular one). Events win over regular screens.
//
// The game builds its loading screen from core/core-splashes-<size>/1, a zip of pictures in EA's
// ".rgb" format (8-byte header: 4 zero bytes, width and height as 16-bit little-endian; then RGBA
// rows; "<name>.txt" next to it says the part in use, "3945,1614"): splashscreen.rgb is the
// background, lang_<language>.rgb the title, splashfamily.rgb the family, splashmattsig.rgb the
// signature. The prepared pictures already have all of that drawn in, so the copy of that zip handed
// to the game has the picture as the background and the other layers clear. Same sizes, so the
// package's map ("0") still fits. Towns without the calendar keep the game's own screen.
#include "calendar.h"
#include "host.h"
#include "launcher/fsutil.h"
#include "launcher/zipread.h"

#include <zlib.h>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <vector>

namespace fs = std::filesystem;

static std::mutex g_mu;
static bool g_checked = false;
static std::string g_picture;   // the chosen PNG ("" = the game's own screen)

// ---- a small PNG reader (8-bit RGB/RGBA, not interlaced: what the preparing step writes) ----
static uint32_t be32(const unsigned char *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static bool png_read(const std::string &path, int &w, int &h, std::vector<unsigned char> &rgba) {
    std::string d;
    if (!fs_read(path, d) || d.size() < 33 || d.compare(0, 8, "\x89PNG\r\n\x1a\n") != 0) return false;
    const unsigned char *b = (const unsigned char *)d.data();
    size_t p = 8;
    int depth = 0, ctype = 0, interlace = 0;
    std::string idat;
    while (p + 12 <= d.size()) {
        uint32_t len = be32(b + p);
        std::string type = d.substr(p + 4, 4);
        if (p + 12 + len > d.size()) return false;
        const unsigned char *c = b + p + 8;
        if (type == "IHDR") { w = (int)be32(c); h = (int)be32(c + 4); depth = c[8]; ctype = c[9]; interlace = c[12]; }
        else if (type == "IDAT") idat.append((const char *)c, len);
        else if (type == "IEND") break;
        p += 12 + len;
    }
    int bpp = ctype == 6 ? 4 : ctype == 2 ? 3 : 0;
    if (depth != 8 || !bpp || interlace || w <= 0 || h <= 0 || w > 16384 || h > 16384) return false;
    size_t stride = (size_t)w * bpp;
    std::vector<unsigned char> raw((stride + 1) * h);
    uLongf rl = (uLongf)raw.size();
    if (uncompress(raw.data(), &rl, (const Bytef *)idat.data(), (uLong)idat.size()) != Z_OK || rl != raw.size()) return false;
    std::vector<unsigned char> img(stride * h);
    for (int y = 0; y < h; y++) {
        int f = raw[y * (stride + 1)];
        const unsigned char *s = &raw[y * (stride + 1) + 1];
        unsigned char *o = &img[y * stride], *up = y ? &img[(y - 1) * stride] : nullptr;
        for (size_t x = 0; x < stride; x++) {
            int a = x >= (size_t)bpp ? o[x - bpp] : 0, u = up ? up[x] : 0, ul = (up && x >= (size_t)bpp) ? up[x - bpp] : 0, v = s[x];
            switch (f) {
                case 1: v += a; break;
                case 2: v += u; break;
                case 3: v += (a + u) / 2; break;
                case 4: { int pp = a + u - ul, pa = abs(pp - a), pb = abs(pp - u), pc = abs(pp - ul); v += (pa <= pb && pa <= pc) ? a : pb <= pc ? u : ul; break; }
                default: break;
            }
            o[x] = (unsigned char)v;
        }
    }
    rgba.resize((size_t)w * h * 4);
    for (size_t i = 0; i < (size_t)w * h; i++) {
        rgba[i * 4] = img[i * bpp]; rgba[i * 4 + 1] = img[i * bpp + 1]; rgba[i * 4 + 2] = img[i * bpp + 2];
        rgba[i * 4 + 3] = bpp == 4 ? img[i * bpp + 3] : 255;
    }
    return true;
}

// the picture scaled to fill dw x dh (area average when shrinking, nearest when growing)
static void scale_into(const std::vector<unsigned char> &src, int sw, int sh, unsigned char *dst, int dw, int dh, int dstride) {
    for (int y = 0; y < dh; y++) {
        int y0 = (int)((int64_t)y * sh / dh), y1 = std::max(y0 + 1, (int)((int64_t)(y + 1) * sh / dh));
        for (int x = 0; x < dw; x++) {
            int x0 = (int)((int64_t)x * sw / dw), x1 = std::max(x0 + 1, (int)((int64_t)(x + 1) * sw / dw));
            unsigned s[4] = {0, 0, 0, 0}, n = 0;
            for (int yy = y0; yy < y1 && yy < sh; yy++)
                for (int xx = x0; xx < x1 && xx < sw; xx++, n++)
                    for (int k = 0; k < 4; k++) s[k] += src[((size_t)yy * sw + xx) * 4 + k];
            unsigned char *o = dst + (size_t)y * dstride + (size_t)x * 4;
            for (int k = 0; k < 4; k++) o[k] = (unsigned char)(n ? s[k] / n : 0);
            o[3] = 255;
        }
    }
}

// ---- the zip the game gets ----
struct ZipOut2 {
    std::string data, central;
    int count = 0;
    static void u16(std::string &s, uint32_t v) { s += (char)(v & 255); s += (char)(v >> 8 & 255); }
    static void u32(std::string &s, uint32_t v) { u16(s, v & 0xffff); u16(s, v >> 16); }
    bool add(const std::string &name, const std::string &body) {
        uLong crc = crc32(0, (const Bytef *)body.data(), (uInt)body.size());
        std::string comp(compressBound((uLong)body.size()) + 64, '\0');
        z_stream z{};
        if (deflateInit2(&z, 1, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) return false;
        z.next_in = (Bytef *)body.data(); z.avail_in = (uInt)body.size();
        z.next_out = (Bytef *)&comp[0]; z.avail_out = (uInt)comp.size();
        int r = deflate(&z, Z_FINISH);
        comp.resize(z.total_out);
        deflateEnd(&z);
        if (r != Z_STREAM_END) return false;
        uint32_t off = (uint32_t)data.size();
        auto common = [&](std::string &s) {
            u16(s, 20); u16(s, 0); u16(s, 8); u16(s, 0); u16(s, 0x21);
            u32(s, (uint32_t)crc); u32(s, (uint32_t)comp.size()); u32(s, (uint32_t)body.size());
            u16(s, (uint32_t)name.size()); u16(s, 0);
        };
        u32(data, 0x04034b50); common(data); data += name; data += comp;
        u32(central, 0x02014b50); u16(central, 20); common(central);
        u16(central, 0); u16(central, 0); u16(central, 0); u32(central, 0); u32(central, off); central += name;
        count++;
        return true;
    }
    std::string finish() {
        std::string out = data + central;
        u32(out, 0x06054b50); u16(out, 0); u16(out, 0); u16(out, count); u16(out, count);
        u32(out, (uint32_t)central.size()); u32(out, (uint32_t)data.size()); u16(out, 0);
        return out;
    }
};
static bool is_overlay(const std::string &n) {
    return (n.compare(0, 5, "lang_") == 0 || n == "splashfamily.rgb" || n == "splashmattsig.rgb") && n.size() > 4 && n.compare(n.size() - 4, 4, ".rgb") == 0;
}
static bool build_zip(const std::string &orig, const std::string &png, const std::string &out) {
    ZipReader z;
    if (!z.open(orig)) { glog("[loading] cannot open %s: %s\n", orig.c_str(), z.error.c_str()); return false; }
    int pw = 0, ph = 0;
    std::vector<unsigned char> pic;
    if (!png_read(png, pw, ph, pic)) { glog("[loading] cannot read %s (8-bit RGB/RGBA PNG needed)\n", png.c_str()); return false; }
    ZipOut2 o;
    for (auto &e : z.entries()) {
        std::string body;
        if (!z.read(e, body)) return false;
        if ((e.name == "splashscreen.rgb" || is_overlay(e.name)) && body.size() >= 8) {
            int tw = (unsigned char)body[4] | (unsigned char)body[5] << 8, th = (unsigned char)body[6] | (unsigned char)body[7] << 8;
            if (body.size() == 8 + (size_t)tw * th * 4) {
                if (e.name == "splashscreen.rgb") {
                    // the part in use (splashscreen.txt: "w,h")
                    int uw = tw, uh = th;
                    std::string t;
                    if (const ZipEntry *te = z.find("splashscreen.txt")) if (z.read(*te, t)) sscanf(t.c_str(), "%d,%d", &uw, &uh);
                    uw = std::min(uw, tw); uh = std::min(uh, th);
                    std::fill(body.begin() + 8, body.end(), 0);
                    scale_into(pic, pw, ph, (unsigned char *)&body[8], uw, uh, tw * 4);
                } else std::fill(body.begin() + 8, body.end(), 0);   // clear: the picture has it
            }
        }
        if (!o.add(e.name, body)) return false;
    }
    z.close();
    fs::create_directories(fs::u8path(out).parent_path());
    if (!fs_write(out + ".tmp", o.finish())) return false;
    std::error_code ec;
    fs::rename(fs::u8path(out + ".tmp"), fs::u8path(out), ec);
    return !ec;
}

// which picture: from list.txt and the town's date
static void choose() {
    g_checked = true;
    if (!calendar_on()) return;
    std::string dir = g_data_root + "/loading_screens";
    std::ifstream f(fs::u8path(dir + "/list.txt"));
    if (!f) return;
    int64_t now = calendar_now_ms(), best_event = -1, best_regular = -1;
    std::string ev, reg, line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream s(line);
        std::string a, b, file;
        if (!(s >> a >> b >> file)) continue;
        int64_t st = calendar_parse(a + " 00:00"), en = b == "-" ? -1 : calendar_parse(b + " 00:00");
        if (st < 0 || st > now) continue;
        if (en >= 0) { if (now < en && st > best_event) { best_event = st; ev = file; } }
        else if (st > best_regular) { best_regular = st; reg = file; }
    }
    std::string pick = !ev.empty() ? ev : reg;
    if (pick.empty()) return;
    if (!fs::exists(fs::u8path(dir + "/" + pick))) { glog("[loading] %s is listed but missing\n", pick.c_str()); return; }
    g_picture = dir + "/" + pick;
    glog("[loading] the town's date %s: loading screen %s\n", calendar_format(now).c_str(), pick.c_str());
}

// host_path: the game opens core/core-splashes-<size>/1 -> our copy (rel: below files/)
std::string loading_screen_redirect(const std::string &rel) {
    if (rel.compare(0, 19, "core/core-splashes-") != 0 || rel.size() < 3 || rel.compare(rel.size() - 2, 2, "/1") != 0) return "";
    std::lock_guard<std::mutex> l(g_mu);
    if (!g_checked) choose();
    if (g_picture.empty()) return "";
    std::string variant = rel.substr(19, rel.size() - 21);   // large / medium / small
    std::string stem = fs_s(fs::u8path(g_picture).stem());
    std::string out = g_data_root + "/files/loading_screen_cache/" + variant + "-" + stem + ".zip";
    std::error_code ec;
    if (fs::exists(fs::u8path(out), ec) && fs::last_write_time(fs::u8path(out), ec) >= fs::last_write_time(fs::u8path(g_picture), ec)) return out;
    // only the current picture is kept
    for (auto &e : fs::directory_iterator(fs::u8path(g_data_root + "/files/loading_screen_cache"), ec))
        if (fs_s(e.path().filename()).compare(0, variant.size() + 1, variant + "-") == 0) fs::remove(e.path(), ec);
    std::string orig = g_data_root + "/files/" + rel;
    if (!build_zip(orig, g_picture, out)) { glog("[loading] could not make the loading screen: the game's own is used\n"); return ""; }
    glog("[loading] %s: %s\n", variant.c_str(), fs_s(fs::u8path(g_picture).filename()).c_str());
    return out;
}
