// elf.cpp -- ARM64 ELF shared-library loader. See elf.h.
#include "elf.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

// ---- minimal ELF64 definitions ----------------------------------------------------------------
struct Ehdr { u8 ident[16]; u16 type, machine; u32 version; u64 entry, phoff, shoff; u32 flags; u16 ehsize, phentsize, phnum, shentsize, shnum, shstrndx; };
struct Phdr { u32 type, flags; u64 offset, vaddr, paddr, filesz, memsz, align; };
struct Dyn { i64 tag; u64 val; };
struct Sym { u32 name; u8 info, other; u16 shndx; u64 value, size; };
struct Rela { u64 offset, info; i64 addend; };

enum { PT_LOAD = 1, PT_DYNAMIC = 2, PT_GNU_EH_FRAME = 0x6474e550 };
enum { DT_NULL = 0, DT_NEEDED = 1, DT_PLTRELSZ = 2, DT_HASH = 4, DT_STRTAB = 5, DT_SYMTAB = 6, DT_RELA = 7,
       DT_RELASZ = 8, DT_STRSZ = 10, DT_INIT = 12, DT_FINI = 13, DT_SONAME = 14, DT_JMPREL = 23,
       DT_INIT_ARRAY = 25, DT_FINI_ARRAY = 26, DT_INIT_ARRAYSZ = 27, DT_FINI_ARRAYSZ = 28,
       DT_GNU_HASH = 0x6ffffef5 };
enum { R_AARCH64_ABS64 = 257, R_AARCH64_GLOB_DAT = 1025, R_AARCH64_JUMP_SLOT = 1026,
       R_AARCH64_RELATIVE = 1027 };

static std::vector<Module *> modules;
static std::map<std::string, Module *> by_name;
static std::unordered_map<std::string, u64> host_syms;
static std::unordered_map<std::string, u64> missing_stubs;
std::vector<std::string> g_missing;
static std::mutex missing_mutex;
static std::vector<std::string> missing_names;  // index -> name for the missing-function stub

void elf_add_host_func(const char *name, HostFn fn) { host_syms[name] = cpu_register_host(name, fn); }
void elf_add_host_data(const char *name, u64 addr) { host_syms[name] = addr; }
bool elf_has_host(const char *name) { return host_syms.count(name) != 0; }
const std::vector<Module *> &elf_modules() { return modules; }
Module *elf_find(const char *soname) { auto it = by_name.find(soname); return it == by_name.end() ? nullptr : it->second; }

// A function nobody provides: calling it logs the name and stops.
static void missing_called(Ctx &c) {
    // The stub's index is not known here; find the name via the return address' caller.
    u64 off;
    const char *who = sym_for_addr(c.lr(), &off);
    fprintf(stderr, "[elf] call to a missing function %s (called from %s+%llx)\n", cpu_host_name(c.svc), who ? who : "?", (unsigned long long)off);
    cpu_dump(c, "missing function");
    abort();
}

static u64 missing_stub(const std::string &name) {
    std::lock_guard<std::mutex> lk(missing_mutex);
    auto it = missing_stubs.find(name);
    if (it != missing_stubs.end()) return it->second;
    // each missing name gets its own host entry so the trace shows the name
    char *n = strdup(("MISSING:" + name).c_str());
    u64 a = cpu_register_host(n, missing_called);
    missing_stubs[name] = a;
    g_missing.push_back(name);
    return a;
}

u64 elf_sym_global(const char *name) {
    for (Module *m : modules) {
        auto it = m->exports.find(name);
        if (it != m->exports.end()) return it->second;
    }
    auto h = host_syms.find(name);
    if (h != host_syms.end()) return h->second;
    return 0;
}

u64 elf_sym(Module *m, const char *name) {
    auto it = m->exports.find(name);
    return it == m->exports.end() ? 0 : it->second;
}

static void *alloc_image(size_t size) {
#ifdef _WIN32
    return VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    void *p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
#endif
}

static bool read_file(const std::string &path, std::vector<u8> &out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    out.resize((size_t)f.tellg());
    f.seekg(0);
    f.read((char *)out.data(), out.size());
    return (bool)f;
}

