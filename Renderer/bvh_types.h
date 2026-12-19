#ifndef BVH_TYPES_H
#define BVH_TYPES_H

#include "vec3.h"
#include "types.h"
#include <cstdint>

class Hittable; // Had to put it because of TLASNode

// Traversal skips nodes when the stack is full, so a tree deeper than this could lose parts of the mesh.
constexpr uint32 BLAS_TRAVERSAL_STACK_SIZE = 64;

struct BLASNode {
    using Ref = uint32; // children are found by their index in the node array

    vec3 aabb_min, aabb_max;
    uint32 left_child, right_child;
    uint32 first_triangle_index, triangle_cnt;

    bool isLeaf() const { return triangle_cnt > 0; }
};

// Node of a wide BLAS (BVH4, BVH8), made by collapsing the binary BLAS. A node stores the boxes of all its children,
// so after loading one node a ray can test up to N boxes. Leaves are not separate nodes, a leaf child points to its triangles.
template <uint32 N>
struct WideBLASNode {
    static constexpr uint32 WIDTH = N;
    static constexpr uint32 EMPTY = ~0u; // child slot is not used

    using Ref = uint32;

    vec3 child_aabb_min[N], child_aabb_max[N];
    uint32 child[N];        // inner child: index of its node, leaf child: index of its first triangle, EMPTY: no child
    uint32 triangle_cnt[N]; // 0 for inner child, > 0 for leaf child

    WideBLASNode() {
        for (uint32 i = 0; i < N; i++) {
            child_aabb_min[i] = vec3(float_max); // inverted box, so no ray can hit an empty slot
            child_aabb_max[i] = vec3(-float_max);
            child[i] = EMPTY;
            triangle_cnt[i] = 0;
        }
    }

    bool isEmpty(uint32 i) const { return child[i] == EMPTY; }
    bool isLeaf(uint32 i) const { return triangle_cnt[i] > 0; }
    Ref childNode(uint32 i) const { return child[i]; }
    uint32 firstTriangle(uint32 i) const { return child[i]; }
};

// Same node as WideBLASNode, but in SoA layout: every box coordinate has its own array (min_x holds the min x of all children).
// SIMD can then load one coordinate of all children at once. Same size and same tree, only the order of the numbers changes.
template <uint32 N>
struct WideBLASNodeSoA {
    static constexpr uint32 WIDTH = N;
    static constexpr uint32 EMPTY = ~0u;
    using Ref = uint32;

    float min_x[N], min_y[N], min_z[N];
    float max_x[N], max_y[N], max_z[N];
    uint32 child[N];
    uint32 triangle_cnt[N];

    bool isEmpty(uint32 i) const { return child[i] == EMPTY; }
    bool isLeaf(uint32 i) const { return triangle_cnt[i] > 0; }
    Ref childNode(uint32 i) const { return child[i]; }
    uint32 firstTriangle(uint32 i) const { return child[i]; }
};

// Same tree as BLASNode, but a node stores the addresses of its children instead of their indices.
// No index math is needed to find a child, but the node is bigger (48 bytes instead of 40)
struct BLASNodePtr {
    using Ref = const BLASNodePtr*;

    vec3 aabb_min, aabb_max;
    const BLASNodePtr* left_child;
    const BLASNodePtr* right_child;
    uint32 first_triangle_index, triangle_cnt;

    bool isLeaf() const { return triangle_cnt > 0; }
};

// Same node as WideBLASNode (AoS), but an inner child is stored as the address of its node.
// A child slot is 8 bytes instead of 4, so BVH4 nodes are 144 bytes instead of 128 and BVH8 nodes 288 instead of 256
template <uint32 N>
struct WideBLASNodePtr {
    static constexpr uint32 WIDTH = N;
    static constexpr uintptr_t EMPTY = ~uintptr_t(0);
    using Ref = const WideBLASNodePtr*;

    vec3 child_aabb_min[N], child_aabb_max[N];
    uintptr_t child[N];     // inner child: address of its node, leaf child: index of its first triangle, EMPTY: no child
    uint32 triangle_cnt[N]; // 0 for inner child, > 0 for leaf child

    bool isEmpty(uint32 i) const { return child[i] == EMPTY; }
    bool isLeaf(uint32 i) const { return triangle_cnt[i] > 0; }
    Ref childNode(uint32 i) const { return reinterpret_cast<Ref>(child[i]); }
    uint32 firstTriangle(uint32 i) const { return static_cast<uint32>(child[i]); }
};

// Size of one CPU BLAS node for a BVH width, SoA nodes are as big as AoS nodes, pointer nodes are bigger
constexpr size_t cpuBLASNodeSize(uint32 width, bool pointer_nodes) {
    switch (width) {
    case 4: return pointer_nodes ? sizeof(WideBLASNodePtr<4>) : sizeof(WideBLASNode<4>);
    case 8: return pointer_nodes ? sizeof(WideBLASNodePtr<8>) : sizeof(WideBLASNode<8>);
    default: return pointer_nodes ? sizeof(BLASNodePtr) : sizeof(BLASNode);
    }
}

struct TLASNode {
    vec3 aabb_min, aabb_max;
    uint32 left_right; // 2x16 bits for left and right child index
    const Hittable* blas; // Valid only for leaf nodes
    bool isLeaf() const { return left_right == 0; } // for interior nodes one of the childs must be greater than 0
};

// Stats of the wide BLASes (BVH4 or BVH8), summed like BLASStats
struct WideBLASStats {
    double collapse_time_ms = 0.0; // only collapsing, the binary BLAS build is not included
    uint64 node_cnt = 0;
    uint64 child_cnt = 0; // used child slots, children per node = child_cnt / node_cnt
    uint32 max_depth = 0; // nodes on the longest path from root, leaves are not nodes here
};

// Summed over all BLASes built since the last reset (scene load or BVH technique switch)
struct BLASStats {
    double build_time_ms = 0.0; // only the build algorithm, without preparing the triangles
    uint32 blas_cnt = 0;
    uint64 node_cnt = 0;
    uint64 leaf_cnt = 0;
    uint64 leaf_triangle_cnt = 0; // average triangles per leaf
    uint32 max_depth = 0;
    double sah_cost_sum = 0.0; // SAH cost of every BLAS added together (average)
    WideBLASStats bvh4, bvh8;
};

struct IntersectResult {
    float t = float_max; // Intersection distance
    // buv is short for barycentrics uv, vec3(alpha, beta, gamma), we currently store only beta and gamma and calculate alpha with those 2
    vec2 buv = vec2();
    uint32 closest_tri_index = ~0u;
};

#endif