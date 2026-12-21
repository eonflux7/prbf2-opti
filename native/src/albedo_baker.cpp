#include "albedo_baker.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace prnative {

namespace {

struct SrgbLuts {
    float to_lin[256];
    uint8_t to_srgb[4096];

    SrgbLuts() {
        for (int i = 0; i < 256; ++i) {
            float x = static_cast<float>(i) / 255.0f;
            to_lin[i] = std::pow(x, 2.2f);
        }
        for (int i = 0; i < 4096; ++i) {
            float x = static_cast<float>(i) / 4095.0f;
            float s = std::pow(std::clamp(x, 0.0f, 1.0f), 1.0f / 2.2f);
            to_srgb[i] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(s * 255.0f)), 0, 255));
        }
    }
};

const SrgbLuts& srgb_luts() {
    static const SrgbLuts luts;
    return luts;
}

inline void sample_bilinear_lin(
    const uint8_t* tex,
    int w,
    int h,
    float u,
    float v,
    const SrgbLuts& luts,
    float& r,
    float& g,
    float& b
) {
    // Wrap UV into [0, 1)
    u = u - std::floor(u);
    v = v - std::floor(v);
    float fx = u * static_cast<float>(w) - 0.5f;
    float fy = v * static_cast<float>(h) - 0.5f;
    int x0 = static_cast<int>(std::floor(fx));
    int y0 = static_cast<int>(std::floor(fy));
    float tx = fx - static_cast<float>(x0);
    float ty = fy - static_cast<float>(y0);

    int ix0 = ((x0 % w) + w) % w;
    int iy0 = ((y0 % h) + h) % h;
    int ix1 = (ix0 + 1) % w;
    int iy1 = (iy0 + 1) % h;

    const uint8_t* p00 = tex + (iy0 * w + ix0) * 3;
    const uint8_t* p10 = tex + (iy0 * w + ix1) * 3;
    const uint8_t* p01 = tex + (iy1 * w + ix0) * 3;
    const uint8_t* p11 = tex + (iy1 * w + ix1) * 3;

    float w00 = (1.0f - tx) * (1.0f - ty);
    float w10 = tx * (1.0f - ty);
    float w01 = (1.0f - tx) * ty;
    float w11 = tx * ty;

    r = w00 * luts.to_lin[p00[0]] + w10 * luts.to_lin[p10[0]] + w01 * luts.to_lin[p01[0]] + w11 * luts.to_lin[p11[0]];
    g = w00 * luts.to_lin[p00[1]] + w10 * luts.to_lin[p10[1]] + w01 * luts.to_lin[p01[1]] + w11 * luts.to_lin[p11[1]];
    b = w00 * luts.to_lin[p00[2]] + w10 * luts.to_lin[p10[2]] + w01 * luts.to_lin[p01[2]] + w11 * luts.to_lin[p11[2]];
}

inline float edge_fn(float ax, float ay, float bx, float by, float cx, float cy) {
    return (cx - ax) * (by - ay) - (cy - ay) * (bx - ax);
}

}  // namespace

