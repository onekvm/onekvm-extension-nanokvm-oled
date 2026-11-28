#include "assets.hpp"
#include "json.hpp"
#include "oan.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <dirent.h>
#include <filesystem>
#include <fstream>
#include <poll.h>
#include <sstream>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>
#include <unordered_map>

namespace onekvm::oled {
extern std::atomic_bool stopped;

namespace {
constexpr std::size_t maxHeaderBytes = 64U * 1024U;
constexpr std::size_t maxAssetBytes = 32U * 1024U * 1024U;
using Clock = std::chrono::steady_clock;

std::string configPath() {
  const char *directory = std::getenv("ONEKVM_EXTENSION_CONFIG");
  return directory != nullptr ? std::string(directory) + "/config.json"
                              : "/run/onekvm/extensions/nanokvm-oled/config.json";
}

struct Request {
  std::string method;
  std::string target;
  std::unordered_map<std::string, std::string> headers;
  std::string bufferedBody;
};

struct AssetStore {
  std::filesystem::path root;
  std::filesystem::path runtime;
};

class FileLock {
public:
  FileLock(const std::filesystem::path &path, int operation)
      : fd_(::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600)) {
    if (fd_ >= 0 && ::flock(fd_, operation) == 0)
      locked_ = true;
  }

  ~FileLock() {
    if (locked_)
      (void)::flock(fd_, LOCK_UN);
    if (fd_ >= 0)
      ::close(fd_);
  }

  explicit operator bool() const { return locked_; }

private:
  int fd_ = -1;
  bool locked_ = false;
};

bool sendAll(int fd, const char *data, std::size_t size);

class UserdataWrite {
public:
  UserdataWrite() = default;
  UserdataWrite(const UserdataWrite &) = delete;
  UserdataWrite &operator=(const UserdataWrite &) = delete;

  bool begin() {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    constexpr char path[] = "/run/onekvm/extension-userdata-write.sock";
    std::memcpy(address.sun_path, path, sizeof(path));
    const timeval timeout{15, 0};
    return fd_ >= 0 &&
           ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
           ::setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0 &&
           ::connect(fd_, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0 &&
           sendAll(fd_, "W", 1) && acknowledged();
  }

  bool finish() const {
    return ::shutdown(fd_, SHUT_WR) == 0 && acknowledged();
  }

  ~UserdataWrite() {
    if (fd_ >= 0)
      ::close(fd_);
  }

private:
  bool acknowledged() const {
    std::array<char, 3> reply{};
    std::size_t received = 0;
    while (received < reply.size()) {
      const ssize_t count = ::read(fd_, reply.data() + received, reply.size() - received);
      if (count < 0 && errno == EINTR)
        continue;
      if (count <= 0)
        return false;
      received += static_cast<std::size_t>(count);
    }
    return std::string_view(reply.data(), reply.size()) == "ok\n";
  }

  int fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
};

std::string base64(std::string_view input) {
  static constexpr char table[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string output;
  output.reserve((input.size() + 2) / 3 * 4);
  for (std::size_t i = 0; i < input.size(); i += 3) {
    const uint32_t value =
        static_cast<unsigned char>(input[i]) << 16 |
        (i + 1 < input.size()
             ? static_cast<unsigned char>(input[i + 1]) << 8
             : 0) |
        (i + 2 < input.size() ? static_cast<unsigned char>(input[i + 2]) : 0);
    output += table[(value >> 18) & 63];
    output += table[(value >> 12) & 63];
    output += i + 1 < input.size() ? table[(value >> 6) & 63] : '=';
    output += i + 2 < input.size() ? table[value & 63] : '=';
  }
  return output;
}

std::string jsonEscape(std::string_view value) {
  std::string output = "\"";
  for (char c : value) {
    if (c == '\\' || c == '"')
      output += '\\';
    output += c;
  }
  output += '"';
  return output;
}

std::string lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](char c) {
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  });
  return value;
}

std::string trim(std::string value) {
  const auto whitespace = [](char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
  };
  while (!value.empty() && whitespace(value.front()))
    value.erase(value.begin());
  while (!value.empty() && whitespace(value.back()))
    value.pop_back();
  return value;
}

bool safeName(std::string_view name) {
  return name.size() > 4 && name.size() <= 96 && name.ends_with(".oan") &&
         std::all_of(name.begin(), name.end(), [](char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
         });
}

