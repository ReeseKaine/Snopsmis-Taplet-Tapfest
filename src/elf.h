// elf.h -- loads Android ARM64 shared libraries into memory (guest address == host address).
#pragma once
#include "cpu.h"
#include <string>
#include <unordered_map>
#include <vector>

struct Module {
    std::string name;      // soname, e.g. "libscorpio.so"
    std::string path;
    u64 base = 0, size = 0;
    u64 phdr = 0;          // guest address of the program headers
    u16 phnum = 0;
    u64 eh_frame_hdr = 0;  // PT_GNU_EH_FRAME
    u64 init = 0, init_array = 0, init_array_n = 0;
    u64 fini_array = 0, fini_array_n = 0;
    std::vector<std::string> needed;
    std::unordered_map<std::string, u64> exports;   // defined dynamic symbols
    // for address -> symbol lookups (debug)
    std::vector<std::pair<u64, std::string>> funcs; // sorted by address
};

// Host-provided symbols (functions get a stub, data objects are given as addresses).
void elf_add_host_func(const char *name, HostFn fn);
void elf_add_host_data(const char *name, u64 addr);
bool elf_has_host(const char *name);

// Load a library and everything it needs from `dir` (guest libraries) or the host table.
Module *elf_load(const std::string &dir, const std::string &soname);
// Run the constructors (dependencies first), once.
void elf_run_init(Module *m);
u64 elf_sym(Module *m, const char *name);       // in this module
u64 elf_sym_global(const char *name);           // in any loaded module, then host
Module *elf_find(const char *soname);
const std::vector<Module *> &elf_modules();
const char *sym_for_addr(u64 a, u64 *off);
// List the imports that nobody provides (logged at load).
extern std::vector<std::string> g_missing;
