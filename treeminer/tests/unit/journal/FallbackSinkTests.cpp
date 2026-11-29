// FallbackSinkTests.cpp — standalone unit tests for treeminer::FallbackSink, the
// last-resort JSONL sink that catches finds when FindJournal::append() throws
// (audit finding A against the journal-first invariant, PLAN.md §3.1).
//
// No GPU, no network. Import tests run against the REAL FindJournal on a fresh SQLite
// file in the system temp directory — the point of this component is what survives into
// the journal, so a mock journal would test the wrong thing. Each case is registered as
// one CTest case (see CMakeLists.txt); running the binary with no arguments executes
// every test. Framework and helper conventions mirror FindJournalTests.cpp deliberately.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "journal/FallbackSink.h"
#include "journal/FindJournal.h"

namespace {

using treeminer::FallbackSink;
using treeminer::FindJournal;
using treeminer::FindKind;
using treeminer::FindRecord;
using treeminer::FindStatus;
using treeminer::FoundPayload;

// ---------------------------------------------------------------------------------------
// Tiny test framework: CHECK/CHECK_EQ throw TestFailure with file:line; a registry maps
// test names to functions so CTest can run each case individually.
// ---------------------------------------------------------------------------------------

struct TestFailure : std::runtime_error {
    explicit TestFailure(const std::string& what) : std::runtime_error(what) {}
};

#define CHECK(condition)                                                              \
    do {                                                                              \
        if (!(condition)) {                                                           \
            throw TestFailure(std::string(__FILE__) + ":" + std::to_string(__LINE__) +\
                              ": CHECK failed: " #condition);                         \
        }                                                                             \
    } while (0)

template <typename A, typename B>
void checkEqImpl(const A& actual, const B& expected, const char* actualText,
                 const char* expectedText, const char* file, int line) {
    if (!(actual == expected)) {
        std::ostringstream message;
        message << file << ":" << line << ": CHECK_EQ failed: " << actualText
                << " == " << expectedText << " (actual: " << actual
                << ", expected: " << expected << ")";
        throw TestFailure(message.str());
    }
}

#define CHECK_EQ(actual, expected) \
    checkEqImpl((actual), (expected), #actual, #expected, __FILE__, __LINE__)

std::map<std::string, std::function<void()>>& registry() {
    static std::map<std::string, std::function<void()>> tests;
    return tests;
}

struct Registrar {
    Registrar(const std::string& name, std::function<void()> fn) {
        registry().emplace(name, std::move(fn));
    }
};

#define TEST_CASE(name)                                        \
    void name();                                               \
    const Registrar registrar_##name(#name, name);             \
    void name()

// ---------------------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------------------

// Fresh database path per test; deletes the db (+ -wal/-shm) on construction and
// destruction so runs are hermetic.
struct TempDb {
    explicit TempDb(const std::string& testName) {
        path = (std::filesystem::temp_directory_path() /
                ("treeminer_fallback_test_" + testName + ".db"))
                   .string();
        cleanup();
    }
    ~TempDb() { cleanup(); }

    void cleanup() const {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::filesystem::remove(path + "-wal", ec);
        std::filesystem::remove(path + "-shm", ec);
    }

    std::string path;
};

std::string readWholeFile(const std::string& filePath) {
    std::ifstream in(filePath, std::ios::binary);
    std::ostringstream contents;
    contents << in.rdbuf();
    return contents.str();
}

// Fresh sink path per test; removes the sink and every sibling the import leaves behind
// ("<sink>.importing.*", "<sink>.imported.*", "<sink>.malformed.*") on construction and
// destruction, so a previous run's files can never make a later run pass by accident.
struct TempSink {
    explicit TempSink(const std::string& testName) {
        path = (std::filesystem::temp_directory_path() /
                ("treeminer_fallback_sink_" + testName + ".jsonl"))
                   .string();
        cleanup();
    }
    ~TempSink() { cleanup(); }

    void cleanup() const {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        for (const auto& sibling : siblings("")) std::filesystem::remove(sibling, ec);
    }

    bool exists() const {
        std::error_code ec;
        return std::filesystem::exists(path, ec);
    }

    // Full paths of every "<sink><tag>*" file, sorted. tag "" matches all siblings.
    std::vector<std::string> siblings(const std::string& tag) const {
        std::vector<std::string> found;
        const std::filesystem::path sinkPath(path);
        const std::string prefix = sinkPath.filename().string() + tag;
        std::error_code ec;
        for (std::filesystem::directory_iterator it(sinkPath.parent_path(), ec), end;
             !ec && it != end; it.increment(ec)) {
            const std::string name = it->path().filename().string();
            if (name.size() > prefix.size() && name.compare(0, prefix.size(), prefix) == 0) {
                found.push_back(it->path().string());
            }
        }
        std::sort(found.begin(), found.end());
        return found;
    }
    std::vector<std::string> archives() const { return siblings(".imported."); }
    std::vector<std::string> claimed() const { return siblings(".importing."); }
    std::vector<std::string> malformedFiles() const { return siblings(".malformed."); }

    bool archiveExists() const { return !archives().empty(); }

    std::vector<std::string> readLines() const {
        std::vector<std::string> lines;
        std::ifstream in(path, std::ios::binary);
        std::string line;
        while (std::getline(in, line)) lines.push_back(line);
        return lines;
    }

    void writeLines(const std::vector<std::string>& lines) const {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        for (const auto& line : lines) out << line << "\n";
    }

    std::string path;
};

// The exact JSONL line the sink writes for `payload`, produced by the real serializer so
// hand-assembled files cannot drift from the sink's actual format.
std::string serializedLine(const FoundPayload& payload, const std::string& scratchName) {
    TempSink scratch(scratchName);
    FallbackSink generator(scratch.path);
    if (!generator.append(payload)) throw std::runtime_error("scratch append failed");
    const std::vector<std::string> lines = scratch.readLines();
    if (lines.size() != 1u) throw std::runtime_error("scratch sink is not one line");
    return lines[0];
}

// IFindJournal that forwards to a real FindJournal but can be switched to refuse every
// append the way a broken SQLite does (FindJournal::append throws JournalError). Lets a
// test take the journal down and bring it back inside one process — the situation the
// background importer exists for.
class FlakyJournal final : public treeminer::IFindJournal {
public:
    explicit FlakyJournal(FindJournal& real) : real_(real) {}

    void setBroken(bool broken) { broken_.store(broken); }

    std::int64_t append(const FoundPayload& payload) override {
        if (broken_.load()) throw treeminer::JournalError("simulated: database is locked");
        return real_.append(payload);
    }
    std::vector<FindRecord> fetchEligible(const std::string& now, std::size_t limit) override {
        return real_.fetchEligible(now, limit);
    }
    std::vector<FindRecord> fetchEligibleOfKind(FindKind kind, const std::string& now,
                                                std::size_t limit) override {
        return real_.fetchEligibleOfKind(kind, now, limit);
    }
    std::vector<FindRecord> fetchAwaitingConfirmation(const std::string& now,
                                                      std::size_t limit) override {
        return real_.fetchAwaitingConfirmation(now, limit);
    }
    std::optional<FindRecord> getById(std::int64_t id) override { return real_.getById(id); }
    void recordAttempt(std::int64_t id, const treeminer::Classification& c,
                       std::optional<int> httpStatus, const std::string& body,
                       const std::optional<std::string>& nextAttemptAt,
                       const std::string& now) override {
        real_.recordAttempt(id, c, httpStatus, body, nextAttemptAt, now);
    }
    std::size_t unparkForDifficulty(std::uint32_t difficulty) override {
        return real_.unparkForDifficulty(difficulty);
    }
    std::size_t unparkXuniForWindow(std::int32_t maxWindows) override {
        return real_.unparkXuniForWindow(maxWindows);
    }
    RecoveryStats recoverOnStartup() override { return real_.recoverOnStartup(); }
    void recordDifficulty(std::uint32_t difficulty, const std::string& at) override {
        real_.recordDifficulty(difficulty, at);
    }
    std::optional<std::uint32_t> lastKnownDifficulty() override {
        return real_.lastKnownDifficulty();
    }
    Counts counts() override { return real_.counts(); }

private:
    FindJournal& real_;
    std::atomic<bool> broken_{false};
};

// Polls `condition` for up to five seconds. Background-importer tests wait on this
// instead of sleeping a fixed time, so they are quick when things work and still fail
// (rather than hang) when they do not.
bool waitFor(const std::function<bool()>& condition) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return condition();
}

FoundPayload makePayload(const std::string& keySuffix, FindKind kind = FindKind::XEN11,
                         std::uint32_t memoryCost = 1727) {
    FoundPayload payload;
    payload.key = "aabbccddeeff00112233445566778899aabbccddeeff001122334455667788" +
                  (keySuffix.size() >= 2 ? keySuffix : "0" + keySuffix);
    payload.hash_to_verify =
        "$argon2id$v=19$m=" + std::to_string(memoryCost) +
        ",t=1,p=1$c29tZXNhbHRzb21lc2FsdDE5$" +
        "TFVYRU4xMWFiY2RlZmdoaWprbG1ub3BxcnN0dXZ3eHl6QUJDREVGRw";
    payload.account = "0x1234567890abcdef1234567890abcdef12345678";
    payload.kind = kind;
    payload.memory_cost = memoryCost;
    payload.worker = "rig0-gpu0";
    payload.attempts = 123456;
    payload.hashes_per_second = 1500.5;
    payload.found_at_utc = "2026-08-09T12:00:00Z";
    return payload;
}

const std::string kNow = "2026-08-09T12:34:56Z";

// Every journaled Pending record, keyed by payload.key. The sink's whole contract is
// "the find reaches the journal intact", so tests assert on hydrated records rather than
// on the sink file's bytes.
std::map<std::string, FindRecord> journaledByKey(FindJournal& journal) {
    std::map<std::string, FindRecord> byKey;
    for (const auto& record : journal.fetchEligible(kNow, 1000)) {
        byKey.emplace(record.payload.key, record);
    }
    return byKey;
}

// Field-by-field equality of the payload as it came back out of the journal. Written out
// long-hand rather than as operator== so a failure names the field that drifted.
void checkPayloadsEqual(const FoundPayload& actual, const FoundPayload& expected) {
    CHECK_EQ(actual.key, expected.key);
    CHECK_EQ(actual.hash_to_verify, expected.hash_to_verify);
    CHECK_EQ(actual.account, expected.account);
    CHECK(actual.kind == expected.kind);
    CHECK_EQ(actual.memory_cost, expected.memory_cost);
    CHECK_EQ(actual.worker, expected.worker);
    CHECK_EQ(actual.attempts, expected.attempts);
    CHECK_EQ(actual.hashes_per_second, expected.hashes_per_second);
    CHECK_EQ(actual.found_at_utc, expected.found_at_utc);
}

// ---------------------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------------------

// The core path: SQLite was broken, three finds fell into the sink, the next boot drains
// them back with nothing lost or altered.
TEST_CASE(append_and_import_round_trip) {
    TempSink sink("round_trip");
    TempDb tmp("round_trip");

    FoundPayload a = makePayload("01", FindKind::XEN11, 1727);
    FoundPayload b = makePayload("02", FindKind::XUNI, 1900);
    b.worker = "rig1-gpu3";
    b.attempts = 987654321ull;
    b.hashes_per_second = 0.125;  // exactly representable; %.17g must not perturb it
    b.found_at_utc = "2026-08-09T12:05:01Z";
    FoundPayload c = makePayload("03", FindKind::XEN11, 2048);
    c.hashes_per_second = 1234.56789;  // NOT exactly representable: the real round-trip test

    FallbackSink fallback(sink.path);
    CHECK(fallback.append(a));
    CHECK(fallback.append(b));
    CHECK(fallback.append(c));
    CHECK_EQ(sink.readLines().size(), 3u);

    FindJournal journal(tmp.path);
    const FallbackSink::ImportStats stats = FallbackSink::importInto(journal, sink.path);
    CHECK_EQ(stats.imported, 3u);
    CHECK_EQ(stats.malformed, 0u);
    CHECK(stats.file_present);

    const auto byKey = journaledByKey(journal);
    CHECK_EQ(byKey.size(), 3u);
    for (const FoundPayload& expected : {a, b, c}) {
        const auto it = byKey.find(expected.key);
        CHECK(it != byKey.end());
        CHECK(it->second.status == FindStatus::Pending);
        checkPayloadsEqual(it->second.payload, expected);
    }

    // Clean pass: the sink is archived, not deleted (evidence), and the next pass starts
    // from an empty sink.
    CHECK(stats.clean);
    CHECK(!stats.pending);
    CHECK_EQ(stats.archived, 1u);
    CHECK(!sink.exists());
    CHECK_EQ(sink.archives().size(), 1u);
    CHECK(sink.claimed().empty());
    CHECK(sink.malformedFiles().empty());
    CHECK(!FallbackSink::hasPending(sink.path));
}

// Re-import must be free: the sink may hold a record that SQLite actually did commit
// (append threw after the INSERT), or that a previous boot already imported before dying
// ahead of the rename. Both collapse onto the journal's UNIQUE key.
TEST_CASE(import_is_idempotent_by_key) {
    TempSink sink("idempotent");
    TempDb tmp("idempotent");

    const FoundPayload payload = makePayload("07", FindKind::XUNI, 1800);

    FallbackSink fallback(sink.path);
    CHECK(fallback.append(payload));
    CHECK(fallback.append(payload));  // same key twice in the sink

    FindJournal journal(tmp.path);
    const std::int64_t directId = journal.append(payload);  // and once directly
    CHECK(directId > 0);

    const FallbackSink::ImportStats stats = FallbackSink::importInto(journal, sink.path);
    CHECK_EQ(stats.imported, 2u);  // both lines were handed over...
    CHECK_EQ(stats.malformed, 0u);

    const auto byKey = journaledByKey(journal);
    CHECK_EQ(byKey.size(), 1u);  // ...and both deduped onto the original row
    CHECK_EQ(byKey.at(payload.key).id, directId);
    checkPayloadsEqual(byKey.at(payload.key).payload, payload);
}

// One damaged line must never strand the good records behind it — that would recreate the
// exact drop this component exists to prevent. A torn tail from a crash mid-write is the
// realistic source of the truncated line.
TEST_CASE(malformed_lines_never_block_recovery) {
    TempSink sink("malformed");
    TempDb tmp("malformed");

    const FoundPayload first = makePayload("11", FindKind::XEN11, 1727);
    const FoundPayload second = makePayload("12", FindKind::XUNI, 1900);

    // Generate the two good lines through the real serializer, then hand-assemble a file
    // with damage between them, so the test cannot drift from the sink's actual format.
    std::vector<std::string> goodLines;
    {
        TempSink scratch("malformed_scratch");
        FallbackSink generator(scratch.path);
        CHECK(generator.append(first));
        CHECK(generator.append(second));
        goodLines = scratch.readLines();
        CHECK_EQ(goodLines.size(), 2u);
    }

    std::string truncated = goodLines[0];
    truncated.resize(truncated.size() / 2);  // cut mid-object, likely mid-string

    sink.writeLines({goodLines[0], "not json", truncated, goodLines[1]});

    FindJournal journal(tmp.path);
    const FallbackSink::ImportStats stats = FallbackSink::importInto(journal, sink.path);
    CHECK_EQ(stats.imported, 2u);
    CHECK_EQ(stats.malformed, 2u);
    CHECK(stats.file_present);

    const auto byKey = journaledByKey(journal);
    CHECK_EQ(byKey.size(), 2u);
    checkPayloadsEqual(byKey.at(first.key).payload, first);
    checkPayloadsEqual(byKey.at(second.key).payload, second);

    // Malformed lines are skipped, not fatal — the good records are in and the file is
    // archived — but the pass is NOT clean: a malformed line is most likely a find, so
    // it is reported and copied out to a sidecar.
    CHECK(!stats.clean);
    CHECK(!stats.pending);
    CHECK(!sink.exists());
    CHECK_EQ(sink.archives().size(), 1u);
    CHECK_EQ(stats.malformed_files.size(), 1u);
    CHECK_EQ(sink.malformedFiles().size(), 1u);
    CHECK_EQ(readWholeFile(stats.malformed_files[0]), "not json\n" + truncated + "\n");
}

// The scenario that used to destroy a find: a torn record is archived by one import, and
// the next clean import deleted that archive — the only copy. Both the sidecar and the
// archive holding the torn line must still be there, byte for byte, after a second
// import, and the second pass's own archive must sit beside them.
TEST_CASE(malformed_line_survives_two_imports) {
    TempSink sink("malformed_survives");
    TempDb tmp("malformed_survives");

    const FoundPayload first = makePayload("31");
    const FoundPayload second = makePayload("32");
    std::string torn = serializedLine(makePayload("33"), "malformed_survives_scratch");
    torn.resize(torn.size() - 40);  // a find whose write was cut short

    FindJournal journal(tmp.path);
    FallbackSink fallback(sink.path);

    sink.writeLines({serializedLine(first, "malformed_survives_scratch"), torn});
    const FallbackSink::ImportStats firstPass = FallbackSink::importInto(journal, sink.path);
    CHECK_EQ(firstPass.imported, 1u);
    CHECK_EQ(firstPass.malformed, 1u);
    CHECK(!firstPass.clean);
    CHECK_EQ(firstPass.malformed_files.size(), 1u);
    const std::vector<std::string> archivesAfterFirst = sink.archives();
    CHECK_EQ(archivesAfterFirst.size(), 1u);
    const std::string firstArchiveBytes = readWholeFile(archivesAfterFirst[0]);
    CHECK(firstArchiveBytes.find(torn) != std::string::npos);

    // A second, entirely clean import.
    CHECK(fallback.append(second));
    const FallbackSink::ImportStats secondPass = FallbackSink::importInto(journal, sink.path);
    CHECK_EQ(secondPass.imported, 1u);
    CHECK_EQ(secondPass.malformed, 0u);
    CHECK(secondPass.clean);

    // And a third call with nothing to do, for good measure.
    CHECK(!FallbackSink::importInto(journal, sink.path).file_present);

    CHECK_EQ(sink.archives().size(), 2u);
    CHECK_EQ(readWholeFile(archivesAfterFirst[0]), firstArchiveBytes);
    CHECK_EQ(sink.malformedFiles().size(), 1u);
    CHECK_EQ(readWholeFile(firstPass.malformed_files[0]), torn + "\n");
    CHECK_EQ(journaledByKey(journal).size(), 2u);
}

// Every import gets its own archive, and no import removes or rewrites an earlier one —
// including several inside the same second, where the timestamps collide.
TEST_CASE(archives_are_never_deleted) {
    TempSink sink("archives_kept");
    TempDb tmp("archives_kept");

    FindJournal journal(tmp.path);
    FallbackSink fallback(sink.path);

    std::map<std::string, std::string> bytesByArchive;
    for (int pass = 0; pass < 4; ++pass) {
        CHECK(fallback.append(makePayload("4" + std::to_string(pass))));
        const std::string sinkBytes = readWholeFile(sink.path);
        const FallbackSink::ImportStats stats = FallbackSink::importInto(journal, sink.path);
        CHECK_EQ(stats.imported, 1u);
        CHECK(stats.clean);
        CHECK_EQ(stats.archived, 1u);

        const std::vector<std::string> archives = sink.archives();
        CHECK_EQ(archives.size(), static_cast<std::size_t>(pass + 1));
        for (const std::string& archive : archives) {
            // New archive: must be this pass's sink, verbatim. Old one: must be unchanged.
            const auto known = bytesByArchive.find(archive);
            if (known == bytesByArchive.end()) {
                CHECK_EQ(readWholeFile(archive), sinkBytes);
                bytesByArchive.emplace(archive, sinkBytes);
            } else {
                CHECK_EQ(readWholeFile(archive), known->second);
            }
        }
    }
    CHECK_EQ(bytesByArchive.size(), 4u);
    CHECK_EQ(journaledByKey(journal).size(), 4u);
}

// Several mining threads hitting the sink at once (a journal outage affects every GPU in
// the same instant). Every record must come back as its own intact line.
TEST_CASE(concurrent_appends_all_recovered) {
    TempSink sink("concurrent_appends");
    TempDb tmp("concurrent_appends");

    const int kThreads = 8;
    const int kPerThread = 25;

    // Half the threads share one FallbackSink (the production shape); the rest each use
    // their own object on the same path, which must be just as safe.
    FallbackSink shared(sink.path);
    std::atomic<int> failedAppends{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            FallbackSink own(sink.path);
            FallbackSink& target = (t % 2 == 0) ? shared : own;
            while (!go.load()) std::this_thread::yield();
            for (int i = 0; i < kPerThread; ++i) {
                FoundPayload payload = makePayload("c" + std::to_string(t) + "x" + std::to_string(i));
                payload.worker = "rig0-gpu" + std::to_string(t);
                if (!target.append(payload)) ++failedAppends;
            }
        });
    }
    go.store(true);
    for (auto& thread : threads) thread.join();
    CHECK_EQ(failedAppends.load(), 0);
    CHECK_EQ(sink.readLines().size(), static_cast<std::size_t>(kThreads * kPerThread));

