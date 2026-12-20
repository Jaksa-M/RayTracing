#include "RTMesh.h"
#include <GLFW/glfw3.h>
#include <algorithm>
#include <immintrin.h>
#include <queue>
#include <type_traits>
#include "bvh_manager.h"
#include "context.h"
#include "gui_settings.h"
#include "interval.h"
#include "math_utility.h"
#include "mesh_utils.h"
#include "ray.h"
#include "transformations.h"
#include "intersection_utility.h"
#include "vec3.h"

// Boxes are tested up to the closest hit so far, or up to the end of the ray when skipping is off
template <bool skip_behind_hit>
__forceinline float boxLimit(float closest_t) {
    if constexpr (skip_behind_hit) return closest_t;
    else return float_max;
}

// Loads the 3 vertices of a triangle, from the packed copy (leaf order) or through the index buffer.
// triangle_index points into the index buffer (3 per triangle), and the packed copy has 3 floats for each index
template <bool packed_leaves>
__forceinline void loadTriangle(uint32 triangle_index, const float* packed_vertices, const ResolvedMeshInfo& res_mesh_info,
                                vec3& v0, vec3& v1, vec3& v2) {
    if constexpr (packed_leaves) {
        const float* p = packed_vertices + triangle_index * 3;
        v0 = vec3(p[0], p[1], p[2]);
        v1 = vec3(p[3], p[4], p[5]);
        v2 = vec3(p[6], p[7], p[8]);
    } else {
        uint32 i0 = res_mesh_info.indices[triangle_index];
        uint32 i1 = res_mesh_info.indices[triangle_index + 1];
        uint32 i2 = res_mesh_info.indices[triangle_index + 2];
        getTriangleVertices(res_mesh_info, i0, i1, i2, v0, v1, v2);
    }
}

// A node is found by its index in the node array, or directly by its address (pointer layout)
template <typename Node>
__forceinline const Node& nodeAt(const std::span<const Node>& nodes, uint32 index) { return nodes[index]; }
template <typename Node>
__forceinline const Node& nodeAt(const std::span<const Node>&, const Node* node) { return *node; }

// Root is always the first node
template <typename Node>
__forceinline typename Node::Ref rootRef(const std::span<const Node>& nodes) {
    if constexpr (std::is_pointer_v<typename Node::Ref>) return nodes.data();
    else return 0;
}

// Node is BLASNode (children by index) or BLASNodePtr (children by address)
template <typename Node, bool nearest_first, bool skip_behind_hit, bool packed_leaves, bool posX, bool posY, bool posZ>
void templatedIntersectBLAS(const ray& r, interval ray_t, IntersectResult& intersect_result, const typename Node::Ref root, float& closest_hit_t,
                           std::span<const Node> bvh_nodes, const ResolvedMeshInfo& res_mesh_info, const float* packed_vertices) {
    const uint32 MAX_STACK_SIZE = BLAS_TRAVERSAL_STACK_SIZE;
    typename Node::Ref node_stack[MAX_STACK_SIZE];
    uint32 stack_top = 0;

    node_stack[stack_top++] = root;

    const vec3 dir = r.direction();
    const vec3 ori = r.origin();
    const vec3 inv_dir = vec3::invertVecSafe(dir);

    // Precompute origin * direction for slab test optimization
    float rox = ori.x() * inv_dir.x();
    float roy = ori.y() * inv_dir.y();
    float roz = ori.z() * inv_dir.z();

    while (stack_top > 0) {
        const Node& node = nodeAt(bvh_nodes, node_stack[--stack_top]);

        // Leaf node: test triangles
        if (node.isLeaf()) {
            for (uint32 i = 0; i < node.triangle_cnt; i++) {
                uint32 triangle_index = node.first_triangle_index * 3 + i * 3;

                vec3 v0, v1, v2;
                loadTriangle<packed_leaves>(triangle_index, packed_vertices, res_mesh_info, v0, v1, v2);

                IntersectResult intersect_res = intersectTriangle(r, ray_t, v0, v1, v2);
                if (intersect_res.t < ray_t.max && intersect_res.t < closest_hit_t) {
                    intersect_res.closest_tri_index = triangle_index;
                    intersect_result = intersect_res;
                    closest_hit_t = intersect_res.t;
                }
            }
            continue;
        }

        const Node* node_left = &nodeAt(bvh_nodes, node.left_child);
        const Node* node_right = &nodeAt(bvh_nodes, node.right_child);
        typename Node::Ref left_child = node.left_child;
        typename Node::Ref right_child = node.right_child;

        float dist_left = infinity;
        float dist_right = infinity;

        slabTestTwoNodes<posX, posY, posZ>(inv_dir, boxLimit<skip_behind_hit>(intersect_result.t), node_left->aabb_min, node_left->aabb_max,
                                           node_right->aabb_min, node_right->aabb_max, rox, roy, roz, dist_left, dist_right);

        bool left_check = dist_left < boxLimit<skip_behind_hit>(intersect_result.t);
        bool right_check = dist_right < boxLimit<skip_behind_hit>(intersect_result.t);

        // Sort children based on distance to prioritize closer node
        if constexpr (nearest_first) {
            if (dist_right < dist_left) {
                std::swap(node_left, node_right);
                std::swap(left_check, right_check);
                std::swap(dist_left, dist_right);
                std::swap(left_child, right_child);
            }
        }

        if (right_check && dist_right < boxLimit<skip_behind_hit>(closest_hit_t) && stack_top < MAX_STACK_SIZE) {
            node_stack[stack_top++] = right_child;
        }
        if (left_check && dist_left < boxLimit<skip_behind_hit>(closest_hit_t) && stack_top < MAX_STACK_SIZE) {
            node_stack[stack_top++] = left_child;
        }
    }
}

