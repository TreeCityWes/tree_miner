#pragma once
// FallbackSink.h — last-resort, append-only plaintext capture for finds that the SQLite
// journal refused to accept. Closes audit finding A against the journal-first invariant
// (PLAN.md §3.1: "INSERT + fsync completes before the first submission attempt").
//
// WHY THIS EXISTS
// ---------------
// FindJournal::append() throws JournalError on any SQLite failure. Before this sink, the
// miner's submit callback caught that, logged it, and DROPPED the find — the precise
// failure class this project was built to eliminate. A dropped find is unrecoverable
// value: the Argon2 key that produced it is not reproducible on demand.
//
// WHAT IT ACTUALLY COVERS (and what it does not — read this honestly)
// ------------------------------------------------------------------
// This sink writes to a file on the SAME DISK as the SQLite database. It therefore does
// NOT survive total-disk failure: a full filesystem, a read-only remount, or dead media
// takes the sink down with the journal. It is not a second copy for durability; it is a
// second *mechanism* for a disjoint set of failures where SQLite specifically fails while
// a plain O_APPEND write still succeeds:
//
//   * SQLITE_BUSY past the 5 s busy_timeout — another process (a stale miner instance, a
//     backup job, an operator's sqlite3 shell in a transaction) holds the write lock.
//   * A stale POSIX file lock on the DB left by a crashed process.
//   * WAL corruption / SQLITE_CORRUPT / SQLITE_NOTADB — the DB is unusable but the
//     filesystem underneath is fine.
//   * SQLITE_FULL from a page-cache or quota condition that a single small append (a few
//     hundred bytes, no WAL amplification, no page allocation) still slips under.
//   * SQLITE_IOERR from an fsync failing on the WAL specifically.
//
// Failures it does NOT cover: disk gone, filesystem read-only, directory unwritable,
// power loss between the find and the write(2). For those the answer is off-box
// replication, which is out of scope for Phase 1.
//
// FORMAT
// ------
// JSONL: one find, one self-contained JSON object, one line, fsync'd before append()
// returns. Self-contained-per-line is deliberate — a torn tail from a crash mid-write
// costs at most one record, and importInto() steps over the damage instead of aborting
// recovery (see "malformed lines never block recovery" below). The damaged line itself is
// kept on disk, never discarded: see FILES.
//
// No JSON library. The treeminer_journal target links sqlite3 and nothing else by design;
// pulling nlohmann_json in here to serialize nine flat fields would put a header-heavy
// dependency on the one code path that has to work when everything else is broken. The
// serializer and parser below are self-contained std-only helpers.
//
// RECOVERY
// --------
// importInto() drains the sink back into the journal. It runs once at startup and then,
// for the life of the process, from FallbackImporter (below): a find's difficulty goes
// stale within minutes, so a sink that is only drained at the next boot of a rig that
// runs for weeks is a find that was captured and then lost anyway. FindJournal::append()
// is idempotent by the UNIQUE key column (it returns the existing row id for a
// duplicate), so re-importing a record that was journaled after all — or imported by a
// pass that died before the file could be archived — is a no-op, not a duplicate
// submission.
//
// FILES (all siblings of the sink, all mode 0600 — they hold find keys)
// ---------------------------------------------------------------------
//   <path>                      live sink; append() writes here.
//   <path>.importing.<stamp>    a sink claimed by an import pass. Present only while a
//                               pass is running, or when a pass could not finish (journal
//                               still refusing writes, crash). Every later pass retries it.
//   <path>.imported.<stamp>     archive of a fully imported sink. NEVER deleted or
//                               overwritten by this code; each pass gets its own name.
//   <path>.malformed.<stamp>    the unparseable lines of the archive with the same stamp,
//                               copied out so a torn record is easy to find and repair by
//                               hand. The archive still holds them too.
// <stamp> is UTC "YYYYMMDDTHHMMSSZ", with "-N" appended if that name is already taken.
//
// THREADING
// ---------
// append() writes each record whole, under a process-wide lock. O_APPEND alone is not
// enough: a short write is finished by a second write(2), and another thread's record can
// land between the two halves — both lines then fail to parse. (On Windows _O_APPEND is a
// seek-then-write with no atomicity at all.) On POSIX the descriptor is additionally
// flock()ed, so a second miner process pointed at the same journal — one of the very
// causes of SQLITE_BUSY — cannot split a record either.
//
// importInto() never reads the live sink. It first RENAMES it to <path>.importing.<stamp>
// while holding the append lock, then releases the lock and imports from the claimed
// file. An append racing the import therefore lands either in the file before it is
// claimed (and is imported by this pass) or in a fresh live sink (and is imported by the
// next); it can never be written into a file that is about to be archived. The append
// lock is held only for that one rename, never across journal writes, so a slow or busy
// journal cannot stall a mining thread's append() behind an import.
//
// Finds arrive a few times per hour at most, so the per-call open/fsync/close cost is
// irrelevant and durability wins outright.

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "treeminer/IFindJournal.h"
#include "treeminer/Types.h"

