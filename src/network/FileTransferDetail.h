#pragma once

#include <cstdint>
#include <string>

// Path, JSON, and SD helpers shared by FileTransferServer.cpp and
// FileTransferUpload.cpp. Not part of the server's public API.
namespace xfer {

void appendJsonEscaped(std::string& out, const char* s);
std::string joinPath(const char* dir, const char* name);
std::string dirnameOf(const char* path);
const char* basenameOf(const char* path);
bool isValidSegment(const char* seg, size_t len);
bool isValidSegment(const char* seg);
bool normalizeUserPath(const char* raw, size_t len, std::string& out, bool allowRoot);
bool normalizeUserPath(const char* raw, std::string& out, bool allowRoot);
bool normalizeUserPath(const std::string& raw, std::string& out, bool allowRoot);
bool isProtectedPath(const char* path);
bool isPartialName(const char* name, size_t len);
bool isPartialName(const char* name);
bool parseU64(const char* s, uint64_t& out);
bool parseHexU32(const char* s, uint32_t& out);
uint32_t crc32Update(uint32_t crc, const uint8_t* data, size_t len);
bool tailHasEocd(const uint8_t* tail, uint32_t n);
bool endsWithIgnoreCase(const char* s, size_t n, const char* ext);
bool resolveUploadDest(const char* dir, const char* name, std::string& dest);
void pumpNetwork();
int recvSlice(int fd, void* buf, size_t len, uint32_t idleTimeoutMs, unsigned long reqStartMs, uint32_t maxDurationMs);
bool writeAll(int fd, const uint8_t* data, size_t len);
void gracefulClose(int fd, bool drainInput);
bool deleteDirContents(const char* path);

// Short socket I/O slice so lwIP recv/send never stalls the main loop long
// enough to trip the 5s task watchdog. Callers loop on EAGAIN/EWOULDBLOCK and
// pump the network up to kUploadSocketTimeoutMs of idle time or the request
// deadline.
constexpr uint32_t kSocketSliceTimeoutMs = 500;
constexpr uint32_t kUploadSocketTimeoutMs = 5000;
constexpr uint32_t kRequestHeaderDeadlineMs = 10000;
constexpr uint32_t kUploadSliceDeadlineMs = 90000;
constexpr uint64_t kMaxPreallocateBytes = 2ull * 1024 * 1024;
constexpr size_t kMaxListEntries = 256;
constexpr int kMaxDeleteDepth = 16;

}  // namespace xfer
