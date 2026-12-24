#include "network/HttpServer.h"

#include <HalTime.h>
#include <Logging.h>
#include <Memory.h>
#include <lwip/sockets.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <strings.h>

#include "network/FileTransferDetail.h"

namespace {

constexpr size_t kMaxHeaderBytes = 4096;
constexpr size_t kFallbackHeaderBytes = 2048;
constexpr size_t kMaxFormBodyBytes = 4096;
constexpr size_t kStreamBufSize = 4096;
constexpr size_t kStreamFallbackBufSize = 1024;
constexpr size_t kMaxReqArgs = 32;
constexpr size_t kMaxReqHeaders = 32;

const char* statusReason(const int status) {
  switch (status) {
    case 200:
      return "OK";
    case 400:
      return "Bad Request";
    case 403:
      return "Forbidden";
    case 404:
      return "Not Found";
    case 408:
      return "Request Timeout";
    case 409:
      return "Conflict";
    case 413:
      return "Payload Too Large";
    case 422:
      return "Unprocessable Content";
    case 431:
      return "Request Header Fields Too Large";
    case 500:
      return "Internal Server Error";
    case 501:
      return "Not Implemented";
    case 503:
      return "Service Unavailable";
    case 507:
      return "Insufficient Storage";
    default:
      return "OK";
  }
}

int hexVal(const char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

bool iequals(const char* a, const size_t aLen, const char* b) {
  const size_t bLen = strlen(b);
  return aLen == bLen && strncasecmp(a, b, aLen) == 0;
}

const char* findHeaderEnd(const char* buf, const size_t len) {
  if (len < 4) {
    return nullptr;
  }
  for (size_t i = 0; i + 3 < len; ++i) {
    if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
      return buf + i;
    }
  }
  return nullptr;
}

const char* findCrlf(const char* begin, const char* end) {
  for (const char* p = begin; p + 1 < end; ++p) {
    if (p[0] == '\r' && p[1] == '\n') {
      return p;
    }
  }
  return nullptr;
}

}  // namespace

bool HttpServer::urlDecode(const char* data, const size_t len, std::string& out, const bool decodePlus) {
  out.clear();
  out.reserve(len);
  for (size_t i = 0; i < len; ++i) {
    if (data[i] == '\0') {
      out.clear();
      return false;
    }
    if (decodePlus && data[i] == '+') {
      out.push_back(' ');
    } else if (data[i] == '%' && i + 2 < len) {
      const int hi = hexVal(data[i + 1]);
      const int lo = hexVal(data[i + 2]);
      if (hi >= 0 && lo >= 0) {
        const uint8_t byte = static_cast<uint8_t>((hi << 4) | lo);
        if (byte == 0) {
          out.clear();
          return false;
        }
        out.push_back(static_cast<char>(byte));
        i += 2;
      } else {
        out.push_back(data[i]);
      }
    } else {
      out.push_back(data[i]);
    }
  }
  return true;
}

HttpServer::HttpServer(const uint16_t port) : port(port) {
  routes.reserve(16);
  rawRoutes.reserve(2);
  reqArgs.reserve(8);
  reqHeaders.reserve(10);
  respHeaders.reserve(4);
}

HttpServer::~HttpServer() { stop(); }

void HttpServer::on(const char* uri, const HttpMethod method, std::function<void()> handler) {
  routes.push_back({uri ? uri : "", method, std::move(handler)});
}

void HttpServer::onRaw(const char* uri, const HttpMethod method, RawHandler handler) {
  rawRoutes.push_back({uri ? uri : "", method, std::move(handler)});
}

void HttpServer::onNotFound(std::function<void()> handler) { notFoundHandler = std::move(handler); }

void HttpServer::collectHeaders(const char* const* names, const size_t count) {
  collectedHeaderNames.clear();
  collectedHeaderNames.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    if (names[i]) {
      collectedHeaderNames.emplace_back(names[i]);
    }
  }
}

