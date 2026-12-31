#include <FlovaLinux.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <openssl/evp.h>

namespace {

uint64_t monotonicMs() {
  struct timespec value = {};
  clock_gettime(CLOCK_MONOTONIC, &value);
  return static_cast<uint64_t>(value.tv_sec) * 1000ULL +
         static_cast<uint64_t>(value.tv_nsec) / 1000000ULL;
}

bool safeComponent(const char* value, bool storageKey = false) {
  if (!value || !value[0]) return false;
  for (const char* cursor = value; *cursor; ++cursor) {
    if (!(('a' <= *cursor && *cursor <= 'z') ||
          ('A' <= *cursor && *cursor <= 'Z') ||
          ('0' <= *cursor && *cursor <= '9') || *cursor == '_' ||
          *cursor == '-' || *cursor == '.' || (storageKey && *cursor == ':')))
      return false;
  }
  return strcmp(value, ".") != 0 && strcmp(value, "..") != 0;
}

bool fsyncRetry(int fd) {
  int result;
  do {
    result = fsync(fd);
  } while (result < 0 && errno == EINTR);
  return result == 0;
}

ssize_t readFull(int fd, void* output, size_t size) {
  uint8_t* cursor = static_cast<uint8_t*>(output);
  size_t total = 0;
  while (total < size) {
    const ssize_t count = ::read(fd, cursor + total, size - total);
    if (count == 0) break;
    if (count < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    total += static_cast<size_t>(count);
  }
  return static_cast<ssize_t>(total);
}

bool writeFull(int fd, const void* input, size_t size) {
  const uint8_t* cursor = static_cast<const uint8_t*>(input);
  size_t total = 0;
  while (total < size) {
    const ssize_t count = ::write(fd, cursor + total, size - total);
    if (count < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (count == 0) return false;
    total += static_cast<size_t>(count);
  }
  return true;
}

bool syncDirectory(const char* path) {
  const int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) return false;
  const bool ok = fsyncRetry(fd);
  close(fd);
  return ok;
}

bool syncParentDirectory(const char* path) {
  const char* slash = strrchr(path, '/');
  if (!slash) return syncDirectory(".");
  if (slash == path) return syncDirectory("/");

  char parent[512];
  const size_t length = static_cast<size_t>(slash - path);
  if (length >= sizeof(parent)) return false;
  memcpy(parent, path, length);
  parent[length] = 0;
  return syncDirectory(parent);
}

bool makeDirectoryEntry(const char* path) {
  struct stat info = {};
  if (stat(path, &info) == 0) return S_ISDIR(info.st_mode);
  if (::mkdir(path, 0700) != 0) {
    if (errno == EEXIST) return stat(path, &info) == 0 && S_ISDIR(info.st_mode);
    return false;
  }
  if (syncParentDirectory(path)) return true;
  // A later begin() should retry creation if the new entry could not be synced.
  rmdir(path);
  return false;
}

bool makeDirectory(const char* path) {
  if (!path || !path[0]) return false;
  char buffer[512] = {};
  if (strlen(path) >= sizeof(buffer)) return false;
  strcpy(buffer, path);
  for (char* cursor = buffer + 1; *cursor; ++cursor) {
    if (*cursor != '/') continue;
    *cursor = 0;
    if (!makeDirectoryEntry(buffer)) return false;
    *cursor = '/';
  }
  if (!makeDirectoryEntry(buffer)) return false;
  struct stat info = {};
  return stat(buffer, &info) == 0 && S_ISDIR(info.st_mode);
}

bool replaceActiveImage(const char* candidate, const char* active, const char* backup) {
  struct stat info;
  if (stat(candidate, &info) != 0 || !S_ISREG(info.st_mode)) return false;
  if (lstat(active, &info) == 0) {
    char pending[512];
    const int length = snprintf(pending, sizeof(pending), "%s.tmp", backup);
    if (length < 0 || static_cast<size_t>(length) >= sizeof(pending)) return false;
    if (unlink(pending) != 0 && errno != ENOENT) return false;
    // Preserve the active inode while publishing its backup. The supervisor's
    // path always resolves to the old or new image, including on rename failure.
    if (linkat(AT_FDCWD, active, AT_FDCWD, pending, AT_SYMLINK_FOLLOW) != 0) return false;
    if (rename(pending, backup) != 0) {
      unlink(pending);
      return false;
    }
    // Linux leaves both names alone when they already refer to the same inode.
    if (unlink(pending) != 0 && errno != ENOENT) return false;
    if (!syncParentDirectory(backup)) return false;
  } else if (errno != ENOENT) {
    return false;
  }

  if (rename(candidate, active) != 0) return false;
  const bool activeSynced = syncParentDirectory(active);
  const bool candidateSynced = syncParentDirectory(candidate);
  return activeSynced && candidateSynced;
}

flova_linux::OtaStageResult copyFile(const char* source, const char* destination,
                                     uint32_t expected, char* digestHex,
                                     size_t digestCapacity) {
  using flova_linux::OtaStageResult;
  int input = open(source, O_RDONLY | O_CLOEXEC);
  if (input < 0) return OtaStageResult::DownloadUnavailable;
  unlink(destination);
  int output = open(destination, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                    0600);
  if (output < 0) {
    close(input);
    return OtaStageResult::StorageFailure;
  }
  EVP_MD_CTX* digest = EVP_MD_CTX_new();
  if (!digest || EVP_DigestInit_ex(digest, EVP_sha256(), nullptr) != 1) {
    if (digest) EVP_MD_CTX_free(digest);
    close(output);
    close(input);
    return OtaStageResult::HashUnavailable;
  }
  uint8_t buffer[4096];
  uint32_t total = 0;
  OtaStageResult status = OtaStageResult::Staged;
  for (;;) {
    const ssize_t count = ::read(input, buffer, sizeof(buffer));
    if (count == 0) break;
    if (count < 0) {
      if (errno == EINTR) continue;
      status = OtaStageResult::DownloadUnavailable;
      break;
    }
    if (total > UINT32_MAX - static_cast<uint32_t>(count) ||
        (expected && total + static_cast<uint32_t>(count) > expected)) {
      status = OtaStageResult::SizeMismatch;
      break;
    }
    if (!writeFull(output, buffer, static_cast<size_t>(count))) {
      status = OtaStageResult::StorageFailure;
      break;
    }
    if (EVP_DigestUpdate(digest, buffer, static_cast<size_t>(count)) != 1) {
      status = OtaStageResult::HashUnavailable;
      break;
    }
    total += static_cast<uint32_t>(count);
  }
  if (status == OtaStageResult::Staged && expected && total != expected)
    status = OtaStageResult::SizeMismatch;
  if (status == OtaStageResult::Staged) {
    if (fchmod(output, 0700) != 0)
      status = OtaStageResult::StorageFailure;
  }
  if (!fsyncRetry(output) && status == OtaStageResult::Staged)
    status = OtaStageResult::StorageFailure;
  close(output);
  close(input);
  if (status == OtaStageResult::Staged && digestHex && digestCapacity >= 65) {
    uint8_t digestBytes[EVP_MAX_MD_SIZE] = {};
    unsigned digestLength = 0;
    if (EVP_DigestFinal_ex(digest, digestBytes, &digestLength) != 1 ||
        digestLength != 32) {
      status = OtaStageResult::HashUnavailable;
    } else {
      for (size_t i = 0; i < 32; ++i)
        snprintf(digestHex + i * 2, 3, "%02x", digestBytes[i]);
      digestHex[64] = 0;
    }
  }
  EVP_MD_CTX_free(digest);
  return status;
}

template <size_t N>
void copyPathChecked(const char* source, char (&dest)[N]) {
  dest[0] = 0;
  if (!source) return;
  const size_t length = strnlen(source, N);
  if (length >= N) return;
  memcpy(dest, source, length + 1);
}

}  // namespace

namespace flova_linux {

uint64_t Clock::milliseconds() const { return monotonicMs(); }

bool Clock::utcValid() const { return utcBaseMs_ != 0; }

uint64_t Clock::utcMilliseconds() const {
  return utcValid() ? utcBaseMs_ + (monotonicMs() - monotonicBaseMs_) : 0;
}

void Clock::setUtc(uint64_t value, uint64_t) {
  utcBaseMs_ = value;
  monotonicBaseMs_ = monotonicMs();
}

FileStorage::FileStorage(const char* directory) : directory_{} {
  copyPathChecked(directory, directory_);
}

bool FileStorage::begin() { return directory_[0] && makeDirectory(directory_); }

bool FileStorage::pathFor(const char* key, char* output, size_t capacity) const {
  // Runtime records use colon-separated namespaces. They are single POSIX
  // filename components; OTA version names retain the stricter validation.
  if (!directory_[0] || !safeComponent(key, true) || !output || !capacity)
    return false;
  const int written = snprintf(output, capacity, "%s/%s", directory_, key);
  return written > 0 && static_cast<size_t>(written) < capacity;
}

size_t FileStorage::recordSize(const char* key) {
  char path[sizeof(directory_) + 128] = {};
  struct stat info = {};
  return pathFor(key, path, sizeof(path)) && stat(path, &info) == 0 &&
                 S_ISREG(info.st_mode) && info.st_size >= 0
             ? static_cast<size_t>(info.st_size)
             : 0;
}

bool FileStorage::read(const char* key, void* output, size_t size) {
  char path[sizeof(directory_) + 128] = {};
  if (!pathFor(key, path, sizeof(path)) || !output) return false;
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return false;
  const ssize_t count = readFull(fd, output, size);
  uint8_t extra = 0;
  ssize_t tail;
  do {
    tail = ::read(fd, &extra, sizeof(extra));
  } while (tail < 0 && errno == EINTR);
  close(fd);
  return count == static_cast<ssize_t>(size) && tail == 0;
}

bool FileStorage::write(const char* key, const void* value, size_t size) {
  char path[sizeof(directory_) + 128] = {};
  char pending[sizeof(path) + 8] = {};
  if (!pathFor(key, path, sizeof(path)) || !value) return false;
  const int length = snprintf(pending, sizeof(pending), "%s.tmp", path);
  if (length <= 0 || static_cast<size_t>(length) >= sizeof(pending)) return false;
  int fd = open(pending, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) return false;
  const bool ok = writeFull(fd, value, size) && fsyncRetry(fd);
  close(fd);
  if (!ok || rename(pending, path) != 0) {
    unlink(pending);
    return false;
  }
  return syncDirectory(directory_);
}

bool FileStorage::remove(const char* key) {
  char path[sizeof(directory_) + 128] = {};
  if (!pathFor(key, path, sizeof(path))) return false;
  if (unlink(path) != 0 && errno != ENOENT) return false;
  return syncDirectory(directory_);
}

bool FileStorage::clear() {
  // Runtime keys are intentionally explicit and bounded. Unknown files remain
  // untouched so applications can share the directory safely.
  static const char* const keys[] = {"config", "settings", "recovery_lock",
                                     "prov_pending", "prov_error",
                                     "ota_pending", "ota_previous", "wifi", "wifi_trial"};
  bool ok = true;
  for (const char* key : keys) ok = remove(key) && ok;
  return ok;
}

flova::StorageInfo FileStorage::capabilities() const {
  flova::StorageInfo value;
  value.usableBytes = 0;
  value.availableBytes = 0;
  value.maxRecordBytes = 16384;
  value.eraseBlockBytes = 1;
  value.writeGranularity = 1;
  value.persistent = true;
  value.wearSensitive = false;
  return value;
}

void Logger::log(const char* message) {
  if (message) fprintf(stderr, "%s\n", message);
}

OtaUpdater::OtaUpdater(const char* root, const char* activeLink)
    : root_{}, activeLink_{} {
  copyPathChecked(root, root_);
  copyPathChecked(activeLink, activeLink_);
}

bool OtaUpdater::pathFor(const char* suffix, const char* version, char* output,
                         size_t capacity) const {
  if (!root_[0] || !safeComponent(version) || !output || !capacity) return false;
  const int written = snprintf(output, capacity, "%s/%s-%s", root_, suffix, version);
  return written > 0 && static_cast<size_t>(written) < capacity;
}

OtaStageResult OtaUpdater::stage(const char* sourcePath, const char* version,
                                 uint32_t expectedBytes,
                                 const char* expectedSha256) {
  if (!root_[0] || !activeLink_[0] || !sourcePath || !safeComponent(version) ||
      !expectedBytes || !expectedSha256 || strlen(expectedSha256) != 64)
    return OtaStageResult::InvalidOffer;
  if (!makeDirectory(root_)) return OtaStageResult::StorageFailure;
  char destination[sizeof(root_) + 128] = {};
  if (!pathFor("staged", version, destination, sizeof(destination)))
    return OtaStageResult::InvalidOffer;
  char pending[sizeof(destination) + 8];
  const int length = snprintf(pending, sizeof(pending), "%s/.stage.pending", root_);
  if (length <= 0 || static_cast<size_t>(length) >= sizeof(pending))
    return OtaStageResult::InvalidOffer;
  char digest[65] = {};
  const OtaStageResult result =
      copyFile(sourcePath, pending, expectedBytes, digest, sizeof(digest));
  if (result != OtaStageResult::Staged) {
    unlink(pending);
    return result;
  }
  if (strcasecmp(digest, expectedSha256) != 0) {
    unlink(pending);
    return OtaStageResult::HashMismatch;
  }
  if (rename(pending, destination) != 0) {
    unlink(pending);
    return OtaStageResult::StorageFailure;
  }
  if (!syncDirectory(root_)) return OtaStageResult::StorageFailure;
  return OtaStageResult::Staged;
}

bool OtaUpdater::activate(const char* version) {
  if (!root_[0] || !activeLink_[0]) return false;
  char staged[sizeof(root_) + 128] = {};
  if (!pathFor("staged", version, staged, sizeof(staged))) return false;
  char previous[sizeof(root_) + 128] = {};
  const int length = snprintf(previous, sizeof(previous), "%s/previous", root_);
  if (length <= 0 || static_cast<size_t>(length) >= sizeof(previous)) return false;
  return replaceActiveImage(staged, activeLink_, previous);
}

bool OtaUpdater::confirm(const char* version) {
  if (!root_[0] || !activeLink_[0] || !safeComponent(version) ||
      access(activeLink_, F_OK) != 0) return false;
  char confirmed[sizeof(root_) + 128] = {};
  char pending[sizeof(confirmed) + 8] = {};
  const int confirmedLen = snprintf(confirmed, sizeof(confirmed), "%s/confirmed", root_);
  const int pendingLen = confirmedLen > 0
                             ? snprintf(pending, sizeof(pending), "%s.tmp", confirmed)
                             : -1;
  if (confirmedLen <= 0 || static_cast<size_t>(confirmedLen) >= sizeof(confirmed) ||
      pendingLen <= 0 || static_cast<size_t>(pendingLen) >= sizeof(pending))
    return false;
  int fd = open(pending, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) return false;
  const bool ok = writeFull(fd, version, strlen(version)) && fsyncRetry(fd);
  close(fd);
  if (!ok || rename(pending, confirmed) != 0) {
    unlink(pending);
    return false;
  }
  return syncDirectory(root_);
}

bool OtaUpdater::rollback() {
  if (!root_[0] || !activeLink_[0]) return false;
  char previous[sizeof(root_) + 128] = {};
  char failed[sizeof(root_) + 128] = {};
  const int prevLen = snprintf(previous, sizeof(previous), "%s/previous", root_);
  const int failLen = snprintf(failed, sizeof(failed), "%s/failed", root_);
  if (prevLen <= 0 || static_cast<size_t>(prevLen) >= sizeof(previous) ||
      failLen <= 0 || static_cast<size_t>(failLen) >= sizeof(failed))
    return false;
  return replaceActiveImage(previous, activeLink_, failed);
}

}  // namespace flova_linux