bool sendAll(int fd, const char *data, std::size_t size) {
  while (size > 0) {
    const ssize_t count = ::send(fd, data, size, MSG_NOSIGNAL);
    if (count < 0 && errno == EINTR)
      continue;
    if (count <= 0)
      return false;
    data += count;
    size -= static_cast<std::size_t>(count);
  }
  return true;
}

void response(int fd, std::string_view status, std::string_view type,
              std::string_view body) {
  std::ostringstream header;
  header << "HTTP/1.1 " << status << "\r\nContent-Type: " << type
         << "\r\nContent-Length: " << body.size()
         << "\r\nConnection: close\r\n\r\n";
  const std::string text = header.str();
  if (sendAll(fd, text.data(), text.size()))
    (void)sendAll(fd, body.data(), body.size());
}

void fileResponse(int fd, const std::filesystem::path &path,
                  std::uintmax_t size) {
  std::ostringstream header;
  header << "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
         << "Content-Length: " << size << "\r\nConnection: close\r\n\r\n";
  const std::string text = header.str();
  if (!sendAll(fd, text.data(), text.size()))
    return;
  std::ifstream file(path, std::ios::binary);
  std::array<char, 16U * 1024U> buffer{};
  while (file) {
    file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const std::streamsize count = file.gcount();
    if (count > 0 &&
        !sendAll(fd, buffer.data(), static_cast<std::size_t>(count)))
      return;
  }
}

bool readRequest(int fd, Request &result, std::string &error) {
  std::string input;
  std::array<char, 4096> buffer{};
  std::size_t headerEnd = std::string::npos;
  while ((headerEnd = input.find("\r\n\r\n")) == std::string::npos) {
    if (input.size() >= maxHeaderBytes) {
      error = "request headers are too large";
      return false;
    }
    const ssize_t count = ::read(fd, buffer.data(), buffer.size());
    if (count < 0 && errno == EINTR)
      continue;
    if (count <= 0) {
      error = "incomplete request headers";
      return false;
    }
    input.append(buffer.data(), static_cast<std::size_t>(count));
  }
  if (headerEnd > maxHeaderBytes) {
    error = "request headers are too large";
    return false;
  }

  const std::size_t firstLineEnd = input.find("\r\n");
  const std::string firstLine = input.substr(0, firstLineEnd);
  const std::size_t firstSpace = firstLine.find(' ');
  const std::size_t secondSpace = firstLine.find(' ', firstSpace + 1);
  if (firstLineEnd == std::string::npos || firstSpace == std::string::npos ||
      secondSpace == std::string::npos) {
    error = "invalid request line";
    return false;
  }
  result.method = firstLine.substr(0, firstSpace);
  result.target = firstLine.substr(firstSpace + 1, secondSpace - firstSpace - 1);

  std::size_t position = firstLineEnd + 2;
  while (position < headerEnd) {
    const std::size_t end = input.find("\r\n", position);
    if (end == std::string::npos || end > headerEnd) {
      error = "invalid request header";
      return false;
    }
    const std::string line = input.substr(position, end - position);
    const std::size_t colon = line.find(':');
    if (colon == std::string::npos) {
      error = "invalid request header";
      return false;
    }
    result.headers[lower(trim(line.substr(0, colon)))] =
        trim(line.substr(colon + 1));
    position = end + 2;
  }
  result.bufferedBody = input.substr(headerEnd + 4);
  return true;
}

ssize_t readBody(int fd, char *buffer, std::size_t size,
                 Clock::time_point deadline, std::string &error) {
  while (true) {
    const auto remaining = deadline - Clock::now();
    if (remaining <= Clock::duration::zero()) {
      error = "asset upload timed out";
      return -1;
    }
    pollfd input{fd, POLLIN, 0};
    const auto wait = std::chrono::ceil<std::chrono::milliseconds>(remaining);
    const int ready = ::poll(&input, 1, static_cast<int>(wait.count()));
    if (ready == 0 || (ready < 0 && errno == EINTR))
      continue;
    const ssize_t count = ready > 0 ? ::recv(fd, buffer, size, MSG_DONTWAIT) : -1;
    if (ready > 0 && count < 0 && (errno == EINTR || errno == EAGAIN))
      continue;
    if (count <= 0) {
      error = "incomplete request body";
      return -1;
    }
    return count;
  }
}

