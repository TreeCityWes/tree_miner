// SubmissionManager unit tests — driven synchronously through runOnce() with a scripted
// transport, the in-memory FakeJournal, and fully controlled clocks (no sleeping, no I/O;
// the one threaded test below waits on a future the fatal callback fulfills).

#include <chrono>
#include <deque>
#include <future>
#include <string>
#include <vector>

#include "FakeJournal.h"
#include "journal/FindJournal.h"  // JournalError only (header-only; nothing linked)
#include "submit/SubmissionManager.h"
#include "test_framework.h"

using treeminer::CircuitBreaker;
using treeminer::FindKind;
using treeminer::FindStatus;
using treeminer::FoundPayload;
using treeminer::ITransport;
using treeminer::SubmissionManager;
using treeminer::TransportResult;
using treeminer_test::FakeJournal;
using StepResult = SubmissionManager::StepResult;

namespace {

FoundPayload payload(const std::string& key, FindKind kind, std::uint32_t m) {
    FoundPayload p;
    p.key = key;
    p.hash_to_verify = "$argon2id$v=19$m=" + std::to_string(m) + ",t=1,p=1$saltsalt$XEN11digest";
    p.account = "0x1111111111111111111111111111111111111111";
    p.kind = kind;
    p.memory_cost = m;
    p.worker = "w1";
    p.attempts = 1000;
    p.hashes_per_second = 1234.5;
    p.found_at_utc = "2026-01-01T00:00:00Z";
    return p;
}

TransportResult ok(int status, std::string body) {
    TransportResult r;
    r.transport_ok = true;
    r.http_status = status;
    r.body = std::move(body);
    return r;
}

TransportResult down() {
    TransportResult r;
    r.transport_ok = false;
    r.error = "connect refused";
    return r;
}

class FakeTransport : public ITransport {
public:
    TransportResult submit(const FoundPayload& p) override {
        submitted_keys.push_back(p.key);
        return take_(submit_queue);
    }
    TransportResult confirm(const std::string& key) override {
        confirmed_keys.push_back(key);
        return take_(confirm_queue);
    }
    TransportResult difficulty() override {
        ++difficulty_calls;
        return take_(difficulty_queue);
    }

    std::deque<TransportResult> submit_queue, confirm_queue, difficulty_queue;
    std::vector<std::string> submitted_keys, confirmed_keys;
    int difficulty_calls = 0;

private:
    static TransportResult take_(std::deque<TransportResult>& q) {
        if (q.empty()) {
            return down();
        }
        TransportResult r = q.front();
        q.pop_front();
        return r;
    }
};

struct Clocks {
    std::int64_t mono = 0;
    std::int64_t wall = 1767225600000LL;  // 2026-01-01T00:00:00Z (minute 0: XUNI window OPEN)
    void advance(std::int64_t ms) {
        mono += ms;
        wall += ms;
    }
};

SubmissionManager::Config testConfig() {
    SubmissionManager::Config cfg;
    cfg.backoff_base_ms = 2000;
    return cfg;
}

const char* kOk200 = R"({"message": "Hash verified successfully and block saved."})";
const char* kDup400 = R"({"message": "Block already exists, continue"})";

// The realistic /get_block 200 body for a given record: gpage.py:331-364 returns the
// stored row itself, so the key and hash_to_verify must be THIS record's values. The
// manager now validates that (finding 4), so a fixture with placeholder key "k" would be
// rejected exactly like an attacker's fabricated 200 — the fixture must earn the ack.
std::string blockRow(const FoundPayload& p) {
    return std::string(R"({"account": ")") + p.account +
           R"(", "block_id": 7, "created_at": "2026-01-01 00:00:00", "hash_to_verify": ")" +
           p.hash_to_verify + R"(", "key": ")" + p.key + R"("})";
}

// FakeJournal whose recordAttempt fails like a broken SQLite volume would: the drain
// thread's exception boundary (finding 8) must contain this, not the process.
class ThrowingJournal : public FakeJournal {
public:
    void recordAttempt(std::int64_t, const treeminer::Classification&, std::optional<int>,
                       const std::string&, const std::optional<std::string>&,
                       const std::string&) override {
        ++throw_count;
        throw treeminer::JournalError("disk I/O error (simulated)");
    }
    int throw_count = 0;
};

}  // namespace