    FindJournal journal(tmp.path);
    const FallbackSink::ImportStats stats = FallbackSink::importInto(journal, sink.path);
    CHECK_EQ(stats.imported, static_cast<std::size_t>(kThreads * kPerThread));
    CHECK_EQ(stats.malformed, 0u);
    CHECK(stats.clean);

    const auto byKey = journaledByKey(journal);
    CHECK_EQ(byKey.size(), static_cast<std::size_t>(kThreads * kPerThread));
    for (int t = 0; t < kThreads; ++t) {
        for (int i = 0; i < kPerThread; ++i) {
            const FoundPayload expected = makePayload("c" + std::to_string(t) + "x" + std::to_string(i));
            const auto it = byKey.find(expected.key);
            CHECK(it != byKey.end());
            CHECK_EQ(it->second.payload.worker, "rig0-gpu" + std::to_string(t));
        }
    }
}

// Imports running while appends are still arriving — what the background importer does
// for the whole life of the process. No record may be archived without having been
// imported: every appended key must be in the journal once the dust settles, and every
// line ever written must be accounted for in the archives.
TEST_CASE(import_concurrent_with_appends_loses_nothing) {
    TempSink sink("import_vs_append");
    TempDb tmp("import_vs_append");

    const int kThreads = 4;
    const int kMaxPerThread = 200;      // bounds the test; far more than six passes need
    const std::size_t kOverlappingPasses = 6;

    FindJournal journal(tmp.path);
    FallbackSink fallback(sink.path);
    std::atomic<int> failedAppends{0};
    std::atomic<int> appended{0};
    std::atomic<bool> stopAppending{false};
    std::atomic<int> appendersRunning{kThreads};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < kMaxPerThread && !stopAppending.load(); ++i) {
                if (fallback.append(makePayload("i" + std::to_string(t) + "x" + std::to_string(i)))) {
                    ++appended;
                } else {
                    ++failedAppends;
                }
            }
            --appendersRunning;
        });
    }

    // Appenders keep going until several imports have each drained something, so the
    // imports are guaranteed to have run while appends were arriving.
    std::size_t imported = 0;
    std::size_t malformed = 0;
    std::size_t passesThatImported = 0;
    bool sawPending = false;
    while (passesThatImported < kOverlappingPasses && appendersRunning.load() > 0) {
        const FallbackSink::ImportStats stats = FallbackSink::importInto(journal, sink.path);
        imported += stats.imported;
        malformed += stats.malformed;
        if (stats.imported > 0) ++passesThatImported;
        if (stats.pending) sawPending = true;
    }
    stopAppending.store(true);
    for (auto& thread : threads) thread.join();
    const FallbackSink::ImportStats last = FallbackSink::importInto(journal, sink.path);
    imported += last.imported;
    malformed += last.malformed;

    const std::size_t total = static_cast<std::size_t>(appended.load());
    CHECK(!sawPending);
    CHECK(total >= kOverlappingPasses);
    CHECK_EQ(failedAppends.load(), 0);
    CHECK_EQ(malformed, 0u);
    CHECK_EQ(imported, total);  // each line imported exactly once: none skipped, none twice
    CHECK_EQ(journaledByKey(journal).size(), total);
    CHECK(!sink.exists());
    CHECK(sink.claimed().empty());

    std::size_t archivedLines = 0;
    for (const std::string& archive : sink.archives()) {
        const std::string bytes = readWholeFile(archive);
        archivedLines += static_cast<std::size_t>(std::count(bytes.begin(), bytes.end(), '\n'));
    }
    CHECK_EQ(archivedLines, total);
    // If the appenders ran out before enough passes overlapped them, the test did not
    // exercise what it is here for.
    CHECK(passesThatImported >= 2u);
}