// Returns where the ray enters the box, or infinity if it misses
template <bool posX, bool posY, bool posZ>
static float slabTestOneNode(const vec3& dir_inv, float t, const vec3& aabb_min, const vec3& aabb_max, float rox, float roy, float roz) {
    float tx_min = ((posX ? aabb_min.x() : aabb_max.x()) * dir_inv.x()) - rox;
    float tx_max = ((posX ? aabb_max.x() : aabb_min.x()) * dir_inv.x()) - rox;
    float ty_min = ((posY ? aabb_min.y() : aabb_max.y()) * dir_inv.y()) - roy;
    float ty_max = ((posY ? aabb_max.y() : aabb_min.y()) * dir_inv.y()) - roy;
    float tz_min = ((posZ ? aabb_min.z() : aabb_max.z()) * dir_inv.z()) - roz;
    float tz_max = ((posZ ? aabb_max.z() : aabb_min.z()) * dir_inv.z()) - roz;

    float tmin = std::max(std::max(tx_min, ty_min), std::max(tz_min, 0.0f));
    float tmax = std::min(std::min(tx_max, ty_max), std::min(tz_max, t));

    return (tmax >= tmin) ? tmin : infinity;
}

// Box test of child i of a wide node, one version for each node layout
template <bool posX, bool posY, bool posZ, uint32 N>
__forceinline float slabTestChild(const WideBLASNode<N>& node, uint32 i, const vec3& dir_inv, float t, float rox, float roy, float roz) {
    return slabTestOneNode<posX, posY, posZ>(dir_inv, t, node.child_aabb_min[i], node.child_aabb_max[i], rox, roy, roz);
}

template <bool posX, bool posY, bool posZ, uint32 N>
__forceinline float slabTestChild(const WideBLASNodePtr<N>& node, uint32 i, const vec3& dir_inv, float t, float rox, float roy, float roz) {
    return slabTestOneNode<posX, posY, posZ>(dir_inv, t, node.child_aabb_min[i], node.child_aabb_max[i], rox, roy, roz);
}

// Same test as slabTestOneNode, the coordinates are read from the SoA arrays
template <bool posX, bool posY, bool posZ, uint32 N>
static float slabTestChild(const WideBLASNodeSoA<N>& node, uint32 i, const vec3& dir_inv, float t, float rox, float roy, float roz) {
    float tx_min = ((posX ? node.min_x[i] : node.max_x[i]) * dir_inv.x()) - rox;
    float tx_max = ((posX ? node.max_x[i] : node.min_x[i]) * dir_inv.x()) - rox;
    float ty_min = ((posY ? node.min_y[i] : node.max_y[i]) * dir_inv.y()) - roy;
    float ty_max = ((posY ? node.max_y[i] : node.min_y[i]) * dir_inv.y()) - roy;
    float tz_min = ((posZ ? node.min_z[i] : node.max_z[i]) * dir_inv.z()) - roz;
    float tz_max = ((posZ ? node.max_z[i] : node.min_z[i]) * dir_inv.z()) - roz;

    float tmin = std::max(std::max(tx_min, ty_min), std::max(tz_min, 0.0f));
    float tmax = std::min(std::min(tx_max, ty_max), std::min(tz_max, t));

    return (tmax >= tmin) ? tmin : infinity;
}

// SIMD box tests: all children of a wide node are tested at once, BVH4 with SSE (4 floats) and BVH8 with AVX (8 floats).
// Simd<N> holds the few operations the test needs for each register size
template <uint32 N>
struct Simd;

template <>
struct Simd<4> {
    using F = __m128;
    static __forceinline F load(const float* p) { return _mm_loadu_ps(p); }
    static __forceinline F set(float v) { return _mm_set1_ps(v); }
    static __forceinline F mul(F a, F b) { return _mm_mul_ps(a, b); }
    static __forceinline F sub(F a, F b) { return _mm_sub_ps(a, b); }
    static __forceinline F min(F a, F b) { return _mm_min_ps(a, b); }
    static __forceinline F max(F a, F b) { return _mm_max_ps(a, b); }
    static __forceinline F greaterEqual(F a, F b) { return _mm_cmp_ps(a, b, _CMP_GE_OQ); }
    static __forceinline F less(F a, F b) { return _mm_cmp_ps(a, b, _CMP_LT_OQ); }
    static __forceinline F select(F mask, F a, F b) { return _mm_blendv_ps(b, a, mask); } // a where mask is set, else b
    static __forceinline uint32 bits(F mask) { return static_cast<uint32>(_mm_movemask_ps(mask)); }
    static __forceinline void store(float* p, F v) { _mm_storeu_ps(p, v); }
};

template <>
struct Simd<8> {
    using F = __m256;
    static __forceinline F load(const float* p) { return _mm256_loadu_ps(p); }
    static __forceinline F set(float v) { return _mm256_set1_ps(v); }
    static __forceinline F mul(F a, F b) { return _mm256_mul_ps(a, b); }
    static __forceinline F sub(F a, F b) { return _mm256_sub_ps(a, b); }
    static __forceinline F min(F a, F b) { return _mm256_min_ps(a, b); }
    static __forceinline F max(F a, F b) { return _mm256_max_ps(a, b); }
    static __forceinline F greaterEqual(F a, F b) { return _mm256_cmp_ps(a, b, _CMP_GE_OQ); }
    static __forceinline F less(F a, F b) { return _mm256_cmp_ps(a, b, _CMP_LT_OQ); }
    static __forceinline F select(F mask, F a, F b) { return _mm256_blendv_ps(b, a, mask); }
    static __forceinline uint32 bits(F mask) { return static_cast<uint32>(_mm256_movemask_ps(mask)); }
    static __forceinline void store(float* p, F v) { _mm256_storeu_ps(p, v); }
};

