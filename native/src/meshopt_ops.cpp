#include "meshopt_ops.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "meshoptimizer.h"

namespace prnative {

namespace {

std::vector<float> extract_positions(
    const uint8_t* vptr,
    size_t vnum,
    size_t vstride,
    size_t pos_off
) {
    if (pos_off + 12 > vstride) {
        throw std::invalid_argument("pos_off + 12 exceeds vstride");
    }
    std::vector<float> pos(vnum * 3);
    for (size_t i = 0; i < vnum; ++i) {
        std::memcpy(&pos[i * 3], vptr + i * vstride + pos_off, 12);
    }
    return pos;
}

std::vector<float> extract_attributes(
    const uint8_t* vptr,
    size_t vnum,
    size_t vstride,
    const std::vector<size_t>& attr_offsets
) {
    const size_t n_attrs = attr_offsets.size();
    for (size_t off : attr_offsets) {
        if (off + 4 > vstride) {
            throw std::invalid_argument("attribute float offset + 4 exceeds vstride");
        }
    }
    std::vector<float> attrs(vnum * n_attrs);
    for (size_t i = 0; i < vnum; ++i) {
        const uint8_t* row = vptr + i * vstride;
        float* dst = &attrs[i * n_attrs];
        for (size_t a = 0; a < n_attrs; ++a) {
            float val = 0.0f;
            std::memcpy(&val, row + attr_offsets[a], 4);
            dst[a] = std::isfinite(val) ? val : 0.0f;
        }
    }
    return attrs;
}

std::pair<py::bytes, py::array_t<uint32_t>> run_vcache_overdraw_fetch(
    const uint8_t* vptr,
    size_t vnum,
    size_t vstride,
    size_t pos_off,
    const uint32_t* idx_ptr,
    size_t inum,
    float overdraw_threshold
) {
    if (vnum == 0 || inum < 3) {
        py::bytes out_v(reinterpret_cast<const char*>(vptr), vnum * vstride);
        py::array_t<uint32_t> out_i(inum);
        if (inum > 0) {
            std::memcpy(out_i.mutable_data(), idx_ptr, inum * sizeof(uint32_t));
        }
        return {std::move(out_v), std::move(out_i)};
    }

    std::vector<uint32_t> opt_idx(inum);
    meshopt_optimizeVertexCache(opt_idx.data(), idx_ptr, inum, vnum);

    if (overdraw_threshold > 0.0f && pos_off + 12 <= vstride) {
        std::vector<float> pos = extract_positions(vptr, vnum, vstride, pos_off);
        std::vector<uint32_t> od_idx(inum);
        meshopt_optimizeOverdraw(
            od_idx.data(),
            opt_idx.data(),
            inum,
            pos.data(),
            vnum,
            sizeof(float) * 3,
            overdraw_threshold
        );
        opt_idx.swap(od_idx);
    }

    std::vector<uint8_t> out_vbuf(vnum * vstride);
    const size_t unique_verts = meshopt_optimizeVertexFetch(
        out_vbuf.data(),
        opt_idx.data(),
        inum,
        vptr,
        vnum,
        vstride
    );

    py::bytes out_v(reinterpret_cast<const char*>(out_vbuf.data()), unique_verts * vstride);
    py::array_t<uint32_t> out_i(inum);
    std::memcpy(out_i.mutable_data(), opt_idx.data(), inum * sizeof(uint32_t));
    return {std::move(out_v), std::move(out_i)};
}

}  // namespace

std::pair<py::bytes, py::array_t<uint32_t>> optimize_mesh(
    const py::bytes& vbytes,
    size_t vstride,
    size_t pos_off,
    const py::array_t<uint32_t, py::array::c_style | py::array::forcecast>& indices,
    float overdraw_threshold,
    bool dedup_vertices
) {
    if (vstride == 0) {
        throw std::invalid_argument("vstride must be > 0");
    }
    char* raw_ptr = nullptr;
    py::ssize_t raw_len = 0;
    if (PYBIND11_BYTES_AS_STRING_AND_SIZE(vbytes.ptr(), &raw_ptr, &raw_len) != 0) {
        throw std::runtime_error("Failed to access vbytes");
    }
    const size_t vnum = static_cast<size_t>(raw_len) / vstride;
    const auto idx_buf = indices.request();
    const size_t inum = static_cast<size_t>(idx_buf.size);
    const auto* idx_ptr = static_cast<const uint32_t*>(idx_buf.ptr);

    if (vnum == 0 || inum < 3) {
        return run_vcache_overdraw_fetch(
            reinterpret_cast<const uint8_t*>(raw_ptr), vnum, vstride, pos_off, idx_ptr, inum, overdraw_threshold
        );
    }

    // Filter out any out-of-range or degenerate triangles defensively
    std::vector<uint32_t> clean_idx;
    clean_idx.reserve(inum);
    const size_t tri_count = inum / 3;
    for (size_t t = 0; t < tri_count; ++t) {
        const uint32_t i0 = idx_ptr[3 * t];
        const uint32_t i1 = idx_ptr[3 * t + 1];
        const uint32_t i2 = idx_ptr[3 * t + 2];
        if (i0 < vnum && i1 < vnum && i2 < vnum && i0 != i1 && i1 != i2 && i2 != i0) {
            clean_idx.push_back(i0);
            clean_idx.push_back(i1);
            clean_idx.push_back(i2);
        }
    }
    if (clean_idx.empty()) {
        return {py::bytes("", 0), py::array_t<uint32_t>(0)};
    }

    const auto* vptr = reinterpret_cast<const uint8_t*>(raw_ptr);
    if (dedup_vertices) {
        std::vector<uint32_t> remap(vnum);
        const size_t unique_v = meshopt_generateVertexRemap(
            remap.data(), clean_idx.data(), clean_idx.size(), vptr, vnum, vstride
        );
        std::vector<uint8_t> dedup_v(unique_v * vstride);
        std::vector<uint32_t> dedup_i(clean_idx.size());
        meshopt_remapVertexBuffer(dedup_v.data(), vptr, vnum, vstride, remap.data());
        meshopt_remapIndexBuffer(dedup_i.data(), clean_idx.data(), clean_idx.size(), remap.data());
        return run_vcache_overdraw_fetch(
            dedup_v.data(), unique_v, vstride, pos_off, dedup_i.data(), dedup_i.size(), overdraw_threshold
        );
    }

    return run_vcache_overdraw_fetch(
        vptr, vnum, vstride, pos_off, clean_idx.data(), clean_idx.size(), overdraw_threshold
    );
}

std::tuple<py::bytes, py::array_t<uint32_t>, float> simplify_mesh(
    const py::bytes& vbytes,
    size_t vstride,
    size_t pos_off,
    const py::array_t<uint32_t, py::array::c_style | py::array::forcecast>& indices,
    size_t target_tris,
    float target_error,
    bool lock_border,
    const std::vector<size_t>& attr_offsets,
    const std::vector<float>& attr_weights,
    bool sloppy,
    bool optimize_after,
    float overdraw_threshold,
    bool error_clamped,
    const py::object& vertex_lock
) {
    if (vstride == 0) {
        throw std::invalid_argument("vstride must be > 0");
    }
    if (attr_offsets.size() != attr_weights.size()) {
        throw std::invalid_argument("attr_offsets and attr_weights must have equal length");
    }
    if (attr_offsets.size() > 32) {
        throw std::invalid_argument("meshoptimizer supports at most 32 attribute floats");
    }

    char* raw_ptr = nullptr;
    py::ssize_t raw_len = 0;
    if (PYBIND11_BYTES_AS_STRING_AND_SIZE(vbytes.ptr(), &raw_ptr, &raw_len) != 0) {
        throw std::runtime_error("Failed to access vbytes");
    }
    const auto* vptr = reinterpret_cast<const uint8_t*>(raw_ptr);
    const size_t vnum = static_cast<size_t>(raw_len) / vstride;
    const auto idx_buf = indices.request();
    const size_t inum = static_cast<size_t>(idx_buf.size);
    const auto* idx_ptr = static_cast<const uint32_t*>(idx_buf.ptr);

    if (vnum < 3 || inum < 3) {
        auto [ov, oi] = run_vcache_overdraw_fetch(vptr, vnum, vstride, pos_off, idx_ptr, inum, overdraw_threshold);
        return {std::move(ov), std::move(oi), 0.0f};
    }

    std::vector<uint32_t> clean_idx;
    clean_idx.reserve(inum);
    const size_t tri_count = inum / 3;
    for (size_t t = 0; t < tri_count; ++t) {
        const uint32_t i0 = idx_ptr[3 * t];
        const uint32_t i1 = idx_ptr[3 * t + 1];
        const uint32_t i2 = idx_ptr[3 * t + 2];
        if (i0 < vnum && i1 < vnum && i2 < vnum && i0 != i1 && i1 != i2 && i2 != i0) {
            clean_idx.push_back(i0);
            clean_idx.push_back(i1);
            clean_idx.push_back(i2);
        }
    }

    const size_t clean_tris = clean_idx.size() / 3;
    const size_t target_index_count = std::max<size_t>(3, target_tris * 3);
    if (clean_tris == 0 || clean_tris <= target_tris) {
        if (optimize_after) {
            auto [ov, oi] = run_vcache_overdraw_fetch(
                vptr, vnum, vstride, pos_off, clean_idx.data(), clean_idx.size(), overdraw_threshold
            );
            return {std::move(ov), std::move(oi), 0.0f};
        }
        py::array_t<uint32_t> out_i(clean_idx.size());
        if (!clean_idx.empty()) {
            std::memcpy(out_i.mutable_data(), clean_idx.data(), clean_idx.size() * sizeof(uint32_t));
        }
        return {vbytes, std::move(out_i), 0.0f};
    }

    std::vector<float> pos = extract_positions(vptr, vnum, vstride, pos_off);
    std::vector<unsigned char> lock_buf;
    const unsigned char* lock_ptr = nullptr;
    if (!vertex_lock.is_none()) {
        auto lock_arr = py::array_t<uint8_t, py::array::c_style | py::array::forcecast>::ensure(vertex_lock);
        if (!lock_arr) {
            throw std::invalid_argument("vertex_lock must be a 1D uint8 array or bytes-like");
        }
        auto linfo = lock_arr.request();
        if (static_cast<size_t>(linfo.size) != vnum) {
            throw std::invalid_argument("vertex_lock length must match vertex count");
        }
        lock_buf.resize(vnum);
        const auto* src = static_cast<const uint8_t*>(linfo.ptr);
        for (size_t i = 0; i < vnum; ++i) {
            lock_buf[i] = src[i] ? meshopt_SimplifyVertex_Lock : 0;
        }
        lock_ptr = lock_buf.data();
    }

    std::vector<uint32_t> simp_idx(clean_idx.size());
    float result_error = 0.0f;
    size_t out_inum = 0;

    if (sloppy) {
        out_inum = meshopt_simplifySloppy(
            simp_idx.data(),
            clean_idx.data(),
            clean_idx.size(),
            pos.data(),
            vnum,
            sizeof(float) * 3,
            lock_ptr,
            target_index_count,
            target_error,
            &result_error
        );
    } else {
        unsigned int options = 0;
        if (lock_border) {
            options |= meshopt_SimplifyLockBorder;
        }
        if (error_clamped) {
            options |= meshopt_SimplifyErrorClamped;
        }

        if (!attr_offsets.empty() || lock_ptr != nullptr) {
            std::vector<float> attrs;
            const float* attr_ptr = nullptr;
            const float* weight_ptr = nullptr;
            size_t attr_cnt = attr_offsets.size();
            if (attr_cnt > 0) {
                attrs = extract_attributes(vptr, vnum, vstride, attr_offsets);
                attr_ptr = attrs.data();
                weight_ptr = attr_weights.data();
            }
            out_inum = meshopt_simplifyWithAttributes(
                simp_idx.data(),
                clean_idx.data(),
                clean_idx.size(),
                pos.data(),
                vnum,
                sizeof(float) * 3,
                attr_ptr,
                attr_cnt * sizeof(float),
                weight_ptr,
                attr_cnt,
                lock_ptr,
                target_index_count,
                target_error,
                options,
                &result_error
            );
        } else {
            out_inum = meshopt_simplify(
                simp_idx.data(),
                clean_idx.data(),
                clean_idx.size(),
                pos.data(),
                vnum,
                sizeof(float) * 3,
                target_index_count,
                target_error,
                options,
                &result_error
            );
        }
    }

    if (out_inum < 3) {
        // Fallback to clean input if simplification collapsed everything
        simp_idx = clean_idx;
        out_inum = clean_idx.size();
        result_error = 0.0f;
    } else {
        simp_idx.resize(out_inum);
    }

    if (optimize_after) {
        auto [ov, oi] = run_vcache_overdraw_fetch(
            vptr, vnum, vstride, pos_off, simp_idx.data(), out_inum, overdraw_threshold
        );
        return {std::move(ov), std::move(oi), result_error};
    }

    // Compact surviving vertices even when optimize_after is false
    std::vector<uint8_t> out_vbuf(vnum * vstride);
    const size_t unique_verts = meshopt_optimizeVertexFetch(
        out_vbuf.data(), simp_idx.data(), out_inum, vptr, vnum, vstride
    );
    py::bytes out_v(reinterpret_cast<const char*>(out_vbuf.data()), unique_verts * vstride);
    py::array_t<uint32_t> out_i(out_inum);
    std::memcpy(out_i.mutable_data(), simp_idx.data(), out_inum * sizeof(uint32_t));
    return {std::move(out_v), std::move(out_i), result_error};
}

py::dict analyze_mesh(
    const py::bytes& vbytes,
    size_t vstride,
    size_t pos_off,
    const py::array_t<uint32_t, py::array::c_style | py::array::forcecast>& indices
) {
    char* raw_ptr = nullptr;
    py::ssize_t raw_len = 0;
    if (PYBIND11_BYTES_AS_STRING_AND_SIZE(vbytes.ptr(), &raw_ptr, &raw_len) != 0) {
        throw std::runtime_error("Failed to access vbytes");
    }
    const auto* vptr = reinterpret_cast<const uint8_t*>(raw_ptr);
    const size_t vnum = vstride > 0 ? (static_cast<size_t>(raw_len) / vstride) : 0;
    const auto idx_buf = indices.request();
    const size_t inum = static_cast<size_t>(idx_buf.size);
    const auto* idx_ptr = static_cast<const uint32_t*>(idx_buf.ptr);

    py::dict d;
    if (vnum == 0 || inum < 3) {
        d["acmr"] = 0.0f;
        d["atvr"] = 0.0f;
        d["overdraw"] = 0.0f;
        d["overfetch"] = 0.0f;
        d["vertices_transformed"] = 0;
        d["bytes_fetched"] = 0;
        return d;
    }

    const auto vc = meshopt_analyzeVertexCache(idx_ptr, inum, vnum, 32, 0, 0);
    const auto vf = meshopt_analyzeVertexFetch(idx_ptr, inum, vnum, vstride);
    float overdraw = 0.0f;
    if (pos_off + 12 <= vstride) {
        std::vector<float> pos = extract_positions(vptr, vnum, vstride, pos_off);
        const auto od = meshopt_analyzeOverdraw(idx_ptr, inum, pos.data(), vnum, sizeof(float) * 3);
        overdraw = od.overdraw;
    }

    d["acmr"] = vc.acmr;
    d["atvr"] = vc.atvr;
    d["overdraw"] = overdraw;
    d["overfetch"] = vf.overfetch;
    d["vertices_transformed"] = vc.vertices_transformed;
    d["bytes_fetched"] = vf.bytes_fetched;
    return d;
}

namespace {

struct QuantPos {
    int64_t x, y, z;
    bool operator==(const QuantPos& o) const { return x == o.x && y == o.y && z == o.z; }
};

struct QuantPosHash {
    size_t operator()(const QuantPos& p) const {
        uint64_t h = static_cast<uint64_t>(p.x) * 73856093ULL;
        h ^= static_cast<uint64_t>(p.y) * 19349663ULL;
        h ^= static_cast<uint64_t>(p.z) * 83492791ULL;
        return static_cast<size_t>(h ^ (h >> 33));
    }
};

inline uint64_t pack_edge(uint32_t a, uint32_t b) {
    if (a > b) std::swap(a, b);
    return (static_cast<uint64_t>(a) << 32) | static_cast<uint64_t>(b);
}

}  // namespace

std::vector<py::array_t<uint8_t>> compute_lod_vertex_locks(
    const std::vector<std::pair<py::bytes, py::array_t<uint32_t, py::array::c_style | py::array::forcecast>>>& mat_meshes,
    size_t vstride,
    size_t pos_off,
    float seam_corner_cos
) {
    if (vstride == 0 || pos_off + 12 > vstride) {
        throw std::invalid_argument("Invalid vstride/pos_off for compute_lod_vertex_locks");
    }

    const size_t n_mats = mat_meshes.size();
    std::unordered_map<QuantPos, uint32_t, QuantPosHash> pos_to_id;
    std::vector<std::array<float, 3>> id_to_pos;

    std::vector<std::vector<uint32_t>> mat_v_to_pid(n_mats);
    std::unordered_map<uint64_t, uint32_t> global_edge_counts;
    std::vector<std::unordered_map<uint64_t, uint32_t>> mat_edge_counts(n_mats);

    for (size_t m = 0; m < n_mats; ++m) {
        char* raw_ptr = nullptr;
        py::ssize_t raw_len = 0;
        if (PYBIND11_BYTES_AS_STRING_AND_SIZE(mat_meshes[m].first.ptr(), &raw_ptr, &raw_len) != 0) {
            throw std::runtime_error("Failed to access vbytes");
        }
        const auto* vptr = reinterpret_cast<const uint8_t*>(raw_ptr);
        const size_t vnum = static_cast<size_t>(raw_len) / vstride;
        auto& v2p = mat_v_to_pid[m];
        v2p.resize(vnum);

        for (size_t i = 0; i < vnum; ++i) {
            float xyz[3];
            std::memcpy(xyz, vptr + i * vstride + pos_off, 12);
            QuantPos qp{
                static_cast<int64_t>(std::llround(xyz[0] * 1000.0)),
                static_cast<int64_t>(std::llround(xyz[1] * 1000.0)),
                static_cast<int64_t>(std::llround(xyz[2] * 1000.0))
            };
            auto it = pos_to_id.find(qp);
            if (it == pos_to_id.end()) {
                uint32_t pid = static_cast<uint32_t>(id_to_pos.size());
                pos_to_id.emplace(qp, pid);
                id_to_pos.push_back({xyz[0], xyz[1], xyz[2]});
                v2p[i] = pid;
            } else {
                v2p[i] = it->second;
            }
        }

        const auto idx_buf = mat_meshes[m].second.request();
        const size_t inum = static_cast<size_t>(idx_buf.size);
        const auto* idx_ptr = static_cast<const uint32_t*>(idx_buf.ptr);
        const size_t tri_cnt = inum / 3;
        auto& me = mat_edge_counts[m];
        me.reserve(tri_cnt * 2);

        for (size_t t = 0; t < tri_cnt; ++t) {
            uint32_t i0 = idx_ptr[3 * t];
            uint32_t i1 = idx_ptr[3 * t + 1];
            uint32_t i2 = idx_ptr[3 * t + 2];
            if (i0 >= vnum || i1 >= vnum || i2 >= vnum) continue;
            uint32_t p0 = v2p[i0], p1 = v2p[i1], p2 = v2p[i2];
            if (p0 == p1 || p1 == p2 || p2 == p0) continue;
            uint64_t e0 = pack_edge(p0, p1);
            uint64_t e1 = pack_edge(p1, p2);
            uint64_t e2 = pack_edge(p2, p0);
            global_edge_counts[e0]++;
            global_edge_counts[e1]++;
            global_edge_counts[e2]++;
            me[e0]++;
            me[e1]++;
            me[e2]++;
        }
    }

    // 1. Mark every pos_id on a true whole-LOD open boundary (global_edge_count == 1)
    std::vector<uint8_t> global_open_pid(id_to_pos.size(), 0);
    for (const auto& kv : global_edge_counts) {
        if (kv.second == 1) {
            uint32_t a = static_cast<uint32_t>(kv.first >> 32);
            uint32_t b = static_cast<uint32_t>(kv.first & 0xFFFFFFFFULL);
            global_open_pid[a] = 1;
            global_open_pid[b] = 1;
        }
    }

    // 2. For each material, lock true open boundaries + non-collinear material-seam corners
    std::vector<py::array_t<uint8_t>> results;
    results.reserve(n_mats);

    for (size_t m = 0; m < n_mats; ++m) {
        const auto& v2p = mat_v_to_pid[m];
        const size_t vnum = v2p.size();
        py::array_t<uint8_t> lock_arr(vnum);
        uint8_t* lptr = lock_arr.mutable_data();
        std::memset(lptr, 0, vnum);

        // Collect seam adjacency (edges that are open in this material but closed globally)
        std::unordered_map<uint32_t, std::vector<uint32_t>> seam_adj;
        for (const auto& kv : mat_edge_counts[m]) {
            if (kv.second == 1) {
                auto git = global_edge_counts.find(kv.first);
                if (git != global_edge_counts.end() && git->second >= 2) {
                    uint32_t a = static_cast<uint32_t>(kv.first >> 32);
                    uint32_t b = static_cast<uint32_t>(kv.first & 0xFFFFFFFFULL);
                    seam_adj[a].push_back(b);
                    seam_adj[b].push_back(a);
                }
            }
        }

        std::unordered_set<uint32_t> locked_seam_corners;
        for (const auto& kv : seam_adj) {
            uint32_t pid = kv.first;
            const auto& nbs = kv.second;
            if (nbs.size() != 2) {
                locked_seam_corners.insert(pid);
                continue;
            }
            const auto& p = id_to_pos[pid];
            const auto& a = id_to_pos[nbs[0]];
            const auto& b = id_to_pos[nbs[1]];
            float ax = a[0] - p[0], ay = a[1] - p[1], az = a[2] - p[2];
            float bx = b[0] - p[0], by = b[1] - p[1], bz = b[2] - p[2];
            float la = std::sqrt(ax * ax + ay * ay + az * az);
            float lb = std::sqrt(bx * bx + by * by + bz * bz);
            if (la < 1e-6f || lb < 1e-6f) {
                locked_seam_corners.insert(pid);
                continue;
            }
            float dot = (ax * bx + ay * by + az * bz) / (la * lb);
            if (dot > seam_corner_cos) {
                // Non-collinear corner on material seam -> lock to prevent wall/trim cracks
                locked_seam_corners.insert(pid);
            }
        }

        for (size_t i = 0; i < vnum; ++i) {
            uint32_t pid = v2p[i];
            if (global_open_pid[pid] || locked_seam_corners.count(pid)) {
                lptr[i] = 1;
            }
        }
        results.push_back(std::move(lock_arr));
    }

    return results;
}

}  // namespace prnative
