#include "bsp_builder.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace prnative {

namespace {

struct BspV8Node {
    float split;
    uint32_t flags;
    uint32_t child[2];
};
static_assert(sizeof(BspV8Node) == 16, "OpenBF2 BspV8::Node must be 16 bytes");

struct TriBounds {
    float min_c[3];
    float max_c[3];
    float cen[3];
};

struct Builder {
    const std::vector<TriBounds>& tb;
    int max_leaf_faces;
    int max_depth;
    std::vector<BspV8Node> nodes;
    std::vector<uint16_t> face_indices;

    static inline float half_area(const float mn[3], const float mx[3]) {
        float dx = std::max(0.0f, mx[0] - mn[0]);
        float dy = std::max(0.0f, mx[1] - mn[1]);
        float dz = std::max(0.0f, mx[2] - mn[2]);
        return dx * dy + dy * dz + dz * dx;
    }

    bool find_best_sah_split(
        const std::vector<uint16_t>& face_list,
        const float bmin[3],
        const float bmax[3],
        int& out_axis,
        float& out_split
    ) const {
        const size_t n = face_list.size();
        float fmin[3] = {
            std::numeric_limits<float>::max(),
            std::numeric_limits<float>::max(),
            std::numeric_limits<float>::max()
        };
        float fmax[3] = {
            std::numeric_limits<float>::lowest(),
            std::numeric_limits<float>::lowest(),
            std::numeric_limits<float>::lowest()
        };
        for (uint16_t fi : face_list) {
            const auto& t = tb[fi];
            for (int a = 0; a < 3; ++a) {
                if (t.min_c[a] < fmin[a]) fmin[a] = t.min_c[a];
                if (t.max_c[a] > fmax[a]) fmax[a] = t.max_c[a];
            }
        }

        out_axis = -1;
        out_split = 0.0f;
        float best_cost = std::numeric_limits<float>::max();

        auto eval_candidate = [&](int axis, float split) {
            if (split <= bmin[axis] || split >= bmax[axis]) return;
            size_t lc = 0;
            size_t rc = 0;
            for (uint16_t fi : face_list) {
                const auto& t = tb[fi];
                if (t.min_c[axis] <= split) ++lc;
                if (t.max_c[axis] >= split) ++rc;
            }
            // Strict lossless reduction required on both sides: never drop spanning faces
            if (lc >= n || rc >= n) return;

            float lmax[3] = {bmax[0], bmax[1], bmax[2]};
            lmax[axis] = split;
            float rmin[3] = {bmin[0], bmin[1], bmin[2]};
            rmin[axis] = split;
            float cost = half_area(bmin, lmax) * static_cast<float>(lc)
                       + half_area(rmin, bmax) * static_cast<float>(rc);
            if (cost < best_cost) {
                best_cost = cost;
                out_axis = axis;
                out_split = split;
            }
        };

        // Pass 1: 16 uniform spatial bins + median centroid across all 3 axes
        constexpr int kBins = 16;
        std::vector<float> coords;
        coords.reserve(n);
        for (int a = 0; a < 3; ++a) {
            float lo = std::max(bmin[a], fmin[a]);
            float hi = std::min(bmax[a], fmax[a]);
            float span = hi - lo;
            if (span <= 1e-5f) continue;
            for (int b = 1; b < kBins; ++b) {
                float s = lo + span * (static_cast<float>(b) / static_cast<float>(kBins));
                eval_candidate(a, s);
            }
            coords.clear();
            for (uint16_t fi : face_list) coords.push_back(tb[fi].cen[a]);
            size_t mid = n / 2;
            std::nth_element(coords.begin(), coords.begin() + mid, coords.end());
            eval_candidate(a, coords[mid]);
        }

        if (out_axis >= 0) return true;

        // Pass 2: exact face min/max quantile planes across all 3 axes for tight clusters
        std::vector<float> events;
        events.reserve(n * 2);
        for (int a = 0; a < 3; ++a) {
            if (bmax[a] - bmin[a] <= 1e-6f) continue;
            events.clear();
            for (uint16_t fi : face_list) {
                events.push_back(tb[fi].min_c[a]);
                events.push_back(tb[fi].max_c[a]);
            }
            std::sort(events.begin(), events.end());
            events.erase(std::unique(events.begin(), events.end()), events.end());
            if (events.size() < 2) continue;
            size_t step = std::max<size_t>(1, events.size() / 32);
            for (size_t i = 0; i + 1 < events.size(); i += step) {
                float s = 0.5f * (events[i] + events[i + 1]);
                eval_candidate(a, s);
            }
        }
        return out_axis >= 0;
    }

