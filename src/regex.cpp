// regex.cpp -- POSIX regcomp/regexec/regerror/regfree for the game, on std::regex.
// bionic layouts: regex_t {int re_magic; size_t re_nsub @8; const char *re_endp @16; re_guts *re_g @24}
// regmatch_t {i64 rm_so, rm_eo}.
#include "host.h"
#include <regex>

enum { REG_EXTENDED = 1, REG_ICASE = 2, REG_NOSUB = 4, REG_NEWLINE = 8, REG_NOTBOL = 1, REG_NOTEOL = 2, REG_STARTEND = 4,
       REG_NOMATCH = 1, REG_BADPAT = 2 };

static int g_regcomp(u64 preg, const char *pattern_in, int cflags) {
    // BSD word boundaries [[:<:]] / [[:>:]] (bionic's regex is BSD's) -> ECMAScript \b
    std::string pattern = pattern_in;
    bool bsd = false;
    for (const char *w : {"[[:<:]]", "[[:>:]]"})
        for (size_t p; (p = pattern.find(w)) != std::string::npos; bsd = true) pattern.replace(p, 7, "\\b");
    auto fl = bsd && (cflags & REG_EXTENDED) ? std::regex::ECMAScript : (cflags & REG_EXTENDED) ? std::regex::extended : std::regex::basic;
    if (cflags & REG_ICASE) fl |= std::regex::icase;
    if (cflags & REG_NOSUB) fl |= std::regex::nosubs;
    try {
        auto *re = new std::regex(pattern, fl);
        wr<i32>(preg, 0xf265);
        wr<u64>(preg + 8, re->mark_count());
        wr<u64>(preg + 16, 0);
        wr<u64>(preg + 24, gptr(re));
        return 0;
    } catch (const std::regex_error &) {
        glog("[regex] bad pattern: %s\n", pattern_in);
        return REG_BADPAT;
    }
}
static int g_regexec(u64 preg, const char *str, u64 nmatch, u64 pmatch, int eflags) {
    auto *re = (std::regex *)rd<u64>(preg + 24);
    if (!re) return REG_BADPAT;
    const char *b = str, *e = str + strlen(str);
    if ((eflags & REG_STARTEND) && pmatch) { b = str + rd<i64>(pmatch); e = str + rd<i64>(pmatch + 8); }
    auto mf = std::regex_constants::match_default;
    if (eflags & REG_NOTBOL) mf |= std::regex_constants::match_not_bol;
    if (eflags & REG_NOTEOL) mf |= std::regex_constants::match_not_eol;
    std::cmatch m;
    if (!std::regex_search(b, e, m, *re, mf)) return REG_NOMATCH;
    for (u64 i = 0; pmatch && i < nmatch; i++) {
        i64 so = -1, eo = -1;
        if (i < m.size() && m[i].matched) { so = m[i].first - str; eo = m[i].second - str; }
        wr<i64>(pmatch + i * 16, so);
        wr<i64>(pmatch + i * 16 + 8, eo);
    }
    return 0;
}
static u64 g_regerror(int code, u64, u64 buf, u64 size) {
    const char *msg = code == REG_NOMATCH ? "regexec() failed to match" : "invalid regular expression";
    if (buf && size) { strncpy((char *)buf, msg, size - 1); ((char *)buf)[size - 1] = 0; }
    return strlen(msg) + 1;
}
static void g_regfree(u64 preg) {
    delete (std::regex *)rd<u64>(preg + 24);
    wr<u64>(preg + 24, 0);
}

void register_regex() {
    HOSTF("regcomp", g_regcomp); HOSTF("regexec", g_regexec); HOSTF("regerror", g_regerror); HOSTF("regfree", g_regfree);
}
