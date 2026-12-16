#include "hittable_list_custom_bvh.h"
#include "traversal_stats.h"
#include "interval.h"
#include <vector>
#include "bvh_manager.h"
#include "intersection_utility.h"
#include "gui_settings.h"

#define DEBUG_BLAS 0

// nearest_first: the nearer child is visited first, otherwise the left child is visited first
// skip_behind_hit: boxes behind the closest hit so far are skipped, otherwise boxes are tested up to the end of the ray
template <bool nearest_first, bool skip_behind_hit, bool posX, bool posY, bool posZ>
bool templatedIntersectTLAS(const ray& r, interval ray_t, HitRecord& rec, std::span<const TLASNode> tlas) {
    HitRecord temp_rec;
    bool hit_anything = false;
    float closest_so_far = ray_t.max;
    temp_rec.t = std::numeric_limits<float>::max();

    const uint32 MAX_STACK_SIZE = 64;
    uint32 stack[MAX_STACK_SIZE];
    uint32 stack_ptr = 0;

    stack[stack_ptr++] = 0; // Start from TLAS root (index 0)

    // Same every loop, so we precalculate it only once
    const vec3 dir = r.direction();
    const vec3 ori = r.origin();
    const vec3 inv_dir = vec3::invertVecSafe(dir);

    const float rox = ori.x() * inv_dir.x();
    const float roy = ori.y() * inv_dir.y();
    const float roz = ori.z() * inv_dir.z();

    // Tree Traversal
    while (stack_ptr > 0) {
        const uint32 node_idx = stack[--stack_ptr];
        const TLASNode& node = tlas[node_idx];
        const float box_limit = skip_behind_hit ? closest_so_far : ray_t.max;

        // Quick AABB reject for the whole node
        float closest_side;
        if (!intersectAABB<posX, posY, posZ>(ori, inv_dir, rox, roy, roz, node.aabb_min, node.aabb_max, box_limit, closest_side) ||
            closest_side > ray_t.max) {
            continue;
        }

        if (node.isLeaf()) {
            // Intersect with corresponding BLAS
            if (node.blas->hit(r, interval(ray_t.min, closest_so_far), temp_rec) && temp_rec.t < closest_so_far) {
                hit_anything = true;
                closest_so_far = temp_rec.t;
                rec = temp_rec;
            }
        }
        else {
            // Decode children
            const uint16_t left = node.left_right & 0xFFFF;
            const uint16_t right = (node.left_right >> 16) & 0xFFFF;

            // Compute distances for both children
            float dist_left, dist_right, exit_left, exit_right;
            bool hit_left, hit_right;
            slabTestTwoTLASNodes<posX, posY, posZ>(ori, inv_dir, rox, roy, roz, tlas[left].aabb_min, tlas[left].aabb_max, tlas[right].aabb_min,
                                                       tlas[right].aabb_max, box_limit, hit_left, dist_left, hit_right, dist_right,
                                                       exit_left, exit_right);

            if (hit_left && hit_right) {
                if constexpr (nearest_first) {
                    // A ray that starts inside both boxes can't tell which is nearer by entry,
                    // so the box it leaves first goes first (mesh boxes overlap a lot)
                    bool inside_both = dist_left <= 0.0f && dist_right <= 0.0f;
                    bool left_first = inside_both ? exit_left < exit_right : dist_left < dist_right;
                    stack[stack_ptr++] = left_first ? right : left;
                    stack[stack_ptr++] = left_first ? left : right;
                } else {
                    stack[stack_ptr++] = right;
                    stack[stack_ptr++] = left;
                }
            }
            else if (hit_left) {
                stack[stack_ptr++] = left;
            }
            else if (hit_right) {
                stack[stack_ptr++] = right;
            }
        }
    }

    return hit_anything;
}

// Picks the traversal for the ray direction signs
template <bool nearest_first, bool skip_behind_hit>
static bool intersectTLAS(const ray& r, interval ray_t, HitRecord& rec, std::span<const TLASNode> tlas) {
    constexpr bool nf = nearest_first, sk = skip_behind_hit;
    uint32 octant = (r.direction().x() >= 0 ? 4 : 0) | (r.direction().y() >= 0 ? 2 : 0) | (r.direction().z() >= 0 ? 1 : 0);
    switch (octant) {
    case 0: return templatedIntersectTLAS<nf, sk, false, false, false>(r, ray_t, rec, tlas);
    case 1: return templatedIntersectTLAS<nf, sk, false, false, true>(r, ray_t, rec, tlas);
    case 2: return templatedIntersectTLAS<nf, sk, false, true, false>(r, ray_t, rec, tlas);
    case 3: return templatedIntersectTLAS<nf, sk, false, true, true>(r, ray_t, rec, tlas);
    case 4: return templatedIntersectTLAS<nf, sk, true, false, false>(r, ray_t, rec, tlas);
    case 5: return templatedIntersectTLAS<nf, sk, true, false, true>(r, ray_t, rec, tlas);
    case 6: return templatedIntersectTLAS<nf, sk, true, true, false>(r, ray_t, rec, tlas);
    default: return templatedIntersectTLAS<nf, sk, true, true, true>(r, ray_t, rec, tlas);
    }
}

