// FallbackSink.cpp — implementation of the last-resort JSONL find sink.
// Rationale, failure-domain coverage and recovery semantics: FallbackSink.h.
//
// Everything in this file is deliberately dependency-free beyond the C++ standard library
// and the platform's raw file API. This is the code path that runs when SQLite is already
// broken; it must not be able to fail for a reason of its own.

#include "journal/FallbackSink.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <io.h>
#include <sys/stat.h>
#include <fcntl.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace treeminer {
namespace {

// ---------------------------------------------------------------------------------------
// Minimal JSON serialization / parsing.
//
// Scope is exactly one flat object of string and number fields — the shape of
// FoundPayload — and nothing more. src/submit/ResponseClassifier.cpp carries a similar
// hand-rolled parser for server responses; these helpers are intentionally a separate,
// self-contained copy rather than a shared one, because that parser lives in a different
// static library (treeminer_submit) and treeminer_journal must not grow a link edge to it
// just to recover finds at boot.
// ---------------------------------------------------------------------------------------

// Escapes '"', '\' and every C0 control character. Bytes >= 0x80 are emitted VERBATIM and
// never \u-escaped: the sink's job is byte-exact round-tripping of whatever the miner
// captured, and re-encoding would require assuming the input is valid UTF-8. In practice
// these fields are hex and ASCII, but "in practice" is not a durability guarantee.
void appendJsonString(std::string& out, const std::string& value) {
    out.push_back('"');
    for (const char rawChar : value) {
        const unsigned char c = static_cast<unsigned char>(rawChar);
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20) {
                    static const char kHex[] = "0123456789abcdef";
                    out += "\\u00";
                    out.push_back(kHex[(c >> 4) & 0xF]);
                    out.push_back(kHex[c & 0xF]);
                } else {
                    out.push_back(rawChar);
                }
                break;
        }
    }
    out.push_back('"');
}

void appendField(std::string& out, const char* key, const std::string& value, bool first) {
    if (!first) out.push_back(',');
    appendJsonString(out, key);
    out.push_back(':');
    appendJsonString(out, value);
}

void appendRawField(std::string& out, const char* key, const std::string& literal,
                    bool first) {
    if (!first) out.push_back(',');
    appendJsonString(out, key);
    out.push_back(':');
    out += literal;
}

void skipWs(const std::string& s, std::size_t& i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) {
        ++i;
    }
}

