#include "bvh_manager.h"
#include "bvh_builder.h"
#include "mesh_buffer_manager.h"
#include "gui_settings.h"
#include "hittable.h"
#include <utility> // for std::pair
#include <algorithm> // for std::max
#include <iostream>
#include <chrono>
#include <numeric> // for std::iota
#include <random>

// How much work a random ray needs in this tree (lower is better).
// Bigger nodes are hit more often, so each node counts by its area compared to the root.
// Testing one triangle costs 1, visiting one inner node costs traversal_cost.
static double sahCost(const std::vector<BLASNode>& nodes, double traversal_cost) {
    auto area = [](const BLASNode& node) {
        vec3 extent = node.aabb_max - node.aabb_min;
        return double(extent.x()) * extent.y() + double(extent.y()) * extent.z() + double(extent.z()) * extent.x();
    };
    double root_area = area(nodes[0]);
    if (root_area <= 0.0) return 0.0; // flat mesh without area, the probabilities can't be computed

    double cost = 0.0;
    for (const BLASNode& node : nodes) {
        double probability = area(node) / root_area;
        if (node.isLeaf()) cost += probability * node.triangle_cnt;
        else cost += probability * traversal_cost;
    }
    return cost;
}

// Depth of the deepest leaf (root has depth 1)
static uint32 maxDepth(const std::vector<BLASNode>& nodes) {
    uint32 max_depth = 0;
    std::vector<std::pair<uint32, uint32>> stack{{0u, 1u}}; // node index, depth
    while (!stack.empty()) {
        auto [index, depth] = stack.back();
        stack.pop_back();
        max_depth = std::max(max_depth, depth);
        if (!nodes[index].isLeaf()) {
            stack.push_back({nodes[index].left_child, depth + 1});
            stack.push_back({nodes[index].right_child, depth + 1});
        }
    }
    return max_depth;
}

// Makes a wide node from binary node bin_index and returns its index. Its children are found by repeatedly opening
// (replacing with its two children) the inner child with the largest surface area, until there are N children
// or all of them are leaves. Leaves and triangle order are the same as in the binary BLAS.
template <uint32 N>
static uint32 collapseNode(const std::vector<BLASNode>& nodes, uint32 bin_index, std::vector<WideBLASNode<N>>& wide_nodes) {
    uint32 wide_index = static_cast<uint32>(wide_nodes.size());
    wide_nodes.emplace_back();

    uint32 children[N]; // binary node indices of the children
    uint32 child_cnt = 0;
    const BLASNode& node = nodes[bin_index];
    if (node.isLeaf()) {
        children[child_cnt++] = bin_index; // only when the root is a leaf (mesh with very few triangles)
    } else {
        children[child_cnt++] = node.left_child;
        children[child_cnt++] = node.right_child;
    }

    while (child_cnt < N) {
        int32 largest = -1;
        float largest_area = -1.0f;
        for (uint32 i = 0; i < child_cnt; i++) {
            const BLASNode& child = nodes[children[i]];
            if (child.isLeaf()) continue;
            vec3 e = child.aabb_max - child.aabb_min;
            float area = e.x() * e.y() + e.y() * e.z() + e.z() * e.x();
            if (area > largest_area) {
                largest_area = area;
                largest = i;
            }
        }
        if (largest == -1) break; // all children are leaves

        uint32 opened = children[largest];
        children[largest] = nodes[opened].left_child;
        children[child_cnt++] = nodes[opened].right_child;
    }

    for (uint32 i = 0; i < child_cnt; i++) {
        const BLASNode& child = nodes[children[i]];
        uint32 child_value = child.isLeaf() ? child.first_triangle_index : collapseNode<N>(nodes, children[i], wide_nodes);

        WideBLASNode<N>& wide_node = wide_nodes[wide_index]; // taken after the recursive call, because emplace_back can move the nodes
        wide_node.child_aabb_min[i] = child.aabb_min;
        wide_node.child_aabb_max[i] = child.aabb_max;
        wide_node.child[i] = child_value;
        wide_node.triangle_cnt[i] = child.isLeaf() ? child.triangle_cnt : 0;
    }
    return wide_index;
}