// Child boxes of one wide node, one register per coordinate (lane i is child i)
template <uint32 N>
struct ChildBoxes {
    typename Simd<N>::F min_x, min_y, min_z, max_x, max_y, max_z;
};

// 4 points stored as x, y, z one after another (12 floats) are split into one register per coordinate
__forceinline void splitXYZ(const float* p, __m128& x, __m128& y, __m128& z) {
    __m128 a = _mm_loadu_ps(p);     // x0 y0 z0 x1
    __m128 b = _mm_loadu_ps(p + 4); // y1 z1 x2 y2
    __m128 c = _mm_loadu_ps(p + 8); // z2 x3 y3 z3
    x = _mm_shuffle_ps(a, _mm_shuffle_ps(b, c, _MM_SHUFFLE(1, 1, 2, 2)), _MM_SHUFFLE(2, 0, 3, 0));
    y = _mm_shuffle_ps(_mm_shuffle_ps(a, b, _MM_SHUFFLE(0, 0, 1, 1)), _mm_shuffle_ps(b, c, _MM_SHUFFLE(2, 2, 3, 3)), _MM_SHUFFLE(2, 0, 2, 0));
    z = _mm_shuffle_ps(_mm_shuffle_ps(a, b, _MM_SHUFFLE(1, 1, 2, 2)), c, _MM_SHUFFLE(3, 0, 2, 0));
}

// AoS boxes (vec3 min/max per child) have to be split into coordinates first, that is the extra cost of AoS with SIMD
template <uint32 N>
__forceinline void loadAoSBoxes(const vec3* box_min, const vec3* box_max, ChildBoxes<N>& b) {
    static_assert(sizeof(vec3) == 3 * sizeof(float), "vec3 must be 3 floats without padding");
    const float* mins = reinterpret_cast<const float*>(box_min);
    const float* maxs = reinterpret_cast<const float*>(box_max);
    if constexpr (N == 4) {
        splitXYZ(mins, b.min_x, b.min_y, b.min_z);
        splitXYZ(maxs, b.max_x, b.max_y, b.max_z);
    } else { // BVH8: children 0-3 and 4-7 are split separately and joined into 8-wide registers
        __m128 lx, ly, lz, hx, hy, hz;
        splitXYZ(mins, lx, ly, lz);
        splitXYZ(mins + 12, hx, hy, hz);
        b.min_x = _mm256_set_m128(hx, lx); b.min_y = _mm256_set_m128(hy, ly); b.min_z = _mm256_set_m128(hz, lz);
        splitXYZ(maxs, lx, ly, lz);
        splitXYZ(maxs + 12, hx, hy, hz);
        b.max_x = _mm256_set_m128(hx, lx); b.max_y = _mm256_set_m128(hy, ly); b.max_z = _mm256_set_m128(hz, lz);
    }
}

template <uint32 N>
__forceinline void loadChildBoxes(const WideBLASNode<N>& node, ChildBoxes<N>& b) { loadAoSBoxes<N>(node.child_aabb_min, node.child_aabb_max, b); }
template <uint32 N>
__forceinline void loadChildBoxes(const WideBLASNodePtr<N>& node, ChildBoxes<N>& b) { loadAoSBoxes<N>(node.child_aabb_min, node.child_aabb_max, b); }

// SoA boxes are already one array per coordinate, so they are loaded directly
template <uint32 N>
__forceinline void loadChildBoxes(const WideBLASNodeSoA<N>& node, ChildBoxes<N>& b) {
    using S = Simd<N>;
    b.min_x = S::load(node.min_x); b.min_y = S::load(node.min_y); b.min_z = S::load(node.min_z);
    b.max_x = S::load(node.max_x); b.max_y = S::load(node.max_y); b.max_z = S::load(node.max_z);
}

// Bit i is set when child slot i is used
template <uint32 N>
__forceinline uint32 usedSlots(const uint32* child) { // AoS and SoA: 4-byte child slots
    if constexpr (N == 4) {
        __m128i empty = _mm_cmpeq_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(child)), _mm_set1_epi32(-1));
        return static_cast<uint32>(_mm_movemask_ps(_mm_castsi128_ps(empty))) ^ 0xFu;
    } else {
        __m256i empty = _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(child)), _mm256_set1_epi32(-1));
        return static_cast<uint32>(_mm256_movemask_ps(_mm256_castsi256_ps(empty))) ^ 0xFFu;
    }
}
template <uint32 N>
__forceinline uint32 usedSlots(const uintptr_t* child) { // AoS with pointers: 8-byte child slots, 4 per register
    uint32 empty = 0;
    for (uint32 k = 0; k < N; k += 4) {
        __m256i e = _mm256_cmpeq_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(child + k)), _mm256_set1_epi64x(-1));
        empty |= static_cast<uint32>(_mm256_movemask_pd(_mm256_castsi256_pd(e))) << k;
    }
    return empty ^ ((1u << N) - 1);
}

