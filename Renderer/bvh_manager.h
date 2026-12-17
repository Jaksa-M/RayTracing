#ifndef BVH_MANAGER_H
#define BVH_MANAGER_H

#include <vector>
#include <array>
#include <unordered_map>
#include <span>
#include "vec3.h"
#include "bvh_builder.h"
#include "types.h"
#include "bvh_types.h"

class MeshBufferManager;
struct GUISettings;
class Hittable;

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
	};
	std::unordered_map<MeshHandle, BVHInfo> bvh_info_;

	std::vector<TLASNode> tlas_nodes_;

	void transformToTriangles(std::span<const float> vertices, std::span<const uint32> indices,
		std::vector<Triangle>& triangles, std::vector<uint32>& triangle_indices);
};

#endif