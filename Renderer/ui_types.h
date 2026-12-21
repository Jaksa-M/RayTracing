#ifndef UI_TYPES_H
#define UI_TYPES_H

#include "vec3.h"
#include <string>

enum class SceneType {
    RT_MESHES,       // scene_rt_meshes
    CORNELL_BOX,     // scene_cornell_box
    OBJ_LOADER,      // scene_custom_meshes
    MATERIAL_TESTING, // scene_material_testing
    OBJ_SINGLE_MESH  // scene_obj_single_mesh (whole OBJ as one mesh, for BVH benchmarking)
};

enum class BVHTechnique {
    MIDPOINT_SPLIT,
    SAH,
    BINNED_SAH
};

// How CPU BLAS nodes are stored, the tree itself is the same
enum class NodeLayout {
    AOS,         // child boxes one after another, children found by index
    SOA,         // one array per box coordinate (BVH4/BVH8 only, BVH2 uses AoS)
    AOS_POINTERS // like AoS, but children found by their address
};

// Order of BLAS nodes in memory, the tree itself is the same
enum class NodeOrder {
    DEPTH_FIRST,   // build order: a node, then its whole subtree
    BREADTH_FIRST, // level by level
    RANDOM         // shuffled with a fixed seed, the worst case for memory locality
};

// Order of the rays of one bounce before they are traced (CPU wavefront only), the rays themselves are the same
enum class RaySort {
    NONE,         // order in which the rays were made
    OCTANT,       // by the octant of the direction (signs of x, y, z)
    MORTON,       // by the Morton code of the origin, so rays starting close together are traced together
    OCTANT_MORTON // by octant first, then by Morton code inside each octant
};

enum class MeshColor {
    MATERIAL,
    GEOMETRIC_NORMAL,
    SHADING_NORMAL,
    DEPTH,
    UV,
    ROUGHNESS
};

struct CameraPreset {
    CameraPreset() {}
    CameraPreset(std::string name, vec3 dir, vec3 pos, vec3 up, vec3 right, float focal_len)
        : name(name), dir(dir), pos(pos), up(up), right(right), focal_len(focal_len) {}
    std::string name;
    vec3 dir;
    vec3 pos;
    vec3 up;
    vec3 right;
    float focal_len;
};

#endif