// Collapses the binary BLAS into a BVH with N children per node and adds its numbers to stats
template <uint32 N>
static void collapseBLAS(const std::vector<BLASNode>& nodes, std::vector<WideBLASNode<N>>& wide_nodes, WideBLASStats& stats) {
    auto start_time = std::chrono::steady_clock::now();
    wide_nodes.clear();
    collapseNode<N>(nodes, 0, wide_nodes);
    std::chrono::duration<double, std::milli> collapse_time = std::chrono::steady_clock::now() - start_time;

    // Depth and the leaf check are done after the timing, so they don't count as collapse time
    uint64 leaf_cnt = 0, leaf_triangle_cnt = 0;
    uint32 max_depth = 0;
    std::vector<std::pair<uint32, uint32>> stack{{0u, 1u}}; // node index, depth
    while (!stack.empty()) {
        auto [index, depth] = stack.back();
        stack.pop_back();
        max_depth = std::max(max_depth, depth);
        const WideBLASNode<N>& node = wide_nodes[index];
        for (uint32 i = 0; i < N; i++) {
            if (node.isEmpty(i)) continue;
            stats.child_cnt++;
            if (node.isLeaf(i)) {
                leaf_cnt++;
                leaf_triangle_cnt += node.triangle_cnt[i];
            } else {
                stack.push_back({node.child[i], depth + 1});
            }
        }
    }

    // Collapsing only regroups the nodes, so the wide BLAS must have exactly the same leaves as the binary one
    uint64 bin_leaf_cnt = 0, bin_leaf_triangle_cnt = 0;
    for (const BLASNode& node : nodes) {
        if (node.isLeaf()) {
            bin_leaf_cnt++;
            bin_leaf_triangle_cnt += node.triangle_cnt;
        }
    }
    if (leaf_cnt != bin_leaf_cnt || leaf_triangle_cnt != bin_leaf_triangle_cnt) {
        std::cerr << "WARNING: BVH" << N << " has " << leaf_cnt << " leaves with " << leaf_triangle_cnt << " triangles, but binary BLAS has "
                  << bin_leaf_cnt << " leaves with " << bin_leaf_triangle_cnt << " triangles.\n";
    }

    stats.collapse_time_ms += collapse_time.count();
    stats.node_cnt += wide_nodes.size();
    stats.max_depth = std::max(stats.max_depth, max_depth);
}

// Indices of the child nodes of a node (leaf children and empty slots have no node)
static void innerChildren(const BLASNode& node, std::vector<uint32>& children) {
    if (node.isLeaf()) return;
    children.push_back(node.left_child);
    children.push_back(node.right_child);
}
template <uint32 N>
static void innerChildren(const WideBLASNode<N>& node, std::vector<uint32>& children) {
    for (uint32 i = 0; i < N; i++) {
        if (!node.isEmpty(i) && !node.isLeaf(i)) children.push_back(node.child[i]);
    }
}

// Changes child indices to the new positions of the nodes
static void remapChildren(BLASNode& node, const std::vector<uint32>& new_index) {
    if (node.isLeaf()) return;
    node.left_child = new_index[node.left_child];
    node.right_child = new_index[node.right_child];
}
template <uint32 N>
static void remapChildren(WideBLASNode<N>& node, const std::vector<uint32>& new_index) {
    for (uint32 i = 0; i < N; i++) {
        if (!node.isEmpty(i) && !node.isLeaf(i)) node.child[i] = new_index[node.child[i]];
    }
}

