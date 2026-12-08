// Shim minimal de l'API Arduino pour compiler sur l'hôte la logique de ConfigFile.cpp.
#ifndef HOST_ARDUINO_H
#define HOST_ARDUINO_H
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <algorithm>
using std::min;
using std::max;
inline uint32_t millis() { return 0; }
// Sortie série muette (les traces des anciennes versions l'appellent directement).
struct HostSerial {
  template<typename... T> void print(T...) {}
  template<typename... T> void println(T...) {}
  template<typename... T> void printf(T...) {}
};
[[maybe_unused]] static HostSerial Serial;
#endif
