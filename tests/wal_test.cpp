#include <gtest/gtest.h>
#include <sys/resource.h>

#include <csignal>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

#include "temp_dir.hpp"
#include "wal.hpp"

namespace {

const Record kSet{Record::Op::Set, "name", "hello world"};
const Record kDel{Record::Op::Del, "name", ""};

std::vector<Record> read_log(const std::string& path) {
    Wal wal(path, SyncMode::Flush);
    std::vector<Record> records;
    wal.replay([&](Record r) { records.push_back(std::move(r)); });
    return records;
}

std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

void write_file(const std::string& path, const std::string& data) {
    std::ofstream(path, std::ios::binary) << data;
}

}  // namespace

TEST(WalRecord, RoundTrips) {
    for (const Record& r : {kSet, kDel, Record{Record::Op::Set, "k", ""},
                            Record{Record::Op::Set, "k", "  spaces  kept "}}) {
        std::string line = encode_record(r);
        ASSERT_EQ(line.back(), '\n');
        line.pop_back();
        EXPECT_EQ(decode_record(line), r);
    }
}

TEST(WalRecord, UsesStandardCrc32) {
    // Expected value computed independently with Python's zlib.crc32.
    EXPECT_EQ(encode_record({Record::Op::Set, "name", "koretimi"}), "84783b90 SET name koretimi\n");
}

TEST(WalRecord, AnyChangedByteIsDetected) {
    std::string line = encode_record(kSet);
    line.pop_back();
    for (std::size_t i = 0; i < line.size(); ++i) {
        std::string damaged = line;
        damaged[i] ^= 1;
        EXPECT_EQ(decode_record(damaged), std::nullopt) << "byte " << i;
    }
}

TEST(Wal, ReplaysInOrderInBothSyncModes) {
    for (SyncMode mode : {SyncMode::Flush, SyncMode::Fsync}) {
        TempDir dir;
        {
            Wal wal(dir.file("log"), mode);
            wal.replay([](Record) { FAIL(); });
            wal.append({kSet});
            wal.append({kDel, kSet});
        }
        EXPECT_EQ(read_log(dir.file("log")), (std::vector{kSet, kDel, kSet}));
    }
}

// Cuts the log at every possible byte, as a crash in mid-write could.
TEST(Wal, RecoversFromATornWriteAtEveryByte) {
    TempDir dir;
    const std::string first = encode_record(kSet);
    const std::string second = encode_record({Record::Op::Set, "other", "value"});
    for (std::size_t cut = 0; cut < second.size(); ++cut) {
        const std::string path = dir.file("log" + std::to_string(cut));
        write_file(path, first + second.substr(0, cut));
        EXPECT_EQ(read_log(path), std::vector{kSet}) << "cut at " << cut;
        EXPECT_EQ(read_file(path), first);  // the partial record is gone from disk

        Wal wal(path, SyncMode::Flush);  // and new records still append cleanly
        wal.replay([](Record) {});
        wal.append({kDel});
        EXPECT_EQ(read_file(path), first + encode_record(kDel));
    }
}

TEST(Wal, RefusesALogDamagedInTheMiddle) {
    TempDir dir;
    std::string data = encode_record(kSet) + encode_record(kDel);
    data[12] ^= 1;
    write_file(dir.file("log"), data);
    EXPECT_THROW(read_log(dir.file("log")), std::runtime_error);
    EXPECT_EQ(read_file(dir.file("log")), data);  // left alone for a person to inspect
}

TEST(Wal, RewriteReplacesEverythingAndStaysAppendable) {
    TempDir dir;
    {
        Wal wal(dir.file("log"), SyncMode::Flush);
        wal.replay([](Record) {});
        for (int i = 0; i < 100; ++i) wal.append({kSet});
        wal.rewrite({kSet});
        EXPECT_EQ(wal.record_count(), 1u);
        wal.append({kDel});
    }
    EXPECT_EQ(read_log(dir.file("log")), (std::vector{kSet, kDel}));
    EXPECT_FALSE(std::filesystem::exists(dir.file("log.tmp")));
}

TEST(Wal, SecondOpenOfTheSameLogIsRefused) {
    TempDir dir;
    Wal first(dir.file("log"), SyncMode::Flush);
    EXPECT_THROW(Wal(dir.file("log"), SyncMode::Flush), std::runtime_error);
}

// Limits the file size so a write really fails part-way, as on a full disk.
TEST(Wal, FailedAppendLeavesTheLogIntact) {
    TempDir dir;
    const std::string path = dir.file("log");
    Wal wal(path, SyncMode::Flush);
    wal.replay([](Record) {});
    wal.append({kSet});
    const std::string before = read_file(path);

    auto old_handler = std::signal(SIGXFSZ, SIG_IGN);
    rlimit old_limit{};
    ASSERT_EQ(::getrlimit(RLIMIT_FSIZE, &old_limit), 0);
    rlimit small = old_limit;
    small.rlim_cur = before.size() + 20;
    ASSERT_EQ(::setrlimit(RLIMIT_FSIZE, &small), 0);
    EXPECT_THROW(wal.append({{Record::Op::Set, "big", std::string(1000, 'x')}}), std::exception);
    ASSERT_EQ(::setrlimit(RLIMIT_FSIZE, &old_limit), 0);
    std::signal(SIGXFSZ, old_handler);

    EXPECT_EQ(read_file(path), before);
    wal.append({kDel});
    EXPECT_EQ(read_file(path), before + encode_record(kDel));
}