// Puts the nodes in the chosen order. The root stays first and the tree stays the same, only the positions in memory change
template <typename Node>
static void reorderNodes(std::vector<Node>& nodes, NodeOrder order) {
    if (order == NodeOrder::DEPTH_FIRST || nodes.size() < 2) return; // nodes are already built in depth-first order

    std::vector<uint32> old_index; // old_index[k] = where the node that goes to position k is now
    old_index.reserve(nodes.size());
    if (order == NodeOrder::BREADTH_FIRST) {
        old_index.push_back(0);
        std::vector<uint32> children;
        for (size_t k = 0; k < old_index.size(); k++) { // old_index is also the queue, it grows while it is read
            children.clear();
            innerChildren(nodes[old_index[k]], children);
            old_index.insert(old_index.end(), children.begin(), children.end());
        }
        if (old_index.size() != nodes.size()) {
            std::cerr << "WARNING: " << nodes.size() - old_index.size() << " BLAS nodes can't be reached from the root, order not changed\n";
            return;
        }
    } else {
        old_index.resize(nodes.size());
        std::iota(old_index.begin(), old_index.end(), 0u);
        std::mt19937 rng(12345); // fixed seed, so every build gives the same order
        std::shuffle(old_index.begin() + 1, old_index.end(), rng);
    }

    std::vector<uint32> new_index(nodes.size());
    for (uint32 k = 0; k < old_index.size(); k++) new_index[old_index[k]] = k;

    std::vector<Node> reordered(nodes.size());
    for (uint32 k = 0; k < old_index.size(); k++) {
        reordered[k] = nodes[old_index[k]];
        remapChildren(reordered[k], new_index);
    }
    nodes = std::move(reordered);
}

// Copies the nodes and stores each inner child as the address of its node instead of its index (same tree, same order).
// The size is set first, so the addresses taken while copying stay valid
static void toPointers(const std::vector<BLASNode>& nodes, std::vector<BLASNodePtr>& ptr_nodes) {
    ptr_nodes.resize(nodes.size());
    for (size_t n = 0; n < nodes.size(); n++) {
        BLASNodePtr& p = ptr_nodes[n];
        p.aabb_min = nodes[n].aabb_min;
        p.aabb_max = nodes[n].aabb_max;
        p.left_child = nodes[n].isLeaf() ? nullptr : &ptr_nodes[nodes[n].left_child];
        p.right_child = nodes[n].isLeaf() ? nullptr : &ptr_nodes[nodes[n].right_child];
        p.first_triangle_index = nodes[n].first_triangle_index;
        p.triangle_cnt = nodes[n].triangle_cnt;
    }
}
template <uint32 N>
static void toPointers(const std::vector<WideBLASNode<N>>& nodes, std::vector<WideBLASNodePtr<N>>& ptr_nodes) {
    ptr_nodes.resize(nodes.size());
    for (size_t n = 0; n < nodes.size(); n++) {
        for (uint32 i = 0; i < N; i++) {
            WideBLASNodePtr<N>& p = ptr_nodes[n];
            p.child_aabb_min[i] = nodes[n].child_aabb_min[i];
            p.child_aabb_max[i] = nodes[n].child_aabb_max[i];
            p.triangle_cnt[i] = nodes[n].triangle_cnt[i];
            if (nodes[n].isEmpty(i)) p.child[i] = WideBLASNodePtr<N>::EMPTY;
            else if (nodes[n].isLeaf(i)) p.child[i] = nodes[n].child[i]; // leaf: first triangle index, as before
            else p.child[i] = reinterpret_cast<uintptr_t>(&ptr_nodes[nodes[n].child[i]]);
        }
    }
}

// Copies the wide nodes into SoA layout, the tree stays the same
template <uint32 N>
static void toSoA(const std::vector<WideBLASNode<N>>& nodes, std::vector<WideBLASNodeSoA<N>>& soa_nodes) {
    soa_nodes.resize(nodes.size());
    for (size_t n = 0; n < nodes.size(); n++) {
        for (uint32 i = 0; i < N; i++) {
            soa_nodes[n].min_x[i] = nodes[n].child_aabb_min[i].x();
            soa_nodes[n].min_y[i] = nodes[n].child_aabb_min[i].y();
            soa_nodes[n].min_z[i] = nodes[n].child_aabb_min[i].z();
            soa_nodes[n].max_x[i] = nodes[n].child_aabb_max[i].x();
            soa_nodes[n].max_y[i] = nodes[n].child_aabb_max[i].y();
            soa_nodes[n].max_z[i] = nodes[n].child_aabb_max[i].z();
            soa_nodes[n].child[i] = nodes[n].child[i];
            soa_nodes[n].triangle_cnt[i] = nodes[n].triangle_cnt[i];
        }
    }
}

