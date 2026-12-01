#include "native_crash.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifdef COUNTLY_USE_BREAKPAD
#include "native_crash_breakpad.hpp"
#endif

namespace cly {
namespace native_crash {

#ifdef _WIN32
std::wstring widen(const std::string &text) {
  if (text.empty()) {
    return std::wstring();
  }
  // the lengths are the byte count of the UTF-8 text and the character count of the wide buffer, as the API expects
  const int length = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0); // Flawfinder: ignore
  std::wstring wide(static_cast<size_t>(length), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), &wide[0], length); // Flawfinder: ignore
  return wide;
}
#endif

namespace {

constexpr size_t CONTEXT_BLOCK_SIZE = size_t{64} * 1024;
constexpr size_t CONTEXT_HEADER_SIZE = 24;
constexpr unsigned char CONTEXT_MAGIC[16] = {'C', 'L', 'Y', '_', 'N', 'A', 'T', 'I', 'V', 'E', '_', 'C', 'T', 'X', '_', '1'};

// Registered with the crash handler, so every dump it writes contains these bytes: the magic, the payload length and
// checksum as little-endian 32-bit numbers, then the payload.
alignas(16) unsigned char context_block[CONTEXT_BLOCK_SIZE];
std::mutex context_mutex;

/**
 * The 32-bit FNV-1a hash of the bytes.
 */
uint32_t fnv1a(const unsigned char *data, size_t size) {
  uint32_t hash = 2166136261u;
  for (size_t index = 0; index < size; index++) {
    hash ^= data[index];
    hash *= 16777619u;
  }
  return hash;
}

void writeUint32(unsigned char *target, uint32_t value) {
  for (int index = 0; index < 4; index++) {
    target[index] = static_cast<unsigned char>((value >> (8 * index)) & 0xFF);
  }
}

uint32_t readUint32(const unsigned char *source) {
  uint32_t value = 0;
  for (int index = 3; index >= 0; index--) {
    value = (value << 8) | source[index];
  }
  return value;
}

bool hasDumpExtension(const std::string &name) {
  if (name.size() <= 4) {
    return false;
  }
  std::string extension = name.substr(name.size() - 4);
  std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
  return extension == ".dmp";
}

#ifdef _WIN32
std::string narrow(const std::wstring &text) {
  if (text.empty()) {
    return std::string();
  }
  const int length = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
  std::string narrowed(static_cast<size_t>(length), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), &narrowed[0], length, nullptr, nullptr);
  return narrowed;
}

FILE *openFile(const std::string &path, const wchar_t *mode) { return _wfopen(widen(path).c_str(), mode); }
#endif

std::string joinPath(const std::string &directory, const std::string &name) {
  if (!directory.empty() && (directory.back() == '/' || directory.back() == '\\')) {
    return directory + name;
  }
  return directory + "/" + name;
}

#ifndef _WIN32
/**
 * Whether the path is a regular file itself, not a link or a special file.
 */
bool isRegularFile(const std::string &path) {
  // cppcheck-suppress y2038-unsafe-call ; only the file type is read, no time field
  struct stat status = {};
  // cppcheck-suppress y2038-unsafe-call ; only the file type is read, no time field
  return lstat(path.c_str(), &status) == 0 && S_ISREG(status.st_mode);
}
#endif

#ifdef COUNTLY_USE_BREAKPAD
/**
 * The absolute form of an existing directory, so that a later change of the working directory does not move the dumps.
 */
std::string absoluteDirectory(const std::string &directory) {
#ifdef _WIN32
  const std::wstring wide = widen(directory);
  const DWORD length = GetFullPathNameW(wide.c_str(), 0, nullptr, nullptr);
  if (length == 0) {
    return directory;
  }
  std::wstring full(length, L'\0');
  const DWORD written = GetFullPathNameW(wide.c_str(), length, &full[0], nullptr);
  full.resize(written);
  return narrow(full);
#else
  // realpath allocates the result itself when it gets no buffer, so no fixed-size buffer can overflow
  char *resolved = realpath(directory.c_str(), nullptr); // Flawfinder: ignore
  if (resolved == nullptr) {
    return directory;
  }
  const std::string absolute(resolved);
  std::free(resolved);
  return absolute;
#endif
}
#endif

} // namespace