// A journal that is still refusing writes must leave the finds on disk, visibly pending,
// and a later pass — same process, no restart — must pick them up.
TEST_CASE(journal_failure_keeps_records_pending) {
    TempSink sink("journal_down");
    TempDb tmp("journal_down");

    FindJournal real(tmp.path);
    FlakyJournal journal(real);
    FallbackSink fallback(sink.path);

    const FoundPayload a = makePayload("51");
    const FoundPayload b = makePayload("52");
    const FoundPayload c = makePayload("53");
    CHECK(fallback.append(a));
    CHECK(fallback.append(b));

    journal.setBroken(true);
    const FallbackSink::ImportStats down = FallbackSink::importInto(journal, sink.path);
    CHECK(down.file_present);
    CHECK_EQ(down.imported, 0u);
    CHECK(!down.clean);
    CHECK(down.pending);
    CHECK_EQ(down.archived, 0u);
    CHECK(!sink.archiveExists());
    CHECK_EQ(sink.claimed().size(), 1u);
    CHECK(FallbackSink::hasPending(sink.path));

    // A find that arrives while the first batch is parked goes to a fresh live sink.
    CHECK(fallback.append(c));
    const FallbackSink::ImportStats stillDown = FallbackSink::importInto(journal, sink.path);
    CHECK(stillDown.pending);
    CHECK_EQ(sink.claimed().size(), 2u);
    CHECK_EQ(real.counts().pending, 0u);

    journal.setBroken(false);
    const FallbackSink::ImportStats up = FallbackSink::importInto(journal, sink.path);
    CHECK_EQ(up.imported, 3u);
    CHECK(up.clean);
    CHECK(!up.pending);
    CHECK_EQ(up.archived, 2u);
    CHECK(sink.claimed().empty());
    CHECK_EQ(sink.archives().size(), 2u);
    CHECK(!FallbackSink::hasPending(sink.path));

    const auto byKey = journaledByKey(real);
    CHECK_EQ(byKey.size(), 3u);
    checkPayloadsEqual(byKey.at(a.key).payload, a);
    checkPayloadsEqual(byKey.at(b.key).payload, b);
    checkPayloadsEqual(byKey.at(c.key).payload, c);
}

