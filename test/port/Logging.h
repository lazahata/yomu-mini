#pragma once

#include <cstdio>
#include <ctime>

#define LOG_ERR(tag, fmt, ...) ((void)std::fprintf(stderr, "E/" tag ": " fmt "\n", ##__VA_ARGS__))
#define LOG_INF(tag, fmt, ...) ((void)0)
#define LOG_DBG(tag, fmt, ...) ((void)0)

inline unsigned long millis() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<unsigned long>(ts.tv_sec * 1000ul + ts.tv_nsec / 1000000ul);
}

inline void yield() {}
