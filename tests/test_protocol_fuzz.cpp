// Protocol fuzzing in the unit suite: random malformed input through every
// decoder, the committed fuzz corpus, and hand-written corner cases.  The
// properties checked are in fuzz/protocol_target.h; CI also runs the same
// target under libFuzzer.  Portable.

#include "test_framework.h"

#include "../fuzz/protocol_target.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>

using namespace lob;
using namespace lob::net;

namespace {

std::size_t iterations() {
    const char* e = std::getenv("LOB_PROTOCOL_FUZZ_ITERS");
    return e != nullptr ? static_cast<std::size_t>(std::strtoull(e, nullptr, 10)) : 20'000;
}

std::vector<unsigned char> randomBytes(std::mt19937_64& rng) {
    std::vector<unsigned char> b(rng() % 200);
    for (auto& c : b) c = static_cast<unsigned char>(rng());
    return b;
}

}  // namespace

TEST(protocol_decoders_survive_random_malformed_input) {
    std::mt19937_64   rng(20261205);
    fuzz::Coverage    cov;
    const std::size_t n = iterations();
    for (std::size_t i = 0; i < n; ++i) {
        std::vector<unsigned char> in;
        switch (i % 4) {
            case 0:  in = fuzz::randomStream(rng, true, 30); break;
            case 1:  in = fuzz::randomStream(rng, false, 30); break;
            case 2:  in = fuzz::randomPacket(rng, 30); break;
            default: in = randomBytes(rng); break;
        }
        const std::string err = fuzz::checkInput(in.data(), in.size(), cov);
        if (!err.empty()) FAIL("input " << i << ": " << err);
    }
    // The random inputs must reach every outcome and decode every message type.
    ASSERT_GT(cov.ok, n / 2);
    ASSERT_GT(cov.bad, n / 4);
    ASSERT_GT(cov.incomplete, n / 100);
    ASSERT_GT(cov.packets_ok, n / 10);
    ASSERT_GT(cov.packets_bad, n / 10);
    for (const MsgType t : {MsgType::LOGON, MsgType::NEW_ORDER, MsgType::CANCEL, MsgType::REPLACE, MsgType::ADMIN,
                            MsgType::LOGON_ACK, MsgType::LOGON_REJECTED, MsgType::ACCEPTED, MsgType::REJECTED,
                            MsgType::EXECUTED, MsgType::CANCELLED, MsgType::REPLACED, MsgType::CANCEL_REJECTED,
                            MsgType::ADMIN_ACK, MsgType::MD_TRADE, MsgType::MD_TOB, MsgType::MD_STATUS})
        if (cov.by_type[static_cast<unsigned char>(t)] == 0)
            FAIL("no message of type '" << static_cast<char>(t) << "' decoded");
}

TEST(protocol_fuzz_corpus_replays_cleanly) {
    const std::filesystem::path dir = std::filesystem::path(LOB_FUZZ_CORPUS_DIR) / "protocol";
    std::size_t                 files = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (!entry.is_regular_file()) continue;
        std::ifstream                    in(entry.path(), std::ios::binary);
        const std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const std::string                err = fuzz::checkInput(bytes.data(), bytes.size());
        if (!err.empty()) FAIL(entry.path().filename().string() << ": " << err);
        ++files;
    }
    ASSERT_GE(files, 20u);
}

TEST(protocol_stream_decoding_corner_cases) {
    unsigned char buf[kMaxMessageSize];
    ClientMessage c;
    ServerMessage s;
    std::size_t   n   = 0;
    const auto    len = encode(Cancel{7}, buf);
    ASSERT_TRUE(decodeClientMessage(buf, len, c, n) == Frame::OK);
    ASSERT_EQ(n, len);
    ASSERT_EQ(std::get<Cancel>(c).cl_ord_id, 7u);
    ASSERT_TRUE(decodeClientMessage(buf, len - 1, c, n) == Frame::INCOMPLETE);
    ASSERT_TRUE(decodeClientMessage(buf, 3, c, n) == Frame::INCOMPLETE);
    ASSERT_TRUE(decodeClientMessage(buf, 0, c, n) == Frame::INCOMPLETE);
    ASSERT_TRUE(decodeServerMessage(buf, len, s, n) == Frame::BAD);   // a client message on a server stream
    buf[3] = 1;                                                        // reserved byte
    ASSERT_TRUE(decodeClientMessage(buf, len, c, n) == Frame::BAD);
    encode(Cancel{7}, buf);
    buf[0] = static_cast<unsigned char>(len + 1);                      // length does not match the type
    ASSERT_TRUE(decodeClientMessage(buf, sizeof buf, c, n) == Frame::BAD);

    // A complete message with an invalid field is BAD, not INCOMPLETE.
    NewOrder o;
    o.symbol = Symbol("AAPL");
    o.qty    = 1;
    encode(o, buf);
    buf[kHeaderSize + 8 + 16] = 7;   // side
    ASSERT_TRUE(decodeClientMessage(buf, NewOrder::kSize, c, n) == Frame::BAD);

    // Symbols are 1-16 bytes: an all-zero symbol is BAD, in either direction.
    encode(o, buf);
    ASSERT_TRUE(decodeClientMessage(buf, NewOrder::kSize, c, n) == Frame::OK);
    std::fill(buf + kHeaderSize + 8, buf + kHeaderSize + 8 + Symbol::kMaxLength, 0);
    ASSERT_TRUE(decodeClientMessage(buf, NewOrder::kSize, c, n) == Frame::BAD);
    ASSERT_TRUE(decodeClientMessage(buf, encode(Admin{}, buf), c, n) == Frame::BAD);
    ASSERT_TRUE(decodeServerMessage(buf, encode(AdminAck{}, buf), s, n) == Frame::BAD);

    // Market data packets: the count must match and fill the datagram exactly.
    std::vector<unsigned char> pkt(kMdPacketHeader, 0);
    lob::detail::storeLE(pkt.data(), std::uint64_t{5});
    lob::detail::storeLE(pkt.data() + 8, std::uint16_t{1});
    MdTob q;
    q.symbol = Symbol("AAPL");
    pkt.insert(pkt.end(), buf, buf + encode(q, buf));
    std::vector<MdMessage> out;
    std::uint64_t          seq = 0;
    ASSERT_TRUE(decodeMdPacket(pkt.data(), pkt.size(), seq, out));
    ASSERT_EQ(seq, 5u);
    ASSERT_EQ(out.size(), 1u);
    auto bad = [&](std::vector<unsigned char> p) {
        const bool ok = decodeMdPacket(p.data(), p.size(), seq, out);
        return !ok && out.size() == 1;   // nothing appended on failure
    };
    auto trailing = pkt;
    trailing.push_back(0);
    ASSERT_TRUE(bad(trailing));
    auto miscounted = pkt;
    miscounted[8] = 2;
    ASSERT_TRUE(bad(miscounted));
    auto reserved = pkt;
    reserved[15] = 1;
    ASSERT_TRUE(bad(reserved));
    auto order = pkt;
    order.resize(kMdPacketHeader);
    order.insert(order.end(), buf, buf + encode(Cancel{1}, buf));   // an order-entry message
    ASSERT_TRUE(bad(order));
    ASSERT_TRUE(bad(std::vector<unsigned char>(kMdPacketHeader - 1, 0)));
}