// Encodes one code point as UTF-8. Only reached for \uXXXX escapes, which this serializer
// never produces above 0x1F — it exists so a hand-edited or foreign-produced sink file
// still imports rather than being written off as malformed.
void appendUtf8(std::string& out, unsigned int cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

bool hexNibble(char c, unsigned int& value) {
    if (c >= '0' && c <= '9') { value = static_cast<unsigned int>(c - '0');      return true; }
    if (c >= 'a' && c <= 'f') { value = static_cast<unsigned int>(c - 'a' + 10); return true; }
    if (c >= 'A' && c <= 'F') { value = static_cast<unsigned int>(c - 'A' + 10); return true; }
    return false;
}

// On success `i` lands one past the closing quote. An unterminated string — the exact
// shape of a torn tail from a crash mid-write — returns false, which is what makes the
// truncated last line of a sink file "malformed" rather than fatal.
bool parseJsonString(const std::string& s, std::size_t& i, std::string& out) {
    if (i >= s.size() || s[i] != '"') return false;
    ++i;
    out.clear();
    while (i < s.size()) {
        const char c = s[i];
        if (c == '"') {
            ++i;
            return true;
        }
        if (c == '\\') {
            ++i;
            if (i >= s.size()) return false;
            const char esc = s[i++];
            switch (esc) {
                case '"':  out.push_back('"');  break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/');  break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u': {
                    if (i + 4 > s.size()) return false;
                    unsigned int cp = 0;
                    for (int k = 0; k < 4; ++k) {
                        unsigned int nibble = 0;
                        if (!hexNibble(s[i + static_cast<std::size_t>(k)], nibble)) {
                            return false;
                        }
                        cp = (cp << 4) | nibble;
                    }
                    i += 4;
                    appendUtf8(out, cp);
                    break;
                }
                default:
                    return false;  // unknown escape: treat the whole line as damaged
            }
            continue;
        }
        out.push_back(c);
        ++i;
    }
    return false;  // ran off the end without a closing quote
}

// Parses one flat {"k":"v","k2":123} object into a key -> raw-text map. Values are either
// JSON strings (unescaped into the map) or bare numeric/literal tokens (kept verbatim for
// the caller to convert). Nested objects and arrays are rejected outright: nothing in
// FoundPayload is structured, so encountering one means the line is not ours.
bool parseFlatObject(const std::string& line, std::map<std::string, std::string>& fields) {
    const std::size_t n = line.size();
    std::size_t i = 0;
    skipWs(line, i);
    if (i >= n || line[i] != '{') return false;
    ++i;
    skipWs(line, i);

    if (i < n && line[i] == '}') {
        ++i;
        skipWs(line, i);
        return i == n;  // syntactically valid but fieldless; the caller rejects it
    }

    for (;;) {
        skipWs(line, i);
        std::string key;
        if (!parseJsonString(line, i, key)) return false;
        skipWs(line, i);
        if (i >= n || line[i] != ':') return false;
        ++i;
        skipWs(line, i);
        if (i >= n) return false;

        std::string value;
        if (line[i] == '"') {
            if (!parseJsonString(line, i, value)) return false;
        } else if (line[i] == '{' || line[i] == '[') {
            return false;
        } else {
            const std::size_t start = i;
            while (i < n && line[i] != ',' && line[i] != '}' && line[i] != ' ' &&
                   line[i] != '\t' && line[i] != '\r' && line[i] != '\n') {
                ++i;
            }
            if (i == start) return false;
            value.assign(line, start, i - start);
        }
        fields[std::move(key)] = std::move(value);

        skipWs(line, i);
        if (i < n && line[i] == ',') {
            ++i;
            continue;
        }
        break;
    }

    if (i >= n || line[i] != '}') return false;  // truncated before the closing brace
    ++i;
    skipWs(line, i);
    return i == n;  // trailing junk after the object means the line is not trustworthy
}

bool lookup(const std::map<std::string, std::string>& fields, const char* key,
            std::string& out) {
    const auto it = fields.find(key);
    if (it == fields.end()) return false;
    out = it->second;
    return true;
}

bool parseU64(const std::string& text, std::uint64_t& out) {
    if (text.empty()) return false;
    errno = 0;
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text.c_str(), &end, 10);
    if (errno != 0 || end == nullptr || *end != '\0' || text[0] == '-') return false;
    out = static_cast<std::uint64_t>(value);
    return true;
}

bool parseDouble(const std::string& text, double& out) {
    if (text.empty()) return false;
    errno = 0;
    char* end = nullptr;
    const double value = std::strtod(text.c_str(), &end);
    if (end == nullptr || *end != '\0') return false;
    out = value;  // ERANGE on subnormals is tolerable; the field is a stats-only rate
    return true;
}

