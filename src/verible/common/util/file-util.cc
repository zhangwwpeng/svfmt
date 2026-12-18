// Copyright 2017-2020 The Verible Authors.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "verible/common/util/file-util.h"

#include <fcntl.h>
#ifdef __APPLE__
#include <copyfile.h>
#elif defined(__linux__)
#include <sys/xattr.h>
#endif

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "verible/common/strings/mem-block.h"
#include "verible/common/util/logging.h"

#ifndef _WIN32
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include <io.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace verible {
namespace file {
std::string_view Basename(std::string_view filename) {
  auto last_slash_pos = filename.find_last_of("/\\");

  return last_slash_pos == std::string_view::npos
             ? filename
             : filename.substr(last_slash_pos + 1);
}

std::string_view Dirname(std::string_view filename) {
  auto last_slash_pos = filename.find_last_of("/\\");

  return last_slash_pos == std::string_view::npos
             ? filename
             : filename.substr(0, last_slash_pos);
}

std::string_view Stem(std::string_view filename) {
  auto last_dot_pos = filename.find_last_of('.');

  return last_dot_pos == std::string_view::npos
             ? filename
             : filename.substr(0, last_dot_pos);
}

// Create an error message derived from "sys_error" (which contains an errno
// number). The message includes the filename as prefix.
// If "sys_error" can not be resolved, creates an UNKNOWN message.
// The "filename" and "fallback_msg" will be copied, no need for them to
// stay alive after the call.
static absl::Status CreateErrorStatusFromSysError(std::string_view filename,
                                                  int sys_error,
                                                  const char *fallback_msg) {
  const char *const system_msg =
      sys_error == 0 ? fallback_msg : strerror(sys_error);
  if (filename.empty()) filename = "<empty-filename>";
  std::string msg = absl::StrCat(filename, ": ", system_msg);
  switch (sys_error) {
    case EPERM:
    case EACCES:
      return {absl::StatusCode::kPermissionDenied, msg};
    case ENOENT:
    case ESRCH:  // Win32 returns this for fs::status() on non-existing file.
      return {absl::StatusCode::kNotFound, msg};
    case EEXIST:
      return {absl::StatusCode::kAlreadyExists, msg};
    case EINVAL:
    case EISDIR:
      return {absl::StatusCode::kInvalidArgument, msg};
    default:
      absl::StrAppend(&msg, " (sys_error=", sys_error, ")");
      return {absl::StatusCode::kUnknown, msg};
  }
}

static absl::Status CreateErrorStatusFromErrno(std::string_view filename,
                                               const char *fallback_msg) {
  return CreateErrorStatusFromSysError(filename, errno, fallback_msg);
}
static absl::Status CreateErrorStatusFromErr(std::string_view filename,
                                             const std::error_code &err,
                                             const char *fallback_msg) {
  // TODO: this assumes that err.value() returns errno-like values. Might not
  // always be the case.
  return CreateErrorStatusFromSysError(filename, err.value(), fallback_msg);
}

absl::Status UpwardFileSearch(std::string_view start, std::string_view filename,
                              std::string *result) {
  std::error_code err;
  const std::string search_file(filename);
  fs::path absolute_path = fs::absolute(std::string(start), err);
  if (err.value() != 0) {
    return CreateErrorStatusFromErr(filename, err,
                                    "invalid config path specified.");
  }
  fs::path probe_dir = absolute_path;
  for (;;) {
    *result = (probe_dir / search_file).string();
    if (FileExists(*result).ok()) return absl::OkStatus();
    fs::path one_up = probe_dir.parent_path();
    if (one_up == probe_dir) break;
    probe_dir = one_up;
  }
  return absl::NotFoundError(absl::StrCat("UpwardFileSearch: starting from '",
                                          start, "', no file '", filename,
                                          "' found'"));
}

absl::Status FileExists(const std::string &filename) {
  std::error_code err;
  const fs::file_status stat = fs::status(filename, err);

  if (err.value() != 0) {
    return CreateErrorStatusFromErr(filename, err, "file exists check");
  }

  if (fs::is_regular_file(stat) || fs::is_fifo(stat)) {
    return absl::OkStatus();
  }

  if (fs::is_directory(stat)) {
    return absl::InvalidArgumentError(
        absl::StrCat(filename, ": is a directory, not a file"));
  }
  return absl::InvalidArgumentError(
      absl::StrCat(filename, ": not a regular file."));
}

static bool ReadIdentity(FILE *stream, FileIdentity *identity) {
#ifdef _WIN32
  BY_HANDLE_FILE_INFORMATION info;
  const auto handle = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stream)));
  if (!GetFileInformationByHandle(handle, &info)) return false;
  identity->device = info.dwVolumeSerialNumber;
  identity->index = (uint64_t{info.nFileIndexHigh} << 32) | info.nFileIndexLow;