namespace treeminer {

class FallbackSink {
public:
    // Records the sink path only. Does NOT create, open or stat anything: this object is
    // constructed on the miner's startup path, where a filesystem error must not abort
    // boot, and it must be safe to construct even when the disk is the thing that is
    // broken. The file is created lazily on the first append(). Never throws.
    explicit FallbackSink(std::string path) noexcept;

    // Appends one find as a single JSONL line and makes it durable before returning:
    // the record is fsync'd, and — when this call created the sink file — so is the
    // parent directory, because a file whose directory entry is not on stable storage
    // can vanish whole in a power loss. Returns false on ANY failure (open, write, fsync,
    // close, directory fsync) and never throws — the caller is already in a failure
    // handler and has nowhere to escalate to except a log line. A false return means the
    // caller must NOT treat the find as captured, and should log at the highest severity
    // it has. (The record may still be in the file and may still be imported later; false
    // only means durability could not be confirmed.) A failed directory fsync is retried
    // by every later append() until it succeeds.
    bool append(const FoundPayload& payload) noexcept;

    const std::string& path() const noexcept { return path_; }

    struct ImportStats {
        std::size_t imported = 0;    // records handed to journal.append() without error
        std::size_t malformed = 0;   // lines that could not be parsed; preserved, not fatal
        bool file_present = false;   // false only when there was nothing on disk to import
        // True only when everything found was imported and archived and nothing needs an
        // operator's attention. False if any line was malformed, the journal refused a
        // record, or a file could not be read or renamed.
        bool clean = true;
        // True when records are still on disk waiting for a later pass (journal refused
        // a write, or a file could not be read/claimed/archived). Malformed lines alone
        // do not set this: they are preserved, not retried.
        bool pending = false;
        std::size_t archived = 0;    // files renamed to "<path>.imported.<stamp>"
        // Sidecar files written by this pass, one per archived file that contained
        // malformed lines. Empty with malformed > 0 means a sidecar could not be written;
        // the lines are then only in the archive.
        std::vector<std::string> malformed_files;
    };

    // Drains the sink at `path` into `journal`. Safe to call at startup and at any time
    // while other threads are calling append() on the same path; passes are serialised
    // against each other.
    //
    // Semantics, all chosen so that recovery degrades gracefully rather than all-or-
    // nothing:
    //   * Nothing on disk — the overwhelmingly common case, since the sink is only
    //     written when SQLite is broken — returns a default ImportStats (file_present
    //     false) with no error and no side effects.
    //   * The live sink is claimed by renaming it to "<path>.importing.<stamp>" (see
    //     THREADING in the file comment), then every claimed file — this pass's and any
    //     left behind by an earlier pass — is read line by line, oldest first.
    //   * An unparseable line increments `malformed` and recovery CONTINUES. One corrupt
    //     line (a torn tail, a stray editor save) must never strand the good records
    //     behind it; that would recreate the very drop this component exists to prevent.
    //     But it is not a clean pass either: the lines are copied to
    //     "<path>.malformed.<stamp>", `clean` is false, and the caller is expected to
    //     report it — a malformed line is most likely a find.
    //   * If journal.append() throws, importing STOPS at that record. The exception is
    //     swallowed, `pending` is set, and the claimed file is left in place so the next
    //     pass retries the whole thing. Records already imported are deduped by key on
    //     the retry.
    //   * A claimed file that was read to EOF with every parseable record appended is
    //     renamed to "<path>.imported.<stamp>". Archives are never removed and never
    //     overwritten: an archive can be the only remaining copy of a torn record.
    //   * A failed rename is not data loss: the file stays where it is and the next pass
    //     re-imports it idempotently.
    static ImportStats importInto(IFindJournal& journal, const std::string& path);