size_t rasterize_uv4_albedo(
    py::array_t<uint8_t, py::array::c_style> out_rgb,
    py::array_t<uint8_t, py::array::c_style> out_mask,
    const py::bytes& vbytes,
    size_t vstride,
    size_t uv4_off,
    size_t uv0_off,
    int uv1_off,
    int uv2_off,
    const py::array_t<uint32_t, py::array::c_style | py::array::forcecast>& indices,
    const py::bytes& base_rgb,
    int base_w,
    int base_h,
    const py::bytes& detail_rgb,
    int detail_w,
    int detail_h,
    const py::bytes& dirt_rgb,
    int dirt_w,
    int dirt_h
) {
    auto rgb_buf = out_rgb.request();
    auto msk_buf = out_mask.request();
    if (rgb_buf.ndim != 3 || rgb_buf.shape[2] != 3 || msk_buf.ndim != 2) {
        throw std::invalid_argument("out_rgb must be (H,W,3) and out_mask must be (H,W)");
    }
    const int H = static_cast<int>(rgb_buf.shape[0]);
    const int W = static_cast<int>(rgb_buf.shape[1]);
    if (msk_buf.shape[0] != H || msk_buf.shape[1] != W) {
        throw std::invalid_argument("out_rgb and out_mask dimensions must match");
    }
    if (vstride == 0 || uv4_off + 8 > vstride || uv0_off + 8 > vstride) {
        throw std::invalid_argument("Invalid vertex stride or UV offsets");
    }

    char* v_raw = nullptr;
    py::ssize_t v_len = 0;
    if (PYBIND11_BYTES_AS_STRING_AND_SIZE(vbytes.ptr(), &v_raw, &v_len) != 0) {
        throw std::runtime_error("Failed to read vbytes");
    }
    const auto* vptr = reinterpret_cast<const uint8_t*>(v_raw);
    const size_t vnum = static_cast<size_t>(v_len) / vstride;

    char* b_raw = nullptr;
    py::ssize_t b_len = 0;
    PYBIND11_BYTES_AS_STRING_AND_SIZE(base_rgb.ptr(), &b_raw, &b_len);
    const auto* base_ptr = reinterpret_cast<const uint8_t*>(b_raw);
    const bool has_base = (base_w > 0 && base_h > 0 && b_len >= static_cast<py::ssize_t>(base_w) * base_h * 3);
    if (!has_base) return 0;

    char* d_raw = nullptr;
    py::ssize_t d_len = 0;
    PYBIND11_BYTES_AS_STRING_AND_SIZE(detail_rgb.ptr(), &d_raw, &d_len);
    const auto* detail_ptr = reinterpret_cast<const uint8_t*>(d_raw);
    const bool has_detail = (
        uv1_off >= 0 && static_cast<size_t>(uv1_off) + 8 <= vstride
        && detail_w > 0 && detail_h > 0
        && d_len >= static_cast<py::ssize_t>(detail_w) * detail_h * 3
    );

    char* r_raw = nullptr;
    py::ssize_t r_len = 0;
    PYBIND11_BYTES_AS_STRING_AND_SIZE(dirt_rgb.ptr(), &r_raw, &r_len);
    const auto* dirt_ptr = reinterpret_cast<const uint8_t*>(r_raw);
    const bool has_dirt = (
        uv2_off >= 0 && static_cast<size_t>(uv2_off) + 8 <= vstride
        && dirt_w > 0 && dirt_h > 0
        && r_len >= static_cast<py::ssize_t>(dirt_w) * dirt_h * 3
    );

    auto idx_buf = indices.request();
    const size_t inum = static_cast<size_t>(idx_buf.size);
    const auto* idx_ptr = static_cast<const uint32_t*>(idx_buf.ptr);
    const size_t tri_cnt = inum / 3;

    auto* dst_rgb = static_cast<uint8_t*>(rgb_buf.ptr);
    auto* dst_msk = static_cast<uint8_t*>(msk_buf.ptr);
    const auto& luts = srgb_luts();

    size_t written = 0;

    auto read_uv = [&](uint32_t vi, size_t off, float& u, float& v) {
        const uint8_t* p = vptr + vi * vstride + off;
        std::memcpy(&u, p, 4);
        std::memcpy(&v, p + 4, 4);
        if (!std::isfinite(u)) u = 0.0f;
        if (!std::isfinite(v)) v = 0.0f;
    };

    for (size_t t = 0; t < tri_cnt; ++t) {
        uint32_t i0 = idx_ptr[3 * t];
        uint32_t i1 = idx_ptr[3 * t + 1];
        uint32_t i2 = idx_ptr[3 * t + 2];
        if (i0 >= vnum || i1 >= vnum || i2 >= vnum) continue;

        float u4_0, v4_0, u4_1, v4_1, u4_2, v4_2;
        read_uv(i0, uv4_off, u4_0, v4_0);
        read_uv(i1, uv4_off, u4_1, v4_1);
        read_uv(i2, uv4_off, u4_2, v4_2);

        float x0 = u4_0 * static_cast<float>(W);
        float y0 = v4_0 * static_cast<float>(H);
        float x1 = u4_1 * static_cast<float>(W);
        float y1 = v4_1 * static_cast<float>(H);
        float x2 = u4_2 * static_cast<float>(W);
        float y2 = v4_2 * static_cast<float>(H);

        float area = edge_fn(x0, y0, x1, y1, x2, y2);
        if (std::fabs(area) < 1e-6f) continue;

        float u0_0, v0_0, u0_1, v0_1, u0_2, v0_2;
        read_uv(i0, uv0_off, u0_0, v0_0);
        read_uv(i1, uv0_off, u0_1, v0_1);
        read_uv(i2, uv0_off, u0_2, v0_2);

        float u1_0 = 0, v1_0 = 0, u1_1 = 0, v1_1 = 0, u1_2 = 0, v1_2 = 0;
        if (has_detail) {
            read_uv(i0, static_cast<size_t>(uv1_off), u1_0, v1_0);
            read_uv(i1, static_cast<size_t>(uv1_off), u1_1, v1_1);
            read_uv(i2, static_cast<size_t>(uv1_off), u1_2, v1_2);
        }

        float u2_0 = 0, v2_0 = 0, u2_1 = 0, v2_1 = 0, u2_2 = 0, v2_2 = 0;
        if (has_dirt) {
            read_uv(i0, static_cast<size_t>(uv2_off), u2_0, v2_0);
            read_uv(i1, static_cast<size_t>(uv2_off), u2_1, v2_1);
            read_uv(i2, static_cast<size_t>(uv2_off), u2_2, v2_2);
        }

        int min_x = std::max(0, static_cast<int>(std::floor(std::min({x0, x1, x2}))));
        int max_x = std::min(W - 1, static_cast<int>(std::ceil(std::max({x0, x1, x2}))));
        int min_y = std::max(0, static_cast<int>(std::floor(std::min({y0, y1, y2}))));
        int max_y = std::min(H - 1, static_cast<int>(std::ceil(std::max({y0, y1, y2}))));

        float inv_area = 1.0f / area;
        for (int py_i = min_y; py_i <= max_y; ++py_i) {
            float cy = static_cast<float>(py_i) + 0.5f;
            for (int px_i = min_x; px_i <= max_x; ++px_i) {
                float cx = static_cast<float>(px_i) + 0.5f;
                float w0 = edge_fn(x1, y1, x2, y2, cx, cy) * inv_area;
                float w1 = edge_fn(x2, y2, x0, y0, cx, cy) * inv_area;
                float w2 = 1.0f - w0 - w1;
                if (w0 < -1e-4f || w1 < -1e-4f || w2 < -1e-4f) continue;

                float u0 = w0 * u0_0 + w1 * u0_1 + w2 * u0_2;
                float v0 = w0 * v0_0 + w1 * v0_1 + w2 * v0_2;
                float r, g, b;
                sample_bilinear_lin(base_ptr, base_w, base_h, u0, v0, luts, r, g, b);

                if (has_detail) {
                    float u1 = w0 * u1_0 + w1 * u1_1 + w2 * u1_2;
                    float v1 = w0 * v1_0 + w1 * v1_1 + w2 * v1_2;
                    float dr, dg, db;
                    sample_bilinear_lin(detail_ptr, detail_w, detail_h, u1, v1, luts, dr, dg, db);
                    r *= dr;
                    g *= dg;
                    b *= db;
                }

                if (has_dirt) {
                    float u2 = w0 * u2_0 + w1 * u2_1 + w2 * u2_2;
                    float v2 = w0 * v2_0 + w1 * v2_1 + w2 * v2_2;
                    float rr, rg, rb;
                    sample_bilinear_lin(dirt_ptr, dirt_w, dirt_h, u2, v2, luts, rr, rg, rb);
                    r *= rr;
                    g *= rg;
                    b *= rb;
                }

                int ir = std::clamp(static_cast<int>(r * 4095.0f + 0.5f), 0, 4095);
                int ig = std::clamp(static_cast<int>(g * 4095.0f + 0.5f), 0, 4095);
                int ib = std::clamp(static_cast<int>(b * 4095.0f + 0.5f), 0, 4095);

                size_t pix = static_cast<size_t>(py_i) * W + px_i;
                dst_rgb[pix * 3 + 0] = luts.to_srgb[ir];
                dst_rgb[pix * 3 + 1] = luts.to_srgb[ig];
                dst_rgb[pix * 3 + 2] = luts.to_srgb[ib];
                dst_msk[pix] = 1;
                ++written;
            }
        }
    }

    return written;
}

