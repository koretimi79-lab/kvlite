#include "wal.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace {

[[noreturn]] void throw_errno(const std::string& what) {
    throw std::system_error(errno, std::generic_category(), what);
}

// Standard CRC-32 (the one zip and PNG use), one table lookup per byte.
std::uint32_t crc32(std::string_view data) {
    static const auto table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int bit = 0; bit < 8; ++bit) c = (c & 1) ? (c >> 1) ^ 0xEDB88320u : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    std::uint32_t crc = 0xFFFFFFFFu;
    for (unsigned char byte : data) crc = (crc >> 8) ^ table[(crc ^ byte) & 0xFF];
    return ~crc;
}

std::string crc_hex(std::string_view data) {
    char hex[9];
    std::snprintf(hex, sizeof hex, "%08x", static_cast<unsigned>(crc32(data)));
    return hex;
}

// write() may accept only part of the data, so loop until all of it is written.
bool write_all(int fd, std::string_view data) {
    while (!data.empty()) {
        ssize_t n = ::write(fd, data.data(), data.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return false;
        data.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

bool sync_fd(int fd) {
#ifdef __APPLE__
    // On macOS fsync() leaves data in the drive's own cache. F_FULLFSYNC does not,
    // but some filesystems lack it, so fall back to fsync().
    if (::fcntl(fd, F_FULLFSYNC) == 0) return true;
#endif
    return ::fsync(fd) == 0;
}

}  // namespace

std::string encode_record(const Record& r) {
    std::string body = r.op == Record::Op::Set ? "SET " + r.key + " " + r.value : "DEL " + r.key;
    return crc_hex(body) + " " + body + "\n";
}

std::optional<Record> decode_record(std::string_view line) {
    if (line.size() < 9 || line[8] != ' ') return std::nullopt;
    std::string_view body = line.substr(9);
    if (line.substr(0, 8) != crc_hex(body)) return std::nullopt;

    std::string_view op = body.substr(0, 4);
    std::string_view rest = body.size() > 4 ? body.substr(4) : std::string_view{};
    if (op == "DEL " && !rest.empty()) return Record{Record::Op::Del, std::string(rest), ""};
    if (op == "SET ") {
        std::size_t space = rest.find(' ');
        if (space == std::string_view::npos || space == 0) return std::nullopt;
        return Record{Record::Op::Set, std::string(rest.substr(0, space)),
                      std::string(rest.substr(space + 1))};
    }
    return std::nullopt;
}

Wal::Wal(std::string path, SyncMode mode) : path_(std::move(path)), mode_(mode) {
    // Two servers appending to one log would corrupt it. The lock is a separate
    // file because compaction replaces the log file itself.
    std::string lock_path = path_ + ".lock";
    lock_fd_ = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lock_fd_ < 0) throw_errno("open " + lock_path);
    if (::flock(lock_fd_, LOCK_EX | LOCK_NB) != 0) {
        ::close(lock_fd_);
        throw std::runtime_error(path_ + " is already in use by another KVLite");
    }
    fd_ = ::open(path_.c_str(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd_ < 0) {
        int saved = errno;
        ::close(lock_fd_);
        errno = saved;
        throw_errno("open " + path_);
    }
    try {
        sync_directory();  // makes the new file's name durable, not just its contents
    } catch (...) {
        ::close(fd_);
        ::close(lock_fd_);
        throw;
    }
}

// Deliberately does no flushing: append() already did, so a crash that skips
// this destructor loses nothing.
Wal::~Wal() {
    ::close(fd_);
    ::close(lock_fd_);  // also releases the lock
}

void Wal::replay(const std::function<void(Record)>& apply) {
    std::ifstream in(path_, std::ios::binary);
    if (!in) throw std::runtime_error("cannot read " + path_);
    const std::size_t file_size = std::filesystem::file_size(path_);

    std::string line;
    while (std::getline(in, line)) {
        const bool has_newline = !in.eof();
        std::optional<Record> record;
        if (has_newline) record = decode_record(line);
        if (!record) {
            const bool last_line = size_ + line.size() + (has_newline ? 1 : 0) >= file_size;
            if (!last_line) {
                throw std::runtime_error(path_ + " is damaged at line " +
                                         std::to_string(record_count_ + 1) +
                                         ", with more records after it. Refusing to start.");
            }
            break;
        }
        apply(std::move(*record));
        size_ += line.size() + 1;
        ++record_count_;
    }
    if (in.bad()) throw std::runtime_error("error reading " + path_);

    dropped_bytes_ = file_size - size_;
    if (dropped_bytes_ > 0) {
        if (::ftruncate(fd_, static_cast<off_t>(size_)) != 0) throw_errno("truncate " + path_);
        if (!sync_fd(fd_)) throw_errno("fsync " + path_);
    }
}

void Wal::append(const std::vector<Record>& records) {
    if (broken_) throw std::runtime_error("log is unusable after an earlier disk error");

    std::string data;
    for (const Record& r : records) data += encode_record(r);

    if (!write_all(fd_, data)) {
        int saved = errno;  // e.g. disk full: remove whatever part was written
        if (::ftruncate(fd_, static_cast<off_t>(size_)) != 0) broken_ = true;
        errno = saved;
        throw_errno("write " + path_);
    }
    if (mode_ == SyncMode::Fsync && !sync_fd(fd_)) {
        // After a failed fsync the OS may have thrown the data away, and a retry
        // can wrongly report success. The only safe reaction is to stop writing.
        broken_ = true;
        throw_errno("fsync " + path_);
    }
    size_ += data.size();
    record_count_ += records.size();
}

void Wal::rewrite(const std::vector<Record>& records) {
    if (broken_) throw std::runtime_error("log is unusable after an earlier disk error");

    // Build the new log beside the old one and make it durable before the rename.
    // rename() is atomic, so a crash leaves either the old log or the new one.
    const std::string tmp = path_ + ".tmp";
    int new_fd = ::open(tmp.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
    if (new_fd < 0) throw_errno("open " + tmp);

    std::size_t bytes = 0;
    std::string chunk;
    bool ok = true;
    for (const Record& r : records) {
        chunk += encode_record(r);
        if (chunk.size() >= 1 << 20) {
            bytes += chunk.size();
            ok = write_all(new_fd, chunk);
            chunk.clear();
            if (!ok) break;
        }
    }
    bytes += chunk.size();
    ok = ok && write_all(new_fd, chunk) && sync_fd(new_fd) &&
         std::rename(tmp.c_str(), path_.c_str()) == 0;
    if (!ok) {
        int saved = errno;
        ::close(new_fd);
        ::unlink(tmp.c_str());
        errno = saved;
        throw_errno("compact " + path_);
    }

    ::close(fd_);
    fd_ = new_fd;  // still open on the same file, which now has the log's name
    size_ = bytes;
    record_count_ = records.size();
    try {
        sync_directory();
    } catch (...) {
        broken_ = true;  // a power cut could bring the old log back without new writes
        throw;
    }
}

void Wal::sync_directory() const {
    std::string dir = std::filesystem::path(path_).parent_path().string();
    if (dir.empty()) dir = ".";
    int dir_fd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
    if (dir_fd < 0) throw_errno("open directory " + dir);
    bool ok = ::fsync(dir_fd) == 0;
    int saved = errno;
    ::close(dir_fd);
    errno = saved;
    if (!ok) throw_errno("fsync directory " + dir);
}