#else
  struct stat info;
  if (fstat(fileno(stream), &info) != 0) return false;
  identity->device = info.st_dev;
  identity->index = info.st_ino;
#endif
  return true;
}

absl::StatusOr<std::string> GetContentAsString(std::string_view filename,
                                              FileIdentity *identity) {
  std::string content;
  FILE *stream = nullptr;
  const bool use_stdin = IsStdin(filename);
  if (use_stdin) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);  // Work around DOS/Win silliness.
#endif
    stream = stdin;
  } else {
    const std::string filename_str = std::string{filename};
    if (absl::Status status = FileExists(filename_str); !status.ok()) {
      return status;  // Bail
    }
    stream = fopen(filename_str.c_str(), "rb");
    std::error_code err;
    const size_t prealloc = fs::file_size(filename_str, err);
    if (err.value() == 0) content.reserve(prealloc);
  }
  if (!stream) {
    return CreateErrorStatusFromErrno(filename, "can't read");
  }
  if (identity && !ReadIdentity(stream, identity)) {
    if (!use_stdin) fclose(stream);
    return absl::UnknownError(absl::StrCat(filename, ": can't identify file"));
  }
  char buffer[4096];
  bool failed = false;
  int read_error = 0;
  for (;;) {
    const size_t bytes_read = fread(buffer, 1, sizeof(buffer), stream);
    content.append(buffer, bytes_read);
    if (bytes_read == sizeof(buffer)) continue;
    failed = ferror(stream);
    if (failed) read_error = errno;
    break;
  }
  if (!use_stdin) fclose(stream);
  if (failed) return CreateErrorStatusFromSysError(filename, read_error, "can't read");

  return content;
}

static absl::StatusOr<std::unique_ptr<MemBlock>> AttemptMemMapFile(
    std::string_view filename) {
#ifndef _WIN32
  class MemMapBlock final : public MemBlock {
   public:
    MemMapBlock(char *buffer, size_t size) : buffer_(buffer), size_(size) {}
    ~MemMapBlock() final { munmap(buffer_, size_); }
    std::string_view AsStringView() const final { return {buffer_, size_}; }

   private:
    char *const buffer_;
    const size_t size_;
  };

  const std::string nul_terminated_filename(filename);
  const int fd = open(nul_terminated_filename.c_str(), O_RDONLY);
  if (fd < 0) {
    return CreateErrorStatusFromErrno(filename, "Can't open file");
  }

  struct stat s;
  if (fstat(fd, &s) < 0) {
    close(fd);
    return CreateErrorStatusFromErrno(filename, "can't stat");
  }

  const size_t file_size = s.st_size;
  void *const buffer = mmap(nullptr, file_size, PROT_READ, MAP_SHARED, fd, 0);
  close(fd);
  if (buffer == MAP_FAILED) {  // NOLINT(performance-no-int-to-ptr)
    return CreateErrorStatusFromErrno(filename, "Can't mmap file");
  }
#ifdef POSIX_MADV_WILLNEED
  // Trigger read-ahead if possible.
  posix_madvise(buffer, file_size, POSIX_MADV_WILLNEED);
#endif
  return std::make_unique<MemMapBlock>(reinterpret_cast<char *>(buffer),
                                       file_size);
#else
  // TODO: implement some memory mapping on Windows.
  return absl::UnimplementedError("No windows mmap implementation yet.");
#endif
}

absl::StatusOr<std::unique_ptr<MemBlock>> GetContentAsMemBlock(
    std::string_view filename) {
  auto mmap_result = AttemptMemMapFile(filename);
  if (mmap_result.status().ok()) {
    return mmap_result;
  }

  // Still here ? Well, let's try the traditional way
  auto content_or = GetContentAsString(filename);
  if (!content_or.ok()) return content_or.status();
  return std::make_unique<StringMemBlock>(std::move(*content_or));
}

