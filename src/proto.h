// proto.h -- minimal protobuf wire-format writer/reader (the game server speaks protobuf).
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

struct PbWriter {
    std::string out;
    void varint(uint64_t v) { while (v >= 0x80) { out += (char)(v | 0x80); v >>= 7; } out += (char)v; }
    void tag(int field, int wire) { varint((uint64_t)field << 3 | wire); }
    void u(int field, uint64_t v) { tag(field, 0); varint(v); }
    void i(int field, int64_t v) { tag(field, 0); varint((uint64_t)v); }
    void b(int field, bool v) { u(field, v ? 1 : 0); }
    void s(int field, const std::string &v) { tag(field, 2); varint(v.size()); out += v; }
    void msg(int field, const PbWriter &m) { s(field, m.out); }
    void f(int field, float v) { tag(field, 5); out.append((const char *)&v, 4); }
    void d(int field, double v) { tag(field, 1); out.append((const char *)&v, 8); }
    void fixed64(int field, uint64_t v) { tag(field, 1); out.append((const char *)&v, 8); }
    void fixed32(int field, uint32_t v) { tag(field, 5); out.append((const char *)&v, 4); }
};

// one field read from a message: wire 0 -> v, wire 2 -> data, wire 1/5 -> v holds the raw bits
struct PbField { int field, wire; uint64_t v; std::string data; };
inline std::vector<PbField> pb_parse(const std::string &in, bool *ok = nullptr) {
    std::vector<PbField> r;
    size_t p = 0;
    auto rv = [&](uint64_t &v) {
        v = 0;
        for (int sh = 0; p < in.size() && sh < 64; sh += 7) {
            uint8_t c = (uint8_t)in[p++];
            v |= (uint64_t)(c & 0x7F) << sh;
            if (!(c & 0x80)) return true;
        }
        return false;
    };
    while (p < in.size()) {
        uint64_t key, v = 0;
        if (!rv(key)) { if (ok) *ok = false; return r; }
        PbField f{(int)(key >> 3), (int)(key & 7), 0, {}};
        if (f.wire == 0) { if (!rv(f.v)) break; }
        else if (f.wire == 2) { if (!rv(v) || p + v > in.size()) break; f.data = in.substr(p, v); p += v; }
        else if (f.wire == 1) { if (p + 8 > in.size()) break; memcpy(&f.v, in.data() + p, 8); p += 8; }
        else if (f.wire == 5) { if (p + 4 > in.size()) break; uint32_t x; memcpy(&x, in.data() + p, 4); f.v = x; p += 4; }
        else { if (ok) *ok = false; return r; }
        r.push_back(f);
    }
    if (ok) *ok = p == in.size();
    return r;
}
