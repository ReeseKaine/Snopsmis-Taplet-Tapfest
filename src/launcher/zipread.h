// zipread.h -- a small read-only ZIP reader (stored + deflate) for the launcher: the player's
// APK and EA's DLC index files. No zip64 (an APK is far below 4 GB).
#pragma once
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

struct ZipEntry {
    std::string name;
    uint16_t method = 0;          // 0 stored, 8 deflate
    uint64_t csize = 0, usize = 0, local_offset = 0;
};

class ZipReader {
public:
    ~ZipReader();
    bool open(const std::string &path);              // reads the central directory
    void close();
    const std::vector<ZipEntry> &entries() const { return list; }
    const ZipEntry *find(const std::string &name) const;
    // the whole entry in memory (for small files)
    bool read(const ZipEntry &e, std::string &out);
    // streams the entry into a file (written to path + ".part", then renamed)
    bool extract(const ZipEntry &e, const std::string &path);
    std::string error;

private:
    bool data_offset(const ZipEntry &e, uint64_t &off);
    bool stream(const ZipEntry &e, const std::function<bool(const char *, size_t)> &sink);
    FILE *f = nullptr;
    std::vector<ZipEntry> list;
};

// the first file of a zip held in memory (EA's DLC index zips hold one XML file)
bool zip_first_file_from_memory(const std::string &zipdata, std::string &out);