// Tests all children of a node at once and writes where the ray enters each box (infinity on a miss).
// Returns a bit for every used child that is hit closer than limit, the same children the scalar loop keeps.
// The math is the same as in slabTestOneNode, in the same order, so the distances are exactly the same
template <bool posX, bool posY, bool posZ, typename Node>
__forceinline uint32 slabTestChildrenSIMD(const Node& node, const vec3& dir_inv, float t, float limit, float rox, float roy, float roz, float* dist) {
    constexpr uint32 N = Node::WIDTH;
    using S = Simd<N>;
    using F = typename S::F;
    ChildBoxes<N> b;
    loadChildBoxes(node, b);

    F tx_min = S::sub(S::mul(posX ? b.min_x : b.max_x, S::set(dir_inv.x())), S::set(rox));
    F tx_max = S::sub(S::mul(posX ? b.max_x : b.min_x, S::set(dir_inv.x())), S::set(rox));
    F ty_min = S::sub(S::mul(posY ? b.min_y : b.max_y, S::set(dir_inv.y())), S::set(roy));
    F ty_max = S::sub(S::mul(posY ? b.max_y : b.min_y, S::set(dir_inv.y())), S::set(roy));
    F tz_min = S::sub(S::mul(posZ ? b.min_z : b.max_z, S::set(dir_inv.z())), S::set(roz));
    F tz_max = S::sub(S::mul(posZ ? b.max_z : b.min_z, S::set(dir_inv.z())), S::set(roz));

    // std::max(a, b) gives the same result as SIMD max(b, a), also for NaN, so the arguments are swapped on purpose
    F tmin = S::max(S::max(S::set(0.0f), tz_min), S::max(ty_min, tx_min));
    F tmax = S::min(S::min(S::set(t), tz_max), S::min(ty_max, tx_max));

    F entry = S::select(S::greaterEqual(tmax, tmin), tmin, S::set(infinity));
    S::store(dist, entry);
    return S::bits(S::less(entry, S::set(limit))) & usedSlots<N>(node.child);
}

// Intersects the triangles of one leaf and keeps the closest hit
template <bool packed_leaves>
static void intersectLeafTriangles(const ray& r, interval ray_t, uint32 first_triangle_index, uint32 triangle_cnt,
                                   IntersectResult& intersect_result, float& closest_hit_t, const ResolvedMeshInfo& res_mesh_info,
                                   const float* packed_vertices) {
    for (uint32 i = 0; i < triangle_cnt; i++) {
        uint32 triangle_index = first_triangle_index * 3 + i * 3;

        vec3 v0, v1, v2;
        loadTriangle<packed_leaves>(triangle_index, packed_vertices, res_mesh_info, v0, v1, v2);

        IntersectResult intersect_res = intersectTriangle(r, ray_t, v0, v1, v2);
        if (intersect_res.t < ray_t.max && intersect_res.t < closest_hit_t) {
            intersect_res.closest_tri_index = triangle_index;
            intersect_result = intersect_res;
            closest_hit_t = intersect_res.t;
        }
    }
}

// Wide BLAS (BVH4/BVH8) traversal: hit children are visited nearest first (or in slot order without nearest_first).
// Node is WideBLASNode (AoS), WideBLASNodeSoA or WideBLASNodePtr (AoS with child addresses), the traversal is the same.
// simd tests all child boxes of a node at once instead of one by one, the hit children and their order stay the same
template <typename Node, bool nearest_first, bool skip_behind_hit, bool packed_leaves, bool simd, bool posX, bool posY, bool posZ>
static void templatedIntersectWideBLAS(const ray& r, interval ray_t, IntersectResult& intersect_result, float& closest_hit_t,
                                       std::span<const Node> nodes, const ResolvedMeshInfo& res_mesh_info, const float* packed_vertices) {
    constexpr uint32 N = Node::WIDTH;
    // Every level can leave at most N - 1 children waiting on the stack
    constexpr uint32 MAX_STACK_SIZE = BLAS_TRAVERSAL_STACK_SIZE * (N - 1);
    typename Node::Ref node_stack[MAX_STACK_SIZE];
    uint32 stack_top = 0;

    node_stack[stack_top++] = rootRef(nodes);

    const vec3 dir = r.direction();
    const vec3 ori = r.origin();
    const vec3 inv_dir = vec3::invertVecSafe(dir);

    // Precompute origin * direction for slab test optimization
    float rox = ori.x() * inv_dir.x();
    float roy = ori.y() * inv_dir.y();
    float roz = ori.z() * inv_dir.z();

    while (stack_top > 0) {
        const Node& node = nodeAt(nodes, node_stack[--stack_top]);

        // Children whose box the ray hits, sorted by distance (insertion sort, there are at most N)
        float hit_dist[N];
        uint32 hit_slot[N];
        uint32 hit_cnt = 0;
        if constexpr (simd) {
            float child_dist[N];
            uint32 hit_mask = slabTestChildrenSIMD<posX, posY, posZ>(node, inv_dir, boxLimit<skip_behind_hit>(intersect_result.t),
                                                                     boxLimit<skip_behind_hit>(closest_hit_t), rox, roy, roz, child_dist);
            for (; hit_mask != 0; hit_mask &= hit_mask - 1) { // hit children in slot order, like the scalar loop
                uint32 i = _tzcnt_u32(hit_mask);
                float dist = child_dist[i];

                uint32 j = hit_cnt++;
                if constexpr (nearest_first) {
                    while (j > 0 && hit_dist[j - 1] > dist) {
                        hit_dist[j] = hit_dist[j - 1];
                        hit_slot[j] = hit_slot[j - 1];
                        j--;
                    }
                }
                hit_dist[j] = dist;
                hit_slot[j] = i;
            }
        } else {
            for (uint32 i = 0; i < N && !node.isEmpty(i); i++) { // used slots are always first
                float dist = slabTestChild<posX, posY, posZ>(node, i, inv_dir, boxLimit<skip_behind_hit>(intersect_result.t), rox, roy, roz);
                if (dist >= boxLimit<skip_behind_hit>(closest_hit_t)) continue; // missed, or farther than the closest hit so far

                uint32 j = hit_cnt++;
                if constexpr (nearest_first) {
                    while (j > 0 && hit_dist[j - 1] > dist) {
                        hit_dist[j] = hit_dist[j - 1];
                        hit_slot[j] = hit_slot[j - 1];
                        j--;
                    }
                }
                hit_dist[j] = dist;
                hit_slot[j] = i;
            }
        }

        // Leaf children, nearest first
        for (uint32 k = 0; k < hit_cnt; k++) {
            uint32 slot = hit_slot[k];
            if (node.isLeaf(slot) && hit_dist[k] < boxLimit<skip_behind_hit>(closest_hit_t)) {
                intersectLeafTriangles<packed_leaves>(r, ray_t, node.firstTriangle(slot), node.triangle_cnt[slot], intersect_result, closest_hit_t,
                                                      res_mesh_info, packed_vertices);
            }
        }

        // Inner children, farthest pushed first so the nearest is on top of the stack
        for (uint32 k = hit_cnt; k-- > 0;) {
            uint32 slot = hit_slot[k];
            if (!node.isLeaf(slot) && hit_dist[k] < boxLimit<skip_behind_hit>(closest_hit_t) && stack_top < MAX_STACK_SIZE) {
                node_stack[stack_top++] = node.childNode(slot);
            }
        }
    }
}