bool readMore(int fd, std::string &buffer, Clock::time_point deadline,
              std::string &error) {
  std::array<char, 8192> incoming{};
  const ssize_t count = readBody(fd, incoming.data(), incoming.size(), deadline, error);
  if (count < 0)
    return false;
  buffer.append(incoming.data(), static_cast<std::size_t>(count));
  return true;
}

bool writeBytes(std::ofstream &file, const char *data, std::size_t size,
                std::size_t &total, std::string &error) {
  if (size > maxAssetBytes - total) {
    error = "asset is too large";
    return false;
  }
  file.write(data, static_cast<std::streamsize>(size));
  if (!file) {
    error = "could not write asset";
    return false;
  }
  total += size;
  return true;
}

bool readFixedBody(int fd, std::string buffer, std::size_t contentLength,
                   std::ofstream &file, std::size_t &total,
                   Clock::time_point deadline, std::string &error) {
  if (contentLength > maxAssetBytes) {
    error = "asset is too large";
    return false;
  }
  if (buffer.size() > contentLength)
    buffer.resize(contentLength);
  if (!writeBytes(file, buffer.data(), buffer.size(), total, error))
    return false;
  std::array<char, 16U * 1024U> incoming{};
  while (total < contentLength) {
    const std::size_t wanted = std::min(incoming.size(), contentLength - total);
    const ssize_t count = readBody(fd, incoming.data(), wanted, deadline, error);
    if (count < 0)
      return false;
    if (!writeBytes(file, incoming.data(), static_cast<std::size_t>(count),
                    total, error))
      return false;
  }
  return true;
}

bool readChunkedBody(int fd, std::string buffer, std::ofstream &file,
                     std::size_t &total, Clock::time_point deadline,
                     std::string &error) {
  while (true) {
    std::size_t lineEnd = buffer.find("\r\n");
    while (lineEnd == std::string::npos) {
      if (buffer.size() > 1024) {
        error = "invalid chunk header";
        return false;
      }
      if (!readMore(fd, buffer, deadline, error))
        return false;
      lineEnd = buffer.find("\r\n");
    }

    std::string sizeText = buffer.substr(0, lineEnd);
    const std::size_t extension = sizeText.find(';');
    if (extension != std::string::npos)
      sizeText.resize(extension);
    sizeText = trim(sizeText);
    std::size_t chunkSize = 0;
    const auto parsed = std::from_chars(sizeText.data(),
                                        sizeText.data() + sizeText.size(),
                                        chunkSize, 16);
    if (sizeText.empty() || parsed.ec != std::errc{} ||
        parsed.ptr != sizeText.data() + sizeText.size() ||
        chunkSize > maxAssetBytes - total) {
      error = "invalid chunk size";
      return false;
    }
    buffer.erase(0, lineEnd + 2);
    if (chunkSize == 0)
      return true;

    std::size_t remaining = chunkSize;
    while (remaining > 0) {
      if (buffer.empty() && !readMore(fd, buffer, deadline, error))
        return false;
      const std::size_t count = std::min(buffer.size(), remaining);
      if (!writeBytes(file, buffer.data(), count, total, error))
        return false;
      buffer.erase(0, count);
      remaining -= count;
    }
    while (buffer.size() < 2) {
      if (!readMore(fd, buffer, deadline, error))
        return false;
    }
    if (buffer.compare(0, 2, "\r\n") != 0) {
      error = "invalid chunk terminator";
      return false;
    }
    buffer.erase(0, 2);
  }
}

std::string durationJSON(uint32_t duration_ms) {
  const uint32_t seconds = duration_ms / 1000U;
  const uint32_t hundredths = (duration_ms % 1000U) / 10U;
  std::string value = std::to_string(seconds) + ".";
  if (hundredths < 10)
    value += '0';
  value += std::to_string(hundredths);
  return value;
}

bool validAssetFile(const std::filesystem::path &path, std::uintmax_t size,
                    OanInfo &info) {
  std::ifstream file(path, std::ios::binary);
  return static_cast<bool>(file) && inspectOan(file, size, info);
}