// Every field must be present. A record missing one is a record we cannot faithfully
// reconstruct, and silently substituting defaults would corrupt the audit trail that is
// this file's entire reason to exist.
bool payloadFromFields(const std::map<std::string, std::string>& fields,
                       FoundPayload& payload) {
    std::string kindText, memoryCostText, attemptsText, rateText;
    if (!lookup(fields, "key", payload.key)) return false;
    if (!lookup(fields, "hash_to_verify", payload.hash_to_verify)) return false;
    if (!lookup(fields, "account", payload.account)) return false;
    if (!lookup(fields, "kind", kindText)) return false;
    if (!lookup(fields, "memory_cost", memoryCostText)) return false;
    if (!lookup(fields, "worker", payload.worker)) return false;
    if (!lookup(fields, "attempts", attemptsText)) return false;
    if (!lookup(fields, "hashes_per_second", rateText)) return false;
    if (!lookup(fields, "found_at_utc", payload.found_at_utc)) return false;

    if (kindText == "XEN11") {
        payload.kind = FindKind::XEN11;
    } else if (kindText == "XUNI") {
        payload.kind = FindKind::XUNI;
    } else {
        return false;
    }

    std::uint64_t memoryCost = 0;
    if (!parseU64(memoryCostText, memoryCost) || memoryCost > 0xFFFFFFFFull) return false;
    payload.memory_cost = static_cast<std::uint32_t>(memoryCost);

    if (!parseU64(attemptsText, payload.attempts)) return false;
    if (!parseDouble(rateText, payload.hashes_per_second)) return false;
    return true;
}

std::string serialize(const FoundPayload& payload) {
    std::string out;
    out.reserve(512);
    out.push_back('{');
    appendField(out, "key", payload.key, /*first=*/true);
    appendField(out, "hash_to_verify", payload.hash_to_verify, false);
    appendField(out, "account", payload.account, false);
    appendField(out, "kind", to_string(payload.kind), false);
    appendRawField(out, "memory_cost", std::to_string(payload.memory_cost), false);
    appendField(out, "worker", payload.worker, false);
    appendRawField(out, "attempts", std::to_string(payload.attempts), false);

    // %.17g is the shortest fixed precision that round-trips every IEEE-754 double
    // exactly. std::to_string would silently truncate to 6 decimals, which would make the
    // imported record differ from the one that was captured — unacceptable for a file
    // whose purpose is evidence.
    char rate[64];
    const int written = std::snprintf(rate, sizeof(rate), "%.17g", payload.hashes_per_second);
    if (written <= 0 || static_cast<std::size_t>(written) >= sizeof(rate)) {
        appendRawField(out, "hashes_per_second", "0", false);  // non-finite / absurd
    } else {
        // NaN/inf have no JSON spelling; store 0 rather than emit an unparseable line.
        const std::string rateText(rate);
        const bool numeric = rateText.find_first_of("ni") == std::string::npos &&
                             rateText.find_first_of("NI") == std::string::npos;
        appendRawField(out, "hashes_per_second", numeric ? rateText : std::string("0"),
                       false);
    }

    appendField(out, "found_at_utc", payload.found_at_utc, false);
    out.push_back('}');
    out.push_back('\n');
    return out;
}

// ---------------------------------------------------------------------------------------
// Raw file I/O. Deliberately not iostreams: we need a real descriptor to fsync, and we
// need to know that the bytes are on stable storage before append() returns.
// ---------------------------------------------------------------------------------------

