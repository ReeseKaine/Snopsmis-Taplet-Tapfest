// debug_hooks.cpp -- temporary investigation hooks (enabled with --debug-hooks).
#include "host.h"
#include <string>
#include <cstdlib>
#include <cstring>

static const char *type_name(u64 obj) {
    if (obj < 0x10000) return "(null)";
    u64 vt = rd<u64>(obj);
    if (vt < 0x10000) return "(no vtable)";
    u64 ti = rd<u64>(vt - 8);
    if (ti < 0x10000) return "(no typeinfo)";
    u64 nm = rd<u64>(ti + 8);
    return nm > 0x10000 ? gstr(nm) : "(no name)";
}

static void h_res_entry(Ctx &c, u64 addr) {
    u64 prov = rd<u64>(c.x(0) + 0x28);
    glog("[hook] resource lookup: ids %d %d %d %d size %.1f, owner %s, provider %s\n", (int)c.x(1), (int)c.x(2),
         (int)c.x(3), (int)c.x(4), c.s(0), type_name(c.x(0)), type_name(prov));
    u64 vt = rd<u64>(prov), base = elf_find("libscorpio-neon.so")->base;
    glog("[hook]   provider vtable +0x10 -> %llx, +0x18 -> %llx (offsets in libscorpio-neon)\n",
         (unsigned long long)(rd<u64>(vt + 0x10) - base), (unsigned long long)(rd<u64>(vt + 0x18) - base));
    cpu_hook_continue(c, addr);
}
static void h_res_result(Ctx &c, u64 addr) {
    u64 x0 = c.x(0);
    glog("[hook]   -> %llx %s\n", (unsigned long long)x0, x0 ? type_name(x0) : "");
    // emulate "cbz x0, 0x127f4a4"
    u64 base = addr - 0x127f34c;
    c.set_pc(x0 ? addr + 4 : base + 0x127f4a4);
}

static u64 scorpio_base;
static void h_hit(Ctx &c, u64 addr) {
    glog("[hook] hit %llx  x0=%llx x1=%llx lr=%llx\n", (unsigned long long)(addr - scorpio_base), (unsigned long long)c.x(0),
         (unsigned long long)c.x(1), (unsigned long long)(c.x(30) - scorpio_base));
    // TSTO_HOOK_MEM=N: also dump 0x30 bytes at register xN
    if (const char *e = getenv("TSTO_HOOK_MEM")) {
        const char *e2 = getenv("TSTO_HOOK_MEM2");   // "OFF:REG" for one hook address (hex offset)
        int reg = atoi(e);
        if (e2 && strtoull(e2, nullptr, 16) == addr - scorpio_base) reg = atoi(strchr(e2, ':') + 1);
        u64 p = c.x(reg);
        if (p > 0x10000) {
            const u8 *b = (const u8 *)p;
            std::string hex;
            char t[4];
            static const int len = getenv("TSTO_HOOK_LEN") ? (int)strtol(getenv("TSTO_HOOK_LEN"), nullptr, 16) : 0x30;
            for (int i = 0; i < len; i++) { snprintf(t, sizeof t, "%02x%s", b[i], (i & 7) == 7 ? " " : ""); hex += t; }
            glog("[hook]   [x%d=%llx] %s\n", reg, (unsigned long long)p, hex.c_str());
        }
    }
    cpu_hook_continue(c, addr);
}

void install_debug_hooks() {
    Module *m = elf_find("libscorpio-neon.so");
    if (!m) return;
    scorpio_base = m->base;
    // TSTO_HOOKS="off1,off2,...": log each time these libscorpio-neon offsets run (the instruction
    // there must not be PC-relative)
    if (const char *e = getenv("TSTO_HOOKS")) {
        std::string s = e;
        size_t i = 0;
        while (i < s.size()) {
            size_t j = s.find(',', i);
            if (j == std::string::npos) j = s.size();
            cpu_add_hook(m->base + strtoull(s.substr(i, j - i).c_str(), nullptr, 16), h_hit);
            i = j + 1;
        }
    }
    cpu_add_hook(m->base + 0x127f2ac, h_res_entry);
    cpu_add_hook(m->base + 0x127f34c, h_res_result);
}
