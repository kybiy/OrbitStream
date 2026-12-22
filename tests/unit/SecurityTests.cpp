#include <gtest/gtest.h>

#include <set>

#include "security/AuthGuard.h"
#include "security/Crypto.h"
#include "security/Handshake.h"

using namespace orbit;
using namespace orbit::security;

TEST(Crypto, HmacSha256MatchesRfc4231TestCase2) {
    const std::string key = "Jefe";
    const std::string data = "what do ya want for nothing?";
    auto mac = HmacSha256(std::span(reinterpret_cast<const std::uint8_t*>(key.data()), key.size()),
                          std::span(reinterpret_cast<const std::uint8_t*>(data.data()), data.size()));
    ASSERT_TRUE(mac.has_value());
    const std::uint8_t expected[32] = {0x5b, 0xdc, 0xc1, 0x46, 0xbf, 0x60, 0x75, 0x4e, 0x6a, 0x04, 0x24,
                                       0x26, 0x08, 0x95, 0x75, 0xc7, 0x5a, 0x00, 0x3f, 0x08, 0x9d, 0x27,
                                       0x39, 0x83, 0x9d, 0xec, 0x58, 0xb9, 0x64, 0xec, 0x38, 0x43};
    EXPECT_TRUE(ConstantTimeEqual(*mac, expected));
}

TEST(Crypto, Sha256OfEmptyInput) {
    auto h = Sha256({});
    ASSERT_TRUE(h.has_value());
    EXPECT_EQ((*h)[0], 0xe3);
    EXPECT_EQ((*h)[31], 0x55);
}

TEST(Crypto, ConstantTimeEqual) {
    const std::uint8_t a[3] = {1, 2, 3}, b[3] = {1, 2, 4}, c[2] = {1, 2};
    EXPECT_TRUE(ConstantTimeEqual(a, a));
    EXPECT_FALSE(ConstantTimeEqual(a, b));
    EXPECT_FALSE(ConstantTimeEqual(a, c));
}

TEST(Crypto, RandomBytesAreNotRepeated) {
    std::set<std::vector<std::uint8_t>> seen;
    for (int i = 0; i < 100; ++i) {
        std::vector<std::uint8_t> v(16);
        ASSERT_TRUE(RandomBytes(v).has_value());
        EXPECT_TRUE(seen.insert(v).second);
    }
}

TEST(SessionCode, DisplayParseRoundTrip) {
    for (int i = 0; i < 50; ++i) {
        auto code = SessionCode::Generate();
        ASSERT_TRUE(code.has_value());
        const auto text = code->Display();
        EXPECT_EQ(text.size(), 29u);  // 24 chars + 5 dashes
        auto parsed = SessionCode::Parse(text);
        ASSERT_TRUE(parsed.has_value());
        EXPECT_TRUE(ConstantTimeEqual(parsed->Key(), code->Key()));
        // Case-insensitive, dashes optional, ambiguous letters tolerated.
        std::string lower;
        for (char c : text) {
            if (c != '-') lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        auto parsedLower = SessionCode::Parse(lower);
        ASSERT_TRUE(parsedLower.has_value());
        EXPECT_TRUE(ConstantTimeEqual(parsedLower->Key(), code->Key()));
    }
}

TEST(SessionCode, RejectsMalformedCodes) {
    EXPECT_FALSE(SessionCode::Parse("").has_value());
    EXPECT_FALSE(SessionCode::Parse("ABCD").has_value());
    EXPECT_FALSE(SessionCode::Parse("ABCD-ABCD-ABCD-ABCD-ABCD-ABCD-A").has_value());
    EXPECT_FALSE(SessionCode::Parse("ABCD-ABCD-ABCD-ABCD-ABCD-ABC!").has_value());
    EXPECT_FALSE(SessionCode::Parse("ABCD-ABCD-ABCD-ABCD-ABCD-ABCU").has_value());  // U is not in the alphabet
}

TEST(Handshake, ProofsDependOnCodeNoncesAndDirection) {
    auto code = *SessionCode::Generate();
    auto other = *SessionCode::Generate();
    Bytes32 hn{}, cn{};
    hn[0] = 1;
    cn[0] = 2;
    const auto client = *ClientProof(code, hn, cn);
    EXPECT_TRUE(ConstantTimeEqual(client, *ClientProof(code, hn, cn)));
    EXPECT_FALSE(ConstantTimeEqual(client, *ClientProof(other, hn, cn)));   // wrong code
    EXPECT_FALSE(ConstantTimeEqual(client, *HostProof(code, hn, cn)));      // no reflection
    Bytes32 hn2 = hn;
    hn2[5] = 9;
    EXPECT_FALSE(ConstantTimeEqual(client, *ClientProof(code, hn2, cn)));  // fresh nonce -> no replay
}

TEST(AuthGuard, LocksOutAfterMaxFailuresAndRecovers) {
    AuthGuard g(3, 10'000'000);
    EXPECT_TRUE(g.MayAttempt(0));
    g.RecordFailure(1);
    g.RecordFailure(2);
    EXPECT_TRUE(g.MayAttempt(3));
    g.RecordFailure(3);
    EXPECT_FALSE(g.MayAttempt(4));
    EXPECT_FALSE(g.MayAttempt(10'000'002));
    EXPECT_TRUE(g.MayAttempt(10'000'003));  // lockout expired
    EXPECT_EQ(g.Failures(), 0u);
}

TEST(AuthGuard, SuccessResetsFailureCount) {
    AuthGuard g(3, 1000);
    g.RecordFailure(1);
    g.RecordFailure(2);
    g.RecordSuccess();
    g.RecordFailure(3);
    EXPECT_TRUE(g.MayAttempt(4));
}
