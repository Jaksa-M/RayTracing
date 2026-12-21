#ifndef GUI_SETTINGS_H
#define GUI_SETTINGS_H

#include "ui_types.h"

struct GUISettings {
    bool enable_BVH = true;
    BVHTechnique BVH_technique = BVHTechnique::SAH;
    uint32 bvh_width = 2;
    uint32 max_leaf_triangles = 2;
    bool adaptive_leaves = false; // SAH and binned SAH also stop splitting when a leaf is cheaper
    float sah_traversal_cost = 1.0f; // cost of visiting a node, compared to testing one triangle
    bool nearest_first = true; // traversal visits the nearer child first
    bool skip_behind_hit = true; // traversal skips boxes that start behind the closest hit so far
    NodeLayout node_layout = NodeLayout::AOS; // how CPU BLAS nodes are stored (AoS, SoA or AoS with pointers)
    NodeOrder node_order = NodeOrder::DEPTH_FIRST; // order of BLAS nodes in memory (CPU and GPU)
    bool align_nodes = false; // CPU BVH4/BVH8 nodes start at a 64-byte boundary (cache line)
    bool packed_leaf_triangles = false; // CPU leaves read a copy of their triangle vertices stored next to each other, no index lookup
    bool simd_box_tests = false; // CPU BVH4/BVH8 test all child boxes at once (SSE/AVX) instead of one by one
    bool wavefront = false; // CPU traces one bounce of all pixels at a time instead of whole pixel paths (needed for ray sorting)
    RaySort ray_sort = RaySort::NONE; // wavefront only: sorts the rays of every bounce before tracing them
    bool sort_camera_rays = false; // wavefront only: camera rays are sorted too, not only the bounce rays
    MeshColor mesh_color = MeshColor::MATERIAL;
    int32 selected_option = -1;
    float trace_percentage = 0.1f;
    int32 max_bounces = 2;
    float environment_light = 1.0f;
    bool debug_rays = false;
    bool freeze_camera = false;
    uint32 block_size = 8;
    bool multithreading = true;
    bool use_tiny_bvh = false;
    bool use_gpu = false;
    int32 spp = 1; // Samples per pixel
};

#endif