BVHManager::BVHManager(GUISettings* settings): settings_(settings) {
    
}

void BVHManager::buildBLAS(MeshBufferManager* mesh_buf_manager, MeshHandle mesh_handle) {
    // BVH for that mesh handle doesn't exists, so we have to build it
    if (auto it = bvh_info_.find(mesh_handle); it == bvh_info_.end()) {
        std::span<const float> vertices = mesh_buf_manager->getAttribute(mesh_handle, AttributeType::Position);
        std::span<uint32> indices = mesh_buf_manager->getIndices(mesh_handle);
        original_indices_.try_emplace(mesh_handle, indices.begin(), indices.end()); // kept only from the first build

        std::vector<Triangle> triangles;
        std::vector<uint32> triangle_indices;

        transformToTriangles(vertices, indices, triangles, triangle_indices);

        BLASBuildSettings build_settings;
        build_settings.max_leaf_triangles = settings_->max_leaf_triangles;
        build_settings.adaptive_leaves = settings_->adaptive_leaves;
        build_settings.traversal_cost = settings_->sah_traversal_cost;
        BVHBuilder bvh_builder(vertices, indices, triangles, triangle_indices, build_settings);

        auto start_time = std::chrono::steady_clock::now();
        switch (settings_->BVH_technique) {
        case BVHTechnique::MIDPOINT_SPLIT: // midpoint split
            bvh_info_[mesh_handle].bvh_nodes = bvh_builder.buildBLAS();
            break;
        case BVHTechnique::SAH: // SAH
            bvh_info_[mesh_handle].bvh_nodes = bvh_builder.buildBLASSAH();
            break;
        case BVHTechnique::BINNED_SAH: // binned SAH
            bvh_info_[mesh_handle].bvh_nodes = bvh_builder.buildBLASBinnedSAH();
            break;
        }
        std::chrono::duration<double, std::milli> build_time = std::chrono::steady_clock::now() - start_time;

        reorderNodes(bvh_info_[mesh_handle].bvh_nodes, settings_->node_order); // not counted as build time
        const std::vector<BLASNode>& nodes = bvh_info_[mesh_handle].bvh_nodes;

        // Traversal stack holds at most one node per level, so a deeper tree could lose nodes during traversal
        uint32 depth = maxDepth(nodes);
        if (depth > BLAS_TRAVERSAL_STACK_SIZE) {
            std::cerr << "WARNING: BLAS of mesh " << mesh_handle << " has depth " << depth << ", but traversal stack holds only "
                      << BLAS_TRAVERSAL_STACK_SIZE << " nodes. Parts of the mesh may not be rendered.\n";
        }

        blas_stats_.build_time_ms += build_time.count();
        blas_stats_.blas_cnt++;
        blas_stats_.node_cnt += nodes.size();
        blas_stats_.max_depth = std::max(blas_stats_.max_depth, depth);
        blas_stats_.sah_cost_sum += sahCost(nodes, settings_->sah_traversal_cost);
        for (const BLASNode& node : nodes) {
            if (node.isLeaf()) {
                blas_stats_.leaf_cnt++;
                blas_stats_.leaf_triangle_cnt += node.triangle_cnt;
            }
        }

        // Wide versions of the same BLAS
        collapseBLAS<4>(nodes, bvh_info_[mesh_handle].bvh4_nodes, blas_stats_.bvh4);
        collapseBLAS<8>(nodes, bvh_info_[mesh_handle].bvh8_nodes, blas_stats_.bvh8);
        reorderNodes(bvh_info_[mesh_handle].bvh4_nodes, settings_->node_order); // collapse always makes depth-first order
        reorderNodes(bvh_info_[mesh_handle].bvh8_nodes, settings_->node_order);
        toSoA<4>(bvh_info_[mesh_handle].bvh4_nodes, bvh_info_[mesh_handle].bvh4_soa_nodes);
        toSoA<8>(bvh_info_[mesh_handle].bvh8_nodes, bvh_info_[mesh_handle].bvh8_soa_nodes);

        // Indices are already in leaf order after the build, so copying the vertices in index order
        // puts the triangles of every leaf next to each other (9 floats per triangle)
        std::vector<float>& packed = bvh_info_[mesh_handle].packed_leaf_vertices;
        packed.resize(indices.size() * 3);
        for (size_t i = 0; i < indices.size(); i++) {
            packed[i * 3 + 0] = vertices[indices[i] * 3 + 0];
            packed[i * 3 + 1] = vertices[indices[i] * 3 + 1];
            packed[i * 3 + 2] = vertices[indices[i] * 3 + 2];
        }

        // Copies with child addresses instead of indices (only when the pointer layout is chosen)
        if (settings_->node_layout == NodeLayout::AOS_POINTERS) {
            BVHInfo& info = bvh_info_[mesh_handle];
            toPointers(info.bvh_nodes, info.bvh_ptr_nodes);
            toPointers<4>(info.bvh4_nodes, info.bvh4_ptr_nodes);
            toPointers<8>(info.bvh8_nodes, info.bvh8_ptr_nodes);
        }

        // Copies of the wide nodes that start at a 64-byte boundary (only when node alignment is on)
        if (settings_->align_nodes) {
            BVHInfo& info = bvh_info_[mesh_handle];
            info.bvh4_aligned.assign(info.bvh4_nodes);
            info.bvh8_aligned.assign(info.bvh8_nodes);
            info.bvh4_soa_aligned.assign(info.bvh4_soa_nodes);
            info.bvh8_soa_aligned.assign(info.bvh8_soa_nodes);
        }
    }
}

