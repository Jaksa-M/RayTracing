#ifndef RT_MESH_H
#define RT_MESH_H

#include <span>
#include "matrix.h"
#include "bvh_builder.h"
#include "mesh.h"
#include "shader.h"
#include "camera.h"
#include "types.h"
#include "mesh_buffer_manager.h"

struct Context;

class RTMesh : public Hittable {
public:
    RTMesh(Context& context, MeshHandle mesh_handle, std::shared_ptr<Material> mat);

    std::string object_type() const override { return "cube triangle mesh"; }

    bool hit(const ray& r, interval ray_t, HitRecord& rec) const override; // Without BVH
    bool hit_BVH(const ray& r, interval ray_t, HitRecord& rec) const; // With BVH

    // Functions to draw box for every node inside BVH tree
    void drawBVHTree(std::span<std::unique_ptr<Mesh>> bounding_boxes, uint32 index, std::unique_ptr<Shader>& shader_prog, Camera& cam);
    void drawBVHLeaves(std::span<std::unique_ptr<Mesh>> bounding_boxes, uint32 index, std::unique_ptr<Shader>& shader_prog, Camera& cam);

    MeshHandle getMeshHandle() const;

    void setTransformationMatrix(const matrix4x4& mat) override;

    void update() override;
    uint32 getTriangleCount() const override;

    void getWorldBoundingBox(vec3& aabb_min, vec3& aabb_max);

    std::span<const BLASNode> getBLASNodes();

private:
    template <bool nearest_first, bool skip_behind_hit, bool packed_leaves>
    void intersectAnyBLAS(const ray& r, interval ray_t, IntersectResult& intersect_result, float& closest_hit_t) const;

    Context& context_;

    MeshHandle mesh_handle_;
    
    ResolvedMeshInfo res_mesh_info_;
    std::span<const BLASNode> bvh_nodes_;
    std::span<const WideBLASNode<4>> bvh4_nodes_;
    std::span<const WideBLASNode<8>> bvh8_nodes_;
    std::span<const WideBLASNodeSoA<4>> bvh4_soa_nodes_; // same nodes in SoA layout
    std::span<const WideBLASNodeSoA<8>> bvh8_soa_nodes_;
    std::span<const BLASNodePtr> bvh_ptr_nodes_; // same nodes with child addresses, empty unless the pointer layout is chosen
    std::span<const WideBLASNodePtr<4>> bvh4_ptr_nodes_;
    std::span<const WideBLASNodePtr<8>> bvh8_ptr_nodes_;
    std::span<const float> packed_leaf_vertices_; // triangle vertices in leaf order, 9 floats per triangle
};
#endif