void listAssets(int fd, const AssetStore &store) {
  FileLock lock(store.runtime / ".assets.lock", LOCK_SH);
  if (!lock) {
    response(fd, "503 Service Unavailable", "text/plain", "asset store busy");
    return;
  }
  std::string output = "[";
  bool first = true;
  DIR *directory = ::opendir(store.root.c_str());
  if (directory == nullptr) {
    if (errno == ENOENT)
      response(fd, "200 OK", "application/json", "[]");
    else
      response(fd, "500 Internal Server Error", "text/plain",
               "could not read asset store");
    return;
  }
  while (const dirent *entry = ::readdir(directory)) {
    const std::string filename(entry->d_name);
    if (!safeName(filename))
      continue;
    const std::filesystem::path path = store.root / filename;
    struct stat information{};
    if (::stat(path.c_str(), &information) < 0 || !S_ISREG(information.st_mode))
      continue;
    const std::uintmax_t size = static_cast<std::uintmax_t>(information.st_size);
    OanInfo info{};
    if (!validAssetFile(path, size, info))
      continue;
    std::string preview(info.frame_bytes, '\0');
    std::ifstream file(path, std::ios::binary);
    file.seekg(static_cast<std::streamoff>(info.first_frame_offset));
    file.read(preview.data(), static_cast<std::streamsize>(preview.size()));
    if (!file)
      continue;
    if (!first)
      output += ',';
    first = false;
    output += "{\"id\":" + jsonEscape(filename) +
              ",\"name\":" + jsonEscape(filename.substr(0, filename.size() - 4)) +
              ",\"width\":" + std::to_string(info.width) +
              ",\"height\":" + std::to_string(info.height) +
              ",\"fps\":" + std::to_string(info.fps) +
              ",\"frames\":" + std::to_string(info.stored_frames) +
              ",\"duration_seconds\":" + durationJSON(info.duration_ms) +
              ",\"size\":" + std::to_string(size) +
              ",\"preview_base64\":" + jsonEscape(base64(preview)) + "}";
  }
  ::closedir(directory);
  output += ']';
  response(fd, "200 OK", "application/json", output);
}

void getAsset(int fd, const AssetStore &store,
              std::string_view target) {
  const std::string name(target.substr(1));
  if (!safeName(name)) {
    response(fd, "400 Bad Request", "text/plain", "invalid name");
    return;
  }
  FileLock lock(store.runtime / ".assets.lock", LOCK_SH);
  if (!lock) {
    response(fd, "503 Service Unavailable", "text/plain", "asset store busy");
    return;
  }
  std::error_code error;
  const std::filesystem::path path = store.root / name;
  const std::uintmax_t size = std::filesystem::file_size(path, error);
  OanInfo info{};
  if (error || !validAssetFile(path, size, info)) {
    response(fd, "404 Not Found", "text/plain", "not found");
    return;
  }
  fileResponse(fd, path, size);
}

void deleteAsset(int fd, const AssetStore &store,
                 std::string_view target) {
  const std::string name(target.substr(1));
  if (!safeName(name)) {
    response(fd, "400 Bad Request", "text/plain", "invalid name");
    return;
  }
  bool referenced = false;
  std::string referenceError;
  if (!configReferencesAsset(configPath(), name, referenced, referenceError)) {
    response(fd, "503 Service Unavailable", "text/plain",
             "could not verify canvas references: " + referenceError);
    return;
  }
  if (referenced) {
    response(fd, "409 Conflict", "application/json",
             "{\"error\":\"asset_in_use\"}");
    return;
  }
  FileLock lock(store.runtime / ".assets.lock", LOCK_EX);
  if (!lock) {
    response(fd, "503 Service Unavailable", "text/plain", "asset store busy");
    return;
  }
  std::error_code fileError;
  const auto path = store.root / name;
  const auto size = std::filesystem::file_size(path, fileError);
  OanInfo info{};
  if (fileError || !validAssetFile(path, size, info)) {
    response(fd, "404 Not Found", "text/plain", "not found");
    return;
  }
  UserdataWrite lease;
  if (!lease.begin()) {
    response(fd, "503 Service Unavailable", "text/plain", "asset store is not writable");
    return;
  }
  std::error_code removeError;
  const bool removed = std::filesystem::remove(path, removeError);
  const bool released = lease.finish();
  if (!removed || removeError) {
    response(fd, "500 Internal Server Error", "text/plain",
             removeError ? removeError.message() : "could not delete asset");
    return;
  }
  if (!released) {
    response(fd, "503 Service Unavailable", "text/plain", "could not finish asset write");
    return;
  }
  response(fd, "200 OK", "application/json", "{\"status\":\"deleted\"}");
}