// The headline fix: a rig that runs for weeks must not need a restart to get its
// fallback finds back. The journal goes down, finds land in the sink, the journal comes
// back, and the importer thread drains the sink on its own timer while the "miner" keeps
// running. A find captured after that is recovered the same way.
TEST_CASE(background_importer_recovers_without_restart) {
    TempSink sink("background");
    TempDb tmp("background");

    FindJournal real(tmp.path);
    FlakyJournal journal(real);
    FallbackSink fallback(sink.path);

    std::mutex passesMutex;
    std::vector<FallbackSink::ImportStats> passes;
    treeminer::FallbackImporter importer(
        journal, sink.path, std::chrono::milliseconds(20),
        [&](const FallbackSink::ImportStats& stats) {
            std::lock_guard<std::mutex> lock(passesMutex);
            passes.push_back(stats);
        });
    CHECK(importer.running());
    const auto passCount = [&] {
        std::lock_guard<std::mutex> lock(passesMutex);
        return passes.size();
    };

    journal.setBroken(true);
    const FoundPayload a = makePayload("61");
    const FoundPayload b = makePayload("62");
    CHECK(fallback.append(a));
    CHECK(fallback.append(b));

    // The importer tries, is refused, and leaves the finds on disk.
    CHECK(waitFor([&] { return passCount() >= 2u; }));
    CHECK_EQ(real.counts().pending, 0u);
    CHECK(FallbackSink::hasPending(sink.path));
    {
        std::lock_guard<std::mutex> lock(passesMutex);
        CHECK(passes.front().pending);
        CHECK_EQ(passes.front().imported, 0u);
    }

    // Journal recovers. No restart, no explicit import call: only the timer.
    journal.setBroken(false);
    CHECK(waitFor([&] { return real.counts().pending == 2u; }));
    CHECK(waitFor([&] { return !FallbackSink::hasPending(sink.path); }));

    // Still running: a later outage is handled the same way, here woken by notify()
    // (what the miner calls after a successful journal write) rather than the timer.
    journal.setBroken(true);
    const FoundPayload c = makePayload("63");
    CHECK(fallback.append(c));
    journal.setBroken(false);
    importer.notify();
    CHECK(waitFor([&] { return real.counts().pending == 3u; }));
    CHECK(waitFor([&] { return !FallbackSink::hasPending(sink.path); }));

    importer.stop();
    CHECK(!importer.running());
    importer.stop();  // idempotent

    const auto byKey = journaledByKey(real);
    CHECK_EQ(byKey.size(), 3u);
    checkPayloadsEqual(byKey.at(a.key).payload, a);
    checkPayloadsEqual(byKey.at(b.key).payload, b);
    checkPayloadsEqual(byKey.at(c.key).payload, c);
    CHECK(sink.claimed().empty());
    CHECK(sink.archiveExists());
    {
        std::lock_guard<std::mutex> lock(passesMutex);
        CHECK(passes.back().clean);
    }
}

