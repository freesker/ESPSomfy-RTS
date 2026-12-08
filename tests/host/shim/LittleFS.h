// Faux LittleFS en mémoire : juste ce qu'utilise ConfigFile (open, read, write, seek, position, size).
#ifndef HOST_LITTLEFS_H
#define HOST_LITTLEFS_H
#include <map>
#include <string>
#include "Arduino.h"

enum SeekMode { SeekSet = 0, SeekCur = 1, SeekEnd = 2 };

class File {
  std::string *data = nullptr;
  size_t pos = 0;
  bool writable = false;
 public:
  File() {}
  File(std::string *d, bool w) : data(d), writable(w) {}
  explicit operator bool() const { return data != nullptr; }
  size_t read(uint8_t *buf, size_t n) {
    if(!data || pos >= data->size()) return 0;
    n = std::min(n, data->size() - pos);
    memcpy(buf, data->data() + pos, n);
    pos += n;
    return n;
  }
  size_t write(uint8_t c) { return this->write(&c, 1); }
  size_t write(const uint8_t *buf, size_t n) {
    if(!data || !writable) return 0;
    if(pos + n > data->size()) data->resize(pos + n);
    memcpy(&(*data)[pos], buf, n);
    pos += n;
    return n;
  }
  size_t position() const { return pos; }
  size_t size() const { return data ? data->size() : 0; }
  bool seek(uint32_t p, SeekMode mode = SeekSet) {
    if(!data) return false;
    size_t base = mode == SeekSet ? 0 : mode == SeekCur ? pos : data->size();
    if(base + p > data->size()) return false;
    pos = base + p;
    return true;
  }
  void flush() {}
  void close() { data = nullptr; pos = 0; }
};

class HostFS {
 public:
  std::map<std::string, std::string> files;
  File open(const char *path, const char *mode) {
    bool w = mode[0] == 'w';
    if(w) files[path].clear();
    else if(!files.count(path)) return File();
    return File(&files[path], w);
  }
  bool exists(const char *path) { return files.count(path) > 0; }
};
extern HostFS LittleFS;
#endif
