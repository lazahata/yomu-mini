#pragma once

#include <HalStorage.h>

#include <cstdint>
#include <memory>
#include <string>

class HttpServer;

// HTTP-only (no WebSocket/WebDAV) file transfer server: serves a small static
// file manager page and a handful of JSON/file endpoints against the SD card.
class FileTransferServer {
 public:
  FileTransferServer();
  ~FileTransferServer();

  // Starts listening on port 80. Call once Wi-Fi is connected. Advertises
  // "x4c.local" via mDNS.
  bool begin();
  void stop();
  void handleClient();
  bool isRunning() const { return running; }
  // Empty if mDNS didn't start (e.g. begin() not called or it failed).
  const std::string& hostname() const { return mdnsHostname; }

 private:
  std::unique_ptr<HttpServer> server;
  bool running = false;
  bool mdnsStarted = false;
  std::string mdnsHostname;

  // One upload at a time. The page posts 1 MB slices (X-Upload-Offset /
  // X-Upload-Total) into dest + ".partial"; the last slice renames it into
  // place. A request without those headers is the whole file (offset 0).
  // Incoming socket chunks are coalesced into 4 KB aligned buffers before
  // writing to SDMMC so writes stay fast without starving lwIP.
  struct UploadState {
    HalFile file;
    std::string destPath;
    std::string partialPath;
    std::string metaPath;
    bool success = false;
    bool chunkOpen = false;
    bool lastChunk = false;
    bool hasChunkCrc = false;
    bool hasTotalCrc = false;
    int statusCode = 500;
    uint32_t expectChunkCrc = 0;
    uint32_t runningChunkCrc = 0xFFFFFFFFu;
    uint32_t expectTotalCrc = 0;
    uint64_t totalSize = 0;
    uint64_t received = 0;
    uint64_t chunkOffset = 0;
    uint64_t chunkExpected = 0;
    uint64_t chunkGot = 0;
    uint64_t resumeOffset = 0;
    uint64_t preallocatedSize = 0;
    // How long the last failed SD write in this slice took. A multi-second
    // write is a full-FAT search; a sub-second one is a stuck transfer.
    uint32_t lastWriteMs = 0;
    static constexpr size_t kWriteBufferSize = 4096;
    std::unique_ptr<uint8_t[]> writeBuffer;
    size_t writeBufferPos = 0;
  } upload;

  bool isSameOrigin() const;
  void handleRoot() const;
  void handleStatus() const;
  void handleTime();
  void handleTimezone();
  void handleFileList() const;
  void handleFonts() const;
  void handleFontSelect();
  void handleFontDelete();
  void handleDownload() const;
  void handleMkdir() const;
  void handleRename() const;
  void handleMove() const;
  void handleDelete() const;
  void handleNotFound() const;

  bool installUploadHandler();
  bool handleUploadStart();
  bool handleUploadChunk(const uint8_t* data, size_t len);
  void handleUploadEnd(uint64_t totalBytes);
  void handleUploadAbort();
  void handleUploadCancel();
  void handleUploadStatus() const;
  void sendUploadResponse() const;
  void writeUploadBytes(const uint8_t* data, size_t len);
  void flushWriteBuffer();
  void writeUploadMeta() const;
  void finishFailedChunk();
  void failFinalization(int code);
  // Position `upload.file` so this request's body is written at `offset`.
  // False leaves statusCode set and the previous active upload untouched.
  bool openPartial(const std::string& dest, uint64_t offset, uint64_t total, uint64_t chunkLen, bool hasTotalCrc,
                   uint32_t expectTotalCrc);
  // Shrink the open partial to `offset` and leave the handle there.
  bool rewindPartial(uint64_t offset);
  // Sync, close, and read the partial back. An EPUB must contain its end
  // marker. False deletes the partial and sets 409 so the page starts over.
  bool commitPartial();
  // Drop this request's bytes. The prefix before chunkOffset stays on the card.
  bool rollbackChunk();
  // Close the in-flight file. If `removePartial`, delete the .partial file.
  void resetUpload(bool removePartial);
};