// A crash part-way through a record leaves a tail with no newline. The next append must
// not be glued onto it: that would turn one lost record into two.
TEST_CASE(append_after_torn_tail_starts_new_line) {
    TempSink sink("torn_tail");
    TempDb tmp("torn_tail");

    const FoundPayload good = makePayload("71");
    std::string torn = serializedLine(makePayload("72"), "torn_tail_scratch");
    torn.resize(torn.size() / 2);
    {
        std::ofstream out(sink.path, std::ios::binary | std::ios::trunc);
        out << torn;  // no trailing newline
    }

    FallbackSink fallback(sink.path);
    CHECK(fallback.append(good));

    FindJournal journal(tmp.path);
    const FallbackSink::ImportStats stats = FallbackSink::importInto(journal, sink.path);
    CHECK_EQ(stats.imported, 1u);
    CHECK_EQ(stats.malformed, 1u);
    const auto byKey = journaledByKey(journal);
    CHECK_EQ(byKey.size(), 1u);
    checkPayloadsEqual(byKey.at(good.key).payload, good);
    CHECK_EQ(stats.malformed_files.size(), 1u);
    CHECK_EQ(readWholeFile(stats.malformed_files[0]), torn + "\n");
}

#ifndef _WIN32
int gDirectorySyncCalls = 0;
bool gDirectorySyncFails = false;
int countingDirectorySync(const std::string&) {
    ++gDirectorySyncCalls;
    return gDirectorySyncFails ? -1 : 0;
}