// Opened read-write, not write-only, so append() can look at the file's last byte through
// the same descriptor (see tailLacksNewline).
#ifdef _WIN32
int openAppend(const char* path, bool exclusive) {
    const int flags = _O_RDWR | _O_CREAT | _O_APPEND | _O_BINARY |
                      (exclusive ? _O_EXCL : 0);
    return ::_open(path, flags, _S_IREAD | _S_IWRITE);
}
int writeAll(int fd, const char* data, std::size_t size) {
    std::size_t offset = 0;
    while (offset < size) {
        const int n = ::_write(fd, data + offset, static_cast<unsigned int>(size - offset));
        if (n <= 0) return -1;
        offset += static_cast<std::size_t>(n);
    }
    return 0;
}
int syncFd(int fd)  { return ::_commit(fd); }
int closeFd(int fd) { return ::_close(fd); }
// True when the file is non-empty and does not end in '\n' — a torn tail. With _O_APPEND
// every write seeks to the end first, so moving the position here is harmless.
bool tailLacksNewline(int fd) {
    if (::_lseeki64(fd, -1, SEEK_END) < 0) return false;  // empty, or not seekable
    char last = '\n';
    return ::_read(fd, &last, 1) == 1 && last != '\n';
}
// No advisory locking and no rename-while-open on Windows: the process-wide append lock
// is the whole story there.
int openForRecord(const std::string& path, bool& created) {
    created = true;
    int fd = openAppend(path.c_str(), /*exclusive=*/true);
    if (fd < 0) {
        created = false;
        fd = openAppend(path.c_str(), /*exclusive=*/false);
    }
    return fd;
}
#else
int openAppend(const char* path, bool exclusive) {
    // 0600: the `key` field IS the mining secret for that find. Nothing but this process
    // (and root) has any business reading the sink.
    const int flags = O_RDWR | O_CREAT | O_APPEND | (exclusive ? O_EXCL : 0);
    int fd = -1;
    do {
        fd = ::open(path, flags, S_IRUSR | S_IWUSR);
    } while (fd < 0 && errno == EINTR);
    return fd;
}
int writeAll(int fd, const char* data, std::size_t size) {
    // O_APPEND makes each write(2) an atomic seek-and-write, but NOT this loop: a short
    // write (a signal, a near-full device) is finished by a second write(2), and another
    // appender can land between the two. Callers therefore hold the append lock (and the
    // flock) across the whole record. A crash inside the loop still leaves a torn line;
    // importInto() counts it as malformed, preserves it, and steps over it.
    std::size_t offset = 0;
    while (offset < size) {
        const ssize_t n = ::write(fd, data + offset, size - offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        offset += static_cast<std::size_t>(n);
    }
    return 0;
}
int syncFd(int fd) {
    int rc = -1;
    do {
        rc = ::fsync(fd);
    } while (rc < 0 && errno == EINTR);
    return rc;
}
int closeFd(int fd) {
    // Do NOT retry close() on EINTR: on Linux the descriptor is already released and a
    // retry could close an unrelated fd opened by another thread in the meantime.
    return ::close(fd);
}

bool tailLacksNewline(int fd) {
    struct stat info {};
    if (::fstat(fd, &info) != 0 || info.st_size <= 0) return false;
    char last = '\n';
    ssize_t n = -1;
    do {
        n = ::pread(fd, &last, 1, info.st_size - 1);
    } while (n < 0 && errno == EINTR);
    return n == 1 && last != '\n';
}

int lockExclusive(int fd) {
    int rc = -1;
    do {
        rc = ::flock(fd, LOCK_EX);
    } while (rc < 0 && errno == EINTR);
    return rc;
}

// Opens the sink for one record and takes an exclusive flock on it. The in-process append
// lock already serialises this process; the flock extends that to a second miner process
// writing the same sink. Because importInto() renames the sink away, a descriptor opened
// just before the rename would write into a file the importer has already read — so after
// the lock is granted, the descriptor is checked against what `path` names NOW, and
// reopened if the file was claimed in the meantime. The importer takes the same flock on
// the claimed file before reading it, which is what makes that check sufficient.
//
// `created` reports whether any attempt created the file (the caller then owes a
// directory fsync). The lock is released by close().
int openForRecord(const std::string& path, bool& created) {
    created = false;
    for (int attempt = 0; attempt < 16; ++attempt) {
        // O_EXCL first so we learn whether we created the file. Falling back to a plain
        // append-open covers both "it already existed" and any other error (which the
        // second open reports).
        int fd = openAppend(path.c_str(), /*exclusive=*/true);
        if (fd >= 0) {
            created = true;
        } else {
            fd = openAppend(path.c_str(), /*exclusive=*/false);
        }
        if (fd < 0) return -1;

        // A filesystem without advisory locks: nothing more can be done across
        // processes, and the in-process lock still holds. Write through this descriptor.
        if (lockExclusive(fd) != 0) return fd;

        struct stat byFd {};
        struct stat byPath {};
        if (::fstat(fd, &byFd) == 0 && ::stat(path.c_str(), &byPath) == 0 &&
            byFd.st_dev == byPath.st_dev && byFd.st_ino == byPath.st_ino) {
            return fd;
        }
        (void)closeFd(fd);  // claimed by an importer between open and lock: start over
    }
    return -1;
}

// fsync on the file alone does not make a NEWLY CREATED file's directory entry durable —
// after a power loss the data blocks can exist with no name pointing at them, and the
// whole sink is gone. Returns 0 only when the directory is known to be on stable storage.
int syncDirectoryReal(const std::string& directory) {
    int dirFd = -1;
    do {
        dirFd = ::open(directory.c_str(), O_RDONLY);
    } while (dirFd < 0 && errno == EINTR);
    if (dirFd < 0) return -1;
    int rc = syncFd(dirFd);
    // EINVAL / EBADF here mean "this filesystem cannot fsync a directory at all" (some
    // network and FUSE mounts). That is not a failure this code can retry its way out of,
    // and reporting it would turn every sink write on such a mount into a fatal error, so
    // it is treated as nothing-to-do. Real I/O errors (EIO, ENOSPC, EROFS) are reported.
    if (rc != 0 && (errno == EINVAL || errno == EBADF)) rc = 0;
    (void)::close(dirFd);
    return rc;
}

std::atomic<detail::DirectorySyncFn> gDirectorySync{&syncDirectoryReal};

int syncDirectory(const std::string& directory) {
    return gDirectorySync.load()(directory);
}
#endif

std::string parentDirectory(const std::string& filePath) {
    const std::filesystem::path parent = std::filesystem::path(filePath).parent_path();
    return parent.empty() ? std::string(".") : parent.string();
}

// ---------------------------------------------------------------------------------------
// Locks. Process-wide rather than per-sink: two FallbackSink objects (or a FallbackSink
// and the static importInto) naming the same file must exclude each other, and there is
// only ever one sink per process in practice.
//
//   appendLock — held for one whole record (open, write, fsync, close) and for the one
//                rename by which an import claims the live sink. Never held across a
//                journal write, so it is only ever held for a few milliseconds.
//   importLock — held for a whole import pass, so two passes cannot work the same claimed
//                file. append() never takes it.
// ---------------------------------------------------------------------------------------
std::mutex& appendLock() {
    static std::mutex lock;
    return lock;
}
std::mutex& importLock() {
    static std::mutex lock;
    return lock;
}

// ---------------------------------------------------------------------------------------
// Import-side file naming.
// ---------------------------------------------------------------------------------------

const char kClaimedTag[]   = ".importing.";
const char kArchivedTag[]  = ".imported.";
const char kMalformedTag[] = ".malformed.";

bool pathExists(const std::string& path) {
    std::error_code ec;
    return std::filesystem::exists(path, ec) && !ec;
}

std::string utcStamp() {
    const std::time_t now =
        std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm parts {};
#ifdef _WIN32
    if (::gmtime_s(&parts, &now) != 0) return "unknown";
#else
    if (::gmtime_r(&now, &parts) == nullptr) return "unknown";
#endif
    char text[32];
    if (std::strftime(text, sizeof(text), "%Y%m%dT%H%M%SZ", &parts) == 0) return "unknown";
    return text;
}

// `wanted` if nothing has that name yet, else wanted-1, wanted-2, ... Callers hold
// importLock, so within this process the answer cannot be raced; an existing file is
// never chosen, which is what guarantees an archive is never overwritten.
std::string unusedPath(const std::string& wanted) {
    if (!pathExists(wanted)) return wanted;
    for (unsigned n = 1;; ++n) {
        const std::string candidate = wanted + "-" + std::to_string(n);
        if (!pathExists(candidate)) return candidate;
    }
}

// Stamps of every "<path>.importing.<stamp>" file, oldest first. Errors (unreadable
// directory) yield an empty list: the files are then simply not seen this pass.
std::vector<std::string> claimedStamps(const std::string& path) {
    std::vector<std::string> stamps;
    const std::string prefix =
        std::filesystem::path(path).filename().string() + kClaimedTag;
    std::error_code ec;
    std::filesystem::directory_iterator it(parentDirectory(path), ec);
    const std::filesystem::directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.size() > prefix.size() && name.compare(0, prefix.size(), prefix) == 0) {
            stamps.push_back(name.substr(prefix.size()));
        }
    }
    std::sort(stamps.begin(), stamps.end());
    return stamps;
}