bool HttpServer::begin() {
  stop();

  hdrBufCap = kMaxHeaderBytes;
  hdrBuf = makeUniqueNoThrow<char[]>(hdrBufCap);
  if (!hdrBuf) {
    hdrBufCap = kFallbackHeaderBytes;
    hdrBuf = makeUniqueNoThrow<char[]>(hdrBufCap);
  }
  streamBufCap = kStreamBufSize;
  streamBuf = makeUniqueNoThrow<uint8_t[]>(streamBufCap);
  if (!streamBuf) {
    streamBufCap = kStreamFallbackBufSize;
    streamBuf = makeUniqueNoThrow<uint8_t[]>(streamBufCap);
  }
  if (!hdrBuf || !streamBuf) {
    LOG_ERR("HTTP", "OOM: server buffers");
    stop();
    return false;
  }

  listenFd = socket(AF_INET, SOCK_STREAM, 0);
  if (listenFd < 0) {
    LOG_ERR("HTTP", "socket() failed (errno=%d)", errno);
    stop();
    return false;
  }

  const int one = 1;
  (void)setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

  const int flags = fcntl(listenFd, F_GETFL, 0);
  if (flags >= 0) {
    (void)fcntl(listenFd, F_SETFL, flags | O_NONBLOCK);
  }

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(port);
  if (bind(listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    LOG_ERR("HTTP", "bind(%u) failed (errno=%d)", static_cast<unsigned>(port), errno);
    stop();
    return false;
  }
  if (listen(listenFd, 4) != 0) {
    LOG_ERR("HTTP", "listen() failed (errno=%d)", errno);
    stop();
    return false;
  }
  return true;
}

void HttpServer::stop() {
  if (activeFd >= 0) {
    close(activeFd);
    activeFd = -1;
  }
  if (listenFd >= 0) {
    close(listenFd);
    listenFd = -1;
  }
  hdrBuf.reset();
  hdrBufCap = 0;
  streamBuf.reset();
  streamBufCap = 0;
}

void HttpServer::resetRequestState() {
  reqContentLength = -1;
  responseSent = false;
  reqArgs.clear();
  reqHeaders.clear();
  respHeaders.clear();
}

bool HttpServer::isCollectedHeader(const char* name, const size_t nameLen) const {
  for (const auto& wanted : collectedHeaderNames) {
    if (iequals(name, nameLen, wanted.c_str())) {
      return true;
    }
  }
  return false;
}

bool HttpServer::parseQueryParams(const char* data, const size_t len) {
  size_t pos = 0;
  while (pos < len) {
    const char* amp = static_cast<const char*>(memchr(data + pos, '&', len - pos));
    const size_t partLen = amp ? static_cast<size_t>(amp - (data + pos)) : (len - pos);
    if (partLen > 0) {
      if (reqArgs.size() >= kMaxReqArgs) {
        return false;
      }
      const char* part = data + pos;
      const char* eq = static_cast<const char*>(memchr(part, '=', partLen));
      std::string key;
      std::string val;
      if (eq) {
        const size_t kLen = static_cast<size_t>(eq - part);
        const size_t vLen = partLen - kLen - 1;
        if (!urlDecode(part, kLen, key, true) || !urlDecode(eq + 1, vLen, val, true)) {
          return false;
        }
      } else {
        if (!urlDecode(part, partLen, key, true)) {
          return false;
        }
      }
      reqArgs.push_back({std::move(key), std::move(val)});
    }
    if (!amp) {
      break;
    }
    pos += partLen + 1;
  }
  return true;
}

bool HttpServer::hasArg(const char* name) const {
  if (!name) return false;
  for (const auto& kv : reqArgs) {
    if (kv.key == name) return true;
  }
  return false;
}

std::string HttpServer::arg(const char* name) const {
  if (!name) return "";
  for (const auto& kv : reqArgs) {
    if (kv.key == name) return kv.value;
  }
  return "";
}

bool HttpServer::hasHeader(const char* name) const {
  if (!name) return false;
  for (const auto& kv : reqHeaders) {
    if (strcasecmp(kv.key.c_str(), name) == 0) return true;
  }
  return false;
}

std::string HttpServer::header(const char* name) const {
  if (!name) return "";
  for (const auto& kv : reqHeaders) {
    if (strcasecmp(kv.key.c_str(), name) == 0) return kv.value;
  }
  return "";
}

void HttpServer::sendHeader(const char* name, const char* value) {
  if (!name || !value) return;
  respHeaders.push_back({name, value});
}

bool HttpServer::sendStatusAndHeaders(const int status, const char* contentType, const char* lengthLine) {
  if (activeFd < 0) return false;
  responseSent = true;
  std::string head;
  head.reserve(256);
  char statusLine[64];
  snprintf(statusLine, sizeof(statusLine), "HTTP/1.1 %d %s\r\n", status, statusReason(status));
  head += statusLine;
  if (contentType && contentType[0] != '\0') {
    head += "Content-Type: ";
    head += contentType;
    head += "\r\n";
  }
  if (lengthLine && lengthLine[0] != '\0') {
    head += lengthLine;
    head += "\r\n";
  }
  for (const auto& kv : respHeaders) {
    head += kv.key;
    head += ": ";
    head += kv.value;
    head += "\r\n";
  }
  head += "Connection: close\r\n\r\n";
  respHeaders.clear();
  return xfer::writeAll(activeFd, reinterpret_cast<const uint8_t*>(head.data()), head.size());
}

void HttpServer::send(const int status, const char* contentType, const char* body) {
  const char* text = body ? body : "";
  sendBytes(status, contentType, reinterpret_cast<const uint8_t*>(text), strlen(text));
}

void HttpServer::sendBytes(const int status, const char* contentType, const uint8_t* data, const size_t len) {
  char lenLine[48];
  snprintf(lenLine, sizeof(lenLine), "Content-Length: %lu", static_cast<unsigned long>(len));
  if (!sendStatusAndHeaders(status, contentType, lenLine)) {
    return;
  }
  if (len > 0 && data) {
    (void)xfer::writeAll(activeFd, data, len);
  }
}

bool HttpServer::beginStream(const int status, const char* contentType, const uint64_t totalLength) {
  char lenLine[48];
  snprintf(lenLine, sizeof(lenLine), "Content-Length: %llu", static_cast<unsigned long long>(totalLength));
  return sendStatusAndHeaders(status, contentType, lenLine);
}

bool HttpServer::writeRaw(const uint8_t* data, const size_t len) {
  if (activeFd < 0) return false;
  return xfer::writeAll(activeFd, data, len);
}

bool HttpServer::handleRawRequest(const RawRoute& route, const uint8_t* preview, const size_t previewLen,
                                  const bool expectContinue, const unsigned long reqStartMs) {
  uint64_t remaining = reqContentLength > 0 ? static_cast<uint64_t>(reqContentLength) : 0;
  if (route.handler.onStart) {
    if (!route.handler.onStart() || responseSent) {
      if (!responseSent && route.handler.onRespond) {
        route.handler.onRespond();
      }
      return responseSent && remaining > 0;
    }
  }

  if (expectContinue && !responseSent) {
    static constexpr char kContinue[] = "HTTP/1.1 100 Continue\r\n\r\n";
    (void)xfer::writeAll(activeFd, reinterpret_cast<const uint8_t*>(kContinue), sizeof(kContinue) - 1);
  }

  uint64_t totalReceived = 0;
  if (remaining > 0 && previewLen > 0) {
    const size_t take = remaining < previewLen ? static_cast<size_t>(remaining) : previewLen;
    if (route.handler.onWrite) {
      if (!route.handler.onWrite(preview, take) || responseSent) {
        if (!responseSent && route.handler.onRespond) {
          route.handler.onRespond();
        }
        return responseSent && remaining > take;
      }
    }
    remaining -= take;
    totalReceived += take;
  }

  if (remaining > 0) {
    if (!streamBuf || streamBufCap == 0) {
      LOG_ERR("HTTP", "OOM: raw stream buffer");
      if (route.handler.onAbort) {
        route.handler.onAbort();
      }
      send(500, "application/json", "{\"error\":\"Out of memory\"}");
      return true;
    }

    while (remaining > 0) {
      if (millis() - reqStartMs >= xfer::kUploadSliceDeadlineMs) {
        if (route.handler.onAbort) {
          route.handler.onAbort();
        }
        return false;
      }
      const size_t want = remaining < streamBufCap ? static_cast<size_t>(remaining) : streamBufCap;
      const int n = xfer::recvSlice(activeFd, streamBuf.get(), want, xfer::kUploadSocketTimeoutMs, reqStartMs,
                                    xfer::kUploadSliceDeadlineMs);
      if (n <= 0) {
        if (route.handler.onAbort) {
          route.handler.onAbort();
        }
        return false;
      }
      if (route.handler.onWrite) {
        if (!route.handler.onWrite(streamBuf.get(), static_cast<size_t>(n)) || responseSent) {
          if (!responseSent && route.handler.onRespond) {
            route.handler.onRespond();
          }
          return responseSent && remaining > static_cast<uint64_t>(n);
        }
      }
      remaining -= static_cast<uint64_t>(n);
      totalReceived += static_cast<uint64_t>(n);
    }
  }

  if (route.handler.onEnd) {
    route.handler.onEnd(totalReceived);
  }
  if (!responseSent && route.handler.onRespond) {
    route.handler.onRespond();
  }
  return false;
}

void HttpServer::handleClient() {
  if (listenFd < 0 || !hdrBuf || hdrBufCap == 0) {
    return;
  }

  const int fd = accept(listenFd, nullptr, nullptr);
  if (fd < 0) {
    return;
  }

  struct ActiveSocketGuard {
    int& activeFdRef;
    int sockFd;
    bool drain = false;
    ~ActiveSocketGuard() {
      if (sockFd >= 0) {
        xfer::gracefulClose(sockFd, drain);
      }
      activeFdRef = -1;
    }
  } guard{activeFd, fd};

  const int one = 1;
  (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  const timeval tv{static_cast<time_t>(xfer::kSocketSliceTimeoutMs / 1000),
                   static_cast<suseconds_t>((xfer::kSocketSliceTimeoutMs % 1000) * 1000)};
  (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  activeFd = fd;
  resetRequestState();
  const unsigned long reqStartMs = millis();

  char* const hdr = hdrBuf.get();
  size_t totalRead = 0;
  const char* hdrEnd = nullptr;
  while (totalRead < hdrBufCap) {
    if (millis() - reqStartMs >= xfer::kRequestHeaderDeadlineMs) {
      break;
    }
    const int n = xfer::recvSlice(fd, hdr + totalRead, hdrBufCap - totalRead, xfer::kUploadSocketTimeoutMs,
                                  reqStartMs, xfer::kRequestHeaderDeadlineMs);
    if (n <= 0) {
      break;
    }
    totalRead += static_cast<size_t>(n);
    hdrEnd = findHeaderEnd(hdr, totalRead);
    if (hdrEnd) {
      break;
    }
  }

  if (!hdrEnd) {
    if (totalRead >= hdrBufCap) {
      send(431, "text/plain", "Headers too large");
      guard.drain = true;
    }
    return;
  }

  const size_t headerBlockLen = static_cast<size_t>(hdrEnd - hdr);
  if (memchr(hdr, '\0', headerBlockLen) != nullptr) {
    send(400, "text/plain", "Bad request");
    return;
  }
  const size_t bodyOffset = headerBlockLen + 4;
  const uint8_t* preview = reinterpret_cast<const uint8_t*>(hdr + bodyOffset);
  const size_t previewLen = totalRead - bodyOffset;

  const char* firstCrlf = findCrlf(hdr, hdrEnd);
  const char* reqLineEnd = firstCrlf ? firstCrlf : hdrEnd;
  const char* headersStart = firstCrlf ? firstCrlf + 2 : hdrEnd;
  const size_t reqLineLen = static_cast<size_t>(reqLineEnd - hdr);
  if (reqLineLen == 0 || memchr(hdr, '\r', reqLineLen) || memchr(hdr, '\n', reqLineLen)) {
    send(400, "text/plain", "Bad request");
    return;
  }

  const char* sp1 = static_cast<const char*>(memchr(hdr, ' ', reqLineLen));
  if (!sp1) {
    send(400, "text/plain", "Bad request");
    return;
  }
  const size_t methodLen = static_cast<size_t>(sp1 - hdr);
  HttpMethod method = HttpMethod::Other;
  if (methodLen == 3 && memcmp(hdr, "GET", 3) == 0) {
    method = HttpMethod::Get;
  } else if (methodLen == 4 && memcmp(hdr, "POST", 4) == 0) {
    method = HttpMethod::Post;
  }

  const char* targetStart = sp1 + 1;
  const size_t afterMethod = reqLineLen - methodLen - 1;
  const char* sp2 = static_cast<const char*>(memchr(targetStart, ' ', afterMethod));
  if (!sp2 || sp2 == targetStart) {
    send(400, "text/plain", "Bad request");
    return;
  }
  const size_t targetLen = static_cast<size_t>(sp2 - targetStart);
  const char* qMark = static_cast<const char*>(memchr(targetStart, '?', targetLen));
  std::string uri;
  const char* queryStart = nullptr;
  size_t queryLen = 0;
  if (qMark) {
    uri.assign(targetStart, static_cast<size_t>(qMark - targetStart));
    queryStart = qMark + 1;
    queryLen = targetLen - static_cast<size_t>(qMark - targetStart) - 1;
  } else {
    uri.assign(targetStart, targetLen);
  }

  bool hasContentLength = false;
  bool isFormUrlEncoded = false;
  bool expectContinue = false;
  const char* line = headersStart;
  while (line < hdrEnd) {
    const char* crlf = findCrlf(line, hdrEnd);
    const char* lineEnd = crlf ? crlf : hdrEnd;
    const size_t lineLen = static_cast<size_t>(lineEnd - line);
    if (memchr(line, '\r', lineLen) || memchr(line, '\n', lineLen)) {
      send(400, "text/plain", "Bad request");
      return;
    }
    const char* colon = static_cast<const char*>(memchr(line, ':', lineLen));
    if (!colon || colon == line) {
      send(400, "text/plain", "Bad request");
      return;
    }
    const char* name = line;
    const size_t nameLen = static_cast<size_t>(colon - line);
    const char* val = colon + 1;
    while (val < lineEnd && (*val == ' ' || *val == '\t')) {
      ++val;
    }
    const char* valEnd = lineEnd;
    while (valEnd > val && (valEnd[-1] == ' ' || valEnd[-1] == '\t')) {
      --valEnd;
    }
    const size_t valLen = static_cast<size_t>(valEnd - val);

    if (iequals(name, nameLen, "Content-Length")) {
      char numBuf[24];
      uint64_t parsed = 0;
      if (valLen == 0 || valLen >= sizeof(numBuf)) {
        send(400, "text/plain", "Bad Content-Length");
        return;
      }
      memcpy(numBuf, val, valLen);
      numBuf[valLen] = '\0';
      if (!xfer::parseU64(numBuf, parsed) || parsed > static_cast<uint64_t>(INT64_MAX)) {
        send(400, "text/plain", "Bad Content-Length");
        return;
      }
      if (hasContentLength && static_cast<uint64_t>(reqContentLength) != parsed) {
        send(400, "text/plain", "Conflicting Content-Length");
        return;
      }
      reqContentLength = static_cast<int64_t>(parsed);
      hasContentLength = true;
    } else if (iequals(name, nameLen, "Transfer-Encoding")) {
      send(501, "text/plain", "Transfer-Encoding not supported");
      return;
    } else if (iequals(name, nameLen, "Content-Type")) {
      if (valLen >= 33 && strncasecmp(val, "application/x-www-form-urlencoded", 33) == 0) {
        isFormUrlEncoded = true;
      }
    } else if (iequals(name, nameLen, "Expect")) {
      if (iequals(val, valLen, "100-continue")) {
        expectContinue = true;
      }
    }

    if (isCollectedHeader(name, nameLen)) {
      if (reqHeaders.size() >= kMaxReqHeaders) {
        send(431, "text/plain", "Too many headers");
        return;
      }
      reqHeaders.push_back({std::string(name, nameLen), std::string(val, valLen)});
    }
    if (!crlf) {
      break;
    }
    line = crlf + 2;
  }

  for (const auto& rr : rawRoutes) {
    if (rr.method == method && rr.uri == uri) {
      guard.drain = handleRawRequest(rr, preview, previewLen, expectContinue, reqStartMs);
      return;
    }
  }

  const Route* matchedRoute = nullptr;
  for (const auto& r : routes) {
    if (r.method == method && r.uri == uri) {
      matchedRoute = &r;
      break;
    }
  }

  if (!matchedRoute) {
    if (notFoundHandler) {
      notFoundHandler();
    }
    return;
  }

  if (queryStart && queryLen > 0 && !parseQueryParams(queryStart, queryLen)) {
    send(400, "text/plain", "Bad query");
    return;
  }

  if (method == HttpMethod::Post && isFormUrlEncoded && reqContentLength > 0) {
    if (static_cast<size_t>(reqContentLength) > kMaxFormBodyBytes) {
      send(413, "text/plain", "Body too large");
      guard.drain = true;
      return;
    }
    if (expectContinue) {
      static constexpr char kContinue[] = "HTTP/1.1 100 Continue\r\n\r\n";
      (void)xfer::writeAll(fd, reinterpret_cast<const uint8_t*>(kContinue), sizeof(kContinue) - 1);
    }
    const size_t bodyLen = static_cast<size_t>(reqContentLength);
    std::string formBody;
    formBody.resize(bodyLen);
    size_t got = std::min(previewLen, bodyLen);
    if (got > 0) {
      memcpy(&formBody[0], preview, got);
    }
    while (got < bodyLen) {
      if (millis() - reqStartMs >= xfer::kRequestHeaderDeadlineMs) {
        send(408, "text/plain", "Request timeout");
        return;
      }
      const int n = xfer::recvSlice(fd, &formBody[got], bodyLen - got, xfer::kUploadSocketTimeoutMs, reqStartMs,
                                    xfer::kRequestHeaderDeadlineMs);
      if (n <= 0) {
        return;
      }
      got += static_cast<size_t>(n);
    }
    if (!parseQueryParams(formBody.data(), formBody.size())) {
      send(400, "text/plain", "Bad form body");
      return;
    }
  }

  if (matchedRoute->handler) {
    matchedRoute->handler();
  }
}
