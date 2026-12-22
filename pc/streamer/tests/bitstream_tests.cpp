#include <vector>

#include "check.h"
#include "encode/bitstream.h"

using namespace rcs::bitstream;
using Bytes = std::vector<uint8_t>;

static void TestAnnexB() {
    const Bytes in = {0, 0, 0, 3, 0x65, 1, 2, 0, 0, 0, 1, 0x41};
    Bytes out;
    CHECK(AppendAnnexB(in.data(), in.size(), 4, out));
    CHECK((out == Bytes{0, 0, 0, 1, 0x65, 1, 2, 0, 0, 0, 1, 0x41}));
    const Bytes two = {0, 2, 7, 8};
    out.clear();
    CHECK(AppendAnnexB(two.data(), two.size(), 2, out));
    CHECK((out == Bytes{0, 0, 0, 1, 7, 8}));
    // A length beyond the end, and half of a length.
    const Bytes bad = {0, 0, 0, 1, 9, 0xFF, 0xFF, 0xFF, 0xFF, 1};
    out.clear();
    CHECK(!AppendAnnexB(bad.data(), bad.size(), 4, out));
    CHECK((out == Bytes{0, 0, 0, 1, 9}));
    out.clear();
    CHECK(!AppendAnnexB(bad.data(), 2, 4, out) && out.empty());
}

static void TestAv1() {
    const Bytes av1c = {0x81, 0, 0, 0, 0x0A, 2, 0xAA, 0xBB};  // a sequence header OBU with its size
    // A frame OBU without a size, as the last OBU of a sample may be.
    const Bytes frame = {0x30, 1, 2, 3};
    Bytes out;
    CHECK(AppendAv1TemporalUnit(frame.data(), frame.size(), av1c.data(), av1c.size(), true, out));
    CHECK((out == Bytes{0x12, 0, 0x0A, 2, 0xAA, 0xBB, 0x32, 3, 1, 2, 3}));
    out.clear();
    CHECK(AppendAv1TemporalUnit(frame.data(), frame.size(), av1c.data(), av1c.size(), false, out));
    CHECK((out == Bytes{0x12, 0, 0x32, 3, 1, 2, 3}));
    // The keyframe brings a delimiter and a sequence header: neither comes twice.
    const Bytes own = {0x12, 0, 0x0A, 1, 0xCC, 0x32, 1, 9};
    out.clear();
    CHECK(AppendAv1TemporalUnit(own.data(), own.size(), av1c.data(), av1c.size(), true, out));
    CHECK(out == own);
    // Sizes over 127 take two bytes; an extension byte stays.
    Bytes big = {0x34, 0x20};
    big.insert(big.end(), 200, 5);
    out.clear();
    CHECK(AppendAv1TemporalUnit(big.data(), big.size(), nullptr, 0, false, out));
    CHECK(out.size() == 2 + 4 + 200 && out[2] == 0x36 && out[3] == 0x20 && out[4] == 0xC8 && out[5] == 0x01);
    // A keyframe nobody could decode, a broken size, nothing at all.
    out.clear();
    CHECK(!AppendAv1TemporalUnit(frame.data(), frame.size(), nullptr, 0, true, out));
    const Bytes broken = {0x32, 9, 1};
    CHECK(!AppendAv1TemporalUnit(broken.data(), broken.size(), av1c.data(), av1c.size(), false, out));
    CHECK(!AppendAv1TemporalUnit(nullptr, 0, av1c.data(), av1c.size(), true, out));
    CHECK(out.empty());
}

void RunBitstreamTests() {
    TestAnnexB();
    TestAv1();
    std::printf("bitstreams done\n");
}
