#pragma once
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// How hard an append pushes a record toward the disk before returning.
enum class SyncMode {
    Flush,  // write() to the OS. Survives the process crashing, not a power cut.
    Fsync,  // write() then fsync(). Also survives a power cut, but is far slower.
};

struct Record {
    enum class Op { Set, Del };
    Op op;
    std::string key;
    std::string value;  // empty for Del
    bool operator==(const Record&) const = default;
};

// One line per record: "<crc32 in hex> SET key value\n" or "<crc32> DEL key\n".
std::string encode_record(const Record& record);
// Takes the line without its newline. Empty result means the line is damaged.
std::optional<Record> decode_record(std::string_view line);

// Append-only write-ahead log. Not thread-safe: Store does the locking.
class Wal {
public:
    // Opens or creates the log. Throws if another process has it open.
    Wal(std::string path, SyncMode mode);
    ~Wal();
    Wal(const Wal&) = delete;
    Wal& operator=(const Wal&) = delete;

    // Feeds every record to apply, oldest first. Call once, before append().
    // A damaged last line is a write the crash interrupted, so it is cut off.
    // Damage anywhere earlier throws, because skipping it would lose data silently.
    void replay(const std::function<void(Record)>& apply);

    // Adds records with a single write. Throws, leaving the log as it was, on failure.
    void append(const std::vector<Record>& records);

    // Atomically replaces the whole log with these records (compaction).
    void rewrite(const std::vector<Record>& records);

    std::size_t record_count() const { return record_count_; }
    std::size_t dropped_bytes() const { return dropped_bytes_; }

private:
    void sync_directory() const;

    std::string path_;
    SyncMode mode_;
    int fd_ = -1;
    int lock_fd_ = -1;
    std::size_t size_ = 0;          // bytes of good records in the file
    std::size_t record_count_ = 0;
    std::size_t dropped_bytes_ = 0;
    bool broken_ = false;           // the file's state is unknown, so refuse writes
};