// Writes the malformed lines of one claimed file to their own fsync'd 0600 file.
bool writeMalformedSidecar(const std::string& sidecarPath,
                           const std::vector<std::string>& lines) {
    std::string body;
    for (const std::string& line : lines) {
        body += line;
        body.push_back('\n');
    }
    const int fd = openAppend(sidecarPath.c_str(), /*exclusive=*/true);
    if (fd < 0) return false;
    bool ok = writeAll(fd, body.data(), body.size()) == 0;
    if (ok) ok = syncFd(fd) == 0;
    if (closeFd(fd) != 0) ok = false;
    return ok;
}

// Imports one claimed file. Returns false only when the journal refused a record, which
// tells the caller there is no point trying the remaining files in this pass.
bool importClaimedFile(IFindJournal& journal, const std::string& path,
                       const std::string& stamp, FallbackSink::ImportStats& stats) {
    const std::string claimed = path + kClaimedTag + stamp;

#ifndef _WIN32
    // Wait out any appender in ANOTHER process that opened the sink before it was
    // renamed and is still writing through that descriptor (see openForRecord). Held
    // until the file has been read; failure to lock just means no such protection.
    int lockFd = -1;
    do {
        lockFd = ::open(claimed.c_str(), O_RDONLY);
    } while (lockFd < 0 && errno == EINTR);
    if (lockFd >= 0) (void)lockExclusive(lockFd);
#endif

    bool journalOk = true;
    bool complete = true;
    std::vector<std::string> malformedLines;
    {
        std::ifstream in(claimed, std::ios::binary);
        if (!in.is_open()) {
            // Unreadable (permissions, or another process holding it on Windows). Leave
            // it claimed; a later pass retries.
            complete = false;
        } else {
            std::string line;
            while (std::getline(in, line)) {
                // A sink written on Windows (or hand-edited there) can carry CR before
                // LF; strip it rather than fail an otherwise-good record on a
                // line-ending detail.
                while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
                    line.pop_back();
                }
                // Blank lines are not damage — append() writes one to close off a torn
                // tail. Ignore them silently.
                if (line.find_first_not_of(" \t") == std::string::npos) continue;

                std::map<std::string, std::string> fields;
                FoundPayload payload;
                if (!parseFlatObject(line, fields) || !payloadFromFields(fields, payload)) {
                    ++stats.malformed;
                    malformedLines.push_back(line);
                    continue;
                }

                try {
                    (void)journal.append(payload);
                    ++stats.imported;
                } catch (...) {
                    // The journal is still broken. Stop here and leave the file claimed
                    // for the next pass — every record already imported dedupes on its
                    // UNIQUE key, so replay is free of side effects.
                    journalOk = false;
                    complete = false;
                    break;
                }
            }
            // getline stopping for any reason other than EOF (a read error mid-file)
            // means we have not seen the whole file; keeping it is the safe choice.
            if (journalOk && !in.eof()) complete = false;
        }
    }

