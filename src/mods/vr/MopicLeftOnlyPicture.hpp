#pragma once

#include <array>
#include <cstdint>
#include <span>

// Mopic: a picture only the left eye has. With the Native Stereo Fix the right eye is a render of its own, so what the
// game draws straight into its main target reaches the left eye only: a full-screen movie over a world that is not drawn
// left the right eye black for minutes. The pictures themselves tell: every sampled pixel of the right eye is black
// while the left eye is lit. The left eye then goes into both halves (MopicNativeSubmitD3D12.cpp), a flat movie as on a
// screen.

namespace uevr::left_only_picture {

inline constexpr uint32_t GRID = 12;
inline constexpr uint32_t SAMPLES = GRID * GRID;
inline constexpr uint8_t BLACK = 2; // of 255
inline constexpr uint8_t LIT = 8; // low: a movie that fades in shows dimly in one eye until it is noticed
inline constexpr uint32_t MIN_LIT = 3;
inline constexpr uint32_t START_LOOKS = 2;
inline constexpr uint32_t END_LOOKS = 24; // about 1.6 s at 60 fps

// The brightest colour channel (0-255) of each sample of one eye.
using Eye = std::array<uint8_t, SAMPLES>;

inline constexpr uint32_t sample_position(uint32_t index, uint32_t size) {
    return (2 * index + 1) * size / (2 * GRID);
}

class Decision {
public:
    // One look at a pair; returns whether only the left eye has a picture. Starts after START_LOOKS in a row, ends after
    // END_LOOKS with something in the right eye: a movie that fades out over the scene is still in the left eye only,
    // while the right one shows the scene behind it. Two black eyes (a cut, a fade) change nothing.
    constexpr bool observe(std::span<const uint8_t> left, std::span<const uint8_t> right) {
        uint32_t left_lit = 0;
        for (const auto value : left) {
            left_lit += value >= LIT ? 1 : 0;
        }
        for (const auto value : right) {
            if (value > BLACK) {
                m_looks = 0;
                if (m_left_only && ++m_right_looks >= END_LOOKS) {
                    m_left_only = false;
                }
                return m_left_only;
            }
        }
        if (left_lit < MIN_LIT) {
            return m_left_only;
        }
        m_right_looks = 0;
        if (m_looks < START_LOOKS) {
            ++m_looks;
        }
        m_left_only = m_left_only || m_looks >= START_LOOKS;
        return m_left_only;
    }

    constexpr bool left_only() const { return m_left_only; }

private:
    uint32_t m_looks{};       // in a row with the left eye only
    uint32_t m_right_looks{}; // since then with something in the right eye
    bool m_left_only{};
};

} // namespace uevr::left_only_picture
