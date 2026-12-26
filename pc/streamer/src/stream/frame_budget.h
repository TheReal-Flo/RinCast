// How much of the bitrate a VR frame may use, against an even share for every refresh of the
// display. The encoder budgets bitrate / refresh rate a frame, so a game that draws 45 frames a
// second on a 90 Hz display would leave half its bitrate unused.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace rcs {

class FrameBudget {
   public:
    // More would only make the frame take longer to arrive and decode.
    static constexpr float kMost = 1.5f;

    // submitNs: when the game finished the frame. Returns 1 to kMost: the refreshes a frame took
    // over the last four, so that over time no more than the bitrate is used.
    float Next(int64_t submitNs, float fps) {
        const double refreshes = m_last && submitNs > m_last ? double(submitNs - m_last) * fps / 1e9 : 1;
        m_last = submitNs;
        m_took[m_count++ % 4] = std::clamp(refreshes, 0.0, 2.0);
        if (m_count < 4) return 1;
        // Back at the display's rate: at once, or its frames would pile up.
        if (m_took[(m_count - 1) % 4] < 1.15 && m_took[(m_count - 2) % 4] < 1.15) return 1;
        const double mean = (m_took[0] + m_took[1] + m_took[2] + m_took[3]) / 4;
        // In steps, so the encoder isn't set anew for every bit of jitter.
        return std::clamp(float(std::floor(mean * 4 + 0.2) / 4), 1.f, kMost);
    }

   private:
    int64_t m_last = 0;
    uint32_t m_count = 0;
    double m_took[4] = {1, 1, 1, 1};
};

}  // namespace rcs
