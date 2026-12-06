// Authentication building blocks: SHA-256, the users file, logon credentials
// on the wire.  Portable (the gateway tests themselves are POSIX only).

#include "test_framework.h"

#include "lob/Sha256.h"
#include "lob/net/Auth.h"
#include "lob/net/Protocol.h"

#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

using namespace lob;
using namespace lob::net;

namespace {

std::string sha(std::string_view s) { return Sha256::toHex(Sha256::hash(s)); }

std::string usersLine(const std::string& name, std::string_view token, const std::string& rest) {
    return name + "," + sha(token) + "," + rest + "\n";
}

}  // namespace

// ─── SHA-256 ──────────────────────────────────────────────────────────────────

TEST(sha256_matches_fips_180_test_vectors) {
    ASSERT_EQ(sha(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    ASSERT_EQ(sha("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    // 56 bytes: the length no longer fits the first block.
    ASSERT_EQ(sha("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    ASSERT_EQ(sha("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqr"
                  "lmnopqrsmnopqrstnopqrstu"),
              "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");
    Sha256 h;
    const std::string chunk(1000, 'a');
    for (int i = 0; i < 1000; ++i) h.update(chunk);
    ASSERT_EQ(Sha256::toHex(h.finish()), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(sha256_incremental_updates_match_one_shot) {
    std::string data;
    for (int i = 0; i < 300; ++i) data.push_back(static_cast<char>('!' + i % 90));
    for (const std::size_t len : {0u, 1u, 55u, 56u, 63u, 64u, 65u, 119u, 120u, 128u, 300u}) {
        const std::string_view msg(data.data(), len);
        for (const std::size_t step : {1u, 3u, 7u, 64u, 100u}) {
            Sha256 h;
            for (std::size_t at = 0; at < len; at += step) h.update(msg.substr(at, step));
            ASSERT_EQ(Sha256::toHex(h.finish()), sha(msg));
        }
    }
}

TEST(sha256_hex_round_trip_and_comparison) {
    const auto d = Sha256::hash("token");
    ASSERT_TRUE(Sha256::fromHex(Sha256::toHex(d)) == d);
    std::string upper = Sha256::toHex(d);
    for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    ASSERT_TRUE(Sha256::fromHex(upper) == d);
    ASSERT_FALSE(Sha256::fromHex(upper.substr(1)).has_value());
    ASSERT_FALSE(Sha256::fromHex(std::string(63, '0') + "g").has_value());
    ASSERT_TRUE(Sha256::equal(d, Sha256::hash("token")));
    ASSERT_FALSE(Sha256::equal(d, Sha256::hash("token2")));
}

// ─── Users file ───────────────────────────────────────────────────────────────

TEST(users_file_parses_users_and_roles) {
    const std::string text = "# username,token_sha256,participant_id,role\n"
                             "\n" +
                             usersLine("alice", "s3cret-alice", "101,trader") +
                             usersLine(" bob ", "s3cret-bob", " 101 , TRADER ") +   // same firm id
                             usersLine("ops.desk-1", "root-token", "1,admin\r");
    const auto parsed = UserDirectory::parse(text);
    ASSERT_TRUE(parsed.errors.empty());
    ASSERT_EQ(parsed.users.size(), 3u);
    ASSERT_EQ(parsed.users[1].name, "bob");
    ASSERT_EQ(parsed.users[1].participant, 101u);
    ASSERT_TRUE(parsed.users[2].role == Role::ADMIN);
    ASSERT_TRUE(parsed.users[2].token_sha256 == Sha256::hash("root-token"));
}

TEST(users_file_reports_bad_lines) {
    const std::string good = sha("x");
    const std::string text = "alice," + good + ",1\n" +                 // 1: too few fields
                             "alice," + good + ",1,trader,x\n" +        // 2: too many
                             "al ice," + good + ",1,trader\n" +         // 3: bad name
                             "this-name-is-too-long," + good + ",1,trader\n" +   // 4
                             "alice," + good.substr(1) + ",1,trader\n" +         // 5: short digest
                             "alice," + good + ",0,trader\n" +          // 6: participant 0
                             "alice," + good + ",4294967296,trader\n" + // 7: too large
                             "alice," + good + ",12x,trader\n" +        // 8: not a number
                             "alice," + good + ",1,root\n" +            // 9: bad role
                             "alice," + good + ",1,trader\n" +          // 10: ok
                             "alice," + good + ",2,admin\n";            // 11: duplicate
    const auto parsed = UserDirectory::parse(text);
    ASSERT_EQ(parsed.users.size(), 1u);
    ASSERT_EQ(parsed.errors.size(), 10u);
    for (std::size_t i = 0; i < 9; ++i) ASSERT_EQ(parsed.errors[i].line, i + 1);
    ASSERT_EQ(parsed.errors[9].line, 11u);
    ASSERT_TRUE(parsed.errors[9].message.find("duplicate") != std::string::npos);
}

TEST(users_file_parses_risk_limits) {
    const auto parsed = UserDirectory::parse(
        usersLine("alice", "t", "101,trader, max_qty=500 ,max_notional=250000.50,MAX_OPEN=20") +
        usersLine("bob", "t", "102,trader,max_open=0") + usersLine("carol", "t", "103,trader"));
    ASSERT_TRUE(parsed.errors.empty());
    const RiskOverrides& a = parsed.users[0].risk;
    ASSERT_EQ(*a.max_order_qty, 500u);
    ASSERT_EQ(*a.max_notional, 25000050);   // in price ticks
    ASSERT_EQ(*a.max_open_orders, 20u);
    ASSERT_EQ(*parsed.users[1].risk.max_open_orders, 0u);   // explicitly unlimited
    ASSERT_FALSE(parsed.users[1].risk.max_order_qty.has_value());
    ASSERT_FALSE(parsed.users[2].risk.max_notional.has_value());

    const auto bad = UserDirectory::parse(usersLine("a", "t", "1,trader,max_qty=-1") +
                                          usersLine("b", "t", "1,trader,max_notional=1.234") +
                                          usersLine("c", "t", "1,trader,max_open=4294967296") +
                                          usersLine("d", "t", "1,trader,max_orders=5") +
                                          usersLine("e", "t", "1,trader,max_qty"));
    ASSERT_EQ(bad.users.size(), 0u);
    ASSERT_EQ(bad.errors.size(), 5u);
    ASSERT_TRUE(bad.errors[3].message.find("unknown limit") != std::string::npos);
}

TEST(users_file_load_errors_name_the_file_and_line) {
    const auto path = (std::filesystem::temp_directory_path() / "lob_users_test.csv").string();
    auto load_error = [&](const std::string& text) {
        {
            std::ofstream out(path, std::ios::binary);
            out << text;
        }
        try {
            (void)UserDirectory::load(path);
        } catch (const std::runtime_error& e) {
            return std::string(e.what());
        }
        return std::string();
    };
    ASSERT_TRUE(load_error("# only a comment\n").find("no users") != std::string::npos);
    ASSERT_TRUE(load_error(usersLine("a", "t", "1,trader") + "b,zz,1,trader\n").find(":2:") != std::string::npos);
    ASSERT_EQ(load_error(usersLine("a", "t", "1,trader")), "");
    ASSERT_TRUE(load_error("").find("no users") != std::string::npos);
    std::filesystem::remove(path);
    bool threw = false;
    try {
        (void)UserDirectory::load(path);
    } catch (const std::runtime_error& e) {
        threw = std::string(e.what()).find("cannot read") != std::string::npos;
    }
    ASSERT_TRUE(threw);
}

TEST(authenticate_checks_the_token_hash) {
    const UserDirectory dir(UserDirectory::parse(usersLine("alice", "s3cret", "101,trader") +
                                                 usersLine("ops", "root", "1,admin"))
                                .users);
    ASSERT_EQ(dir.size(), 2u);
    const User* u = dir.authenticate("alice", "s3cret");
    ASSERT_TRUE(u != nullptr);
    ASSERT_EQ(u->participant, 101u);
    ASSERT_TRUE(dir.authenticate("alice", "s3cret ") == nullptr);
    ASSERT_TRUE(dir.authenticate("alice", "S3cret") == nullptr);
    ASSERT_TRUE(dir.authenticate("alice", "") == nullptr);
    ASSERT_TRUE(dir.authenticate("ALICE", "s3cret") == nullptr);   // names are case-sensitive
    ASSERT_TRUE(dir.authenticate("mallory", "s3cret") == nullptr);
    ASSERT_TRUE(dir.authenticate("ops", "root")->role == Role::ADMIN);
}

TEST(user_directory_rejects_invalid_users) {
    auto throws = [](const std::vector<User>& users) {
        try {
            const UserDirectory d(users);
        } catch (const std::invalid_argument&) {
            return true;
        }
        return false;
    };
    const User ok{"alice", Sha256::hash("t"), 1, Role::TRADER, {}};
    ASSERT_FALSE(throws({ok}));
    ASSERT_TRUE(throws({ok, ok}));
    ASSERT_TRUE(throws({User{"", Sha256::hash("t"), 1, Role::TRADER, {}}}));
    ASSERT_TRUE(throws({User{"bob", Sha256::hash("t"), 0, Role::TRADER, {}}}));
}

// ─── Credentials on the wire ──────────────────────────────────────────────────

TEST(fixed_text_accepts_only_printable_ascii) {
    FixedText<4> t;
    ASSERT_TRUE(FixedText<4>::tryParse("ab~!", t));
    ASSERT_EQ(t.view(), "ab~!");
    ASSERT_TRUE(FixedText<4>::tryParse("", t));
    ASSERT_TRUE(t.empty());
    ASSERT_FALSE(FixedText<4>::tryParse("abcde", t));      // too long
    ASSERT_FALSE(FixedText<4>::tryParse("a b", t));        // space
    ASSERT_FALSE(FixedText<4>::tryParse("a\tb", t));       // control character
    ASSERT_FALSE(FixedText<4>::tryParse("\xC3\xA9", t));   // non-ASCII
    bool threw = false;
    try {
        (void)Logon::credentials("alice", std::string(33, 'x'));
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    ASSERT_TRUE(threw);
}

TEST(logon_and_admin_messages_round_trip) {
    unsigned char buf[kMaxMessageSize];
    Logon l = Logon::credentials("alice", std::string(32, 'k'));
    l.owner = 9;
    ASSERT_EQ(encode(l, buf), Logon::kSize);
    ASSERT_TRUE(Logon::kSize <= kMaxMessageSize);
    Logon back;
    ASSERT_TRUE(decode(buf, Logon::kSize, back));
    ASSERT_EQ(back.user.view(), "alice");
    ASSERT_EQ(back.token.view(), std::string(32, 'k'));
    ASSERT_EQ(back.owner, 9u);

    // Text fields must be canonical: no byte after the terminating zero, and
    // printable characters only.
    encode(l, buf);
    buf[kHeaderSize + 10] = 'x';   // after "alice\0"
    ASSERT_FALSE(decode(buf, Logon::kSize, back));
    encode(l, buf);
    buf[kHeaderSize + 1] = ' ';
    ASSERT_FALSE(decode(buf, Logon::kSize, back));

    AdminAck a{Symbol("AAPL"), AdminAction::RESUME, RejectReason::NOT_AUTHORIZED, TradingStatus::HALTED};
    ASSERT_EQ(encode(a, buf), AdminAck::kSize);
    AdminAck a2;
    ASSERT_TRUE(decode(buf, AdminAck::kSize, a2));
    ASSERT_TRUE(a2.action == AdminAction::RESUME);
    ASSERT_TRUE(a2.reason == RejectReason::NOT_AUTHORIZED);
    ASSERT_TRUE(a2.status == TradingStatus::HALTED);
    buf[kHeaderSize + 16] = 'X';   // unknown action
    ASSERT_FALSE(decode(buf, AdminAck::kSize, a2));

    ASSERT_EQ(encode(LogonRejected{LogonRejectReason::TIMEOUT}, buf), LogonRejected::kSize);
    LogonRejected r;
    ASSERT_TRUE(decode(buf, LogonRejected::kSize, r));
    ASSERT_TRUE(r.reason == LogonRejectReason::TIMEOUT);
    buf[kHeaderSize] = 'Q';
    ASSERT_FALSE(decode(buf, LogonRejected::kSize, r));
    ASSERT_EQ(encode(Admin{Symbol("MSFT"), AdminAction::HALT}, buf), Admin::kSize);
    ASSERT_EQ(messageSize(MsgType::ADMIN), Admin::kSize);
}
