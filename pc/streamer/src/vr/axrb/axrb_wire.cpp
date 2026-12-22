#include "axrb_wire.h"

namespace rcs::axrb {

void MessageReader::Append(const void* data, size_t size) {
    if (m_offset) {
        m_buffer.erase(m_buffer.begin(), m_buffer.begin() + ptrdiff_t(m_offset));
        m_offset = 0;
    }
    const auto* bytes = static_cast<const uint8_t*>(data);
    m_buffer.insert(m_buffer.end(), bytes, bytes + size);
}

MessageReader::Result MessageReader::Next(Message& out) {
    if (m_error) return Result::Error;
    while (m_buffer.size() - m_offset >= sizeof(RcaxHeader)) {
        std::memcpy(&out.header, m_buffer.data() + m_offset, sizeof(RcaxHeader));
        const RcaxHeaderCheck check = rcax_check_header(&out.header);
        // Checked before the payload arrives: a bad length must not make us wait for it.
        switch (check) {
            case RCAX_HEADER_BAD_MAGIC:
                m_error = RCAX_ERROR_BAD_MESSAGE;
                m_errorText = "not an RCAX message";
                return Result::Error;
            case RCAX_HEADER_BAD_VERSION:
                m_error = RCAX_ERROR_VERSION;
                m_errorText = "another protocol version";
                return Result::Error;
            case RCAX_HEADER_TOO_LONG:
                m_error = RCAX_ERROR_BAD_MESSAGE;
                m_errorText = "payload too long";
                return Result::Error;
            case RCAX_HEADER_TOO_SHORT:
                m_error = RCAX_ERROR_BAD_MESSAGE;
                m_errorText = "payload shorter than its message";
                return Result::Error;
            default: break;
        }
        const size_t whole = sizeof(RcaxHeader) + out.header.length;
        if (m_buffer.size() - m_offset < whole) return Result::NeedMore;
        out.payload = m_buffer.data() + m_offset + sizeof(RcaxHeader);
        m_offset += whole;
        if (check == RCAX_HEADER_UNKNOWN_TYPE) continue;  // from a newer client: skip it
        return Result::Message;
    }
    return Result::NeedMore;
}

void MessageReader::Reset() {
    m_buffer.clear();
    m_offset = 0;
    m_error = {};
    m_errorText = "";
}

void AppendMessage(std::vector<uint8_t>& out, uint16_t type, const void* payload, uint32_t size, uint32_t sequence) {
    const RcaxHeader header = rcax_header(type, size, sequence);
    const auto* h = reinterpret_cast<const uint8_t*>(&header);
    out.insert(out.end(), h, h + sizeof(header));
    if (size) {
        const auto* p = static_cast<const uint8_t*>(payload);
        out.insert(out.end(), p, p + size);
    }
}

}  // namespace rcs::axrb