std::vector<std::string> listDumpFiles(const std::string &directory) {
  std::vector<std::string> names;
#ifdef _WIN32
  WIN32_FIND_DATAW entry;
  HANDLE search = FindFirstFileW(widen(joinPath(directory, "*")).c_str(), &entry);
  if (search == INVALID_HANDLE_VALUE) {
    return names;
  }
  do {
    const std::string name = narrow(entry.cFileName);
    // a link is never read as a dump, so that the SDK sends no file outside the directory; other reparse points, such as
    // the files of a cloud-synced or a compressed folder, are the files themselves
    const bool link = (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 && IsReparseTagNameSurrogate(entry.dwReserved0);
    if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 && !link && hasDumpExtension(name)) {
      names.push_back(name);
    }
  } while (FindNextFileW(search, &entry));
  FindClose(search);
#else
  DIR *opened = opendir(directory.c_str());
  if (opened == nullptr) {
    return names;
  }
  // NOLINTNEXTLINE(concurrency-mt-unsafe): the directory stream belongs to this call alone
  for (struct dirent *entry = readdir(opened); entry != nullptr; entry = readdir(opened)) {
    const std::string name = entry->d_name;
    if (!hasDumpExtension(name)) {
      continue;
    }
#if defined(_DIRENT_HAVE_D_TYPE) || defined(__APPLE__)
    const bool typeKnown = entry->d_type != DT_UNKNOWN;
    const bool regular = entry->d_type == DT_REG;
#else
    const bool typeKnown = false;
    const bool regular = false;
#endif
    // links and special files are never read as dumps; lstat gives the type the file system does not report
    if (typeKnown ? regular : isRegularFile(joinPath(directory, name))) {
      names.push_back(name);
    }
  }
  closedir(opened);
#endif
  std::sort(names.begin(), names.end());
  std::vector<std::string> paths;
  paths.reserve(names.size());
  for (const std::string &name : names) {
    paths.push_back(joinPath(directory, name));
  }
  return paths;
}

bool isDirectory(const std::string &path) {
#ifdef _WIN32
  const DWORD attributes = GetFileAttributesW(widen(path).c_str());
  return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
  DIR *opened = opendir(path.c_str());
  if (opened == nullptr) {
    return false;
  }
  closedir(opened);
  return true;
#endif
}

long long fileSize(const std::string &path) {
#ifdef _WIN32
  FILE *file = openFile(path, L"rb");
  if (file == nullptr) {
    return -1;
  }
  const bool seeked = _fseeki64(file, 0, SEEK_END) == 0;
  const long long size = seeked ? _ftelli64(file) : -1;
  std::fclose(file);
  return size;
#else
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) {
    return -1;
  }
  return static_cast<long long>(file.tellg());
#endif
}

bool readFile(const std::string &path, std::string &content) {
#ifdef _WIN32
  FILE *file = openFile(path, L"rb");
  if (file == nullptr) {
    return false;
  }
  content.clear();
  std::vector<char> buffer(65536);
  size_t read = 0;
  while ((read = std::fread(buffer.data(), 1, buffer.size(), file)) > 0) {
    content.append(buffer.data(), read);
  }
  const bool failed = std::ferror(file) != 0;
  std::fclose(file);
  return !failed;
#else
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    return false;
  }
  content.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
  return !file.bad();
#endif
}

bool removeFile(const std::string &path) {
#ifdef _WIN32
  return _wremove(widen(path).c_str()) == 0;
#else
  return std::remove(path.c_str()) == 0;
#endif
}

DumpClaim::~DumpClaim() { release(); }

#ifdef _WIN32
void DumpClaim::release() {
  if (handle != nullptr) {
    CloseHandle(handle);
    handle = nullptr;
  }
}