HittableListCustomBVH::HittableListCustomBVH() {}

HittableListCustomBVH::HittableListCustomBVH(std::shared_ptr<Hittable> object) {
    add(object);
}

void HittableListCustomBVH::add(std::shared_ptr<Hittable> object) {
    objects_.push_back(object);
}

#if DEBUG_BLAS
bool HittableListCustomBVH::hit(const ray& r, interval ray_t, HitRecord& rec) const {
    if (cpu_traversal_counters.enabled.load(std::memory_order_relaxed)) {
        cpu_traversal_counters.rays.fetch_add(1, std::memory_order_relaxed); // one call is one traced ray
    }
    HitRecord temp_rec;
    bool hit_anything = false;
    auto closest_so_far = ray_t.max;
    temp_rec.t = std::numeric_limits<float>::max();

    for (const auto& object : objects_) {
        vec3 aabb_min_ws, aabb_max_ws;
        object->getWorldBoundingBox(aabb_min_ws, aabb_max_ws);
        // Skipping bounds that can`t produce closer t (looking in world space, where multiple BVH's are)
        float closest_side; // not even used for root node, but have to leave it for correct function call
        vec3 inv_dir = vec3(1.0f / r.direction().x(), 1.0f / r.direction().y(), 1.0f / r.direction().z());
        if (!intersectAABB(r, inv_dir, aabb_min_ws, aabb_max_ws, ray_t.max, closest_side) || closest_side > ray_t.max) continue;

        if (object->hit(r, interval(ray_t.min, closest_so_far), temp_rec) && temp_rec.t < closest_so_far) {
            hit_anything = true;
            closest_so_far = temp_rec.t;
            rec = temp_rec;
        }
    }

    return hit_anything;
}
#else
bool HittableListCustomBVH::hit(const ray& r, interval ray_t, HitRecord& rec) const {
    if (cpu_traversal_counters.enabled.load(std::memory_order_relaxed)) {
        cpu_traversal_counters.rays.fetch_add(1, std::memory_order_relaxed); // one call is one traced ray
    }
    if (tlas_.empty()) return false;

    bool nearest_first = !settings_ || settings_->nearest_first;
    bool skip_behind_hit = !settings_ || settings_->skip_behind_hit;
    if (nearest_first && skip_behind_hit) return intersectTLAS<true, true>(r, ray_t, rec, tlas_);
    if (nearest_first) return intersectTLAS<true, false>(r, ray_t, rec, tlas_);
    if (skip_behind_hit) return intersectTLAS<false, true>(r, ray_t, rec, tlas_);
    return intersectTLAS<false, false>(r, ray_t, rec, tlas_);
}
#endif // !DEBUG_BLAS

void HittableListCustomBVH::buildTLAS(BVHManager* bvh_manager, std::span<MeshHandle> meshes, std::span<std::shared_ptr<Hittable>> rt_meshes) {
    std::vector<std::pair<vec3, vec3>> bounds; // bounding box bounds for each mesh
    for (uint32 i = 0; i < meshes.size(); i++) {
        std::span<const BLASNode> blas_nodes = bvh_manager->getBLASNodes(meshes[i]);

        // rt_meshes is in the same order as meshes. So rt_meshes[i] points to the mesh and meshes[i] hold mesh_handle of that mesh.
        // Used to convert bounding box bounds from local to world space, because TLAS is working on world space
        const matrix4x4& local_to_world_mat = rt_meshes[i]->getLocalToWorldMatrix();
        
        // Assuming index 0 is root of each BLAS
        vec3 aabb_min_ws = blas_nodes[0].aabb_min;
        vec3 aabb_max_ws = blas_nodes[0].aabb_max;
        transformAABB(aabb_min_ws, aabb_max_ws, local_to_world_mat);
        bounds.emplace_back(aabb_min_ws, aabb_max_ws);
    }
    bvh_manager->buildTLAS(bounds, rt_meshes);
    tlas_ = bvh_manager->getTLASNodes();
    settings_ = bvh_manager->getSettings();
}