    uint32_t build_node(
        const std::vector<uint16_t>& face_list,
        const float bmin[3],
        const float bmax[3],
        int depth
    ) {
        const uint32_t node_idx = static_cast<uint32_t>(nodes.size());
        nodes.push_back(BspV8Node{0.0f, 0u, {0u, 0u}});

        int axis = -1;
        float split = 0.0f;
        const bool found_split = find_best_sah_split(face_list, bmin, bmax, axis, split);

        if (!found_split) {
            if (face_list.size() > 255) {
                throw std::runtime_error(
                    "BspV8: cannot losslessly split >255 co-located spanning faces without collision loss"
                );
            }
            // Emit single-leaf node (all faces on left leaf, 0 on right leaf)
            uint32_t cnt = static_cast<uint32_t>(face_list.size());
            nodes[node_idx].split = bmax[0];
            nodes[node_idx].flags = 0u | 4u | 8u | (cnt << 16);
            nodes[node_idx].child[0] = static_cast<uint32_t>(face_indices.size());
            for (uint16_t fi : face_list) {
                face_indices.push_back(fi);
            }
            nodes[node_idx].child[1] = static_cast<uint32_t>(face_indices.size());
            return node_idx;
        }

        std::vector<uint16_t> left_faces;
        std::vector<uint16_t> right_faces;
        left_faces.reserve(face_list.size());
        right_faces.reserve(face_list.size());

        for (uint16_t fi : face_list) {
            const auto& t = tb[fi];
            if (t.min_c[axis] <= split) left_faces.push_back(fi);
            if (t.max_c[axis] >= split) right_faces.push_back(fi);
        }

        nodes[node_idx].split = split;
        uint32_t flags = static_cast<uint32_t>(axis & 3);

        auto handle_side = [&](int side, const std::vector<uint16_t>& side_faces, const float cmin[3], const float cmax[3]) {
            const bool must_split = side_faces.size() > 255;
            const bool want_split = (
                static_cast<int>(side_faces.size()) > max_leaf_faces
                && depth < max_depth
                && side_faces.size() < face_list.size()
            );
            if (must_split || want_split) {
                uint32_t child_idx = build_node(side_faces, cmin, cmax, depth + 1);
                nodes[node_idx].child[side] = child_idx;
            } else {
                // Leaf: OpenBF2 encodes faceCount in 8 bits (0..255)
                uint32_t cnt = static_cast<uint32_t>(side_faces.size());
                flags |= (cnt << (16 + 8 * side));
                flags |= (4u << side);
                nodes[node_idx].child[side] = static_cast<uint32_t>(face_indices.size());
                for (uint32_t j = 0; j < cnt; ++j) {
                    face_indices.push_back(side_faces[j]);
                }
            }
        };

        float lmin[3] = {bmin[0], bmin[1], bmin[2]};
        float lmax[3] = {bmax[0], bmax[1], bmax[2]};
        lmax[axis] = split;

        float rmin[3] = {bmin[0], bmin[1], bmin[2]};
        float rmax[3] = {bmax[0], bmax[1], bmax[2]};
        rmin[axis] = split;

        handle_side(0, left_faces, lmin, lmax);
        handle_side(1, right_faces, rmin, rmax);
        nodes[node_idx].flags = flags;
        return node_idx;
    }
};

}  // namespace

