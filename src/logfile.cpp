#include "internal.hpp"

#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "scotland2/shared/modloader.h"

namespace MemoryWatchdog::logfile {
namespace {

void appendStr(char* dst, size_t cap, size_t& len, const char* s) {
    while (s && *s && len + 1 < cap) dst[len++] = *s++;
    dst[len] = 0;
}

void mkdirRecursive(const char* path) {
    char tmp[220];
    size_t n = 0;
    while (path[n] && n + 1 < sizeof(tmp)) {
        tmp[n] = path[n];
        if (path[n] == '/' && n > 0) {
            tmp[n] = 0;
            mkdir(tmp, 0755);
            tmp[n] = '/';
        }
        ++n;
    }
    tmp[n] = 0;
    mkdir(tmp, 0755);
}

}  // namespace

bool buildPath(const char* fileName, char* out, size_t outCap) {
    if (!fileName || !out || outCap < 32) return false;
    char dir[220];
    size_t len = 0;
    appendStr(dir, sizeof(dir), len, "/sdcard/ModData/");
    appendStr(dir, sizeof(dir), len, modloader::get_application_id().c_str());
    appendStr(dir, sizeof(dir), len, "/logs2/MemoryWatchdog");
    mkdirRecursive(dir);
    len = 0;
    appendStr(out, outCap, len, dir);
    appendStr(out, outCap, len, "/");
    appendStr(out, outCap, len, fileName);
    return true;
}

int openAppend(const char* fileName) {
    char path[256];
    if (!buildPath(fileName, path, sizeof(path))) return -1;
    const int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    return fd >= 0 ? fd : -1;
}

void writeLine(int fd, const char* data, size_t len) {
    if (fd < 0 || !data || len == 0) return;
    const ssize_t ignored = write(fd, data, len);
    (void)ignored;
}

}  // namespace MemoryWatchdog::logfile