DumpClaim::Result DumpClaim::claim(const std::string &path) {
  release();
  // without sharing, no other process opens the dump while this one holds it, and this one no dump that its writer holds
  HANDLE opened = CreateFileW(widen(path).c_str(), GENERIC_READ | DELETE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (opened == INVALID_HANDLE_VALUE) {
    const DWORD error = GetLastError();
    return (error == ERROR_SHARING_VIOLATION || error == ERROR_FILE_NOT_FOUND) ? Result::TAKEN : Result::NOT_OPENED;
  }
  BY_HANDLE_FILE_INFORMATION information = {};
  if (!GetFileInformationByHandle(opened, &information) || (information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
    CloseHandle(opened);
    return Result::NOT_OPENED;
  }
  handle = opened;
  return Result::CLAIMED;
}

long long DumpClaim::size() {
  LARGE_INTEGER byteCount = {};
  if (handle == nullptr || !GetFileSizeEx(handle, &byteCount)) {
    return -1;
  }
  return static_cast<long long>(byteCount.QuadPart);
}

bool DumpClaim::readAll(std::string &content) {
  content.clear();
  LARGE_INTEGER start = {};
  if (handle == nullptr || !SetFilePointerEx(handle, start, nullptr, FILE_BEGIN)) {
    return false;
  }
  std::vector<char> buffer(65536);
  DWORD received = 0;
  while (ReadFile(handle, buffer.data(), static_cast<DWORD>(buffer.size()), &received, nullptr)) {
    if (received == 0) {
      return true;
    }
    content.append(buffer.data(), received);
  }
  return false;
}

bool DumpClaim::remove() {
  if (handle == nullptr) {
    return false;
  }
  // marked while the handle is open, the dump is deleted when the handle closes, so that no other process opens it in
  // between; SetFileInformationByHandle is looked up, because older MinGW headers lack it
  typedef BOOL(WINAPI * SetInformationFunction)(HANDLE, int, LPVOID, DWORD);
  // cppcheck-suppress misra-c2012-12.3 ; the comma separates function arguments, it is no comma operator
  const SetInformationFunction setInformation = reinterpret_cast<SetInformationFunction>(reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetFileInformationByHandle")));
  struct {
    BOOLEAN deleteFile;
  } disposition = {TRUE};
  // 4 is FileDispositionInfo
  const bool marked = setInformation != nullptr && setInformation(handle, 4, &disposition, sizeof(disposition)) != 0;
  release();
  return marked;
}
#else
void DumpClaim::release() {
  if (descriptor >= 0) {
    close(descriptor);
    descriptor = -1;
  }
}

DumpClaim::Result DumpClaim::claim(const std::string &path) {
  release();
  // O_NOFOLLOW refuses a link, and O_NONBLOCK keeps a special file such as a FIFO from blocking the open
  const int opened = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC); // Flawfinder: ignore
  if (opened < 0) {
    return errno == ENOENT ? Result::TAKEN : Result::NOT_OPENED;
  }
  // the lock is advisory, so every SDK process takes it before it reads
  if (flock(opened, LOCK_EX | LOCK_NB) != 0) {
    const bool held = errno == EWOULDBLOCK;
    close(opened);
    return held ? Result::TAKEN : Result::NOT_OPENED;
  }
  // cppcheck-suppress y2038-unsafe-call ; only the file type, the links and the identity are read, no time field
  struct stat byDescriptor = {};
  // cppcheck-suppress y2038-unsafe-call ; only the file type, the links and the identity are read, no time field
  if (fstat(opened, &byDescriptor) != 0 || !S_ISREG(byDescriptor.st_mode)) {
    close(opened);
    return Result::NOT_OPENED;
  }
  // the locked file must still be the one at the path: another process may have deleted it between the open and the lock
  // cppcheck-suppress y2038-unsafe-call ; only the file type, the links and the identity are read, no time field
  struct stat byPath = {};
  // cppcheck-suppress y2038-unsafe-call ; only the file type, the links and the identity are read, no time field
  if (byDescriptor.st_nlink == 0 || lstat(path.c_str(), &byPath) != 0 || byPath.st_dev != byDescriptor.st_dev || byPath.st_ino != byDescriptor.st_ino) {
    close(opened);
    return Result::TAKEN;
  }
  descriptor = opened;
  claimedPath = path;
  return Result::CLAIMED;
}

long long DumpClaim::size() {
  // cppcheck-suppress y2038-unsafe-call ; only the size is read, no time field
  struct stat status = {};
  // cppcheck-suppress y2038-unsafe-call ; only the size is read, no time field
  if (descriptor < 0 || fstat(descriptor, &status) != 0) {
    return -1;
  }
  return static_cast<long long>(status.st_size);
}

bool DumpClaim::readAll(std::string &content) {
  content.clear();
  if (descriptor < 0 || lseek(descriptor, 0, SEEK_SET) != 0) {
    return false;
  }
  std::vector<char> buffer(65536);
  while (true) {
    const ssize_t received = ::read(descriptor, buffer.data(), buffer.size()); // Flawfinder: ignore
    if (received == 0) {
      return true;
    }
    if (received < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    content.append(buffer.data(), static_cast<size_t>(received));
  }
}

bool DumpClaim::remove() {
  if (descriptor < 0) {
    return false;
  }
  // deleted while the lock is held, so that another process that opened it meanwhile finds no link left and skips it
  const bool removed = unlink(claimedPath.c_str()) == 0;
  release();
  return removed;
}
#endif

namespace {
// The minidump stream types that hold the command line and the environment of a Linux process
constexpr std::uint32_t LINUX_COMMAND_LINE_STREAM = 0x47670006;
constexpr std::uint32_t LINUX_ENVIRONMENT_STREAM = 0x47670007;
constexpr std::uint64_t MINIDUMP_HEADER_SIZE = 32;
constexpr std::uint64_t MINIDUMP_STREAM_COUNT_OFFSET = 8;
constexpr std::uint64_t MINIDUMP_DIRECTORY_OFFSET = 12;
constexpr std::uint64_t MINIDUMP_TIME_OFFSET = 20;
constexpr std::uint64_t MINIDUMP_DIRECTORY_ENTRY_SIZE = 12;

/**
 * Reads the little-endian 32-bit number at 'offset' into 'value'. Returns false when the bytes are not all in 'data'.
 */
bool readUInt32(const std::string &data, std::uint64_t offset, std::uint32_t &value) {
  if (offset + 4 > data.size()) {
    return false;
  }
  value = 0;
  for (std::uint64_t index = 4; index > 0; index--) {
    value = (value << 8) | static_cast<unsigned char>(data[static_cast<size_t>(offset + index - 1)]);
  }
  return true;
}

/**
 * Whether the data starts with a whole minidump header and its signature.
 */
bool isMinidump(const std::string &data) { return data.size() >= MINIDUMP_HEADER_SIZE && data.compare(0, 4, "MDMP") == 0; }
} // namespace

void removeProcessDetails(std::string &dump) {
  std::uint32_t count = 0;
  std::uint32_t directory = 0;
  if (!isMinidump(dump) || !readUInt32(dump, MINIDUMP_STREAM_COUNT_OFFSET, count) || !readUInt32(dump, MINIDUMP_DIRECTORY_OFFSET, directory)) {
    return;
  }
  for (std::uint64_t index = 0; index < count; index++) {
    const std::uint64_t entry = directory + index * MINIDUMP_DIRECTORY_ENTRY_SIZE;
    std::uint32_t type = 0;
    std::uint32_t size = 0;
    std::uint32_t location = 0;
    if (!readUInt32(dump, entry, type) || !readUInt32(dump, entry + 4, size) || !readUInt32(dump, entry + 8, location)) {
      return;
    }
    if ((type == LINUX_COMMAND_LINE_STREAM || type == LINUX_ENVIRONMENT_STREAM) && static_cast<std::uint64_t>(location) + size <= dump.size()) {
      dump.replace(location, size, size, '\0');
    }
  }
}

std::chrono::system_clock::time_point crashTime(const std::string &dump, std::chrono::system_clock::time_point now) {
  std::uint32_t seconds = 0;
  if (!isMinidump(dump) || !readUInt32(dump, MINIDUMP_TIME_OFFSET, seconds) || seconds == 0) {
    return now;
  }
  const std::chrono::system_clock::time_point crashed(std::chrono::seconds{seconds});
  return crashed > now ? now : crashed;
}

std::string base64Encode(const std::string &bytes) {
  static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string encoded;
  encoded.reserve(((bytes.size() + 2) / 3) * 4);
  size_t index = 0;
  for (; index + 2 < bytes.size(); index += 3) {
    const uint32_t triple = (static_cast<unsigned char>(bytes[index]) << 16) | (static_cast<unsigned char>(bytes[index + 1]) << 8) | static_cast<unsigned char>(bytes[index + 2]);
    encoded.push_back(alphabet[(triple >> 18) & 0x3F]);
    encoded.push_back(alphabet[(triple >> 12) & 0x3F]);
    encoded.push_back(alphabet[(triple >> 6) & 0x3F]);
    encoded.push_back(alphabet[triple & 0x3F]);
  }
  const size_t rest = bytes.size() - index;
  if (rest > 0) {
    uint32_t triple = static_cast<unsigned char>(bytes[index]) << 16;
    if (rest == 2) {
      triple |= static_cast<unsigned char>(bytes[index + 1]) << 8;
    }
    encoded.push_back(alphabet[(triple >> 18) & 0x3F]);
    encoded.push_back(alphabet[(triple >> 12) & 0x3F]);
    encoded.push_back(rest == 2 ? alphabet[(triple >> 6) & 0x3F] : '=');
    encoded.push_back('=');
  }
  return encoded;
}

size_t maxContextPayload() { return CONTEXT_BLOCK_SIZE - CONTEXT_HEADER_SIZE; }

std::string encodeContextBlock(const std::string &payload) {
  if (payload.size() > maxContextPayload()) {
    return std::string();
  }
  std::string block(CONTEXT_HEADER_SIZE + payload.size(), '\0');
  unsigned char *bytes = reinterpret_cast<unsigned char *>(&block[0]);
  std::copy(std::begin(CONTEXT_MAGIC), std::end(CONTEXT_MAGIC), bytes);
  writeUint32(bytes + 16, static_cast<uint32_t>(payload.size()));
  writeUint32(bytes + 20, fnv1a(reinterpret_cast<const unsigned char *>(payload.data()), payload.size()));
  std::copy(payload.begin(), payload.end(), bytes + CONTEXT_HEADER_SIZE);
  return block;
}

bool findContextPayload(const std::string &dump, std::string &payload) {
  const std::string magic(reinterpret_cast<const char *>(CONTEXT_MAGIC), sizeof(CONTEXT_MAGIC));
  for (std::string::size_type at = dump.find(magic); at != std::string::npos; at = dump.find(magic, at + 1)) {
    if (dump.size() - at < CONTEXT_HEADER_SIZE) {
      break;
    }
    const unsigned char *header = reinterpret_cast<const unsigned char *>(dump.data() + at);
    const uint32_t length = readUint32(header + 16);
    if (length == 0 || length > maxContextPayload() || dump.size() - at - CONTEXT_HEADER_SIZE < length) {
      continue;
    }
    const unsigned char *candidate = header + CONTEXT_HEADER_SIZE;
    if (fnv1a(candidate, length) == readUint32(header + 20)) {
      payload.assign(reinterpret_cast<const char *>(candidate), length);
      return true;
    }
  }
  return false;
}

bool setContextPayload(const std::string &payload) {
  std::lock_guard<std::mutex> lock(context_mutex);
  // the length goes last, and the fences keep the compiler from moving it before the payload: a dump written in the
  // middle of the change holds either the old block or no valid block
  writeUint32(context_block + 16, 0);
  std::atomic_signal_fence(std::memory_order_seq_cst);
  if (payload.size() > maxContextPayload()) {
    return false;
  }
  std::copy(std::begin(CONTEXT_MAGIC), std::end(CONTEXT_MAGIC), context_block);
  std::copy(payload.begin(), payload.end(), context_block + CONTEXT_HEADER_SIZE);
  writeUint32(context_block + 20, fnv1a(reinterpret_cast<const unsigned char *>(payload.data()), payload.size()));
  std::atomic_signal_fence(std::memory_order_seq_cst);
  writeUint32(context_block + 16, static_cast<uint32_t>(payload.size()));
  std::atomic_signal_fence(std::memory_order_seq_cst);
  return true;
}

std::string contextBlock() {
  std::lock_guard<std::mutex> lock(context_mutex);
  return std::string(reinterpret_cast<const char *>(context_block), sizeof(context_block));
}

bool isHandlerAvailable() {
#ifdef COUNTLY_USE_BREAKPAD
  return true;
#else
  return false;
#endif
}

bool installHandler(const std::string &directory, std::string &error) {
#ifdef COUNTLY_USE_BREAKPAD
  if (!isDirectory(directory)) {
    error = "the crash dump directory [" + directory + "] does not exist";
    return false;
  }
  return breakpad::install(absoluteDirectory(directory), context_block, sizeof(context_block), error);
#else
  (void)directory;
  error = "this build has no crash handler, build the SDK with COUNTLY_USE_BREAKPAD";
  return false;
#endif
}

void uninstallHandler() {
#ifdef COUNTLY_USE_BREAKPAD
  breakpad::uninstall();
#endif
}

bool isHandlerInstalled() {
#ifdef COUNTLY_USE_BREAKPAD
  return breakpad::isInstalled();
#else
  return false;
#endif
}

} // namespace native_crash
} // namespace cly