// Picks the traversal for the ray direction signs
template <typename Node, bool nearest_first, bool skip_behind_hit, bool packed_leaves, bool simd>
__forceinline void intersectWideBLAS(const ray& r, interval ray_t, IntersectResult& intersect_result, float& closest_hit_t,
                              std::span<const Node> nodes, const ResolvedMeshInfo& res_mesh_info, const float* packed_vertices) {
    constexpr bool nf = nearest_first, sk = skip_behind_hit, pk = packed_leaves;
    const float* pv = packed_vertices;
    uint32 octant = (r.direction().x() >= 0 ? 4 : 0) | (r.direction().y() >= 0 ? 2 : 0) | (r.direction().z() >= 0 ? 1 : 0);
    switch (octant) {
    case 0: return templatedIntersectWideBLAS<Node, nf, sk, pk, simd, false, false, false>(r, ray_t, intersect_result, closest_hit_t, nodes, res_mesh_info, pv);
    case 1: return templatedIntersectWideBLAS<Node, nf, sk, pk, simd, false, false, true>(r, ray_t, intersect_result, closest_hit_t, nodes, res_mesh_info, pv);
    case 2: return templatedIntersectWideBLAS<Node, nf, sk, pk, simd, false, true, false>(r, ray_t, intersect_result, closest_hit_t, nodes, res_mesh_info, pv);
    case 3: return templatedIntersectWideBLAS<Node, nf, sk, pk, simd, false, true, true>(r, ray_t, intersect_result, closest_hit_t, nodes, res_mesh_info, pv);
    case 4: return templatedIntersectWideBLAS<Node, nf, sk, pk, simd, true, false, false>(r, ray_t, intersect_result, closest_hit_t, nodes, res_mesh_info, pv);
    case 5: return templatedIntersectWideBLAS<Node, nf, sk, pk, simd, true, false, true>(r, ray_t, intersect_result, closest_hit_t, nodes, res_mesh_info, pv);
    case 6: return templatedIntersectWideBLAS<Node, nf, sk, pk, simd, true, true, false>(r, ray_t, intersect_result, closest_hit_t, nodes, res_mesh_info, pv);
    default: return templatedIntersectWideBLAS<Node, nf, sk, pk, simd, true, true, true>(r, ray_t, intersect_result, closest_hit_t, nodes, res_mesh_info, pv);
    }
}

// Picks scalar or SIMD box tests. This and the octant switch are forced inline, an extra call for every BLAS made scalar runs ~1.5% slower
template <typename Node, bool nearest_first, bool skip_behind_hit, bool packed_leaves>
__forceinline void intersectWideBLASAnyTest(bool simd, const ray& r, interval ray_t, IntersectResult& intersect_result, float& closest_hit_t,
                                            std::span<const Node> nodes, const ResolvedMeshInfo& res_mesh_info, const float* packed_vertices) {
    constexpr bool nf = nearest_first, sk = skip_behind_hit, pk = packed_leaves;
    if (simd) return intersectWideBLAS<Node, nf, sk, pk, true>(r, ray_t, intersect_result, closest_hit_t, nodes, res_mesh_info, packed_vertices);
    return intersectWideBLAS<Node, nf, sk, pk, false>(r, ray_t, intersect_result, closest_hit_t, nodes, res_mesh_info, packed_vertices);
}

// Same for the binary BLAS
template <typename Node, bool nearest_first, bool skip_behind_hit, bool packed_leaves>
static void intersectBinaryBLAS(const ray& r, interval ray_t, IntersectResult& intersect_result, typename Node::Ref root, float& closest_hit_t,
                                std::span<const Node> nodes, const ResolvedMeshInfo& res_mesh_info, const float* packed_vertices) {
    constexpr bool nf = nearest_first, sk = skip_behind_hit, pk = packed_leaves;
    const float* pv = packed_vertices;
    uint32 octant = (r.direction().x() >= 0 ? 4 : 0) | (r.direction().y() >= 0 ? 2 : 0) | (r.direction().z() >= 0 ? 1 : 0);
    switch (octant) {
    case 0: return templatedIntersectBLAS<Node, nf, sk, pk, false, false, false>(r, ray_t, intersect_result, root, closest_hit_t, nodes, res_mesh_info, pv);
    case 1: return templatedIntersectBLAS<Node, nf, sk, pk, false, false, true>(r, ray_t, intersect_result, root, closest_hit_t, nodes, res_mesh_info, pv);
    case 2: return templatedIntersectBLAS<Node, nf, sk, pk, false, true, false>(r, ray_t, intersect_result, root, closest_hit_t, nodes, res_mesh_info, pv);
    case 3: return templatedIntersectBLAS<Node, nf, sk, pk, false, true, true>(r, ray_t, intersect_result, root, closest_hit_t, nodes, res_mesh_info, pv);
    case 4: return templatedIntersectBLAS<Node, nf, sk, pk, true, false, false>(r, ray_t, intersect_result, root, closest_hit_t, nodes, res_mesh_info, pv);
    case 5: return templatedIntersectBLAS<Node, nf, sk, pk, true, false, true>(r, ray_t, intersect_result, root, closest_hit_t, nodes, res_mesh_info, pv);
    case 6: return templatedIntersectBLAS<Node, nf, sk, pk, true, true, false>(r, ray_t, intersect_result, root, closest_hit_t, nodes, res_mesh_info, pv);
    default: return templatedIntersectBLAS<Node, nf, sk, pk, true, true, true>(r, ray_t, intersect_result, root, closest_hit_t, nodes, res_mesh_info, pv);
    }
}