int main() {
    // --- pure time helpers ---
    TEST_CASE("isoUtc formats epoch ms as ISO-8601 UTC");
    {
        CHECK_STREQ(SubmissionManager::isoUtc(0), "1970-01-01T00:00:00Z");
        CHECK_STREQ(SubmissionManager::isoUtc(784111777000LL), "1994-11-06T08:49:37Z");
        CHECK_STREQ(SubmissionManager::isoUtc(1767225600000LL), "2026-01-01T00:00:00Z");
    }

    TEST_CASE("parseHttpDateMs parses IMF-fixdate");
    {
        auto ms = SubmissionManager::parseHttpDateMs("Sun, 06 Nov 1994 08:49:37 GMT");
        CHECK(ms.has_value());
        CHECK_EQ(ms.value_or(0), 784111777000LL);
        CHECK(!SubmissionManager::parseHttpDateMs("not a date").has_value());
        CHECK(!SubmissionManager::parseHttpDateMs("Sun, 06 Nov 1994 08:49:37 PST").has_value());
    }

    TEST_CASE("xuniWindowAt models the :55-:05 server window");
    {
        // minute 56 -> open, closes at :05 past the next hour.
        auto w = SubmissionManager::xuniWindowAt(56LL * 60000LL);
        CHECK(w.open);
        CHECK_EQ(w.ms_until_close, 4LL * 60000LL + 5LL * 60000LL);
        // minute 3 -> open, closes at :05.
        w = SubmissionManager::xuniWindowAt(3LL * 60000LL);
        CHECK(w.open);
        CHECK_EQ(w.ms_until_close, 2LL * 60000LL);
        // minute 30 -> closed.
        w = SubmissionManager::xuniWindowAt(30LL * 60000LL);
        CHECK(!w.open);
        // boundary: exactly :55 open, exactly :05 closed.
        CHECK(SubmissionManager::xuniWindowAt(55LL * 60000LL).open);
        CHECK(!SubmissionManager::xuniWindowAt(5LL * 60000LL).open);
    }

    // --- happy path: 200 + /get_block confirmation -> Acked ---
    TEST_CASE("200 with confirmed lookup becomes Acked");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        std::vector<FindStatus> outcomes;
        m.setOutcomeCallback([&](const auto&, const auto& classification, auto) {
            outcomes.push_back(classification.next_status);
        });
        const auto p = payload("aa11", FindKind::XEN11, 100000);
        auto id = j.append(p);
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(ok(200, blockRow(p)));
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK(j.record(id).status == FindStatus::Acked);
        CHECK(j.record(id).confirmed_at.has_value());
        CHECK_EQ(t.confirmed_keys.size(), static_cast<std::size_t>(1));
        CHECK_STREQ(t.confirmed_keys[0], "aa11");
        CHECK_EQ(m.metrics().acked, 1u);
        CHECK_EQ(m.metrics().reconciled_via_get_block, 1u);
        CHECK_EQ(outcomes.size(), static_cast<std::size_t>(1));
        CHECK(outcomes.front() == FindStatus::Acked);
    }

    // --- the unconfirmed-200: confirm 404 -> back to Pending ---
    TEST_CASE("200 with absent lookup is resubmitted (unconfirmed-200)");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        const auto p = payload("aa22", FindKind::XEN11, 100000);
        auto id = j.append(p);
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(ok(404, R"({"error": "Data not found for provided key"})"));
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK(j.record(id).status == FindStatus::Pending);
        CHECK(j.record(id).next_attempt_at.has_value());
        CHECK_EQ(m.metrics().unconfirmed_200_detected, 1u);
        // Second pass (after backoff) resubmits and this time it sticks.
        clk.advance(10000);
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(ok(200, blockRow(p)));
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK(j.record(id).status == FindStatus::Acked);
        CHECK_EQ(m.metrics().submitted, 2u);
        CHECK_EQ(m.metrics().resubmitted, 1u);
    }

    // --- duplicate + lookup -> Acked ---
    TEST_CASE("duplicate response confirms via lookup to Acked");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        const auto p = payload("aa33", FindKind::XEN11, 100000);
        auto id = j.append(p);
        t.submit_queue.push_back(ok(400, kDup400));
        t.confirm_queue.push_back(ok(200, blockRow(p)));
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK(j.record(id).status == FindStatus::Acked);
    }

    // --- lookup unavailable -> stays AcceptedUnconfirmed ---
    TEST_CASE("unavailable lookup leaves AcceptedUnconfirmed");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        auto id = j.append(payload("aa44", FindKind::XEN11, 100000));
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(down());
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK(j.record(id).status == FindStatus::AcceptedUnconfirmed);
        CHECK_EQ(m.metrics().accepted_unconfirmed, 1u);
        CHECK(j.record(id).status_reason.find("unavailable") != std::string::npos);
        // v1.1: a backed-off next_attempt_at is persisted so fetchAwaitingConfirmation
        // re-drives this record later (and does not hot-loop it right now).
        CHECK_STREQ(j.record(id).next_attempt_at.value_or(""),
                    SubmissionManager::isoUtc(clk.wall + 2000));
        CHECK_EQ(t.confirmed_keys.size(), static_cast<std::size_t>(1));
    }

    // --- difficulty hint propagation from a 401 body ---
    TEST_CASE("401 difficulty parks and propagates the m= hint");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        std::vector<std::uint32_t> hints;
        std::vector<FindStatus> outcomes;
        m.setDifficultyHintCallback([&](std::uint32_t d) { hints.push_back(d); });
        m.setOutcomeCallback([&](const auto&, const auto& classification, auto) {
            outcomes.push_back(classification.next_status);
        });
        auto id = j.append(payload("aa55", FindKind::XEN11, 100000));
        t.submit_queue.push_back(
            ok(401, R"({"message": "Hash does not contain 'm=104000'. Your memory_cost setting in your miner will be autoadjusted."})"));
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK(j.record(id).status == FindStatus::ParkedDifficulty);
        CHECK_EQ(hints.size(), static_cast<std::size_t>(1));
        CHECK_EQ(hints.empty() ? 0 : hints[0], 104000u);
        CHECK_EQ(m.lastObservedDifficulty().value_or(0), 104000u);
        CHECK(!j.difficulty_log.empty());
        CHECK_EQ(j.difficulty_log.back().first, 104000u);
        CHECK_EQ(outcomes.size(), static_cast<std::size_t>(1));
        CHECK(outcomes.front() == FindStatus::ParkedDifficulty);
    }

    // --- wrong-difficulty guard (council review 2026-11) ---
    const char* k401Low =
        R"({"message": "Hash does not contain 'm=11000'. Your memory_cost setting in your miner will be autoadjusted."})";
    const char* k401NoHint = R"({"message": "address temporarily blocked"})";

    TEST_CASE("guard: a find below the hard floor is never submitted, with or without an observation");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        auto cfg = testConfig();
        cfg.min_submit_difficulty = 10000;
        SubmissionManager m(j, t, cfg, [&] { return clk.mono; }, [&] { return clk.wall; });
        auto low = j.append(payload("f100", FindKind::XEN11, 9999));
        CHECK(m.runOnce() == StepResult::Submitted);  // no observation at all
        CHECK(j.record(low).status == FindStatus::ParkedDifficulty);
        // A (wrong) low observation must not reopen the gate either.
        m.observeDifficulty(100);
        clk.advance(5000);
        m.runOnce();
        CHECK(j.record(low).status == FindStatus::ParkedDifficulty);
        CHECK(t.submitted_keys.empty());
        CHECK_EQ(m.metrics().floor_blocked, static_cast<std::uint64_t>(2));
        // At the floor exactly is allowed through.
        auto at = j.append(payload("f101", FindKind::XEN11, 10000));
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(ok(200, blockRow(j.record(at).payload)));
        clk.advance(5000);
        m.runOnce();
        CHECK(j.record(at).status == FindStatus::Acked);
        CHECK_EQ(t.submitted_keys.size(), static_cast<std::size_t>(1));
    }

    TEST_CASE("guard: a stale observation is refreshed and a raised difficulty parks the find unsent");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        auto cfg = testConfig();
        cfg.pre_park_below_difficulty = true;
        cfg.difficulty_max_age_ms = 3000;
        SubmissionManager m(j, t, cfg, [&] { return clk.mono; }, [&] { return clk.wall; });
        m.observeDifficulty(10000);
        clk.advance(8000);  // the poller's sample is now 8 s old; the server moved to 11000
        auto id = j.append(payload("f200", FindKind::XEN11, 10000));
        t.difficulty_queue.push_back(ok(200, R"({"difficulty": "11000"})"));
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK_EQ(t.difficulty_calls, 1);
        CHECK(t.submitted_keys.empty());  // the Nov 1 case: nothing reaches the server
        CHECK(j.record(id).status == FindStatus::ParkedDifficulty);
        CHECK_EQ(m.lastObservedDifficulty().value_or(0), 11000u);
        CHECK_EQ(m.metrics().wire_difficulty_401, static_cast<std::uint64_t>(0));
    }

    TEST_CASE("guard: a fresh observation submits without an extra /difficulty call");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        auto cfg = testConfig();
        cfg.pre_park_below_difficulty = true;
        cfg.difficulty_max_age_ms = 3000;
        SubmissionManager m(j, t, cfg, [&] { return clk.mono; }, [&] { return clk.wall; });
        m.observeDifficulty(10000);
        clk.advance(1000);
        auto id = j.append(payload("f300", FindKind::XEN11, 10000));
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(ok(200, blockRow(j.record(id).payload)));
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK_EQ(t.difficulty_calls, 0);
        CHECK(j.record(id).status == FindStatus::Acked);
    }

    TEST_CASE("guard: a failed refresh means no submit, and the find stays Pending");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        auto cfg = testConfig();
        cfg.difficulty_max_age_ms = 3000;
        SubmissionManager m(j, t, cfg, [&] { return clk.mono; }, [&] { return clk.wall; });
        auto id = j.append(payload("f400", FindKind::XEN11, 10000));
        CHECK(m.runOnce() == StepResult::Idle);  // difficulty_queue empty => transport down
        CHECK(t.submitted_keys.empty());
        CHECK(j.record(id).status == FindStatus::Pending);
        CHECK_EQ(m.metrics().difficulty_refresh_failures, static_cast<std::uint64_t>(1));
        CHECK(m.runOnce() == StepResult::Idle);  // retry gate: no second GET yet
        CHECK_EQ(t.difficulty_calls, 1);
        // Garbage 200 is not an observation either.
        clk.advance(2500);
        t.difficulty_queue.push_back(ok(200, "<html>captive portal</html>"));
        m.runOnce();
        CHECK(t.submitted_keys.empty());
        // A real answer releases it.
        clk.advance(2500);
        t.difficulty_queue.push_back(ok(200, R"({"difficulty": "10000"})"));
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(ok(200, blockRow(j.record(id).payload)));
        m.runOnce();
        CHECK(j.record(id).status == FindStatus::Acked);
    }

    TEST_CASE("guard: a wire 401 holds ALL submissions, doubling on repeats, reset by an ack");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        auto cfg = testConfig();
        cfg.wire_401_cooldown_ms = 60000;
        SubmissionManager m(j, t, cfg, [&] { return clk.mono; }, [&] { return clk.wall; });
        auto a = j.append(payload("f500", FindKind::XEN11, 10000));
        auto b = j.append(payload("f501", FindKind::XEN11, 20000));
        auto c2 = j.append(payload("f502", FindKind::XEN11, 20000));
        auto d = j.append(payload("f503", FindKind::XEN11, 20000));
        t.submit_queue.push_back(ok(401, k401Low));
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK(j.record(a).status == FindStatus::ParkedDifficulty);
        CHECK_EQ(m.metrics().wire_difficulty_401, static_cast<std::uint64_t>(1));
        CHECK(m.wire401HoldRemainingMs() == 60000);
        // During the hold nothing is sent, even a find far above any plausible difficulty.
        clk.advance(59000);
        CHECK(m.runOnce() == StepResult::Idle);
        CHECK_EQ(t.submitted_keys.size(), static_cast<std::size_t>(1));
        // Hold over: the next one goes out; a second 401 in a row doubles the hold.
        clk.advance(1000);
        t.submit_queue.push_back(ok(401, k401Low));
        m.runOnce();
        CHECK(j.record(b).status == FindStatus::ParkedDifficulty);
        CHECK(m.wire401HoldRemainingMs() == 120000);
        clk.advance(119000);
        CHECK(m.runOnce() == StepResult::Idle);
        clk.advance(1000);
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(ok(200, blockRow(j.record(c2).payload)));
        m.runOnce();
        CHECK(j.record(c2).status == FindStatus::Acked);
        CHECK(m.wire401HoldRemainingMs() == 0);
        // The ack reset the streak: the next 401 holds for the base 60 s again.
        clk.advance(5000);
        t.submit_queue.push_back(ok(401, k401Low));
        m.runOnce();
        CHECK(j.record(d).status == FindStatus::ParkedDifficulty);
        CHECK(m.wire401HoldRemainingMs() == 60000);
        CHECK_EQ(m.metrics().wire_difficulty_401, static_cast<std::uint64_t>(3));
    }

    TEST_CASE("guard: an unrecognized wire 401 holds and forces a /difficulty refresh");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        auto cfg = testConfig();
        cfg.pre_park_below_difficulty = true;
        cfg.difficulty_max_age_ms = 3000;
        cfg.wire_401_cooldown_ms = 60000;
        SubmissionManager m(j, t, cfg, [&] { return clk.mono; }, [&] { return clk.wall; });
        m.observeDifficulty(10000);
        auto a = j.append(payload("f600", FindKind::XEN11, 10000));
        auto b = j.append(payload("f601", FindKind::XEN11, 10000));
        t.submit_queue.push_back(ok(401, k401NoHint));
        m.runOnce();
        CHECK(j.record(a).status == FindStatus::Quarantined);
        CHECK(m.wire401HoldRemainingMs() == 60000);
        CHECK_EQ(m.metrics().wire_difficulty_401, static_cast<std::uint64_t>(0));
        clk.advance(60000);
        t.difficulty_queue.push_back(ok(200, R"({"difficulty": "12000"})"));
        m.runOnce();
        CHECK_EQ(t.difficulty_calls, 1);
        CHECK(j.record(b).status == FindStatus::ParkedDifficulty);  // parked locally, unsent
        CHECK_EQ(t.submitted_keys.size(), static_cast<std::size_t>(1));
    }

    TEST_CASE("guard: a 401 with an m= hint parks the rest locally (the Nov 1 excursion)");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        auto cfg = testConfig();
        cfg.pre_park_below_difficulty = true;
        cfg.min_submit_difficulty = 10000;
        cfg.wire_401_cooldown_ms = 60000;
        SubmissionManager m(j, t, cfg, [&] { return clk.mono; }, [&] { return clk.wall; });
        m.observeDifficulty(10000);
        auto a = j.append(payload("f700", FindKind::XEN11, 10000));
        auto b = j.append(payload("f701", FindKind::XEN11, 10000));
        t.submit_queue.push_back(ok(401, k401Low));
        m.runOnce();
        CHECK(j.record(a).status == FindStatus::ParkedDifficulty);
        CHECK_EQ(m.lastObservedDifficulty().value_or(0), 11000u);
        clk.advance(61000);
        m.runOnce();
        CHECK(j.record(b).status == FindStatus::ParkedDifficulty);
        CHECK_EQ(t.submitted_keys.size(), static_cast<std::size_t>(1));  // exactly one on the wire
        // Difficulty falls back: both release and drain.
        m.observeDifficulty(10000);
        CHECK(j.record(a).status == FindStatus::Pending);
        CHECK(j.record(b).status == FindStatus::Pending);
    }

    // --- 429 Retry-After drives next_attempt_at ---
    TEST_CASE("429 Retry-After is honored in next_attempt_at");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        auto id = j.append(payload("aa66", FindKind::XEN11, 100000));
        TransportResult r = ok(429, R"({"message": "slow down"})");
        r.retry_after = "30";
        t.submit_queue.push_back(r);
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK(j.record(id).status == FindStatus::Pending);
        CHECK_STREQ(j.record(id).next_attempt_at.value_or(""),
                    SubmissionManager::isoUtc(clk.wall + 30000));
    }

    // --- server clock offset from the Date header ---
    TEST_CASE("Date headers feed the server clock offset");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        CHECK(!m.serverClockOffsetMs().has_value());
        const auto p = payload("aa77", FindKind::XEN11, 100000);
        auto id = j.append(p);
        TransportResult r = ok(200, kOk200);
        // Server is 90 s ahead of our wall clock.
        r.date_header = SubmissionManager::isoUtc(0);  // placeholder, replaced below
        r.date_header = "Thu, 01 Jan 2026 00:01:30 GMT";
        t.submit_queue.push_back(r);
        t.confirm_queue.push_back(ok(200, blockRow(p)));
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK(m.serverClockOffsetMs().has_value());
        CHECK_EQ(m.serverClockOffsetMs().value_or(0), 90000LL);
        (void)id;
    }

    // --- outage: breaker opens, /difficulty probes, half-open drains, recovery at 1/s ---
    TEST_CASE("outage opens the breaker; recovery closes it through a real submission");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;  // 2026-01-01T00:30:00Z — XUNI window closed
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        std::vector<CircuitBreaker::State> network_states;
        m.setNetworkStateCallback(
            [&](CircuitBreaker::State state) { network_states.push_back(state); });
        const auto p = payload("bb11", FindKind::XEN11, 100000);
        auto id = j.append(p);

        for (int i = 0; i < 3; ++i) {
            if (i > 0) {
                clk.advance(60000);  // clear per-record backoff and pacing
            }
            t.submit_queue.push_back(down());
            CHECK(m.runOnce() == StepResult::Submitted);
        }
        CHECK(m.breakerState() == CircuitBreaker::State::Open);
        CHECK(!network_states.empty());
        CHECK(network_states.back() == CircuitBreaker::State::Open);
        CHECK_EQ(m.metrics().transport_failures, 3u);

        // OPEN: no /verify traffic; probe not due yet right after opening.
        CHECK(m.runOnce() == StepResult::Idle);
        CHECK_EQ(t.submitted_keys.size(), static_cast<std::size_t>(3));

        // Failed probe escalates; successful probe arms HALF_OPEN.
        clk.advance(6000);
        t.difficulty_queue.push_back(down());
        CHECK(m.runOnce() == StepResult::Probed);
        CHECK(m.breakerState() == CircuitBreaker::State::Open);
        clk.advance(11000);
        t.difficulty_queue.push_back(ok(200, R"({"difficulty": "100000"})"));
        CHECK(m.runOnce() == StepResult::Probed);
        CHECK(m.breakerState() == CircuitBreaker::State::HalfOpen);
        CHECK(network_states.back() == CircuitBreaker::State::HalfOpen);
        CHECK_EQ(m.lastObservedDifficulty().value_or(0), 100000u);

        // HALF_OPEN: one real queued submission; success closes and drain restarts at 1/s.
        clk.advance(60000);
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(ok(200, blockRow(p)));
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK(m.breakerState() == CircuitBreaker::State::Closed);
        CHECK(network_states.back() == CircuitBreaker::State::Closed);
        CHECK(j.record(id).status == FindStatus::Acked);
        CHECK_EQ(static_cast<int>(m.drainRatePerSecond()), 1);
    }

    // --- pacing gate between submissions ---
    TEST_CASE("adaptive pacing gates back-to-back submissions");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;  // window closed; XEN11 only
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        const auto p1 = payload("cc11", FindKind::XEN11, 100000);
        const auto p2 = payload("cc22", FindKind::XEN11, 100000);
        j.append(p1);
        j.append(p2);
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(ok(200, blockRow(p1)));
        CHECK(m.runOnce() == StepResult::Submitted);
        // Immediately after: pacing gate holds (rate is finite).
        CHECK(m.runOnce() == StepResult::Idle);
        clk.advance(1000);
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(ok(200, blockRow(p2)));
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK_EQ(t.submitted_keys.size(), static_cast<std::size_t>(2));
    }

    // --- XUNI window transition unparks parked XUNI ---
    TEST_CASE("window opening unparks XUNI within budget");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;  // 00:30 — closed
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        CHECK(m.runOnce() == StepResult::Idle);  // closed window: no unpark
        CHECK_EQ(j.unpark_xuni_calls, 0);
        clk.wall = 1767228900000LL;  // 00:55 — window opens
        CHECK(m.runOnce() == StepResult::Idle);
        CHECK_EQ(j.unpark_xuni_calls, 1);
        CHECK(m.runOnce() == StepResult::Idle);  // still open: no re-trigger
        CHECK_EQ(j.unpark_xuni_calls, 1);
    }

    TEST_CASE("closed-window XUNI backlog does not hide a later XEN11");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;  // 00:30 - XUNI window closed
        auto cfg = testConfig();
        cfg.fetch_limit = 2;
        SubmissionManager m(j, t, cfg, [&] { return clk.mono; },
                            [&] { return clk.wall; });
        j.append(payload("xuni-1", FindKind::XUNI, 100000));
        j.append(payload("xuni-2", FindKind::XUNI, 100000));
        j.append(payload("xuni-3", FindKind::XUNI, 100000));
        const auto xen = payload("xen-1", FindKind::XEN11, 100000);
        const auto xen_id = j.append(xen);
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(ok(200, blockRow(xen)));

        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK_STREQ(t.submitted_keys.front(), "xen-1");
        CHECK(j.record(xen_id).status == FindStatus::Acked);
    }

    // --- falling difficulty unparks difficulty-parked records ---
    TEST_CASE("observed difficulty decrease unparks records");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        // The FIRST observation un-parks even though there is no trend yet. A process that
        // just restarted has last_difficulty_ empty, and records parked before the restart
        // may already be valid again at the current floor; waiting for a strict decrease
        // could strand them indefinitely while difficulty trends upward.
        m.observeDifficulty(104000);
        CHECK(m.difficultyTrend() == treeminer::DifficultyTrend::Unknown);
        CHECK_EQ(j.unpark_difficulty_calls.size(), static_cast<std::size_t>(1));
        CHECK_EQ(j.unpark_difficulty_calls[0], 104000u);

        // A rise cannot re-qualify anything, so it must not touch the journal.
        m.observeDifficulty(106000);
        CHECK(m.difficultyTrend() == treeminer::DifficultyTrend::Rising);
        CHECK_EQ(j.unpark_difficulty_calls.size(), static_cast<std::size_t>(1));

        // A fall re-qualifies every parked record with m >= the new floor.
        m.observeDifficulty(100000);
        CHECK(m.difficultyTrend() == treeminer::DifficultyTrend::Falling);
        CHECK_EQ(j.unpark_difficulty_calls.size(), static_cast<std::size_t>(2));
        CHECK_EQ(j.unpark_difficulty_calls[1], 100000u);
    }

    TEST_CASE("failed difficulty unpark retries at the same floor until successful");
    {
        struct FailOnceJournal : FakeJournal {
            bool fail = false;
            std::size_t unparkForDifficulty(std::uint32_t floor) override {
                if (fail) {
                    fail = false;
                    throw treeminer::JournalError("simulated unpark failure");
                }
                return FakeJournal::unparkForDifficulty(floor);
            }
        } j;
        FakeTransport t;
        Clocks clk;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        m.observeDifficulty(104000);
        const auto id = j.append(payload("abcd", FindKind::XEN11, 100000));
        j.find_(id)->status = FindStatus::ParkedDifficulty;
        j.fail = true;
        bool failed = false;
        try {
            m.observeDifficulty(100000);
        } catch (const treeminer::JournalError&) {
            failed = true;
        }
        CHECK(failed);
        CHECK(j.record(id).status == FindStatus::ParkedDifficulty);
        m.observeDifficulty(100000);
        CHECK(j.record(id).status == FindStatus::Pending);
        m.observeDifficulty(100000);
        CHECK_EQ(j.unpark_difficulty_calls.size(), static_cast<std::size_t>(2));
    }

    // --- confirmation-retry drain (contract v1.1: fetchAwaitingConfirmation) ---
    TEST_CASE("confirmation retry succeeds -> Acked");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;  // 00:30 — XUNI window closed
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        const auto p = payload("dd11", FindKind::XEN11, 100000);
        auto id = j.append(p);
        j.find_(id)->status = FindStatus::AcceptedUnconfirmed;  // earlier 200, lookup failed
        t.confirm_queue.push_back(ok(200, blockRow(p)));
        CHECK(m.runOnce() == StepResult::ConfirmRetried);  // no Pending work: retry only
        CHECK(j.record(id).status == FindStatus::Acked);
        CHECK(j.record(id).confirmed_at.has_value());
        CHECK(t.submitted_keys.empty());  // never re-POSTs an unconfirmed record
        CHECK_EQ(m.metrics().confirmation_retries, 1u);
        CHECK_EQ(m.metrics().reconciled_via_get_block, 1u);
    }

    TEST_CASE("confirmation retry finds 404 -> Pending (unconfirmed-200 caught late)");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        const auto p = payload("dd22", FindKind::XEN11, 100000);
        auto id = j.append(p);
        j.find_(id)->status = FindStatus::AcceptedUnconfirmed;
        t.confirm_queue.push_back(ok(404, R"({"error": "Data not found for provided key"})"));
        CHECK(m.runOnce() == StepResult::ConfirmRetried);
        CHECK(j.record(id).status == FindStatus::Pending);
        CHECK(j.record(id).next_attempt_at.has_value());
        CHECK_EQ(m.metrics().unconfirmed_200_detected, 1u);
        // After the backoff it re-enters the normal submission drain.
        clk.advance(10000);
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(ok(200, blockRow(p)));
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK(j.record(id).status == FindStatus::Acked);
    }

    TEST_CASE("confirmation retry transport-down stays unconfirmed with future backoff");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        const auto p = payload("dd33", FindKind::XEN11, 100000);
        auto id = j.append(p);
        j.find_(id)->status = FindStatus::AcceptedUnconfirmed;
        t.confirm_queue.push_back(down());
        CHECK(m.runOnce() == StepResult::ConfirmRetried);
        CHECK(j.record(id).status == FindStatus::AcceptedUnconfirmed);
        CHECK_STREQ(j.record(id).next_attempt_at.value_or(""),
                    SubmissionManager::isoUtc(clk.wall + 2000));
        CHECK_EQ(t.confirmed_keys.size(), static_cast<std::size_t>(1));
        // Backoff holds: an immediate second step issues no further lookups.
        CHECK(m.runOnce() == StepResult::Idle);
        CHECK_EQ(t.confirmed_keys.size(), static_cast<std::size_t>(1));
        // Past the backoff the retry lands and the record confirms.
        clk.advance(3000);
        t.confirm_queue.push_back(ok(200, blockRow(p)));
        CHECK(m.runOnce() == StepResult::ConfirmRetried);
        CHECK(j.record(id).status == FindStatus::Acked);
    }

    TEST_CASE("breaker OPEN suppresses confirmation retries");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        const auto p1 = payload("ee11", FindKind::XEN11, 100000);
        j.append(p1);
        for (int i = 0; i < 3; ++i) {
            if (i > 0) {
                clk.advance(60000);
            }
            t.submit_queue.push_back(down());
            CHECK(m.runOnce() == StepResult::Submitted);
        }
        CHECK(m.breakerState() == CircuitBreaker::State::Open);
        // An unconfirmed record eligible right now...
        const auto p2 = payload("ee22", FindKind::XEN11, 100000);
        auto u = j.append(p2);
        j.find_(u)->status = FindStatus::AcceptedUnconfirmed;
        // ...is NOT probed while the breaker is OPEN (probe isn't due yet either).
        CHECK(m.runOnce() == StepResult::Idle);
        CHECK(t.confirmed_keys.empty());
        // Once the breaker recovers, the confirmation retry drains again.
        clk.advance(6000);
        t.difficulty_queue.push_back(ok(200, R"({"difficulty": "100000"})"));
        CHECK(m.runOnce() == StepResult::Probed);  // HALF_OPEN now
        clk.advance(60000);
        t.submit_queue.push_back(ok(200, kOk200));   // half-open probe: the Pending record
        t.confirm_queue.push_back(ok(200, blockRow(p1)));
        t.confirm_queue.push_back(ok(200, blockRow(p2)));  // then the retry for ee22
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK(j.record(u).status == FindStatus::Acked);
    }

    // --- head-of-line blocking: neither kind may starve the other out of the fetch slice ---
    TEST_CASE("XEN11 drains past a deep closed-window XUNI backlog");
    {
        // Regression: fetchEligible used to return one mixed oldest-first LIMIT slice. With
        // fetch_limit (16) or more XUNI journaled ahead of a XEN11 — normal after any outage
        // that spans a :55-:05 window — the slice was all-XUNI, none of it selectable while
        // the window is closed, and the XEN11 sat undelivered until the next window (up to
        // ~50 minutes) against a perfectly healthy server.
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;  // 00:30 — XUNI window CLOSED
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });

        // 20 XUNI (> fetch_limit of 16) journaled BEFORE the one XEN11: worst-case ordering.
        for (int i = 0; i < 20; ++i) {
            char key[8];
            std::snprintf(key, sizeof(key), "xu%02d", i);
            j.append(payload(key, FindKind::XUNI, 100000));
        }
        const auto xen = payload("xen1", FindKind::XEN11, 100000);
        j.append(xen);

        t.submit_queue.push_back(ok(200, "{\"message\": \"Block added\"}"));
        t.confirm_queue.push_back(ok(200, blockRow(xen)));
        CHECK(m.runOnce() == StepResult::Submitted);  // was Idle before the fix
        CHECK_EQ(t.submitted_keys.size(), static_cast<std::size_t>(1));
        CHECK_EQ(t.submitted_keys[0], std::string("xen1"));
        // The closed-window XUNI stayed Pending — parked-in-place, not starved and not dead.
        CHECK_EQ(j.counts().pending, static_cast<std::size_t>(20));
    }

    TEST_CASE("closing window: XUNI preempts past a deep XEN11 backlog");
    {
        // The symmetric direction: a XEN11 backlog deeper than fetch_limit used to hide any
        // XUNI from the slice entirely, so the preemption rule ("XUNI cannot wait near the
        // window's end", PLAN §10.5) had nothing to act on and the XUNI aged out.
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767225600000LL + 4 * 60 * 1000;  // 00:04 — window open, closes at :05
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });

        for (int i = 0; i < 20; ++i) {
            char key[8];
            std::snprintf(key, sizeof(key), "xe%02d", i);
            j.append(payload(key, FindKind::XEN11, 100000));
        }
        const auto xuni = payload("xuni1", FindKind::XUNI, 100000);
        j.append(xuni);

        t.submit_queue.push_back(ok(200, "{\"message\": \"Block added\"}"));
        t.confirm_queue.push_back(ok(200, blockRow(xuni)));
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK_EQ(t.submitted_keys.size(), static_cast<std::size_t>(1));
        // With <=60 s to the window close, the XUNI goes first even though 20 older XEN11
        // exist — they remain valid after :05; the XUNI does not.
        CHECK_EQ(t.submitted_keys[0], std::string("xuni1"));
    }

    // =============================================================================
    // Finding 4 — a confirmation 200 is only an ack when its body proves our row.
    // =============================================================================

    TEST_CASE("confirmation requires one complete JSON row and checks any supplied account");
    {
        using Check = SubmissionManager::ConfirmBodyCheck;
        treeminer::FindRecord rec;
        rec.payload = payload("aabb", FindKind::XEN11, 100000);
        rec.payload.account = "0x" + std::string(40, 'A');
        auto row = rec.payload;
        row.account = "0x" + std::string(40, 'a');
        CHECK(SubmissionManager::confirmationMatches(rec, blockRow(row)) == Check::Confirmed);
        row.account.back() = 'b';
        CHECK(SubmissionManager::confirmationMatches(rec, blockRow(row)) == Check::AccountMismatch);

        const std::string base = R"({"key":"aabb","hash_to_verify":")" +
                                 rec.payload.hash_to_verify + R"(")";
        CHECK(SubmissionManager::confirmationMatches(rec, base + "}") == Check::Confirmed);
        CHECK(SubmissionManager::confirmationMatches(rec, base) == Check::Malformed);
        CHECK(SubmissionManager::confirmationMatches(rec, base + "}junk") == Check::Malformed);
        CHECK(SubmissionManager::confirmationMatches(rec, base + "}" + '\0' + "junk") ==
              Check::Malformed);
        CHECK(SubmissionManager::confirmationMatches(rec, base + R"(,"account":null})") ==
              Check::Malformed);
        CHECK(SubmissionManager::confirmationMatches(rec, base + R"(,"k\u0065y":"aabb"})") ==
              Check::Malformed);
    }

    TEST_CASE("confirmationMatches validates key and hash byte-for-byte");
    {
        using Check = SubmissionManager::ConfirmBodyCheck;
        treeminer::FindRecord rec;
        rec.payload = payload("aabb", FindKind::XEN11, 100000);
        // The real row (gpage.py:331-364) confirms.
        CHECK(SubmissionManager::confirmationMatches(rec, blockRow(rec.payload)) ==
              Check::Confirmed);
        // A body that only echoes the key is NOT a confirmation: the key is in the request
        // URL, so anyone on the plaintext path can produce it, and Acked is terminal. The
        // stored row always carries hash_to_verify; without it nothing is proven.
        CHECK(SubmissionManager::confirmationMatches(rec, R"({"key": "aabb"})") ==
              Check::Malformed);
        CHECK(SubmissionManager::confirmationMatches(
                  rec, R"({"key": "aabb", "block_id": 7, "account": "0x1111"})") ==
              Check::Malformed);
        CHECK(SubmissionManager::confirmationMatches(
                  rec, R"({"key": "aabb", "hash_to_verify": {"nested": 1}})") ==
              Check::Malformed);
        // Non-JSON, empty, HTML error pages, arrays, and key-less objects are all
        // Malformed: a body that identifies nothing can confirm nothing.
        CHECK(SubmissionManager::confirmationMatches(rec, "") == Check::Malformed);
        CHECK(SubmissionManager::confirmationMatches(rec, "<html>502</html>") ==
              Check::Malformed);
        CHECK(SubmissionManager::confirmationMatches(rec, "OK") == Check::Malformed);
        CHECK(SubmissionManager::confirmationMatches(rec, R"([{"key": "aabb"}])") ==
              Check::Malformed);
        CHECK(SubmissionManager::confirmationMatches(rec, R"({"block_id": 7})") ==
              Check::Malformed);
        // A different key is some other row — not a confirmation of ours. Byte equality:
        // case differences are mismatches too.
        CHECK(SubmissionManager::confirmationMatches(rec, R"({"key": "ffff"})") ==
              Check::KeyMismatch);
        CHECK(SubmissionManager::confirmationMatches(rec, R"({"key": "AABB"})") ==
              Check::KeyMismatch);
        // Our key with a different stored hash is the serious case.
        CHECK(SubmissionManager::confirmationMatches(
                  rec, R"({"key": "aabb", "hash_to_verify": "$argon2id$other"})") ==
              Check::HashMismatch);
    }

    TEST_CASE("initial confirm: 200 with WRONG key stays AcceptedUnconfirmed, then recovers");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;  // 00:30 — XUNI window closed
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        const auto p = payload("ff11", FindKind::XEN11, 100000);
        const auto other = payload("attacker", FindKind::XEN11, 100000);
        auto id = j.append(p);
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(ok(200, blockRow(other)));  // 200, but not OUR row
        CHECK(m.runOnce() == StepResult::Submitted);
        // Not Acked (nothing proven), not Pending (server may hold the row): unconfirmed
        // with the normal per-record backoff in the future.
        CHECK(j.record(id).status == FindStatus::AcceptedUnconfirmed);
        CHECK_STREQ(j.record(id).next_attempt_at.value_or(""),
                    SubmissionManager::isoUtc(clk.wall + 2000));
        CHECK_EQ(m.metrics().acked, 0u);
        CHECK_EQ(m.metrics().reconciled_via_get_block, 0u);
        CHECK_EQ(m.metrics().confirm_body_rejected, 1u);
        CHECK(j.record(id).status_reason.find("different key") != std::string::npos);
        // The retry path re-asks after the backoff; a genuine row then acks it.
        clk.advance(3000);
        t.confirm_queue.push_back(ok(200, blockRow(p)));
        CHECK(m.runOnce() == StepResult::ConfirmRetried);
        CHECK(j.record(id).status == FindStatus::Acked);
    }

    TEST_CASE("initial confirm: 200 with garbage body stays AcceptedUnconfirmed");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        auto id = j.append(payload("ff22", FindKind::XEN11, 100000));
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(ok(200, "<html><body>captive portal</body></html>"));
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK(j.record(id).status == FindStatus::AcceptedUnconfirmed);
        CHECK(j.record(id).next_attempt_at.has_value());
        CHECK_EQ(m.metrics().acked, 0u);
        CHECK_EQ(m.metrics().confirm_body_rejected, 1u);
    }

    TEST_CASE("initial confirm: 200 JSON missing the key field stays AcceptedUnconfirmed");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        auto id = j.append(payload("ff33", FindKind::XEN11, 100000));
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(ok(200, R"({"block_id": 7, "account": "0x1111"})"));
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK(j.record(id).status == FindStatus::AcceptedUnconfirmed);
        CHECK(j.record(id).next_attempt_at.has_value());
        CHECK_EQ(m.metrics().confirm_body_rejected, 1u);
    }

    TEST_CASE("initial confirm: matching key but mismatched hash_to_verify is never acked");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        const auto p = payload("ff44", FindKind::XEN11, 100000);
        auto id = j.append(p);
        auto impostor = p;  // same key, different stored hash: server row is NOT our find
        impostor.hash_to_verify = "$argon2id$v=19$m=100000,t=1,p=1$saltsalt$SOMEONEELSE";
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(ok(200, blockRow(impostor)));
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK(j.record(id).status == FindStatus::AcceptedUnconfirmed);
        CHECK(j.record(id).next_attempt_at.has_value());
        CHECK_EQ(m.metrics().acked, 0u);
        CHECK_EQ(m.metrics().confirm_body_rejected, 1u);
        CHECK(j.record(id).status_reason.find("DIFFERENT hash_to_verify") !=
              std::string::npos);
    }

    TEST_CASE("confirm retry: 200 with wrong key stays AcceptedUnconfirmed with backoff");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        const auto p = payload("gg11", FindKind::XEN11, 100000);
        const auto other = payload("attacker", FindKind::XEN11, 100000);
        auto id = j.append(p);
        j.find_(id)->status = FindStatus::AcceptedUnconfirmed;
        t.confirm_queue.push_back(ok(200, blockRow(other)));
        CHECK(m.runOnce() == StepResult::ConfirmRetried);
        CHECK(j.record(id).status == FindStatus::AcceptedUnconfirmed);
        CHECK_STREQ(j.record(id).next_attempt_at.value_or(""),
                    SubmissionManager::isoUtc(clk.wall + 2000));
        CHECK_EQ(m.metrics().acked, 0u);
        CHECK_EQ(m.metrics().confirm_body_rejected, 1u);
        // Past the backoff, a genuine row still acks it.
        clk.advance(3000);
        t.confirm_queue.push_back(ok(200, blockRow(p)));
        CHECK(m.runOnce() == StepResult::ConfirmRetried);
        CHECK(j.record(id).status == FindStatus::Acked);
    }

    TEST_CASE("confirm retry: garbage and hash-mismatch 200s stay AcceptedUnconfirmed");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        const auto p = payload("gg22", FindKind::XEN11, 100000);
        auto id = j.append(p);
        j.find_(id)->status = FindStatus::AcceptedUnconfirmed;
        t.confirm_queue.push_back(ok(200, "not json at all"));
        CHECK(m.runOnce() == StepResult::ConfirmRetried);
        CHECK(j.record(id).status == FindStatus::AcceptedUnconfirmed);
        CHECK(j.record(id).next_attempt_at.has_value());
        // And the serious flavor on the retry path too: same key, different hash.
        auto impostor = p;
        impostor.hash_to_verify = "$argon2id$v=19$m=100000,t=1,p=1$saltsalt$SOMEONEELSE";
        clk.advance(3000);
        t.confirm_queue.push_back(ok(200, blockRow(impostor)));
        CHECK(m.runOnce() == StepResult::ConfirmRetried);
        CHECK(j.record(id).status == FindStatus::AcceptedUnconfirmed);
        CHECK_EQ(m.metrics().acked, 0u);
        CHECK_EQ(m.metrics().confirm_body_rejected, 2u);
    }

    TEST_CASE("initial confirm: a 200 that only echoes the key is never acked");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        const auto p = payload("ff55", FindKind::XEN11, 100000);
        auto id = j.append(p);
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(ok(200, R"({"key": "ff55"})"));  // forged ack
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK(j.record(id).status == FindStatus::AcceptedUnconfirmed);
        CHECK(j.record(id).next_attempt_at.has_value());
        CHECK_EQ(m.metrics().acked, 0u);
        CHECK_EQ(m.metrics().confirm_body_rejected, 1u);
        // Same on the retry path; the genuine row still acks afterwards.
        clk.advance(3000);
        t.confirm_queue.push_back(ok(200, R"({"key": "ff55"})"));
        CHECK(m.runOnce() == StepResult::ConfirmRetried);
        CHECK(j.record(id).status == FindStatus::AcceptedUnconfirmed);
        CHECK_EQ(m.metrics().confirm_body_rejected, 2u);
        clk.advance(10000);
        t.confirm_queue.push_back(ok(200, blockRow(p)));
        CHECK(m.runOnce() == StepResult::ConfirmRetried);
        CHECK(j.record(id).status == FindStatus::Acked);
    }

    // =============================================================================
    // A /get_block 404 demotes to Pending only when it is the verifier's own answer.
    // =============================================================================

    TEST_CASE("isBlockNotFoundBody accepts the verifier's JSON error, not proxy pages");
    {
        CHECK(SubmissionManager::isBlockNotFoundBody(
            R"({"error": "Data not found for provided key"})"));
        CHECK(SubmissionManager::isBlockNotFoundBody(R"({"error": "not found"})"));
        CHECK(!SubmissionManager::isBlockNotFoundBody(""));
        CHECK(!SubmissionManager::isBlockNotFoundBody("Not Found"));
        CHECK(!SubmissionManager::isBlockNotFoundBody(
            "<html><head><title>404 Not Found</title></head><body>nginx</body></html>"));
        CHECK(!SubmissionManager::isBlockNotFoundBody(R"({"status": 404})"));
        CHECK(!SubmissionManager::isBlockNotFoundBody(R"([{"error": "x"}])"));
    }

    TEST_CASE("initial confirm: a proxy's HTML 404 does not resubmit");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        const auto p = payload("nf11", FindKind::XEN11, 100000);
        auto id = j.append(p);
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(
            ok(404, "<html><head><title>404 Not Found</title></head></html>"));
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK(j.record(id).status == FindStatus::AcceptedUnconfirmed);
        CHECK_STREQ(j.record(id).next_attempt_at.value_or(""),
                    SubmissionManager::isoUtc(clk.wall + 2000));
        CHECK_EQ(m.metrics().unconfirmed_200_detected, 0u);
        CHECK(j.record(id).status_reason.find("not the verifier's") != std::string::npos);
        // However long the proxy keeps answering, the find is never POSTed again.
        for (int i = 0; i < 5; ++i) {
            clk.advance(600000);
            t.confirm_queue.push_back(ok(404, "Not Found"));
            CHECK(m.runOnce() == StepResult::ConfirmRetried);
            CHECK(j.record(id).status == FindStatus::AcceptedUnconfirmed);
        }
        CHECK_EQ(t.submitted_keys.size(), static_cast<std::size_t>(1));
        CHECK_EQ(m.metrics().unconfirmed_200_detected, 0u);
        // The verifier's real answers still work once it is reachable again.
        clk.advance(600000);
        t.confirm_queue.push_back(ok(200, blockRow(p)));
        CHECK(m.runOnce() == StepResult::ConfirmRetried);
        CHECK(j.record(id).status == FindStatus::Acked);
    }

    // =============================================================================
    // Infrastructure responses on /verify: retry, open the breaker, throttle the drain.
    // =============================================================================

    TEST_CASE("HTML 403s never quarantine: finds stay Pending, breaker opens, drain throttles");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;  // 00:30 — XUNI window closed
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        const auto p1 = payload("in11", FindKind::XEN11, 100000);
        const auto p2 = payload("in22", FindKind::XEN11, 100000);
        const auto p3 = payload("in33", FindKind::XEN11, 100000);
        auto a = j.append(p1);
        auto b = j.append(p2);
        auto c3 = j.append(p3);
        const char* kWaf = "<html><body><h1>403 Forbidden</h1></body></html>";

        t.submit_queue.push_back(ok(403, kWaf));
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK(j.record(a).status == FindStatus::Pending);
        CHECK_STREQ(j.record(a).next_attempt_at.value_or(""),
                    SubmissionManager::isoUtc(clk.wall + 2000));  // per-record backoff
        CHECK(m.drainRatePerSecond() < 1.0);  // throttled, not doubled
        CHECK(m.breakerState() == CircuitBreaker::State::Closed);

        clk.advance(5000);
        t.submit_queue.push_back(ok(404, "<html>404 Not Found</html>"));
        CHECK(m.runOnce() == StepResult::Submitted);
        clk.advance(5000);
        t.submit_queue.push_back(ok(400, "<html>400 Bad Request</html>"));
        CHECK(m.runOnce() == StepResult::Submitted);

        // Three unusable answers in a row: same as three transport failures.
        CHECK(m.breakerState() == CircuitBreaker::State::Open);
        CHECK_EQ(m.metrics().quarantined, 0u);
        CHECK_EQ(j.counts().quarantined, static_cast<std::size_t>(0));
        CHECK_EQ(j.counts().pending, static_cast<std::size_t>(3));
        CHECK_EQ(static_cast<int>(m.drainRatePerSecond() * 100), 25);  // at the floor
        CHECK(t.confirmed_keys.empty());

        // Recovery: valid probe, then everything drains and acks.
        clk.advance(6000);
        t.difficulty_queue.push_back(ok(200, R"({"difficulty": "100000"})"));
        CHECK(m.runOnce() == StepResult::Probed);
        CHECK(m.breakerState() == CircuitBreaker::State::HalfOpen);
        for (const auto* p : {&p1, &p2, &p3}) {  // oldest-first drain order
            clk.advance(600000);
            t.submit_queue.push_back(ok(200, kOk200));
            t.confirm_queue.push_back(ok(200, blockRow(*p)));
            CHECK(m.runOnce() == StepResult::Submitted);
        }
        CHECK(j.record(a).status == FindStatus::Acked);
        CHECK(j.record(b).status == FindStatus::Acked);
        CHECK(j.record(c3).status == FindStatus::Acked);
        CHECK(m.breakerState() == CircuitBreaker::State::Closed);
    }

    TEST_CASE("an application-JSON 400 still quarantines and still counts as a healthy trip");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        auto id = j.append(payload("in44", FindKind::XEN11, 100000));
        t.submit_queue.push_back(ok(400, R"({"error": "Invalid key format"})"));
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK(j.record(id).status == FindStatus::Quarantined);
        CHECK(m.drainRatePerSecond() > 1.0);
        CHECK(m.breakerState() == CircuitBreaker::State::Closed);
    }

    // =============================================================================
    // Server-supplied difficulty is validated before anything acts on it.
    // =============================================================================

    TEST_CASE("an HTML 200 from /difficulty is not a successful probe");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        std::vector<std::uint32_t> hints;
        m.setDifficultyHintCallback([&](std::uint32_t d) { hints.push_back(d); });
        const auto p = payload("pr11", FindKind::XEN11, 100000);
        auto id = j.append(p);
        for (int i = 0; i < 3; ++i) {
            if (i > 0) {
                clk.advance(60000);
            }
            t.submit_queue.push_back(down());
            CHECK(m.runOnce() == StepResult::Submitted);
        }
        CHECK(m.breakerState() == CircuitBreaker::State::Open);

        // Maintenance page: 200, but no difficulty in it. The breaker must stay OPEN, so
        // no real find is spent on a half-open test submit into the maintenance page.
        clk.advance(6000);
        t.difficulty_queue.push_back(
            ok(200, "<html><body>Down for maintenance, back soon</body></html>"));
        CHECK(m.runOnce() == StepResult::Probed);
        CHECK(m.breakerState() == CircuitBreaker::State::Open);
        // JSON-shaped, still not a difficulty.
        const char* bad_bodies[] = {
            R"({"status": "ok"})",          R"({"difficulty": "0"})",
            R"({"difficulty": "-1"})",      R"({"difficulty": "1024junk"})",
            R"({"difficulty": "7"})",       R"({"difficulty": "100000001"})",
            R"({"difficulty": -5})",        R"({"difficulty": ""})",
            R"({"difficulty": "99999999999999999999"})",
        };
        for (const char* body : bad_bodies) {
            clk.advance(120000);
            t.difficulty_queue.push_back(ok(200, body));
            CHECK(m.runOnce() == StepResult::Probed);
            CHECK(m.breakerState() == CircuitBreaker::State::Open);
        }
        CHECK(!m.lastObservedDifficulty().has_value());
        CHECK(hints.empty());
        CHECK(j.difficulty_log.empty());
        CHECK(j.unpark_difficulty_calls.empty());
        CHECK_EQ(t.submitted_keys.size(), static_cast<std::size_t>(3));

        // A real answer is still accepted afterwards.
        clk.advance(120000);
        t.difficulty_queue.push_back(ok(200, R"({"difficulty": "100000"})"));
        CHECK(m.runOnce() == StepResult::Probed);
        CHECK(m.breakerState() == CircuitBreaker::State::HalfOpen);
        CHECK_EQ(m.lastObservedDifficulty().value_or(0), 100000u);
        CHECK_EQ(hints.size(), static_cast<std::size_t>(1));
        (void)id;
    }

    TEST_CASE("invalid difficulty values keep the last valid observation and unpark nothing");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;
        auto cfg = testConfig();
        cfg.pre_park_below_difficulty = true;
        cfg.difficulty_max_age_ms = 3000;
        SubmissionManager m(j, t, cfg, [&] { return clk.mono; }, [&] { return clk.wall; });
        std::vector<std::uint32_t> hints;
        m.setDifficultyHintCallback([&](std::uint32_t d) { hints.push_back(d); });
        m.observeDifficulty(100000);
        CHECK_EQ(j.unpark_difficulty_calls.size(), static_cast<std::size_t>(1));

        // Direct observations (the poller's path): zero, sub-Argon2, oversized.
        m.observeDifficulty(0);
        m.observeDifficulty(7);
        m.observeDifficulty(100000001u);
        m.observeDifficulty(4294967295u);  // what a negative int becomes after the cast
        CHECK_EQ(m.lastObservedDifficulty().value_or(0), 100000u);
        CHECK(m.difficultyTrend() == treeminer::DifficultyTrend::Unknown);
        CHECK_EQ(j.unpark_difficulty_calls.size(), static_cast<std::size_t>(1));

        // The pre-submit refresh: a garbage-suffixed value is not an observation, so the
        // find is not submitted and not parked against it.
        auto id = j.append(payload("dv11", FindKind::XEN11, 100000));
        clk.advance(8000);
        t.difficulty_queue.push_back(ok(200, R"({"difficulty": "1024junk"})"));
        CHECK(m.runOnce() == StepResult::Idle);
        CHECK(t.submitted_keys.empty());
        CHECK(j.record(id).status == FindStatus::Pending);
        CHECK_EQ(m.lastObservedDifficulty().value_or(0), 100000u);
        CHECK_EQ(m.metrics().difficulty_refresh_failures, static_cast<std::uint64_t>(1));
        CHECK(hints.empty());
        CHECK(j.difficulty_log.empty());
        CHECK_EQ(j.unpark_difficulty_calls.size(), static_cast<std::size_t>(1));

        // The boundary value itself is accepted.
        m.observeDifficulty(treeminer::kMinServerDifficulty);
        CHECK_EQ(m.lastObservedDifficulty().value_or(0), 8u);
    }

    TEST_CASE("a 401 difficulty rejection with m=0 parks the find but observes nothing");
    {
        FakeJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        std::vector<std::uint32_t> hints;
        m.setDifficultyHintCallback([&](std::uint32_t d) { hints.push_back(d); });
        auto id = j.append(payload("dv22", FindKind::XEN11, 100000));
        t.submit_queue.push_back(ok(401, R"({"message": "Hash does not contain 'm=0'."})"));
        CHECK(m.runOnce() == StepResult::Submitted);
        CHECK(j.record(id).status == FindStatus::ParkedDifficulty);
        CHECK(hints.empty());
        CHECK(!m.lastObservedDifficulty().has_value());
        CHECK(j.difficulty_log.empty());
        CHECK(j.unpark_difficulty_calls.empty());
    }

    // =============================================================================
    // Finding 8 — exceptions inside the drain step must never escape (std::terminate).
    // =============================================================================

    TEST_CASE("journal exception is contained: fatal callback fires once, loop goes inert");
    {
        ThrowingJournal j;
        FakeTransport t;
        Clocks clk;
        clk.wall = 1767227400000LL;
        SubmissionManager m(j, t, testConfig(), [&] { return clk.mono; },
                            [&] { return clk.wall; });
        std::vector<std::string> fatals;
        m.setFatalCallback([&](const std::string& what) { fatals.push_back(what); });
        const auto p = payload("hh11", FindKind::XEN11, 100000);
        j.append(p);
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(ok(200, blockRow(p)));
        bool escaped = false;
        StepResult r = StepResult::Submitted;
        try {
            r = m.runOnce();  // recordAttempt throws JournalError inside
        } catch (...) {
            escaped = true;
        }
        CHECK(!escaped);
        CHECK(r == StepResult::Idle);
        CHECK_EQ(j.throw_count, 1);
        CHECK_EQ(fatals.size(), static_cast<std::size_t>(1));
        CHECK(fatals[0].find("disk I/O error") != std::string::npos);
        CHECK_EQ(m.metrics().thread_loop_exceptions, 1u);
        // First exception wins: the manager is inert now — no further journal/transport
        // work, no second callback.
        clk.advance(60000);
        CHECK(m.runOnce() == StepResult::Idle);
        CHECK_EQ(j.throw_count, 1);
        CHECK_EQ(fatals.size(), static_cast<std::size_t>(1));
        // stop() is safe even though start() was never called.
        m.stop();
    }

    TEST_CASE("thread loop survives a journal exception and stop() joins cleanly");
    {
        // The one threaded test: the real threadLoop_ hits the throwing journal on its
        // first step, halts itself, and stays joinable. The fatal callback fulfills a
        // promise, so the wait is event-driven — no sleeps, no polling.
        ThrowingJournal j;
        FakeTransport t;
        SubmissionManager m(j, t, testConfig());  // default (real) clocks: fine, the
                                                  // fatal fires on the very first step
        std::promise<std::string> fatal_promise;
        auto fatal_future = fatal_promise.get_future();
        m.setFatalCallback(
            [&](const std::string& what) { fatal_promise.set_value(what); });
        const auto p = payload("hh22", FindKind::XEN11, 100000);
        j.append(p);
        t.submit_queue.push_back(ok(200, kOk200));
        t.confirm_queue.push_back(ok(200, blockRow(p)));
        m.start();
        CHECK(fatal_future.wait_for(std::chrono::seconds(10)) ==
              std::future_status::ready);
        // The loop halted itself (running_ cleared by handleFatal_); stop() must still
        // join the finished-but-joinable thread instead of early-returning past it.
        m.stop();
        CHECK_EQ(m.metrics().thread_loop_exceptions, 1u);
        CHECK_EQ(j.throw_count, 1);
    }

    return testfw::summary("submission_manager");
}