void renameAsset(int fd, const AssetStore &store,
                 const Request &request) {
  const std::string prefix = "/rename?name=";
  const std::string separator = "&new_name=";
  const std::size_t separatorAt = request.target.find(separator, prefix.size());
  if (separatorAt == std::string::npos) {
    response(fd, "400 Bad Request", "text/plain", "invalid rename request");
    return;
  }
  const std::string oldName =
      request.target.substr(prefix.size(), separatorAt - prefix.size());
  const std::string newName = request.target.substr(separatorAt + separator.size());
  if (!safeName(oldName) || !safeName(newName)) {
    response(fd, "400 Bad Request", "text/plain", "invalid name");
    return;
  }
  bool referenced = false;
  std::string referenceError;
  if (!configReferencesAsset(configPath(), oldName, referenced, referenceError)) {
    response(fd, "503 Service Unavailable", "text/plain",
             "could not verify canvas references: " + referenceError);
    return;
  }
  if (referenced) {
    response(fd, "409 Conflict", "application/json",
             "{\"error\":\"asset_in_use\"}");
    return;
  }
  FileLock lock(store.runtime / ".assets.lock", LOCK_EX);
  if (!lock) {
    response(fd, "503 Service Unavailable", "text/plain", "asset store busy");
    return;
  }
  const auto oldPath = store.root / oldName;
  const auto newPath = store.root / newName;
  std::error_code fileError;
  const auto size = std::filesystem::file_size(oldPath, fileError);
  OanInfo info{};
  if (fileError || !validAssetFile(oldPath, size, info)) {
    response(fd, "404 Not Found", "text/plain", "not found");
    return;
  }
  if (oldName == newName) {
    response(fd, "200 OK", "application/json", "{\"status\":\"renamed\"}");
    return;
  }
  if (std::filesystem::exists(newPath, fileError) || fileError) {
    response(fd, fileError ? "500 Internal Server Error" : "409 Conflict",
             fileError ? "text/plain" : "application/json",
             fileError ? fileError.message() : "{\"error\":\"asset_exists\"}");
    return;
  }
  UserdataWrite lease;
  if (!lease.begin()) {
    response(fd, "503 Service Unavailable", "text/plain", "asset store is not writable");
    return;
  }
  std::filesystem::rename(oldPath, newPath, fileError);
  const bool released = lease.finish();
  if (fileError) {
    response(fd, "500 Internal Server Error", "text/plain", fileError.message());
    return;
  }
  if (!released) {
    response(fd, "503 Service Unavailable", "text/plain", "could not finish asset write");
    return;
  }
  response(fd, "200 OK", "application/json", "{\"status\":\"renamed\"}");
}