// Calls the traversal for the BVH width, node layout and leaf triangle storage, made for the chosen switches
template <bool nearest_first, bool skip_behind_hit, bool packed_leaves>
void RTMesh::intersectAnyBLAS(const ray& r, interval ray_t, IntersectResult& intersect_result, float& closest_hit_t) const {
    constexpr bool nf = nearest_first, sk = skip_behind_hit, pk = packed_leaves;
    const float* pv = packed_leaf_vertices_.data();
    NodeLayout layout = context_.settings->node_layout;
    // Pointer nodes exist only after a build with the pointer layout, until then the index nodes are used
    bool soa = layout == NodeLayout::SOA;
    bool ptr = layout == NodeLayout::AOS_POINTERS && !bvh_ptr_nodes_.empty();
    // Wide nodes test their child boxes one by one, or all at once with SIMD (BVH2 always tests its two boxes the scalar way)
    bool simd = context_.settings->simd_box_tests;
    const ResolvedMeshInfo& mi = res_mesh_info_;
    switch (context_.settings->bvh_width) {
    case 4:
        if (soa) return intersectWideBLASAnyTest<WideBLASNodeSoA<4>, nf, sk, pk>(simd, r, ray_t, intersect_result, closest_hit_t, bvh4_soa_nodes_, mi, pv);
        if (ptr) return intersectWideBLASAnyTest<WideBLASNodePtr<4>, nf, sk, pk>(simd, r, ray_t, intersect_result, closest_hit_t, bvh4_ptr_nodes_, mi, pv);
        return intersectWideBLASAnyTest<WideBLASNode<4>, nf, sk, pk>(simd, r, ray_t, intersect_result, closest_hit_t, bvh4_nodes_, mi, pv);
    case 8:
        if (soa) return intersectWideBLASAnyTest<WideBLASNodeSoA<8>, nf, sk, pk>(simd, r, ray_t, intersect_result, closest_hit_t, bvh8_soa_nodes_, mi, pv);
        if (ptr) return intersectWideBLASAnyTest<WideBLASNodePtr<8>, nf, sk, pk>(simd, r, ray_t, intersect_result, closest_hit_t, bvh8_ptr_nodes_, mi, pv);
        return intersectWideBLASAnyTest<WideBLASNode<8>, nf, sk, pk>(simd, r, ray_t, intersect_result, closest_hit_t, bvh8_nodes_, mi, pv);
    default:
        if (ptr) return intersectBinaryBLAS<BLASNodePtr, nf, sk, pk>(r, ray_t, intersect_result, rootRef(bvh_ptr_nodes_), closest_hit_t, bvh_ptr_nodes_, res_mesh_info_, pv);
        return intersectBinaryBLAS<BLASNode, nf, sk, pk>(r, ray_t, intersect_result, 0, closest_hit_t, bvh_nodes_, res_mesh_info_, pv);
    }
}

RTMesh::RTMesh(Context& context, MeshHandle mesh_handle, std::shared_ptr<Material> mat)
    : context_(context), mesh_handle_(mesh_handle) {
    mat_ = mat;
    update();
}

bool RTMesh::hit_BVH(const ray& r, interval ray_t, HitRecord& rec) const {
    ray changed_ray = r;  // Create new ray that will be changing
    // Apply inversed transformation to the new ray.
    changed_ray.setOrigin(transformPoint(r.origin(), world_to_local_mat_));
    changed_ray.setDirection(transformDirection(r.direction(), matrix3x3(world_to_local_mat_)));

    // Converting bounds to local space
    float local_min = (changed_ray.origin() - transformPoint(r.at(ray_t.min), world_to_local_mat_)).length();
    float local_max = (changed_ray.origin() - transformPoint(r.at(ray_t.max), world_to_local_mat_)).length();
    ray_t.min = (local_min < local_max) ? local_min : local_max;
    ray_t.max = (local_max > local_min) ? local_max : local_min;
    //ray_t = {0, std::numeric_limits<float>::max()};  // this ray_t is for local bounds checking

    // Start from the closest hit found so far in other meshes, so boxes behind it are skipped.
    // Capped at float_max, because a missed triangle returns t = float_max and must never count as a hit
    float start_t = (ray_t.max < float_max) ? ray_t.max : float_max;
    IntersectResult intersect_result;
    intersect_result.t = start_t;
    float closest_hit_t = start_t;

    // Every combination of the switches has its own traversal
    const GUISettings& s = *context_.settings;
    switch ((s.nearest_first ? 4 : 0) | (s.skip_behind_hit ? 2 : 0) | (s.packed_leaf_triangles ? 1 : 0)) {
    case 0: intersectAnyBLAS<false, false, false>(changed_ray, ray_t, intersect_result, closest_hit_t); break;
    case 1: intersectAnyBLAS<false, false, true>(changed_ray, ray_t, intersect_result, closest_hit_t); break;
    case 2: intersectAnyBLAS<false, true, false>(changed_ray, ray_t, intersect_result, closest_hit_t); break;
    case 3: intersectAnyBLAS<false, true, true>(changed_ray, ray_t, intersect_result, closest_hit_t); break;
    case 4: intersectAnyBLAS<true, false, false>(changed_ray, ray_t, intersect_result, closest_hit_t); break;
    case 5: intersectAnyBLAS<true, false, true>(changed_ray, ray_t, intersect_result, closest_hit_t); break;
    case 6: intersectAnyBLAS<true, true, false>(changed_ray, ray_t, intersect_result, closest_hit_t); break;
    default: intersectAnyBLAS<true, true, true>(changed_ray, ray_t, intersect_result, closest_hit_t); break;
    }

    bool found_hit = intersect_result.closest_tri_index != ~0u; // set only when a triangle was hit
    if (found_hit) {
        rec.mat = mat_;

        uint32 i0 = res_mesh_info_.indices[intersect_result.closest_tri_index];
        uint32 i1 = res_mesh_info_.indices[intersect_result.closest_tri_index + 1];
        uint32 i2 = res_mesh_info_.indices[intersect_result.closest_tri_index + 2];

        vec3 v0, v1, v2;
        getTriangleVertices(res_mesh_info_, i0, i1, i2, v0, v1, v2);
        v0 = local_to_world_mat_ * v0;
        v1 = local_to_world_mat_ * v1;
        v2 = local_to_world_mat_ * v2;
        vec3 triangle_normal = unit_vector(cross(v1 - v0, v2 - v0));
        rec.set_face_normal(r, triangle_normal);

        rec.p = barycentricInterpolate(v0, v1, v2, intersect_result.buv);

        // Has to be in world space
        rec.t = (r.origin() - rec.p).length();

        rec.mesh_handle = mesh_handle_;
        rec.buv = intersect_result.buv;
        rec.triangle_index = intersect_result.closest_tri_index;
        rec.mesh_buf_manager = context_.mesh_buf_manager;
        rec.local_to_world_mat = local_to_world_mat_;
    }

    return found_hit;
}