// append() creating the sink file is only durable once the parent directory is fsync'd.
// If that fails the caller must not be told "captured", and the sync stays owed until a
// later append gets it through. (POSIX only: Windows has no directory fsync.)
TEST_CASE(directory_sync_failure_fails_append_and_is_retried) {
    TempSink sink("dirsync");
    TempDb tmp("dirsync");

    struct RestoreSync {
        ~RestoreSync() { treeminer::detail::setDirectorySyncForTesting(nullptr); }
    } restore;
    gDirectorySyncCalls = 0;
    gDirectorySyncFails = true;
    treeminer::detail::setDirectorySyncForTesting(&countingDirectorySync);

    const FoundPayload a = makePayload("81");
    const FoundPayload b = makePayload("82");
    const FoundPayload c = makePayload("83");
    const FoundPayload d = makePayload("84");

    FallbackSink fallback(sink.path);
    CHECK(!fallback.append(a));  // file created, directory not synced: not "captured"
    CHECK_EQ(gDirectorySyncCalls, 1);
    CHECK(!fallback.append(b));  // file already exists, but the sync is still owed
    CHECK_EQ(gDirectorySyncCalls, 2);

    gDirectorySyncFails = false;
    CHECK(fallback.append(c));   // retried and succeeded
    CHECK_EQ(gDirectorySyncCalls, 3);
    CHECK(fallback.append(d));   // nothing owed any more
    CHECK_EQ(gDirectorySyncCalls, 3);

    // The records whose append reported failure were still written; nothing is thrown
    // away just because durability could not be confirmed at the time.
    treeminer::detail::setDirectorySyncForTesting(nullptr);
    FindJournal journal(tmp.path);
    const FallbackSink::ImportStats stats = FallbackSink::importInto(journal, sink.path);
    CHECK_EQ(stats.imported, 4u);
    CHECK_EQ(stats.malformed, 0u);
    CHECK_EQ(journaledByKey(journal).size(), 4u);
}
#endif