#ifndef _WIN32
    if (lockFd >= 0) (void)::close(lockFd);
#endif

    if (!complete) {
        stats.clean = false;
        stats.pending = true;
        return journalOk;
    }

    // Every parseable record is in the journal. Malformed lines are most likely finds
    // that tore, so they are not a clean pass: copy them out where an operator will see
    // them BEFORE the file moves to its archive name. If the copy fails they are still in
    // the archive, which is never deleted.
    if (!malformedLines.empty()) {
        stats.clean = false;
        const std::string sidecar = unusedPath(path + kMalformedTag + stamp);
        if (writeMalformedSidecar(sidecar, malformedLines)) {
            stats.malformed_files.push_back(sidecar);
        }
    }

    const std::string archive = unusedPath(path + kArchivedTag + stamp);
    std::error_code renameEc;
    std::filesystem::rename(claimed, archive, renameEc);
    if (renameEc) {
        // Harmless for the records (they are journaled; a replay dedupes) but the file
        // is still claimed, so say so.
        stats.clean = false;
        stats.pending = true;
    } else {
        ++stats.archived;
    }
    return true;
}

}  // namespace

namespace detail {

DirectorySyncFn setDirectorySyncForTesting(DirectorySyncFn fn) noexcept {
#ifndef _WIN32
    return gDirectorySync.exchange(fn != nullptr ? fn : &syncDirectoryReal);
#else
    (void)fn;
    return nullptr;
#endif
}

}  // namespace detail