void BVHManager::rebuildBLAS(MeshBufferManager* mesh_buf_manager, MeshHandle mesh_handle) {
    // buildBLAS skips meshes that already have a BLAS, so the old one is removed first
    bvh_info_.erase(mesh_handle);
    if (auto it = original_indices_.find(mesh_handle); it != original_indices_.end()) {
        std::span<uint32> indices = mesh_buf_manager->getIndices(mesh_handle);
        std::copy(it->second.begin(), it->second.end(), indices.begin());
    }
    buildBLAS(mesh_buf_manager, mesh_handle);
}

void BVHManager::buildTLAS(std::span<const std::pair<vec3, vec3>> blas_bounds, std::span<std::shared_ptr<Hittable>> rt_meshes) {
    BVHBuilder bvh_builder;
    tlas_nodes_ = bvh_builder.buildTLAS(blas_bounds, rt_meshes);
}

std::span<const BLASNode> BVHManager::getBLASNodes(MeshHandle mesh_handle) const {
    if (auto it = bvh_info_.find(mesh_handle); it != bvh_info_.end()) {
        return std::span(it->second.bvh_nodes);
    }
    return {};
}

// The aligned copy exists only when node alignment was on during the build, otherwise the normal array is used
template <typename T>
static std::span<const T> pickNodes(const std::vector<T>& nodes, const CacheAlignedArray<T>& aligned) {
    return aligned.empty() ? std::span<const T>(nodes) : aligned.span();
}

std::span<const WideBLASNode<4>> BVHManager::getBLAS4Nodes(MeshHandle mesh_handle) const {
    if (auto it = bvh_info_.find(mesh_handle); it != bvh_info_.end()) {
        return pickNodes(it->second.bvh4_nodes, it->second.bvh4_aligned);
    }
    return {};
}

