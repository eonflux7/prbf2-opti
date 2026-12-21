#include "dxt_ops.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "rgbcx.h"

namespace prnative {

void init_dxt() {
    rgbcx::init(rgbcx::bc1_approx_mode::cBC1Ideal);
}

py::bytes encode_dxt1_mip(
    const py::buffer& rgb24,
    int width,
    int height,
    int level,
    bool allow_3color
) {
    if (width <= 0 || height <= 0) {
        throw std::invalid_argument("width and height must be positive");
    }
    const py::buffer_info info = rgb24.request();
    const size_t expected = static_cast<size_t>(width) * static_cast<size_t>(height) * 3;
    if (static_cast<size_t>(info.size * info.itemsize) < expected) {
        throw std::invalid_argument("rgb24 buffer too small for width*height*3");
    }
    const auto* src = static_cast<const uint8_t*>(info.ptr);

    const int bw = std::max(1, (width + 3) / 4);
    const int bh = std::max(1, (height + 3) / 4);
    const uint32_t clamped_level = static_cast<uint32_t>(
        std::clamp(level, static_cast<int>(rgbcx::MIN_LEVEL), static_cast<int>(rgbcx::MAX_LEVEL))
    );

    std::vector<uint8_t> out(static_cast<size_t>(bw) * static_cast<size_t>(bh) * 8);
    uint8_t block_rgba[64];

    for (int by = 0; by < bh; ++by) {
        const int py0 = by * 4;
        for (int bx = 0; bx < bw; ++bx) {
            const int px0 = bx * 4;
            for (int ly = 0; ly < 4; ++ly) {
                const int py = std::min(height - 1, py0 + ly);
                const uint8_t* row = src + static_cast<size_t>(py) * static_cast<size_t>(width) * 3;
                for (int lx = 0; lx < 4; ++lx) {
                    const int px = std::min(width - 1, px0 + lx);
                    const uint8_t* p = row + static_cast<size_t>(px) * 3;
                    uint8_t* d = block_rgba + (ly * 4 + lx) * 4;
                    d[0] = p[0];
                    d[1] = p[1];
                    d[2] = p[2];
                    d[3] = 255;
                }
            }
            uint8_t* dst = out.data() + (static_cast<size_t>(by) * bw + bx) * 8;
            // Never use transparent black selector for opaque DXT1 lightmaps/albedo
            rgbcx::encode_bc1(clamped_level, dst, block_rgba, allow_3color, false);
        }
    }

    return py::bytes(reinterpret_cast<const char*>(out.data()), out.size());
}

py::bytes decode_dxt1_mip(
    const py::buffer& dxt1_blocks,
    int width,
    int height
) {
    if (width <= 0 || height <= 0) {
        throw std::invalid_argument("width and height must be positive");
    }
    const int bw = std::max(1, (width + 3) / 4);
    const int bh = std::max(1, (height + 3) / 4);
    const size_t expected = static_cast<size_t>(bw) * static_cast<size_t>(bh) * 8;

    const py::buffer_info info = dxt1_blocks.request();
    if (static_cast<size_t>(info.size * info.itemsize) < expected) {
        throw std::invalid_argument("dxt1_blocks buffer too small");
    }
    const auto* src = static_cast<const uint8_t*>(info.ptr);

    std::vector<uint8_t> out(static_cast<size_t>(width) * static_cast<size_t>(height) * 3);
    uint8_t block_rgba[64];

    for (int by = 0; by < bh; ++by) {
        const int py0 = by * 4;
        for (int bx = 0; bx < bw; ++bx) {
            const int px0 = bx * 4;
            const uint8_t* blk = src + (static_cast<size_t>(by) * bw + bx) * 8;
            rgbcx::unpack_bc1(blk, block_rgba, false, rgbcx::bc1_approx_mode::cBC1Ideal);

            for (int ly = 0; ly < 4; ++ly) {
                const int py = py0 + ly;
                if (py >= height) break;
                uint8_t* row = out.data() + static_cast<size_t>(py) * static_cast<size_t>(width) * 3;
                for (int lx = 0; lx < 4; ++lx) {
                    const int px = px0 + lx;
                    if (px >= width) break;
                    const uint8_t* s = block_rgba + (ly * 4 + lx) * 4;
                    uint8_t* d = row + static_cast<size_t>(px) * 3;
                    d[0] = s[0];
                    d[1] = s[1];
                    d[2] = s[2];
                }
            }
        }
    }

    return py::bytes(reinterpret_cast<const char*>(out.data()), out.size());
}

std::tuple<py::bytes, int, int> downsample_rgb_2x(
    const py::buffer& rgb24,
    int width,
    int height
) {
    if (width <= 0 || height <= 0) {
        throw std::invalid_argument("width and height must be positive");
    }
    const py::buffer_info info = rgb24.request();
    const size_t expected = static_cast<size_t>(width) * static_cast<size_t>(height) * 3;
    if (static_cast<size_t>(info.size * info.itemsize) < expected) {
        throw std::invalid_argument("rgb24 buffer too small");
    }
    const auto* src = static_cast<const uint8_t*>(info.ptr);

    const int nw = std::max(1, width / 2);
    const int nh = std::max(1, height / 2);
    std::vector<uint8_t> out(static_cast<size_t>(nw) * static_cast<size_t>(nh) * 3);

    for (int y = 0; y < nh; ++y) {
        const int y0 = std::min(height - 1, y * 2);
        const int y1 = std::min(height - 1, y * 2 + 1);
        const uint8_t* r0 = src + static_cast<size_t>(y0) * static_cast<size_t>(width) * 3;
        const uint8_t* r1 = src + static_cast<size_t>(y1) * static_cast<size_t>(width) * 3;
        uint8_t* dst = out.data() + static_cast<size_t>(y) * static_cast<size_t>(nw) * 3;

        for (int x = 0; x < nw; ++x) {
            const size_t x0 = static_cast<size_t>(std::min(width - 1, x * 2)) * 3;
            const size_t x1 = static_cast<size_t>(std::min(width - 1, x * 2 + 1)) * 3;
            uint8_t* d = dst + static_cast<size_t>(x) * 3;
            d[0] = static_cast<uint8_t>((r0[x0] + r0[x1] + r1[x0] + r1[x1] + 2) >> 2);
            d[1] = static_cast<uint8_t>((r0[x0 + 1] + r0[x1 + 1] + r1[x0 + 1] + r1[x1 + 1] + 2) >> 2);
            d[2] = static_cast<uint8_t>((r0[x0 + 2] + r0[x1 + 2] + r1[x0 + 2] + r1[x1 + 2] + 2) >> 2);
        }
    }

    return {py::bytes(reinterpret_cast<const char*>(out.data()), out.size()), nw, nh};
}

py::bytes extract_dxt5_rgb_as_dxt1(
    const py::buffer& dxt5_mip
) {
    const py::buffer_info info = dxt5_mip.request();
    const size_t byte_len = static_cast<size_t>(info.size * info.itemsize);
    const size_t n_blocks = byte_len / 16;
    const auto* src = static_cast<const uint8_t*>(info.ptr);

    std::vector<uint8_t> out(n_blocks * 8);
    for (size_t i = 0; i < n_blocks; ++i) {
        const uint8_t* s = src + i * 16 + 8;
        uint8_t* d = out.data() + i * 8;
        uint16_t c0 = 0, c1 = 0;
        uint32_t bits = 0;
        std::memcpy(&c0, s, 2);
        std::memcpy(&c1, s + 2, 2);
        std::memcpy(&bits, s + 4, 4);
        if (c0 > c1) {
            std::memcpy(d, s, 8);
        } else if (c0 < c1) {
            std::memcpy(d, &c1, 2);
            std::memcpy(d + 2, &c0, 2);
            const uint32_t flipped = bits ^ 0x55555555u;
            std::memcpy(d + 4, &flipped, 4);
        } else {
            const uint32_t zero = 0;
            std::memcpy(d, &c0, 2);
            std::memcpy(d + 2, &c1, 2);
            std::memcpy(d + 4, &zero, 4);
        }
    }
    return py::bytes(reinterpret_cast<const char*>(out.data()), out.size());
}

}  // namespace prnative