    // One log-ready line for a pass, e.g.
    //   "imported=3 | malformed=1 | archived=1 | malformed lines kept in <file>"
    // with " | records still on disk, will retry" appended when stats.pending.
    static std::string describe(const ImportStats& stats);

    // True when importInto(journal, path) would find something to do: the live sink or a
    // claimed-but-unfinished file exists. Cheap (one stat plus one directory listing).
    static bool hasPending(const std::string& path) noexcept;

private:
    std::string path_;
    // The sink file was created by this object and its directory entry has not yet been
    // fsync'd successfully. Guarded by the process-wide append lock.
    bool directorySyncPending_ = false;
};

// Background drain: the "without a restart" half of recovery. Owns one thread that, every
// `interval` (and immediately on notify()), checks FallbackSink::hasPending() and runs
// FallbackSink::importInto() if there is anything to import. While passes keep ending
// with records still pending — the journal is still refusing writes — the wait backs off
// to at most 8x `interval`; notify() always cuts the wait short.
//
// The caller's submit path only ever calls notify(), which sets a flag and returns: the
// import itself, including any time spent inside a busy journal, runs on this thread.
class FallbackImporter {
public:
    // Called on the importer thread after every pass that found something on disk.
    using Callback = std::function<void(const FallbackSink::ImportStats&)>;

    static constexpr std::chrono::milliseconds kDefaultInterval{30000};

    // Starts the thread. `journal` must outlive this object. Never throws: if the thread
    // cannot be started, running() is false and the sink is only drained at startup.
    FallbackImporter(IFindJournal& journal, std::string path,
                     std::chrono::milliseconds interval = kDefaultInterval,
                     Callback onPass = {}) noexcept;
    ~FallbackImporter();  // stop()

    FallbackImporter(const FallbackImporter&) = delete;
    FallbackImporter& operator=(const FallbackImporter&) = delete;

    // Asks for a pass now — call it after a journal write succeeds, which is the moment
    // the journal is known to be accepting writes again. Never blocks on an import and
    // never throws. Cheap enough to call on every find.
    void notify() noexcept;

    // Stops and joins the thread; a pass already running is allowed to finish.
    // Idempotent. Must not be called from the pass callback.
    void stop() noexcept;

    bool running() const noexcept { return thread_.joinable(); }

private:
    void threadLoop_() noexcept;

    IFindJournal& journal_;
    const std::string path_;
    const std::chrono::milliseconds interval_;
    const Callback onPass_;

    std::mutex mutex_;  // guards stop_ and notified_ only; never held during a pass
    std::condition_variable cv_;
    bool stop_ = false;
    bool notified_ = false;
    std::thread thread_;
};

namespace detail {

// Test seam for the one failure append() cannot otherwise be made to hit on demand: the
// fsync of the sink's parent directory. The function receives the directory path and
// returns 0 on success. Passing nullptr restores the real implementation; the previous
// function is returned. POSIX only — Windows has no directory fsync and never calls it.
using DirectorySyncFn = int (*)(const std::string& directory);
DirectorySyncFn setDirectorySyncForTesting(DirectorySyncFn fn) noexcept;

}  // namespace detail

}  // namespace treeminer
