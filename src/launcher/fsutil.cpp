// fsutil.cpp -- see fsutil.h
#include "fsutil.h"

#include <chrono>
#include <cstring>
#include <system_error>

namespace fs = std::filesystem;

fs::path fs_p(const std::string &utf8) {
    return fs::path(std::u8string((const char8_t *)utf8.data(), utf8.size()));
}
std::string fs_s(const fs::path &p) {
    std::u8string u = p.u8string();
    return std::string((const char *)u.data(), u.size());
}

FILE *fs_fopen(const std::string &path, const char *mode) {
#ifdef _WIN32
    std::wstring m(mode, mode + strlen(mode));
    return _wfopen(fs_p(path).c_str(), m.c_str());
#else
    return fopen(path.c_str(), mode);
#endif
}
long long ftell64(FILE *f) {
#ifdef _WIN32
    return _ftelli64(f);
#else
    return ftello(f);
#endif
}
int fseek64(FILE *f, long long off) {
#ifdef _WIN32
    return _fseeki64(f, off, SEEK_SET);
#else
    return fseeko(f, off, SEEK_SET);
#endif
}

bool fs_exists(const std::string &path) { std::error_code ec; return fs::exists(fs_p(path), ec); }
bool fs_isdir(const std::string &path) { std::error_code ec; return fs::is_directory(fs_p(path), ec); }
long long fs_size(const std::string &path) {
    std::error_code ec;
    auto s = fs::file_size(fs_p(path), ec);
    return ec ? -1 : (long long)s;
}
long long fs_mtime(const std::string &path) {
    std::error_code ec;
    auto t = fs::last_write_time(fs_p(path), ec);
    if (ec) return 0;
    auto sys = std::chrono::clock_cast<std::chrono::system_clock>(t);
    return std::chrono::duration_cast<std::chrono::seconds>(sys.time_since_epoch()).count();
}
bool fs_mkdirs(const std::string &dir) {
    std::error_code ec;
    fs::create_directories(fs_p(dir), ec);
    return fs_isdir(dir);
}
bool fs_mkdirs_for(const std::string &file) {
    fs::path par = fs_p(file).parent_path();
    if (par.empty()) return true;
    std::error_code ec;
    fs::create_directories(par, ec);
    return fs::is_directory(par, ec);
}
bool fs_replace(const std::string &from, const std::string &to) {
    std::error_code ec;
    fs::rename(fs_p(from), fs_p(to), ec);
    return !ec;
}
bool fs_remove(const std::string &path) { std::error_code ec; return fs::remove(fs_p(path), ec); }
bool fs_remove_all(const std::string &path) {
    std::error_code ec;
    fs::remove_all(fs_p(path), ec);
    return !ec;
}
bool fs_copy_file(const std::string &from, const std::string &to) {
    fs_mkdirs_for(to);
    std::error_code ec;
    fs::copy_file(fs_p(from), fs_p(to), fs::copy_options::overwrite_existing, ec);
    return !ec;
}
bool fs_read(const std::string &path, std::string &out) {
    FILE *f = fs_fopen(path, "rb");
    if (!f) return false;
    out.clear();
    char b[65536];
    size_t n;
    while ((n = fread(b, 1, sizeof b, f)) > 0) out.append(b, n);
    fclose(f);
    return true;
}
bool fs_write(const std::string &path, const std::string &data) {
    fs_mkdirs_for(path);
    std::string tmp = path + ".tmp";
    FILE *f = fs_fopen(tmp, "wb");
    if (!f) return false;
    bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
    ok = (fclose(f) == 0) && ok;
    if (ok) ok = fs_replace(tmp, path);
    if (!ok) fs_remove(tmp);
    return ok;
}
std::vector<std::string> fs_list(const std::string &dir) {
    std::vector<std::string> r;
    std::error_code ec;
    for (auto &e : fs::directory_iterator(fs_p(dir), ec)) r.push_back(fs_s(e.path().filename()));
    return r;
}
std::string fs_join(const std::string &a, const std::string &b) {
    if (a.empty()) return b;
    char last = a.back();
    return (last == '/' || last == '\\') ? a + b : a + "/" + b;
}
std::string fs_basename(const std::string &path) { return fs_s(fs_p(path).filename()); }
long long fs_free_space(const std::string &dir) {
    std::error_code ec;
    fs::path p = fs_p(dir);
    while (!p.empty() && !fs::exists(p, ec)) p = p.parent_path();
    auto s = fs::space(p.empty() ? fs::path(".") : p, ec);
    return ec ? -1 : (long long)s.available;
}
