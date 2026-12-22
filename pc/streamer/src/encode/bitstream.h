// From the way MP4 files (and VideoToolbox) store encoded frames to the plain streams the
// headset's decoder takes: H.264 and HEVC as Annex B, AV1 as a temporal unit of OBUs that all
// carry their size.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace rcs::bitstream {

inline void AppendNal(const uint8_t* nal, size_t size, std::vector<uint8_t>& out) {
    static constexpr uint8_t kStartCode[4] = {0, 0, 0, 1};
    out.insert(out.end(), kStartCode, kStartCode + 4);
    out.insert(out.end(), nal, nal + size);
}

// NAL units behind lengths of `lengthBytes` (1 to 4) each. False when the data doesn't add up;
// the units before the bad one are in `out`.
inline bool AppendAnnexB(const uint8_t* data, size_t size, int lengthBytes, std::vector<uint8_t>& out) {
    if (lengthBytes < 1 || lengthBytes > 4) return false;
    for (size_t at = 0; at < size;) {
        if (size - at < size_t(lengthBytes)) return false;
        size_t length = 0;
        for (int i = 0; i < lengthBytes; i++) length = length << 8 | data[at++];
        if (length > size - at) return false;
        if (length) AppendNal(data + at, length, out);
        at += length;
    }
    return true;
}

namespace detail {

enum : uint8_t { kObuSequenceHeader = 1, kObuTemporalDelimiter = 2 };

struct Obu {
    uint8_t type = 0;
    uint8_t header[2] = {};  // with the size flag set
    int headerSize = 1;
    const uint8_t* payload = nullptr;
    size_t size = 0;
};

// The OBU at `at`, which moves behind it.
inline bool NextObu(const uint8_t* data, size_t size, size_t& at, Obu& out) {
    if (at >= size || data[at] & 0x80) return false;  // the forbidden bit
    const uint8_t first = data[at++];
    out.type = first >> 3 & 15;
    out.header[0] = first | 2;
    out.headerSize = 1;
    if (first & 4) {
        if (at >= size) return false;
        out.header[1] = data[at++];
        out.headerSize = 2;
    }
    out.size = size - at;  // without a size it is the last one, up to the end
    if (first & 2) {
        uint64_t length = 0;
        for (int i = 0;; i++) {
            if (i == 8 || at >= size) return false;
            const uint8_t b = data[at++];
            length |= uint64_t(b & 0x7F) << (7 * i);
            if (!(b & 0x80)) break;
        }
        if (length > size - at) return false;
        out.size = size_t(length);
    }
    out.payload = data + at;
    at += out.size;
    return true;
}

inline void AppendObu(const Obu& obu, std::vector<uint8_t>& out) {
    out.insert(out.end(), obu.header, obu.header + obu.headerSize);
    size_t length = obu.size;
    do {
        out.push_back(uint8_t((length & 0x7F) | (length > 0x7F ? 0x80 : 0)));
        length >>= 7;
    } while (length);
    out.insert(out.end(), obu.payload, obu.payload + obu.size);
}

}  // namespace detail

// One AV1 sample as a temporal unit: a temporal delimiter, the sequence header (`av1c` is the
// file format's 'av1C' box, which holds it) when the frame is a keyframe and doesn't bring its
// own, then the sample's OBUs. False when the sample doesn't parse; nothing is appended then.
inline bool AppendAv1TemporalUnit(const uint8_t* sample, size_t size, const uint8_t* av1c, size_t av1cSize, bool keyframe,
                                  std::vector<uint8_t>& out) {
    using namespace detail;
    std::vector<uint8_t> frame, config;
    bool haveSequence = false;
    Obu obu;
    for (size_t at = 0; at < size;) {
        if (!NextObu(sample, size, at, obu)) return false;
        if (obu.type == kObuTemporalDelimiter) continue;
        haveSequence |= obu.type == kObuSequenceHeader;
        AppendObu(obu, frame);
    }
    if (frame.empty()) return false;
    if (keyframe && !haveSequence) {
        for (size_t at = 4; at < av1cSize;) {  // after the box's four bytes of flags
            if (!NextObu(av1c, av1cSize, at, obu)) return false;
            if (obu.type == kObuSequenceHeader) AppendObu(obu, config);
        }
        if (config.empty()) return false;  // no decoder could start here
    }
    out.push_back(0x12);
    out.push_back(0x00);
    out.insert(out.end(), config.begin(), config.end());
    out.insert(out.end(), frame.begin(), frame.end());
    return true;
}

}  // namespace rcs::bitstream