bool RTMesh::hit(const ray& r, interval ray_t, HitRecord& rec) const {
    if (context_.settings->enable_BVH == false) {
        ray changed_ray = r;
        changed_ray.setOrigin(transformPoint(r.origin(), world_to_local_mat_));
        changed_ray.setDirection(transformDirection(r.direction(), matrix3x3(world_to_local_mat_)));

        // ray_t min and max are currently in world space and we need to convert them to local space because the
        // intersection is being done in local space.

        // Converting bounds to local space
        float local_min = (changed_ray.origin() - transformPoint(r.at(ray_t.min), world_to_local_mat_)).length();
        float local_max = (changed_ray.origin() - transformPoint(r.at(ray_t.max), world_to_local_mat_)).length();
        ray_t.min = (local_min < local_max) ? local_min : local_max;
        ray_t.max = (local_max > local_min) ? local_max : local_min;
        //ray_t = {0, std::numeric_limits<float>::max()};

        IntersectResult closest_intersection;
        
        // Iterate over every triangle inside the mesh
        for (uint32 i = 0; i < res_mesh_info_.indices.size(); i += 3) {
            point3 p1 = point3(res_mesh_info_.vertices[res_mesh_info_.indices[i] * 3], res_mesh_info_.vertices[res_mesh_info_.indices[i] * 3 + 1],
                               res_mesh_info_.vertices[res_mesh_info_.indices[i] * 3 + 2]);
            point3 p2 = point3(res_mesh_info_.vertices[res_mesh_info_.indices[i + 1] * 3], res_mesh_info_.vertices[res_mesh_info_.indices[i + 1] * 3 + 1],
                       res_mesh_info_.vertices[res_mesh_info_.indices[i + 1] * 3 + 2]);
            point3 p3 = point3(res_mesh_info_.vertices[res_mesh_info_.indices[i + 2] * 3], res_mesh_info_.vertices[res_mesh_info_.indices[i + 2] * 3 + 1],
                       res_mesh_info_.vertices[res_mesh_info_.indices[i + 2] * 3 + 2]);

            IntersectResult intersect_res = intersectTriangle(changed_ray, ray_t, p1, p2, p3);
            if (intersect_res.t < closest_intersection.t) { // Update only if this hit is closer
                intersect_res.closest_tri_index = i;
                closest_intersection = intersect_res;
            }
        }
        if (closest_intersection.t != float_max) {
            rec.mat = mat_;

            uint32 i0 = res_mesh_info_.indices[closest_intersection.closest_tri_index];
            uint32 i1 = res_mesh_info_.indices[closest_intersection.closest_tri_index + 1];
            uint32 i2 = res_mesh_info_.indices[closest_intersection.closest_tri_index + 2];

            vec3 v0, v1, v2;
            getTriangleVertices(res_mesh_info_, i0, i1, i2, v0, v1, v2);
            v0 = local_to_world_mat_ * v0;
            v1 = local_to_world_mat_ * v1;
            v2 = local_to_world_mat_ * v2;
            vec3 triangle_normal = unit_vector(cross(v1 - v0, v2 - v0));
            rec.set_face_normal(r, triangle_normal);

            rec.p = barycentricInterpolate(v0, v1, v2, closest_intersection.buv);

            // Has to be in world space
            rec.t = (r.origin() - rec.p).length();

            vec3 n0, n1, n2;
            getTriangleNormals(res_mesh_info_, i0, i1, i2, n0, n1, n2);

            rec.mesh_handle = mesh_handle_;
            rec.buv = closest_intersection.buv;
            rec.triangle_index = closest_intersection.closest_tri_index;
            rec.mesh_buf_manager = context_.mesh_buf_manager;
            rec.local_to_world_mat = local_to_world_mat_;

            return true;
        }
        return false;
    }
    else {
        return hit_BVH(r, ray_t, rec);
    }
}