absl::Status SetContents(std::string_view filename, std::string_view content) {
  VLOG(1) << __FUNCTION__ << ": Writing file: " << filename;
  FILE *out = fopen(std::string(filename).c_str(), "wb");
  if (!out) return CreateErrorStatusFromErrno(filename, "can't write.");
  while (!content.empty()) {
    const size_t w = fwrite(content.data(), 1, content.size(), out);
    if (w == 0) {
      const int write_error = errno;
      fclose(out);
      return CreateErrorStatusFromSysError(filename, write_error, "can't write");
    }
    content.remove_prefix(w);
  }
  if (fclose(out) != 0) {
    return CreateErrorStatusFromErrno(filename, "closing.");
  }
  return absl::OkStatus();
}

#ifdef __APPLE__
static bool CopyExtendedAttributes(const char *source, const char *destination) {
  return copyfile(source, destination, nullptr, COPYFILE_XATTR | COPYFILE_ACL) == 0;
}
#elif defined(__linux__)
static bool CopyExtendedAttributes(const char *source, const char *destination) {
  ssize_t size = listxattr(source, nullptr, 0);
  if (size <= 0) return size == 0 || errno == ENOTSUP;
  std::vector<char> names(size);
  size = listxattr(source, names.data(), names.size());
  if (size < 0) return false;
  for (const char *name = names.data(); name < names.data() + size;
       name += std::strlen(name) + 1) {
    const ssize_t length = getxattr(source, name, nullptr, 0);
    if (length < 0) return false;
    // Keep a nonempty buffer even for zero-byte attributes so a concurrent
    // change cannot turn the read into another size query.
    std::vector<char> value(std::max<ssize_t>(length, 1));
    const ssize_t read = getxattr(source, name, value.data(), value.size());
    if (read < 0 || setxattr(destination, name, value.data(), read, 0) != 0) {
      return false;
    }
  }
  return true;
}
#endif

absl::Status ReplaceContentsAtomically(std::string_view filename,
                                       FileIdentity original_identity,
                                       std::string_view original_content,
                                       std::string_view content) {
  std::error_code error;
  // fopen("wb") follows symlinks. Preserve that behavior while replacing the
  // resolved file, rather than replacing the symlink itself.
  const fs::path target = fs::canonical(std::string(filename), error);
  if (error) return CreateErrorStatusFromErr(filename, error, "can't resolve file");
  const auto target_status = fs::status(target, error);
  if (error) return CreateErrorStatusFromErr(filename, error, "can't stat file");
  if (!fs::is_regular_file(target_status)) {
    return absl::InvalidArgumentError(
        absl::StrCat(filename, ": in-place formatting requires a regular file"));
  }
  const auto link_count = fs::hard_link_count(target, error);
  if (error) return CreateErrorStatusFromErr(filename, error, "can't count hard links");
  if (link_count != 1) {
    return absl::FailedPreconditionError(
        absl::StrCat(filename, ": refusing to replace a file with multiple hard links"));
  }
  // Replacing a file only requires write access to its directory on POSIX.
  // Match the old fopen("wb") behavior for a read-only target.
  const int writability_probe =
#ifdef _WIN32
      _open(target.string().c_str(), _O_WRONLY | _O_BINARY);
#else
      open(target.c_str(), O_WRONLY);
#endif
  if (writability_probe < 0) return CreateErrorStatusFromErrno(filename, "can't write");
#ifdef _WIN32
  _close(writability_probe);
#else
  close(writability_probe);
#endif

  std::string temporary = (target.parent_path() / ".svfmt-XXXXXX").string();
  int fd;
#ifdef _WIN32
  if (_mktemp_s(temporary.data(), temporary.size() + 1) != 0) {
    return absl::UnknownError(absl::StrCat(filename, ": can't create temporary name"));
  }
  fd = _open(temporary.c_str(), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY,
             _S_IREAD | _S_IWRITE);
#else
  fd = mkstemp(temporary.data());
#endif
  if (fd < 0) return CreateErrorStatusFromErrno(filename, "can't create temporary file");

#ifdef _WIN32
  FILE *out = _fdopen(fd, "wb");
#else
  FILE *out = fdopen(fd, "wb");
#endif
  if (!out) {
    const int open_error = errno;
#ifdef _WIN32
    _close(fd);
#else
    close(fd);
#endif
    fs::remove(temporary, error);
    return CreateErrorStatusFromSysError(filename, open_error, "can't open temporary file");
  }

  while (!content.empty()) {
    const size_t written = fwrite(content.data(), 1, content.size(), out);
    if (written == 0) {
      const int write_error = errno;
      fclose(out);
      fs::remove(temporary, error);
      return CreateErrorStatusFromSysError(filename, write_error, "can't write");
    }
    content.remove_prefix(written);
  }
  if (fclose(out) != 0) {
    const int close_error = errno;
    fs::remove(temporary, error);
    return CreateErrorStatusFromSysError(filename, close_error, "can't close temporary file");
  }

  fs::permissions(temporary, target_status.permissions(), fs::perm_options::replace, error);
#if defined(__APPLE__) || defined(__linux__)
  if (!error && !CopyExtendedAttributes(target.c_str(), temporary.c_str())) {
    const auto status = CreateErrorStatusFromErrno(filename, "can't copy file metadata");
    fs::remove(temporary, error);
    return status;
  }
#endif
  if (!error) {
    FileIdentity current_identity;
    const auto current = GetContentAsString(target.string(), &current_identity);
    bool unchanged = current.ok() && current_identity == original_identity &&
                     *current == original_content &&
                     fs::canonical(std::string(filename), error) == target;
#ifdef _WIN32
    unchanged = unchanged && fs::hard_link_count(target, error) == 1;
#else
    struct stat latest;
    unchanged = unchanged && stat(target.c_str(), &latest) == 0 &&
                latest.st_nlink == 1 && latest.st_dev == original_identity.device &&
                latest.st_ino == original_identity.index &&
                static_cast<uintmax_t>(latest.st_size) == original_content.size();
#endif
    if (!unchanged) {
      std::error_code ignored;
      fs::remove(temporary, ignored);
      if (!current.ok()) return current.status();
      return absl::AbortedError(absl::StrCat(filename, ": file changed during formatting"));
    }
    fs::rename(temporary, target, error);
  }
  if (error) {
    const auto status = CreateErrorStatusFromErr(filename, error, "can't replace file");
    std::error_code ignored;
    fs::remove(temporary, ignored);
    return status;
  }
  return absl::OkStatus();
}

