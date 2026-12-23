// The part of each eye's picture that the headset's lenses can't show. SteamVR publishes its shape, and most games leave it
// black. Per row: how far in from the left and from the right it reaches.
#pragma once
#include <algorithm>
#include <utility>
#include <vector>

namespace pox {

struct LensMask {
    static constexpr int kRows = 512;
    std::vector<float> reach;  // left and right edge of what's visible, 0 to 1, for each row from the top; empty: not known
    bool operator==(const LensMask&) const = default;
};

// From SteamVR's hidden area mesh: triangles (x, y per corner, 0 to 1, y up from the bottom: checked
// against an Index's pictures) that together cover what can't be seen.
inline LensMask LensMaskFrom(const float* corners, size_t triangles) {
    LensMask mask;
    if (!corners || !triangles) return mask;
    mask.reach.resize(2 * LensMask::kRows);
    std::vector<std::pair<float, float>> spans;
    for (int row = 0; row < LensMask::kRows; ++row) {
        const float y = 1 - (row + 0.5f) / LensMask::kRows;
        spans.clear();
        for (size_t t = 0; t < triangles; ++t) {
            const float* p = corners + 6 * t;
            float from = 2, to = -1;  // where this row crosses the triangle
            for (int k = 0; k < 3; ++k) {
                const float *a = p + 2 * k, *b = p + 2 * ((k + 1) % 3);
                if ((a[1] <= y) == (b[1] <= y)) continue;
                const float x = a[0] + (b[0] - a[0]) * (y - a[1]) / (b[1] - a[1]);
                from = std::min(from, x);
                to = std::max(to, x);
            }
            if (to > from) spans.push_back({from, to});
        }
        std::sort(spans.begin(), spans.end());
        constexpr float kGap = 0.002f;  // between triangles that share an edge
        float left = 0, right = 1;
        for (const auto& [from, to] : spans)
            if (from <= left + kGap) left = std::max(left, to);
        std::sort(spans.begin(), spans.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        for (const auto& [from, to] : spans)
            if (to >= right - kGap) right = std::min(right, from);
        mask.reach[2 * row] = left;
        mask.reach[2 * row + 1] = right;
    }
    return mask;
}

}  // namespace pox