Module *elf_load(const std::string &dir, const std::string &soname) {
    if (Module *m = elf_find(soname.c_str())) return m;
    std::string path = dir + "/" + soname;
    std::vector<u8> file;
    if (!read_file(path, file)) return nullptr;
    const Ehdr *eh = (const Ehdr *)file.data();
    if (file.size() < sizeof(Ehdr) || memcmp(eh->ident, "\x7f" "ELF", 4) || eh->ident[4] != 2 || eh->machine != 183) {
        fprintf(stderr, "[elf] %s is not an ARM64 ELF\n", path.c_str());
        return nullptr;
    }
    const Phdr *ph = (const Phdr *)(file.data() + eh->phoff);
    u64 lo = ~0ull, hi = 0;
    for (int i = 0; i < eh->phnum; i++) {
        if (ph[i].type != PT_LOAD) continue;
        lo = std::min<u64>(lo, ph[i].vaddr & ~0xFFFull);
        hi = std::max<u64>(hi, ph[i].vaddr + ph[i].memsz);
    }
    if (lo != 0) { fprintf(stderr, "[elf] %s: first segment not at 0\n", path.c_str()); return nullptr; }
    size_t size = (hi + 0xFFFF) & ~0xFFFFull;
    u8 *img = (u8 *)alloc_image(size);
    if (!img) { fprintf(stderr, "[elf] out of memory for %s\n", path.c_str()); return nullptr; }
    memset(img, 0, size);
    u64 base = gptr(img);

    Module *m = new Module;
    m->name = soname;
    m->path = path;
    m->base = base;
    m->size = size;
    u64 dyn = 0;
    for (int i = 0; i < eh->phnum; i++) {
        const Phdr &p = ph[i];
        if (p.type == PT_LOAD) memcpy(img + p.vaddr, file.data() + p.offset, p.filesz);
        if (p.type == PT_DYNAMIC) dyn = base + p.vaddr;
        if (p.type == PT_GNU_EH_FRAME) m->eh_frame_hdr = base + p.vaddr;
    }
    m->phdr = base + eh->phoff;   // first LOAD starts at file offset 0, so the headers are mapped
    m->phnum = eh->phnum;

    // dynamic section
    u64 strtab = 0, symtab = 0, rela = 0, relasz = 0, jmprel = 0, pltrelsz = 0, hash = 0, gnuhash = 0;
    std::vector<u64> needed_off;
    for (const Dyn *d = (const Dyn *)dyn; d && d->tag != DT_NULL; d++) {
        switch (d->tag) {
        case DT_NEEDED: needed_off.push_back(d->val); break;
        case DT_STRTAB: strtab = base + d->val; break;
        case DT_SYMTAB: symtab = base + d->val; break;
        case DT_RELA: rela = base + d->val; break;
        case DT_RELASZ: relasz = d->val; break;
        case DT_JMPREL: jmprel = base + d->val; break;
        case DT_PLTRELSZ: pltrelsz = d->val; break;
        case DT_HASH: hash = base + d->val; break;
        case DT_GNU_HASH: gnuhash = base + d->val; break;
        case DT_INIT: m->init = base + d->val; break;
        case DT_INIT_ARRAY: m->init_array = base + d->val; break;
        case DT_INIT_ARRAYSZ: m->init_array_n = d->val / 8; break;
        case DT_FINI_ARRAY: m->fini_array = base + d->val; break;
        case DT_FINI_ARRAYSZ: m->fini_array_n = d->val / 8; break;
        }
    }
    for (u64 o : needed_off) m->needed.push_back(gstr(strtab + o));

    // number of dynamic symbols
    u64 nsyms = 0;
    if (hash) {
        nsyms = rd<u32>(hash + 4);
    } else if (gnuhash) {
        u32 nbuckets = rd<u32>(gnuhash), symoffset = rd<u32>(gnuhash + 4), bloom = rd<u32>(gnuhash + 8);
        u64 buckets = gnuhash + 16 + (u64)bloom * 8;
        u64 chain = buckets + (u64)nbuckets * 4;
        u32 last = 0;
        for (u32 b = 0; b < nbuckets; b++) last = std::max(last, rd<u32>(buckets + b * 4));
        if (last >= symoffset) {
            while (!(rd<u32>(chain + (u64)(last - symoffset) * 4) & 1)) last++;
            nsyms = last + 1;
        } else {
            nsyms = symoffset;
        }
    }
    const Sym *syms = (const Sym *)symtab;
    for (u64 i = 1; i < nsyms; i++) {
        const Sym &s = syms[i];
        if (s.shndx == 0) continue;   // undefined
        int bind = s.info >> 4, type = s.info & 15;
        if (bind == 0) continue;      // local
        const char *nm = gstr(strtab + s.name);
        m->exports[nm] = base + s.value;
        if (type == 2 /*FUNC*/) m->funcs.push_back({base + s.value, nm});
    }
    std::sort(m->funcs.begin(), m->funcs.end());

    modules.push_back(m);
    by_name[soname] = m;

    // dependencies: guest libraries first (if present in dir), else host
    for (auto &n : m->needed) {
        if (elf_find(n.c_str())) continue;
        std::vector<u8> probe;
        std::ifstream f(dir + "/" + n, std::ios::binary);
        if (f.good() && n != "libopenal.so") {   // OpenAL comes from the PC
            f.close();
            if (!elf_load(dir, n)) fprintf(stderr, "[elf] failed to load %s\n", n.c_str());
        }
    }

    // relocations
    auto apply = [&](u64 tab, u64 sz) {
        for (u64 o = 0; o < sz; o += sizeof(Rela)) {
            const Rela &r = *(const Rela *)(tab + o);
            u32 type = (u32)r.info, si = (u32)(r.info >> 32);
            u64 where = base + r.offset;
            if (type == R_AARCH64_RELATIVE) { wr<u64>(where, base + r.addend); continue; }
            if (type != R_AARCH64_ABS64 && type != R_AARCH64_GLOB_DAT && type != R_AARCH64_JUMP_SLOT) {
                fprintf(stderr, "[elf] %s: relocation type %u not supported\n", soname.c_str(), type);
                continue;
            }
            const Sym &s = syms[si];
            const char *nm = gstr(strtab + s.name);
            u64 val = 0;
            if (si == 0) {
                val = 0;
            } else {
                val = elf_sym_global(nm);
                if (!val && s.shndx != 0) val = base + s.value;   // own definition
                if (!val) {
                    int bind = s.info >> 4;
                    if (bind == 2 /*WEAK*/) val = 0;
                    else if ((s.info & 15) == 1 /*OBJECT*/) {
                        fprintf(stderr, "[elf] %s: missing data symbol %s\n", soname.c_str(), nm);
                        val = 0;
                    } else {
                        val = missing_stub(nm);
                    }
                }
            }
            wr<u64>(where, val + r.addend);
        }
    };
    apply(rela, relasz);
    apply(jmprel, pltrelsz);
    fprintf(stderr, "[elf] loaded %s at %llx (%llu KB, %zu exports)\n", soname.c_str(), (unsigned long long)base,
            (unsigned long long)(size >> 10), m->exports.size());
    return m;
}