std::string JoinPath(std::string_view base, std::string_view name) {
  fs::path p = fs::path(std::string(base)) / fs::path(std::string(name));
  return p.lexically_normal().string();
}

absl::Status CreateDir(std::string_view dir) {
  const std::string path(dir);
  std::error_code err;
  if (fs::create_directory(path, err) || err.value() == 0) {
    return absl::OkStatus();
  }
  return CreateErrorStatusFromErr(dir, err, "can't create directory");
}

absl::StatusOr<Directory> ListDir(std::string_view dir) {
  std::error_code err;
  Directory d;

  d.path = dir.empty() ? "." : std::string(dir);

  fs::file_status stat = fs::status(d.path, err);
  if (err.value() != 0) {
    return CreateErrorStatusFromErr(d.path, err, "Opening directory");
  }
  if (!fs::is_directory(stat)) {
    return absl::InvalidArgumentError(absl::StrCat(dir, ": not a directory"));
  }

  for (const fs::directory_entry &entry : fs::directory_iterator(d.path)) {
    const std::string entry_name = entry.path().string();
    if (entry.is_directory()) {
      d.directories.push_back(entry_name);
    } else {
      d.files.push_back(entry_name);
    }
  }

  std::sort(d.files.begin(), d.files.end());
  std::sort(d.directories.begin(), d.directories.end());
  return d;
}

bool IsStdin(std::string_view filename) {
  static constexpr std::string_view kStdinFilename = "-";
  return filename == kStdinFilename;
}

namespace testing {

std::string RandomFileBasename(std::string_view prefix) {
  return absl::StrCat(prefix, "-", rand());
}

ScopedTestFile::ScopedTestFile(std::string_view base_dir,
                               std::string_view content,
                               std::string_view use_this_filename)
    // There is no secrecy needed for test files,
    // file name just need to be unique enough.
    : filename_(JoinPath(base_dir, use_this_filename.empty()
                                       ? RandomFileBasename("scoped-file")
                                       : use_this_filename)) {
  const absl::Status status = SetContents(filename_, content);
  CHECK(status.ok()) << status.message();  // ok for test-only code
}

ScopedTestFile::~ScopedTestFile() { unlink(filename_.c_str()); }
}  // namespace testing
}  // namespace file
}  // namespace verible