FallbackSink::FallbackSink(std::string path) noexcept : path_(std::move(path)) {
    // Intentionally empty: no open, no stat, no mkdir. See the header — this runs during
    // startup and on the failure path, and must not be able to throw or block.
}

bool FallbackSink::append(const FoundPayload& payload) noexcept {
    try {
        std::string line = serialize(payload);

        // One record, start to finish, under the lock: see THREADING in the header.
        std::lock_guard<std::mutex> lock(appendLock());

        bool created = false;
        const int fd = openForRecord(path_, created);
        if (fd < 0) return false;
        if (created) directorySyncPending_ = true;

        // A torn tail (a crash or a failed write part-way through an earlier record) has
        // no newline. Appending straight after it would glue this record onto the damage
        // and lose both; start a fresh line instead.
        if (!created && tailLacksNewline(fd)) line.insert(line.begin(), '\n');

        bool ok = writeAll(fd, line.data(), line.size()) == 0;
        if (ok) ok = syncFd(fd) == 0;
        // close() can surface a deferred write error; a successful fsync above has already
        // committed the bytes, so treat a close failure as failure only if it is the first
        // error we have seen.
        const int closeResult = closeFd(fd);
        if (ok && closeResult != 0) ok = false;

#ifndef _WIN32
        // The caller is about to be told "captured". That is only true once the file's
        // NAME is durable too, so a failed directory fsync fails the append, and stays
        // owed: every later append retries it until it succeeds.
        if (ok && directorySyncPending_) {
            if (syncDirectory(parentDirectory(path_)) == 0) {
                directorySyncPending_ = false;
            } else {
                ok = false;
            }
        }
#else
        directorySyncPending_ = false;  // no directory fsync on Windows
#endif
        return ok;
    } catch (...) {
        // std::bad_alloc from serialize() is the only realistic path here. noexcept
        // contract: report failure, never propagate into the caller's failure handler.
        return false;
    }
}

std::string FallbackSink::describe(const ImportStats& stats) {
    std::string text = "imported=" + std::to_string(stats.imported) +
                       " | malformed=" + std::to_string(stats.malformed) +
                       " | archived=" + std::to_string(stats.archived);
    if (!stats.malformed_files.empty()) {
        text += " | malformed lines kept in";
        for (const std::string& file : stats.malformed_files) text += " " + file;
    } else if (stats.malformed > 0) {
        text += stats.pending ? " | malformed lines still in the sink"
                              : " | malformed lines kept only in the .imported archive";
    }
    if (stats.pending) text += " | records still on disk, will retry";
    return text;
}

bool FallbackSink::hasPending(const std::string& path) noexcept {
    try {
        return pathExists(path) || !claimedStamps(path).empty();
    } catch (...) {
        return true;  // cannot tell: let importInto() find out
    }
}