void dilate_rgb_gutter(
    py::array_t<uint8_t, py::array::c_style> rgb,
    py::array_t<uint8_t, py::array::c_style> mask,
    int iterations
) {
    auto rgb_buf = rgb.request();
    auto msk_buf = mask.request();
    if (rgb_buf.ndim != 3 || rgb_buf.shape[2] != 3 || msk_buf.ndim != 2) {
        throw std::invalid_argument("rgb must be (H,W,3) and mask must be (H,W)");
    }
    const int H = static_cast<int>(rgb_buf.shape[0]);
    const int W = static_cast<int>(rgb_buf.shape[1]);
    auto* cur_rgb = static_cast<uint8_t*>(rgb_buf.ptr);
    auto* cur_msk = static_cast<uint8_t*>(msk_buf.ptr);

    std::vector<uint8_t> next_rgb(static_cast<size_t>(H) * W * 3);
    std::vector<uint8_t> next_msk(static_cast<size_t>(H) * W);

    static const int dx[8] = {-1, 0, 1, -1, 1, -1, 0, 1};
    static const int dy[8] = {-1, -1, -1, 0, 0, 1, 1, 1};

    for (int it = 0; it < iterations; ++it) {
        std::memcpy(next_rgb.data(), cur_rgb, next_rgb.size());
        std::memcpy(next_msk.data(), cur_msk, next_msk.size());
        bool any_filled = false;

        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                size_t idx = static_cast<size_t>(y) * W + x;
                if (cur_msk[idx]) continue;

                int sr = 0, sg = 0, sb = 0, cnt = 0;
                for (int k = 0; k < 8; ++k) {
                    int nx = x + dx[k];
                    int ny = y + dy[k];
                    if (nx < 0 || nx >= W || ny < 0 || ny >= H) continue;
                    size_t nidx = static_cast<size_t>(ny) * W + nx;
                    if (cur_msk[nidx]) {
                        sr += cur_rgb[nidx * 3 + 0];
                        sg += cur_rgb[nidx * 3 + 1];
                        sb += cur_rgb[nidx * 3 + 2];
                        ++cnt;
                    }
                }
                if (cnt > 0) {
                    next_rgb[idx * 3 + 0] = static_cast<uint8_t>(sr / cnt);
                    next_rgb[idx * 3 + 1] = static_cast<uint8_t>(sg / cnt);
                    next_rgb[idx * 3 + 2] = static_cast<uint8_t>(sb / cnt);
                    next_msk[idx] = 1;
                    any_filled = true;
                }
            }
        }

        std::memcpy(cur_rgb, next_rgb.data(), next_rgb.size());
        std::memcpy(cur_msk, next_msk.data(), next_msk.size());
        if (!any_filled) break;
    }
}

}  // namespace prnative