std::span<const WideBLASNode<8>> BVHManager::getBLAS8Nodes(MeshHandle mesh_handle) const {
    if (auto it = bvh_info_.find(mesh_handle); it != bvh_info_.end()) {
        return pickNodes(it->second.bvh8_nodes, it->second.bvh8_aligned);
    }
    return {};
}

std::span<const WideBLASNodeSoA<4>> BVHManager::getBLAS4SoANodes(MeshHandle mesh_handle) const {
    if (auto it = bvh_info_.find(mesh_handle); it != bvh_info_.end()) {
        return pickNodes(it->second.bvh4_soa_nodes, it->second.bvh4_soa_aligned);
    }
    return {};
}

std::span<const WideBLASNodeSoA<8>> BVHManager::getBLAS8SoANodes(MeshHandle mesh_handle) const {
    if (auto it = bvh_info_.find(mesh_handle); it != bvh_info_.end()) {
        return pickNodes(it->second.bvh8_soa_nodes, it->second.bvh8_soa_aligned);
    }
    return {};
}

std::span<const float> BVHManager::getPackedLeafVertices(MeshHandle mesh_handle) const {
    if (auto it = bvh_info_.find(mesh_handle); it != bvh_info_.end()) {
        return std::span(it->second.packed_leaf_vertices);
    }
    return {};
}

std::span<const BLASNodePtr> BVHManager::getBLASPtrNodes(MeshHandle mesh_handle) const {
    if (auto it = bvh_info_.find(mesh_handle); it != bvh_info_.end()) {
        return std::span(it->second.bvh_ptr_nodes);
    }
    return {};
}

std::span<const WideBLASNodePtr<4>> BVHManager::getBLAS4PtrNodes(MeshHandle mesh_handle) const {
    if (auto it = bvh_info_.find(mesh_handle); it != bvh_info_.end()) {
        return std::span(it->second.bvh4_ptr_nodes);
    }
    return {};
}

std::span<const WideBLASNodePtr<8>> BVHManager::getBLAS8PtrNodes(MeshHandle mesh_handle) const {
    if (auto it = bvh_info_.find(mesh_handle); it != bvh_info_.end()) {
        return std::span(it->second.bvh8_ptr_nodes);
    }
    return {};
}

std::span<const TLASNode> BVHManager::getTLASNodes() const {
    return tlas_nodes_;
}

const BLASStats& BVHManager::getBLASStats() const {
    return blas_stats_;
}

void BVHManager::resetBLASStats() {
    blas_stats_ = BLASStats();
}

void BVHManager::clear() {
    bvh_info_.clear();
    original_indices_.clear();
    std::vector<TLASNode>().swap(tlas_nodes_); // swap frees the memory
}

void BVHManager::transformToTriangles(std::span<const float> vertices, std::span<const uint32> indices,
    std::vector<Triangle>& triangles, std::vector<uint32>& triangle_indices) {

    // Calculate each triangle centroid and insert that, coordinates and vertex normals into triangles vector
    for (uint32 i = 0; i < indices.size(); i += 3) {
        uint32 i0 = indices[i];
        uint32 i1 = indices[i + 1];
        uint32 i2 = indices[i + 2];

        point3 v0(vertices[i0 * 3], vertices[i0 * 3 + 1], vertices[i0 * 3 + 2]);
        point3 v1(vertices[i1 * 3], vertices[i1 * 3 + 1], vertices[i1 * 3 + 2]);
        point3 v2(vertices[i2 * 3], vertices[i2 * 3 + 1], vertices[i2 * 3 + 2]);

        point3 centroid = (v0 + v1 + v2) * (1.0f / 3.0f);

        triangles.push_back({ v0, v1, v2, vec3(), vec3(), vec3(), centroid}); // normals are not important right now
    }

    // Keeps track of where each triangle is, because we will swap indices while creating BVH, in order not to swap whole 
    // Triangle structure which can be pretty big.
    for (int i = 0; i < triangles.size(); i++) {
        triangle_indices.push_back(i);
    }
}