void uploadAsset(int fd, const AssetStore &store,
                 const Request &request) {
  const std::string name = request.target.substr(13);
  if (!safeName(name)) {
    response(fd, "400 Bad Request", "text/plain", "invalid name");
    return;
  }
  const auto transfer = request.headers.find("transfer-encoding");
  const bool chunked = transfer != request.headers.end() &&
                       lower(transfer->second).find("chunked") != std::string::npos;
  std::size_t contentLength = 0;
  if (!chunked) {
    const auto length = request.headers.find("content-length");
    if (length == request.headers.end()) {
      response(fd, "411 Length Required", "text/plain",
               "content length is required");
      return;
    }
    const std::string value = trim(length->second);
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(),
                                        contentLength, 10);
    if (value.empty() || parsed.ec != std::errc{} ||
        parsed.ptr != value.data() + value.size()) {
      response(fd, "400 Bad Request", "text/plain", "invalid content length");
      return;
    }
    if (contentLength > maxAssetBytes) {
      response(fd, "413 Content Too Large", "text/plain", "asset is too large");
      return;
    }
  }

  FileLock lock(store.runtime / ".assets.lock", LOCK_EX);
  if (!lock) {
    response(fd, "503 Service Unavailable", "text/plain", "asset store busy");
    return;
  }
  UserdataWrite lease;
  if (!lease.begin()) {
    response(fd, "503 Service Unavailable", "text/plain", "asset store is not writable");
    return;
  }
  // Leave time to close the upload and release the host's 15-second lease.
  const auto deadline = Clock::now() + std::chrono::seconds(13);
  std::error_code directoryError;
  std::filesystem::create_directories(store.root, directoryError);
  if (directoryError) {
    (void)lease.finish();
    response(fd, "500 Internal Server Error", "text/plain", directoryError.message());
    return;
  }
  const std::filesystem::path temporary = store.root / (name + ".partial");
  std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
  std::size_t total = 0;
  std::string error;
  if (!file)
    error = "could not write asset";
  const auto expect = request.headers.find("expect");
  if (file && expect != request.headers.end() &&
      lower(expect->second).find("100-continue") != std::string::npos) {
    static constexpr std::string_view continueResponse =
        "HTTP/1.1 100 Continue\r\n\r\n";
    if (!sendAll(fd, continueResponse.data(), continueResponse.size()))
      error = "client disconnected";
  }
  bool success = error.empty() &&
                 (chunked ? readChunkedBody(fd, request.bufferedBody, file,
                                            total, deadline, error)
                          : readFixedBody(fd, request.bufferedBody, contentLength,
                                          file, total, deadline, error));
  file.flush();
  success = success && file.good();
  file.close();

  OanInfo info{};
  success = success && file.good() && validAssetFile(temporary, total, info);
  if (success && Clock::now() >= deadline) {
    error = "asset upload timed out";
    success = false;
  }
  std::error_code renameError;
  if (success)
    std::filesystem::rename(temporary, store.root / name, renameError);
  if (!success || renameError) {
    std::error_code removeError;
    std::filesystem::remove(temporary, removeError);
    (void)lease.finish();
    if (renameError || error == "could not write asset")
      response(fd, "500 Internal Server Error", "text/plain",
               renameError ? renameError.message() : error);
    else if (error == "asset is too large")
      response(fd, "413 Content Too Large", "text/plain", error);
    else if (error == "asset upload timed out")
      response(fd, "408 Request Timeout", "text/plain", error);
    else if (!error.empty())
      response(fd, "400 Bad Request", "text/plain", error);
    else
      response(fd, "400 Bad Request", "text/plain", "invalid asset");
    return;
  }
  if (!lease.finish()) {
    response(fd, "503 Service Unavailable", "text/plain", "could not finish asset write");
    return;
  }
  response(fd, "201 Created", "application/json", "{\"status\":\"ok\"}");
}

void wakePlayback(int wakeFd) {
  if (wakeFd < 0)
    return;
  const uint64_t one = 1;
  if (::write(wakeFd, &one, sizeof(one)) < 0 && errno != EAGAIN)
    std::fprintf(stderr, "onekvm-nanokvm-oled: playback wake: %s\n",
                 std::strerror(errno));
}

void requestPlayback(int fd, const AssetStore &store,
                     const Request &request, int wakeFd) {
  const std::string prefix = "/play?name=";
  const std::string name = request.target.substr(prefix.size());
  if (!safeName(name)) {
    response(fd, "400 Bad Request", "text/plain", "invalid name");
    return;
  }
  FileLock lock(store.runtime / ".assets.lock", LOCK_SH);
  if (!lock) {
    response(fd, "503 Service Unavailable", "text/plain", "asset store busy");
    return;
  }
  std::error_code fileError;
  const auto path = store.root / name;
  const auto size = std::filesystem::file_size(path, fileError);
  OanInfo playInfo{};
  if (fileError || !validAssetFile(path, size, playInfo)) {
    response(fd, "404 Not Found", "text/plain", "not found");
    return;
  }
  const auto requestPath = store.runtime / ".play.request";
  const auto temporary = store.runtime / ".play.request.partial";
  {
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    if (!file || !(file << name) || !file.flush()) {
      response(fd, "500 Internal Server Error", "text/plain",
               "could not queue playback");
      return;
    }
  }
  std::error_code renameError;
  std::filesystem::rename(temporary, requestPath, renameError);
  if (renameError) {
    std::error_code ignored;
    std::filesystem::remove(temporary, ignored);
    response(fd, "500 Internal Server Error", "text/plain",
             "could not queue playback");
    return;
  }
  wakePlayback(wakeFd);
  response(fd, "202 Accepted", "application/json", "{\"status\":\"queued\"}");
}