FallbackSink::ImportStats FallbackSink::importInto(IFindJournal& journal,
                                                   const std::string& path) {
    ImportStats stats;
    std::lock_guard<std::mutex> passLock(importLock());

    // Files an earlier pass claimed but could not finish (journal still broken, crash).
    std::vector<std::string> stamps = claimedStamps(path);

    // Claim the live sink. This rename is the only step that excludes append(): once it
    // is done, appenders create a fresh sink and nothing can reach the claimed file.
    bool renamed = false;
    {
        std::lock_guard<std::mutex> lock(appendLock());
        if (pathExists(path)) {
            stats.file_present = true;
            const std::string claimed = unusedPath(path + kClaimedTag + utcStamp());
            std::error_code renameEc;
            std::filesystem::rename(path, claimed, renameEc);
            if (renameEc) {
                // Cannot claim it (read-only directory, or held open on Windows). Leave
                // it where it is rather than read a file appenders can still write to.
                stats.clean = false;
                stats.pending = true;
            } else {
                renamed = true;
                stamps.push_back(claimed.substr(path.size() + sizeof(kClaimedTag) - 1));
            }
        }
    }

    if (stamps.empty()) return stats;  // the normal case: SQLite never failed
    stats.file_present = true;

    for (std::size_t i = 0; i < stamps.size(); ++i) {
        if (!importClaimedFile(journal, path, stamps[i], stats)) {
            // Journal refused: the files not yet tried stay claimed for the next pass.
            break;
        }
    }

#ifndef _WIN32
    // Make the renames durable. Best effort: if one is lost in a power cut the file
    // simply reappears under its previous name and is imported again, idempotently.
    if (renamed || stats.archived > 0) (void)syncDirectory(parentDirectory(path));
#else
    (void)renamed;
#endif
    return stats;
}

// ---------------------------------------------------------------------------------------
// FallbackImporter
// ---------------------------------------------------------------------------------------

FallbackImporter::FallbackImporter(IFindJournal& journal, std::string path,
                                   std::chrono::milliseconds interval,
                                   Callback onPass) noexcept
    : journal_(journal),
      path_(std::move(path)),
      interval_(interval.count() > 0 ? interval : std::chrono::milliseconds(1)),
      onPass_(std::move(onPass)) {
    try {
        thread_ = std::thread([this] { threadLoop_(); });
    } catch (...) {
        // Out of threads. running() reports it; the startup drain still works.
    }
}

FallbackImporter::~FallbackImporter() {
    stop();
}

void FallbackImporter::notify() noexcept {
    try {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            notified_ = true;
        }
        cv_.notify_all();
    } catch (...) {
        // A lost wake-up costs at most one interval.
    }
}

void FallbackImporter::stop() noexcept {
    try {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    } catch (...) {
    }
}

void FallbackImporter::threadLoop_() noexcept {
    // Consecutive passes that left records pending. Stretches the wait (to 8x at most) so
    // a journal that stays broken for hours is not hammered — each attempt can sit in
    // SQLite's busy handler while holding the journal's own lock.
    unsigned stalledPasses = 0;
    for (;;) {
        try {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                const auto wait = interval_ * (1u << std::min(stalledPasses, 3u));
                cv_.wait_for(lock, wait, [this] { return stop_ || notified_; });
                if (stop_) return;
                notified_ = false;
            }

            if (!FallbackSink::hasPending(path_)) {
                stalledPasses = 0;
                continue;
            }
            const FallbackSink::ImportStats stats = FallbackSink::importInto(journal_, path_);
            stalledPasses = stats.pending ? stalledPasses + 1 : 0;
            if (onPass_ && stats.file_present) onPass_(stats);
        } catch (...) {
            // bad_alloc, or a throwing callback. Never let it reach std::terminate; the
            // files are untouched and the next pass retries.
            ++stalledPasses;
            // Check stop_ at the top of the next iteration as usual.
        }
    }
}

}  // namespace treeminer
