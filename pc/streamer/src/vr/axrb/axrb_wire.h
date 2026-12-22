// The byte stream of the AXRB bridge (pc/common/rincast_axrb_bridge.h), cut into messages.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "rincast_axrb_bridge.h"

namespace rcs::axrb {

// One received message. `payload` is valid until the reader's next call.
struct Message {
    RcaxHeader header{};
    const uint8_t* payload = nullptr;

    // The message's structure. The reader only hands out payloads at least that long.
    template <typename T>
    T As() const {
        T value;
        std::memcpy(&value, payload, sizeof(value));
        return value;
    }
};

// Takes the bytes as they arrive and gives the messages out one by one, checked against the
// contract's receiver rules: messages of an unknown type are skipped; a wrong magic, another
// version, and a payload that is too long or too short end the connection.
class MessageReader {
   public:
    enum class Result { Message, NeedMore, Error };

    void Append(const void* data, size_t size);
    Result Next(Message& out);
    void Reset();

    // After Result::Error: what to answer. The reader stays in that state until Reset.
    RcaxErrorCode Error() const { return m_error; }
    const char* ErrorText() const { return m_errorText; }

   private:
    std::vector<uint8_t> m_buffer;
    size_t m_offset = 0;  // of the first byte not given out yet
    RcaxErrorCode m_error{};
    const char* m_errorText = "";
};

// Appends header and payload to `out`.
void AppendMessage(std::vector<uint8_t>& out, uint16_t type, const void* payload, uint32_t size, uint32_t sequence);

}  // namespace rcs::axrb