void handle(int fd, const AssetStore &store, int wakeFd) {
  Request request;
  std::string error;
  if (!readRequest(fd, request, error)) {
    response(fd, "400 Bad Request", "text/plain", error);
    return;
  }
  if (request.method == "GET" &&
      (request.target == "/" || request.target.empty())) {
    listAssets(fd, store);
    return;
  }
  if (request.method == "GET" && request.target.size() > 1 &&
      request.target.front() == '/') {
    getAsset(fd, store, request.target);
    return;
  }
  if (request.method == "DELETE" && request.target.size() > 1 &&
      request.target.front() == '/') {
    deleteAsset(fd, store, request.target);
    return;
  }
  if (request.method == "POST" &&
      request.target.rfind("/upload?name=", 0) == 0) {
    uploadAsset(fd, store, request);
    return;
  }
  if (request.method == "POST" &&
      request.target.rfind("/rename?name=", 0) == 0) {
    renameAsset(fd, store, request);
    return;
  }
  if (request.method == "POST" && request.target.rfind("/play?name=", 0) == 0) {
    requestPlayback(fd, store, request, wakeFd);
    return;
  }
  response(fd, "404 Not Found", "text/plain", "not found");
}
} // namespace

bool configReferencesAsset(const std::string &path, std::string_view assetName,
                           bool &referenced, std::string &error) {
  referenced = false;
  std::error_code existsError;
  if (!std::filesystem::exists(path, existsError)) {
    if (existsError) {
      error = existsError.message();
      return false;
    }
    return true;
  }
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    error = "could not read OLED config";
    return false;
  }
  const std::string raw{std::istreambuf_iterator<char>(file),
                        std::istreambuf_iterator<char>()};
  Json settings;
  if (!parseJSON(raw, settings, error) || settings.type != Json::Type::Object)
    return false;
  const Json *layoutValue = settings.get("layout_json");
  if (layoutValue == nullptr)
    return true;
  if (layoutValue->type != Json::Type::String) {
    error = "OLED layout_json is not a string";
    return false;
  }
  if (layoutValue->string.empty())
    return true;
  Json layout;
  if (!parseJSON(layoutValue->string, layout, error) ||
      layout.type != Json::Type::Object)
    return false;
  const Json *elements = layout.get("elements");
  if (elements == nullptr)
    return true;
  if (elements->type != Json::Type::Array) {
    error = "OLED layout elements is not an array";
    return false;
  }
  for (const Json &element : elements->array) {
    if (element.type != Json::Type::Object)
      continue;
    const Json *type = element.get("type");
    const Json *asset = element.get("asset");
    if (type != nullptr && type->type == Json::Type::String &&
        type->string == "animation" && asset != nullptr &&
        asset->type == Json::Type::String && asset->string == assetName) {
      referenced = true;
      return true;
    }
  }
  return true;
}

bool runAssetServer(const std::string &socketPath, const std::string &dataPath,
                    std::string &error, int wakeFd) {
  const AssetStore store{dataPath, std::filesystem::path(socketPath).parent_path()};
  std::error_code filesystemError;
  std::filesystem::create_directories(store.runtime, filesystemError);
  if (filesystemError) {
    error = filesystemError.message();
    return false;
  }
  ::unlink(socketPath.c_str());
  const int server = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (server < 0) {
    error = std::strerror(errno);
    return false;
  }
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (socketPath.size() >= sizeof(address.sun_path)) {
    error = "asset socket path too long";
    ::close(server);
    return false;
  }
  std::strncpy(address.sun_path, socketPath.c_str(),
               sizeof(address.sun_path) - 1);
  if (::bind(server, reinterpret_cast<sockaddr *>(&address), sizeof(address)) <
          0 ||
      ::listen(server, 4) < 0) {
    error = std::strerror(errno);
    ::close(server);
    ::unlink(socketPath.c_str());
    return false;
  }
  // The API server joins onekvm-extension, so the socket group needs write
  // permission as well as read/execute permission.  The service umask would
  // otherwise produce mode 0750, which makes connect(2) fail with EPERM.
  if (::chmod(socketPath.c_str(), 0660) < 0) {
    error = std::strerror(errno);
    ::close(server);
    ::unlink(socketPath.c_str());
    return false;
  }
  while (!stopped.load()) {
    const int client = ::accept4(server, nullptr, nullptr, SOCK_CLOEXEC);
    if (client < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    handle(client, store, wakeFd);
    ::close(client);
  }
  ::close(server);
  ::unlink(socketPath.c_str());
  return true;
}
} // namespace onekvm::oled