std::tuple<py::tuple, py::tuple, py::bytes, py::bytes> build_bsp_v8(
    const py::array_t<float, py::array::c_style | py::array::forcecast>& vertices,
    const py::array_t<uint16_t, py::array::c_style | py::array::forcecast>& faces,
    int max_leaf_faces,
    int max_depth
) {
    auto vbuf = vertices.request();
    auto fbuf = faces.request();
    if (vbuf.ndim != 2 || vbuf.shape[1] != 3) {
        throw std::invalid_argument("vertices must have shape (V, 3)");
    }
    if (fbuf.ndim != 2 || fbuf.shape[1] != 3) {
        throw std::invalid_argument("faces must have shape (F, 3)");
    }
    const size_t vnum = static_cast<size_t>(vbuf.shape[0]);
    const size_t fnum = static_cast<size_t>(fbuf.shape[0]);
    if (fnum > 65535) {
        throw std::invalid_argument("BspV8 supports at most 65535 faces (uint16 face indices)");
    }

    const auto* vptr = static_cast<const float*>(vbuf.ptr);
    const auto* fptr = static_cast<const uint16_t*>(fbuf.ptr);

    float bmin[3] = {
        std::numeric_limits<float>::max(),
        std::numeric_limits<float>::max(),
        std::numeric_limits<float>::max()
    };
    float bmax[3] = {
        std::numeric_limits<float>::lowest(),
        std::numeric_limits<float>::lowest(),
        std::numeric_limits<float>::lowest()
    };

    if (fnum == 0 || vnum == 0) {
        py::tuple tmin = py::make_tuple(0.0f, 0.0f, 0.0f);
        py::tuple tmax = py::make_tuple(0.0f, 0.0f, 0.0f);
        return {tmin, tmax, py::bytes("", 0), py::bytes("", 0)};
    }

    std::vector<TriBounds> tb(fnum);
    std::vector<uint16_t> all_faces(fnum);
    for (size_t f = 0; f < fnum; ++f) {
        all_faces[f] = static_cast<uint16_t>(f);
        uint16_t i0 = fptr[3 * f + 0];
        uint16_t i1 = fptr[3 * f + 1];
        uint16_t i2 = fptr[3 * f + 2];
        if (i0 >= vnum || i1 >= vnum || i2 >= vnum) {
            throw std::invalid_argument("Face vertex index out of range");
        }
        const float* p0 = vptr + i0 * 3;
        const float* p1 = vptr + i1 * 3;
        const float* p2 = vptr + i2 * 3;
        for (int a = 0; a < 3; ++a) {
            float mn = std::min({p0[a], p1[a], p2[a]});
            float mx = std::max({p0[a], p1[a], p2[a]});
            tb[f].min_c[a] = mn;
            tb[f].max_c[a] = mx;
            tb[f].cen[a] = (p0[a] + p1[a] + p2[a]) * (1.0f / 3.0f);
            if (mn < bmin[a]) bmin[a] = mn;
            if (mx > bmax[a]) bmax[a] = mx;
        }
    }

    Builder builder{tb, std::max(1, std::min(max_leaf_faces, 255)), std::max(1, max_depth), {}, {}};
    builder.nodes.reserve(std::max<size_t>(16, fnum / 2));
    builder.face_indices.reserve(fnum * 2);

    if (fnum <= static_cast<size_t>(builder.max_leaf_faces)) {
        // Single root node with all faces in left leaf, 0 in right leaf
        BspV8Node root{};
        root.split = bmax[0];
        root.flags = 0u | 4u | 8u | (static_cast<uint32_t>(fnum) << 16);
        root.child[0] = 0u;
        root.child[1] = static_cast<uint32_t>(fnum);
        builder.nodes.push_back(root);
        builder.face_indices = all_faces;
    } else {
        builder.build_node(all_faces, bmin, bmax, 0);
    }

    py::tuple tmin = py::make_tuple(bmin[0], bmin[1], bmin[2]);
    py::tuple tmax = py::make_tuple(bmax[0], bmax[1], bmax[2]);
    py::bytes nodes_bytes(
        reinterpret_cast<const char*>(builder.nodes.data()),
        builder.nodes.size() * sizeof(BspV8Node)
    );
    py::bytes idx_bytes(
        reinterpret_cast<const char*>(builder.face_indices.data()),
        builder.face_indices.size() * sizeof(uint16_t)
    );
    return {std::move(tmin), std::move(tmax), std::move(nodes_bytes), std::move(idx_bytes)};
}

py::bytes build_face_adjacency(
    const py::array_t<uint16_t, py::array::c_style | py::array::forcecast>& faces
) {
    auto fbuf = faces.request();
    if (fbuf.ndim != 2 || fbuf.shape[1] != 3) {
        throw std::invalid_argument("faces must have shape (F, 3)");
    }
    const size_t fnum = static_cast<size_t>(fbuf.shape[0]);
    const auto* fptr = static_cast<const uint16_t*>(fbuf.ptr);

    std::vector<int32_t> adj(fnum * 3, -1);
    std::unordered_map<uint32_t, std::pair<uint32_t, uint8_t>> edge_owner;
    edge_owner.reserve(fnum * 3);

    auto pack = [](uint16_t a, uint16_t b) -> uint32_t {
        if (a > b) std::swap(a, b);
        return (static_cast<uint32_t>(a) << 16) | static_cast<uint32_t>(b);
    };

    for (size_t f = 0; f < fnum; ++f) {
        uint16_t v[3] = {fptr[3 * f + 0], fptr[3 * f + 1], fptr[3 * f + 2]};
        for (uint8_t e = 0; e < 3; ++e) {
            uint16_t a = v[e];
            uint16_t b = v[(e + 1) % 3];
            uint32_t key = pack(a, b);
            auto it = edge_owner.find(key);
            if (it == edge_owner.end()) {
                edge_owner.emplace(key, std::make_pair(static_cast<uint32_t>(f), e));
            } else {
                uint32_t other_f = it->second.first;
                uint8_t other_e = it->second.second;
                if (other_f != f) {
                    adj[f * 3 + e] = static_cast<int32_t>(other_f);
                    if (adj[other_f * 3 + other_e] == -1) {
                        adj[other_f * 3 + other_e] = static_cast<int32_t>(f);
                    }
                }
            }
        }
    }

    return py::bytes(reinterpret_cast<const char*>(adj.data()), adj.size() * sizeof(int32_t));
}

}  // namespace prnative
