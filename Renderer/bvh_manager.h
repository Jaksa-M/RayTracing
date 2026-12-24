#ifndef BVH_MANAGER_H
#define BVH_MANAGER_H

#include <vector>
#include <array>
#include <unordered_map>
#include <span>
#include <memory>
#include <new>
#include <cstring>
#include <type_traits>
#include "vec3.h"
#include "bvh_builder.h"
#include "types.h"
#include "bvh_types.h"

class MeshBufferManager;
struct GUISettings;
class Hittable;

// Copy of an array that starts at a 64-byte boundary (start of a cache line).
// Then a 128-byte BVH4 node always fills exactly 2 cache lines and a 256-byte BVH8 node 4, instead of 3 and 5.
template <typename T>
class CacheAlignedArray {
public:
	static constexpr std::size_t ALIGNMENT = 64;

	void assign(std::span<const T> src) {
		static_assert(std::is_trivially_copyable_v<T>);
		data_.reset(static_cast<T*>(::operator new(src.size_bytes(), std::align_val_t(ALIGNMENT))));
		std::memcpy(data_.get(), src.data(), src.size_bytes());
		size_ = src.size();
	}
	std::span<const T> span() const { return {data_.get(), size_}; }
	bool empty() const { return size_ == 0; }

private:
	struct Free {
		void operator()(T* p) const { ::operator delete(p, std::align_val_t(ALIGNMENT)); }
	};
	std::unique_ptr<T, Free> data_;
	std::size_t size_ = 0;
};

class BVHManager {
public:
	BVHManager(GUISettings* settings);

	void buildBLAS(MeshBufferManager* mesh_buf_manager, MeshHandle mesh_handle); // building BLASes
	void rebuildBLAS(MeshBufferManager* mesh_buf_manager, MeshHandle mesh_handle); // building BLAS again with current BVH technique
    void buildTLAS(std::span<const std::pair<vec3, vec3>> blas_bounds,
                   std::span<std::shared_ptr<Hittable>> rt_meshes); // building TLAS

	std::span<const BLASNode> getBLASNodes(MeshHandle mesh_handle) const;
	std::span<const WideBLASNode<4>> getBLAS4Nodes(MeshHandle mesh_handle) const;
	std::span<const WideBLASNode<8>> getBLAS8Nodes(MeshHandle mesh_handle) const;
	std::span<const WideBLASNodeSoA<4>> getBLAS4SoANodes(MeshHandle mesh_handle) const;
	std::span<const WideBLASNodeSoA<8>> getBLAS8SoANodes(MeshHandle mesh_handle) const;
	std::span<const float> getPackedLeafVertices(MeshHandle mesh_handle) const;
	std::span<const BLASNodePtr> getBLASPtrNodes(MeshHandle mesh_handle) const; // empty unless the pointer layout was chosen
	std::span<const WideBLASNodePtr<4>> getBLAS4PtrNodes(MeshHandle mesh_handle) const;
	std::span<const WideBLASNodePtr<8>> getBLAS8PtrNodes(MeshHandle mesh_handle) const;
	std::span<const TLASNode> getTLASNodes() const;

	const GUISettings* getSettings() const { return settings_; }
	const BLASStats& getBLASStats() const;
	void resetBLASStats(); // called before a scene load or a BVH rebuild, so stats describe only the current BVH
	void clear(); // removes all BLASes and the TLAS (when the scene is changed)

private:
	GUISettings* settings_;
	BLASStats blas_stats_;
	struct BVHInfo {
		std::vector<BLASNode> bvh_nodes;
		std::vector<WideBLASNode<4>> bvh4_nodes; // bvh_nodes collapsed to 4 children per node
		std::vector<WideBLASNode<8>> bvh8_nodes; // bvh_nodes collapsed to 8 children per node
		std::vector<WideBLASNodeSoA<4>> bvh4_soa_nodes; // same wide nodes in SoA layout
		std::vector<WideBLASNodeSoA<8>> bvh8_soa_nodes;
		std::vector<float> packed_leaf_vertices; // 3 vertices of every triangle, in leaf order (no index lookup)
		// Same wide nodes starting at a 64-byte boundary, made only when node alignment is on
		CacheAlignedArray<WideBLASNode<4>> bvh4_aligned;
		CacheAlignedArray<WideBLASNode<8>> bvh8_aligned;
		CacheAlignedArray<WideBLASNodeSoA<4>> bvh4_soa_aligned;
		CacheAlignedArray<WideBLASNodeSoA<8>> bvh8_soa_aligned;
		// Same nodes with child addresses instead of indices, made only when the pointer layout is chosen.
		// The addresses point into these vectors, so they must never be resized after the build
		std::vector<BLASNodePtr> bvh_ptr_nodes;
		std::vector<WideBLASNodePtr<4>> bvh4_ptr_nodes;
		std::vector<WideBLASNodePtr<8>> bvh8_ptr_nodes;
	};
	std::unordered_map<MeshHandle, BVHInfo> bvh_info_;
	// Index order before the first build. The build reorders the indices, so a rebuild starts from this order again,
	// otherwise the same settings could give a slightly different tree after every rebuild
	std::unordered_map<MeshHandle, std::vector<uint32>> original_indices_;

	std::vector<TLASNode> tlas_nodes_;

	void transformToTriangles(std::span<const float> vertices, std::span<const uint32> indices,
		std::vector<Triangle>& triangles, std::vector<uint32>& triangle_indices);
};

#endif