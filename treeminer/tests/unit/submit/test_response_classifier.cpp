// ResponseClassifier unit tests — one test per truth-table row, with the REAL server
// strings from repos/xenminer/gpage.py (line references in comments).

#include <string>

#include "submit/ResponseClassifier.h"
#include "test_framework.h"

using treeminer::Classification;
using treeminer::FindKind;
using treeminer::FindStatus;
using treeminer::classify;
using treeminer::kTransportError;

int main() {
    // --- Row: 200 -> AcceptedUnconfirmed, needs_lookup_confirmation (gpage.py:515,
    // unconfirmed-200 risk at gpage.py:492-494) ---
    TEST_CASE("200 success is only AcceptedUnconfirmed");
    {
        auto c = classify(200, R"({"message": "Hash verified successfully and block saved."})",
                          FindKind::XEN11);
        CHECK(c.next_status == FindStatus::AcceptedUnconfirmed);
        CHECK(c.needs_lookup_confirmation);
        CHECK(!c.server_difficulty_hint.has_value());
    }
    {
        auto c = classify(200, R"({"message": "Hash verified successfully and block saved."})",
                          FindKind::XUNI);
        CHECK(c.next_status == FindStatus::AcceptedUnconfirmed);
        CHECK(c.needs_lookup_confirmation);
    }

    // --- Row: 400 "already exists" -> AcceptedUnconfirmed duplicate (gpage.py:510) ---
    TEST_CASE("400 duplicate key acks via lookup");
    {
        auto c = classify(400, R"({"message": "Block already exists, continue"})",
                          FindKind::XEN11);
        CHECK(c.next_status == FindStatus::AcceptedUnconfirmed);
        CHECK(c.needs_lookup_confirmation);
        CHECK(c.reason.find("duplicate") != std::string::npos);
    }
    {
        // Substring fallback: non-JSON body containing the marker still classifies.
        auto c = classify(400, "Block already exists, continue", FindKind::XUNI);
        CHECK(c.next_status == FindStatus::AcceptedUnconfirmed);
        CHECK(c.needs_lookup_confirmation);
    }

    // --- Row: 401 difficulty message -> ParkedDifficulty + m={N} hint (gpage.py:416) ---
    TEST_CASE("401 difficulty message parks and surfaces the hint");
    {
        auto c = classify(401,
                          R"({"message": "Hash does not contain 'm=104000'. Your memory_cost setting in your miner will be autoadjusted."})",
                          FindKind::XEN11);
        CHECK(c.next_status == FindStatus::ParkedDifficulty);
        CHECK(c.server_difficulty_hint.has_value());
        CHECK_EQ(c.server_difficulty_hint.value_or(0), 104000u);
        CHECK(!c.needs_lookup_confirmation);
    }
    {
        // Substring fallback (no JSON wrapper).
        auto c = classify(401, "Hash does not contain 'm=99000'. Your memory_cost setting "
                               "in your miner will be autoadjusted.",
                          FindKind::XEN11);
        CHECK(c.next_status == FindStatus::ParkedDifficulty);
        CHECK_EQ(c.server_difficulty_hint.value_or(0), 99000u);
    }

    // --- Row: 401 XUNI window, CURRENT server string (gpage.py:434) ---
    TEST_CASE("401 XUNI window (current string) parks XUNI");
    {
        auto c = classify(401, R"({"message": "XUNI Submitted outside of proper time frame."})",
                          FindKind::XUNI);
        CHECK(c.next_status == FindStatus::ParkedXuniWindow);
    }

    // --- Row: 401 XUNI window, LEGACY variant (gpage.py:497) ---
    TEST_CASE("401 XUNI window (legacy string) parks XUNI");
    {
        auto c = classify(401, R"({"message": "XUNI found outside of time window"})",
                          FindKind::XUNI);
        CHECK(c.next_status == FindStatus::ParkedXuniWindow);
    }

    // --- Row: XUNI-window rejection for a XEN11 record is impossible (docs/05 §2) ->
    // Quarantined, loud ---
    TEST_CASE("401 XUNI window for XEN11 is quarantined loudly");
    {
        auto c = classify(401, R"({"message": "XUNI Submitted outside of proper time frame."})",
                          FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Quarantined);
        CHECK(c.reason.find("IMPOSSIBLE") != std::string::npos);
    }
    {
        auto c = classify(401, R"({"message": "XUNI found outside of time window"})",
                          FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Quarantined);
        CHECK(c.reason.find("IMPOSSIBLE") != std::string::npos);
    }

    // --- Row: 401 "Hash verification failed." -> PermanentlyInvalid (gpage.py:519) ---
    TEST_CASE("401 verification failure is permanently invalid");
    {
        auto c = classify(401, R"({"message": "Hash verification failed."})", FindKind::XEN11);
        CHECK(c.next_status == FindStatus::PermanentlyInvalid);
    }
    {
        auto c = classify(401, R"({"message": "Hash verification failed."})", FindKind::XUNI);
        CHECK(c.next_status == FindStatus::PermanentlyInvalid);
    }

    // --- Row: 429 -> Pending, Retry-After honored via reason hint ---
    TEST_CASE("429 stays pending and honors Retry-After");
    {
        auto c = classify(429, R"({"message": "slow down"})", FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Pending);
    }
    {
        auto c = classify(429, R"({"message": "slow down"})", FindKind::XEN11,
                          std::optional<std::string>("30"));
        CHECK(c.next_status == FindStatus::Pending);
        CHECK(c.reason.find("retry_after_s=30") != std::string::npos);
    }
    {
        // HTTP-date Retry-After is unsupported: still Pending, no hint.
        auto c = classify(429, R"({"message": "slow down"})", FindKind::XEN11,
                          std::optional<std::string>("Wed, 21 Oct 2015 07:28:00 GMT"));
        CHECK(c.next_status == FindStatus::Pending);
        CHECK(c.reason.find("retry_after_s=") == std::string::npos);
    }

    // --- Row: 408/425/5xx/transport error/empty body -> Pending with backoff ---
    TEST_CASE("transport-class failures stay pending");
    {
        auto c = classify(kTransportError, "", FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Pending);
    }
    {
        auto c = classify(408, "Request Timeout", FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Pending);
    }
    {
        auto c = classify(425, "Too Early", FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Pending);
    }
    {
        auto c = classify(500, "<html>Internal Server Error</html>", FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Pending);
    }
    {
        auto c = classify(502, "Bad Gateway", FindKind::XUNI);
        CHECK(c.next_status == FindStatus::Pending);
    }
    {
        auto c = classify(503, R"({"message": "Service Unavailable"})", FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Pending);
    }
    {
        // Empty body, even on 200: never conclusive (mock server "empty-body" fault).
        auto c = classify(200, "", FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Pending);
    }
    {
        auto c = classify(200, "   \n", FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Pending);
    }

    // --- Row: unknown responses in the verifier's JSON envelope -> Quarantined ---
    TEST_CASE("unknown application responses quarantine, never drop");
    {
        // Real validation 400s from gpage.py:391,395,399 ({"error": ...} schema).
        auto c = classify(400, R"({"error": "Invalid key format"})", FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Quarantined);
    }
    {
        auto c = classify(400, R"({"error": "Invalid salt format"})", FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Quarantined);
    }
    {
        auto c = classify(400, R"({"error": "Missing hash_to_verify, key, or account"})",
                          FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Quarantined);
    }
    {
        // gpage.py:439 targets message: a 401 with no m= digits and no XUNI marker.
        auto c = classify(401,
                          R"({"message": "Hash does not contain any of the valid targets ['XEN11'] in the last 87 characters. Adjust target_substr in your miner."})",
                          FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Quarantined);
    }
    {
        // An unknown 4xx that IS in the application's envelope still quarantines
        // (PLAN §8.2): the verifier said something about this find we do not understand.
        auto c = classify(403, R"({"message": "account suspended"})", FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Quarantined);
    }
    {
        auto c = classify(422, R"({"error": "unprocessable"})", FindKind::XUNI);
        CHECK(c.next_status == FindStatus::Quarantined);
    }

    // --- Row: anything the verifier's application did not write -> Pending (retry) ---
    // Quarantined never releases, so a maintenance window or proxy incident must not be
    // able to reach it: these used to quarantine (and destroy) every find submitted.
    TEST_CASE("infrastructure responses stay pending, never quarantine");
    {
        auto c = classify(403, "Forbidden", FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Pending);
        CHECK(c.reason.find("infrastructure") != std::string::npos);
    }
    {
        auto c = classify(404, "Not Found", FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Pending);
    }
    {
        auto c = classify(405, "Method Not Allowed", FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Pending);
    }
    {
        auto c = classify(301, "Moved Permanently", FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Pending);
    }
    {
        // A redirect is infrastructure whatever its body looks like.
        auto c = classify(302, R"({"message": "moved"})", FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Pending);
    }
    {
        // nginx's own 400 page.
        auto c = classify(400,
                          "<html>\r\n<head><title>400 Bad Request</title></head>\r\n<body>"
                          "<center><h1>400 Bad Request</h1></center><hr><center>nginx"
                          "</center></body></html>",
                          FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Pending);
        CHECK(!c.needs_lookup_confirmation);
    }
    {
        // WAF block page.
        auto c = classify(403,
                          "<!DOCTYPE html><html><head><title>Attention Required!</title>"
                          "</head><body><h1>Sorry, you have been blocked</h1></body></html>",
                          FindKind::XUNI);
        CHECK(c.next_status == FindStatus::Pending);
    }
    {
        // HTML 401 (proxy auth page): not the verifier, so neither quarantine nor a hold.
        auto c = classify(401, "<html><body>401 Authorization Required</body></html>",
                          FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Pending);
    }
    {
        // Terminal states need the JSON envelope even when the marker text is present.
        auto c = classify(401, "<html>Hash verification failed.</html>", FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Pending);
    }
    {
        auto c = classify(401, "<html>XUNI found outside of time window</html>",
                          FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Pending);
    }
    {
        // A stray "m=<digit>" in a non-application page is not the difficulty rejection.
        auto c = classify(401, "<html><a href=\"/login?item=3\">sign in</a></html>",
                          FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Pending);
        CHECK(!c.server_difficulty_hint.has_value());
    }
    {
        // Captive portal: 200 to everything. Not the verifier's 200, so not "accepted".
        auto c = classify(200, "<html><body>Please sign in to the network</body></html>",
                          FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Pending);
        CHECK(!c.needs_lookup_confirmation);
    }

    // --- Row: 401 difficulty rejection whose number is not a usable difficulty ---
    TEST_CASE("401 difficulty rejection with an implausible m= parks without a hint");
    {
        auto c = classify(401, R"({"message": "Hash does not contain 'm=0'."})", FindKind::XEN11);
        CHECK(c.next_status == FindStatus::ParkedDifficulty);
        CHECK(!c.server_difficulty_hint.has_value());
    }
    {
        auto c = classify(401, R"({"message": "Hash does not contain 'm=99999999999999'."})",
                          FindKind::XEN11);
        CHECK(c.next_status == FindStatus::ParkedDifficulty);
        CHECK(!c.server_difficulty_hint.has_value());
    }

    // --- Structured parse before substring fallback ---
    TEST_CASE("JSON message field wins over incidental body text");
    {
        // The marker only appears inside a different JSON field; the "message" field is
        // unrecognized -> Quarantined (no naive whole-body substring hit on "message").
        auto c = classify(401, R"({"debug": "Hash verification failed.", "message": "totally new response"})",
                          FindKind::XEN11);
        CHECK(c.next_status == FindStatus::Quarantined);
    }
    {
        // Escaped quotes inside the message decode correctly.
        auto c = classify(401,
                          "{\"message\": \"Hash does not contain \\u0027m=123456\\u0027.\"}",
                          FindKind::XEN11);
        CHECK(c.next_status == FindStatus::ParkedDifficulty);
        CHECK_EQ(c.server_difficulty_hint.value_or(0), 123456u);
    }

    // --- helper coverage ---
    TEST_CASE("extractJsonField and parseDifficultyHint helpers");
    {
        auto v = treeminer::extractJsonField(R"({"difficulty": "104000"})", "difficulty");
        CHECK(v.has_value());
        CHECK_STREQ(v.value_or(""), "104000");
    }
    {
        auto v = treeminer::extractJsonField(R"({"a": 1, "difficulty": 98000})", "difficulty");
        CHECK(v.has_value());
        CHECK_STREQ(v.value_or(""), "98000");
    }
    {
        CHECK(!treeminer::extractJsonField("not json", "difficulty").has_value());
        CHECK(!treeminer::extractJsonField("{}", "difficulty").has_value());
    }
    {
        CHECK_EQ(treeminer::parseDifficultyHint("m=1234 tail").value_or(0), 1234u);
        CHECK(!treeminer::parseDifficultyHint("no hint here").has_value());
        CHECK(!treeminer::parseDifficultyHint("m=99999999999999").has_value());  // > uint32
        CHECK_EQ(treeminer::parseDifficultyHint("memory m=x then m=42").value_or(0), 42u);
        // Hints go through the same range check as every other difficulty source.
        CHECK(!treeminer::parseDifficultyHint("m=0").has_value());
        CHECK(!treeminer::parseDifficultyHint("m=7").has_value());
        CHECK_EQ(treeminer::parseDifficultyHint("m=8").value_or(0), 8u);
        CHECK(!treeminer::parseDifficultyHint("m=100000001").has_value());
    }

    TEST_CASE("parseServerDifficulty accepts only a whole in-range decimal integer");
    {
        using treeminer::parseServerDifficulty;
        CHECK_EQ(parseServerDifficulty("100").value_or(0), 100u);
        CHECK_EQ(parseServerDifficulty("104000").value_or(0), 104000u);
        CHECK_EQ(parseServerDifficulty("8").value_or(0), treeminer::kMinServerDifficulty);
        CHECK_EQ(parseServerDifficulty("100000000").value_or(0),
                 treeminer::kMaxServerDifficulty);
        // negative, zero, below the Argon2 minimum
        CHECK(!parseServerDifficulty("-1").has_value());
        CHECK(!parseServerDifficulty("0").has_value());
        CHECK(!parseServerDifficulty("7").has_value());
        // trailing / leading garbage, whitespace, sign, other notations
        CHECK(!parseServerDifficulty("1024junk").has_value());
        CHECK(!parseServerDifficulty("junk1024").has_value());
        CHECK(!parseServerDifficulty(" 1024").has_value());
        CHECK(!parseServerDifficulty("1024\n").has_value());
        CHECK(!parseServerDifficulty("+1024").has_value());
        CHECK(!parseServerDifficulty("1024.0").has_value());
        CHECK(!parseServerDifficulty("1e5").has_value());
        CHECK(!parseServerDifficulty("0x400").has_value());
        CHECK(!parseServerDifficulty("").has_value());
        CHECK(!parseServerDifficulty("null").has_value());
        // oversized, including values that would overflow 32 and 64 bits
        CHECK(!parseServerDifficulty("100000001").has_value());
        CHECK(!parseServerDifficulty("4294967297").has_value());
        CHECK(!parseServerDifficulty("99999999999999999999999999").has_value());
        CHECK(treeminer::isValidServerDifficulty(8));
        CHECK(!treeminer::isValidServerDifficulty(0));
        CHECK(!treeminer::isValidServerDifficulty(4294967295ull));
    }
    {
        CHECK_EQ(treeminer::parseRetryAfterSeconds("120").value_or(-1), 120L);
        CHECK_EQ(treeminer::parseRetryAfterSeconds(" 5 ").value_or(-1), 5L);
        CHECK(!treeminer::parseRetryAfterSeconds("Wed, 21 Oct 2015 07:28:00 GMT").has_value());
    }

    // --- determinism spot check ---
    TEST_CASE("classification is deterministic");
    {
        const std::string body = R"({"message": "Hash does not contain 'm=104000'."})";
        auto a = classify(401, body, FindKind::XEN11);
        auto b = classify(401, body, FindKind::XEN11);
        CHECK(a.next_status == b.next_status);
        CHECK_EQ(a.server_difficulty_hint.value_or(0), b.server_difficulty_hint.value_or(0));
        CHECK_STREQ(a.reason, b.reason);
    }

    return testfw::summary("response_classifier");
}