// The overwhelmingly common boot: SQLite never failed, so no sink was ever created.
// Import must be a silent no-op that neither errors nor creates the file.
TEST_CASE(missing_file_is_clean_noop) {
    TempSink sink("missing");
    TempDb tmp("missing");
    CHECK(!sink.exists());

    FindJournal journal(tmp.path);
    const FallbackSink::ImportStats stats = FallbackSink::importInto(journal, sink.path);
    CHECK_EQ(stats.imported, 0u);
    CHECK_EQ(stats.malformed, 0u);
    CHECK(!stats.file_present);

    CHECK(!sink.exists());
    CHECK(!sink.archiveExists());
    CHECK_EQ(journal.counts().pending, 0u);
}

// JSONL is a line-oriented format holding fields the miner does not sanitize. Quotes,
// backslashes, embedded newlines and non-ASCII bytes must survive escape/unescape
// byte-exactly, or a "recovered" find would be submitted with a corrupted payload.
TEST_CASE(append_survives_weird_content) {
    TempSink sink("weird");
    TempDb tmp("weird");

    FoundPayload payload = makePayload("21", FindKind::XUNI, 4096);
    // hash_to_verify stays under the journal's 150-char server limit so the record lands
    // Pending rather than PermanentlyInvalid; the nastiness goes in the free-text fields.
    payload.hash_to_verify = "$argon2id$v=19$m=4096,t=1,p=1$c2FsdA$\"quoted\\backslash\"";
    payload.worker = "rig\"0\\gpu\nline2\ttab\x01ctrl-\xc3\xa9-\xe6\x97\xa5\xe6\x9c\xac";
    payload.found_at_utc = "2026-08-09T12:00:00Z\r\nspliced";
    payload.attempts = 18446744073709551615ull;  // u64 max: no silent narrowing
    payload.hashes_per_second = 0.1 + 0.2;       // 0.30000000000000004; %.17g or bust

    FallbackSink fallback(sink.path);
    CHECK(fallback.append(payload));

    // Embedded newlines must have been escaped, not written raw: one find, one line.
    CHECK_EQ(sink.readLines().size(), 1u);

    FindJournal journal(tmp.path);
    const FallbackSink::ImportStats stats = FallbackSink::importInto(journal, sink.path);
    CHECK_EQ(stats.imported, 1u);
    CHECK_EQ(stats.malformed, 0u);

    const auto byKey = journaledByKey(journal);
    CHECK_EQ(byKey.size(), 1u);
    checkPayloadsEqual(byKey.at(payload.key).payload, payload);
}

}  // namespace

// ---------------------------------------------------------------------------------------
// Runner: no arguments = all tests; otherwise each argument names one test (CTest mode).
// ---------------------------------------------------------------------------------------

int main(int argc, char** argv) {
    std::vector<std::string> selected;
    if (argc > 1) {
        for (int i = 1; i < argc; ++i) selected.emplace_back(argv[i]);
    } else {
        for (const auto& entry : registry()) selected.push_back(entry.first);
    }

    int failures = 0;
    for (const auto& name : selected) {
        const auto it = registry().find(name);
        if (it == registry().end()) {
            std::cerr << "[MISSING] unknown test: " << name << "\n";
            ++failures;
            continue;
        }
        try {
            it->second();
            std::cout << "[ PASS ] " << name << "\n";
        } catch (const std::exception& error) {
            std::cerr << "[ FAIL ] " << name << "\n         " << error.what() << "\n";
            ++failures;
        }
    }
    if (failures != 0) {
        std::cerr << failures << " test(s) failed\n";
        return 1;
    }
    std::cout << "all " << selected.size() << " test(s) passed\n";
    return 0;
}
