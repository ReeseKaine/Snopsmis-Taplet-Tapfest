// fsutil.h -- file helpers for the launcher. Paths are UTF-8 strings everywhere (on Windows they
// are converted to wide paths here, so names with accents work).
#pragma once
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

std::filesystem::path fs_p(const std::string &utf8);
std::string fs_s(const std::filesystem::path &p);           // path -> UTF-8
FILE *fs_fopen(const std::string &path, const char *mode);
long long ftell64(FILE *f);
int fseek64(FILE *f, long long off);
bool fs_exists(const std::string &path);
bool fs_isdir(const std::string &path);
long long fs_size(const std::string &path);                 // -1 if missing
long long fs_mtime(const std::string &path);                // seconds since 1970, 0 if missing
bool fs_mkdirs(const std::string &dir);
bool fs_mkdirs_for(const std::string &file);                 // the file's parent folder
bool fs_replace(const std::string &from, const std::string &to);   // rename over an existing file
bool fs_remove(const std::string &path);
bool fs_remove_all(const std::string &path);
bool fs_copy_file(const std::string &from, const std::string &to);
bool fs_read(const std::string &path, std::string &out);
bool fs_write(const std::string &path, const std::string &data);    // via a temporary file
std::vector<std::string> fs_list(const std::string &dir);   // names in a folder
std::string fs_join(const std::string &a, const std::string &b);
std::string fs_basename(const std::string &path);
long long fs_free_space(const std::string &dir);             // bytes, -1 unknown