void RTMesh::drawBVHTree(std::span<std::unique_ptr<Mesh>> bounding_boxes, uint32 index, std::unique_ptr<Shader>& shader_prog, Camera& cam) {
    shader_prog->bind();
    shader_prog->setMat4("view", cam.getViewMatrix().asPointer());
    shader_prog->setMat4("projection", cam.getProjectionMatrix().asPointer());
    bounding_boxes[index] = MeshUtils::GenerateLineCube(7);

    // BFS traversal
    std::queue<std::pair<uint32, int32>> queue;  // Each entry contains the node index and its level
    queue.push(std::make_pair(0u, 0));                // Root node, level 0

    while (queue.empty() == false) {
        std::pair<uint32, int32> front = queue.front();
        uint32 node_index = front.first;
        int32 level = front.second;
        queue.pop();

        const BLASNode& node = bvh_nodes_[node_index];

        // Draw the bounding box for the current node
        vec3 center = (node.aabb_min + node.aabb_max) * 0.5f;
        vec3 scale = node.aabb_max - node.aabb_min;

        matrix4x4 translation_matrix = transformation::create_translation_matrix(center);
        matrix4x4 scaling_matrix = transformation::create_scaling_matrix(scale.x(), scale.y(), scale.z());
        // Using transformation_mat so the boxes can move where the mesh is moved
        matrix4x4 model_matrix = local_to_world_mat_ * translation_matrix * scaling_matrix;

        // Color calculated based on BVH tree level
        vec3 color = vec3(1.0f - level * 0.1f, level * 0.1f, 0.5f);
        shader_prog->setVec3("color", color.asPointer());

        shader_prog->setMat4("model_matrix", model_matrix.asPointer());
        bounding_boxes[index]->draw(GL_LINES);

        // Add children to the queue if this is not a leaf node
        if (node.isLeaf() == false) {
            queue.push({node.left_child, level + 1});
            queue.push({node.right_child, level + 1});
        }
    }
    shader_prog->unbind();
}

void RTMesh::drawBVHLeaves(std::span<std::unique_ptr<Mesh>> bounding_boxes, uint32 index, std::unique_ptr<Shader>& shader_prog, Camera& cam) {
    shader_prog->bind();
    shader_prog->setMat4("view", cam.getViewMatrix().asPointer());
    shader_prog->setMat4("projection", cam.getProjectionMatrix().asPointer());
    bounding_boxes[index] = MeshUtils::GenerateLineCube(7);

    // Leaves have their own color
    vec3 color = vec3(1.0f, 1.0f, 0.0f);
    shader_prog->setVec3("color", color.asPointer());

    for (int i = 0; i < bvh_nodes_.size(); i++) {
        if (bvh_nodes_[i].isLeaf() == true) {
            vec3 center = (bvh_nodes_[i].aabb_min + bvh_nodes_[i].aabb_max) * 0.5f;
            vec3 scale = bvh_nodes_[i].aabb_max - bvh_nodes_[i].aabb_min;

            matrix4x4 translation_matrix = transformation::create_translation_matrix(center);
            matrix4x4 scaling_matrix = transformation::create_scaling_matrix(scale.x(), scale.y(), scale.z());
            // Using transformation_mat so the boxes can move where the mesh is moved
            matrix4x4 model_matrix = local_to_world_mat_ * translation_matrix * scaling_matrix;

            shader_prog->setMat4("model_matrix", model_matrix.asPointer());  // Used for transformations
            bounding_boxes[index]->draw(GL_LINES);
        }
    }
    shader_prog->unbind();
}

MeshHandle RTMesh::getMeshHandle() const {
    return mesh_handle_;
}

void RTMesh::setTransformationMatrix(const matrix4x4& mat) {
    Hittable::setTransformationMatrix(mat);  // Call base class function
}

void RTMesh::update() {
    bvh_nodes_ = context_.bvh_manager->getBLASNodes(mesh_handle_);
    bvh4_nodes_ = context_.bvh_manager->getBLAS4Nodes(mesh_handle_);
    bvh8_nodes_ = context_.bvh_manager->getBLAS8Nodes(mesh_handle_);
    bvh4_soa_nodes_ = context_.bvh_manager->getBLAS4SoANodes(mesh_handle_);
    bvh8_soa_nodes_ = context_.bvh_manager->getBLAS8SoANodes(mesh_handle_);
    bvh_ptr_nodes_ = context_.bvh_manager->getBLASPtrNodes(mesh_handle_);
    bvh4_ptr_nodes_ = context_.bvh_manager->getBLAS4PtrNodes(mesh_handle_);
    bvh8_ptr_nodes_ = context_.bvh_manager->getBLAS8PtrNodes(mesh_handle_);
    packed_leaf_vertices_ = context_.bvh_manager->getPackedLeafVertices(mesh_handle_);
    res_mesh_info_.vertices = context_.mesh_buf_manager->getAttribute(mesh_handle_, AttributeType::Position);
    res_mesh_info_.indices = context_.mesh_buf_manager->getIndices(mesh_handle_);
    res_mesh_info_.vertex_normals = context_.mesh_buf_manager->getAttribute(mesh_handle_, AttributeType::Normal);
    res_mesh_info_.uv = context_.mesh_buf_manager->getAttribute(mesh_handle_, AttributeType::UV);
}

uint32 RTMesh::getTriangleCount() const {
    return static_cast<uint32>(res_mesh_info_.indices.size() / 3);
}

void RTMesh::getWorldBoundingBox(vec3& aabb_min, vec3& aabb_max) {
    const BLASNode& node = bvh_nodes_[0];

    aabb_min = node.aabb_min;
    aabb_max = node.aabb_max;
    transformAABB(aabb_min, aabb_max, local_to_world_mat_); // transforms aabb from local to world space
}

std::span<const BLASNode> RTMesh::getBLASNodes() {
    return bvh_nodes_;
}