static std::vector<Module *> inited;

void elf_run_init(Module *m) {
    if (std::find(inited.begin(), inited.end(), m) != inited.end()) return;
    inited.push_back(m);
    for (auto &n : m->needed)
        if (Module *d = elf_find(n.c_str())) elf_run_init(d);
    if (m->init) call_guest(m->init);
    for (u64 i = 0; i < m->init_array_n; i++) {
        u64 f = rd<u64>(m->init_array + i * 8);
        if (f == 0 || f == ~0ull) continue;
        call_guest(f);
    }
    fprintf(stderr, "[elf] constructors of %s done (%llu)\n", m->name.c_str(), (unsigned long long)m->init_array_n);
}

const char *sym_for_addr(u64 a, u64 *off) {
    *off = 0;
    for (Module *m : modules) {
        if (a < m->base || a >= m->base + m->size) continue;
        auto it = std::upper_bound(m->funcs.begin(), m->funcs.end(), std::make_pair(a, std::string("\xff")));
        static thread_local char buf[256];   // no thread_local with a destructor (see pthread.cpp me())
        if (it == m->funcs.begin()) { snprintf(buf, sizeof buf, "%s", m->name.c_str()); *off = a - m->base; return buf; }
        --it;
        snprintf(buf, sizeof buf, "%s:%s", m->name.c_str(), it->second.c_str());
        *off = a - it->first;
        return buf;
    }
    return nullptr;
}
