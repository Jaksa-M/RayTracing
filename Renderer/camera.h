#ifndef CAMERA_H
#define CAMERA_H

#include "hittable.h"
#include "material.h"
#include "hittable_list.h"
#include "matrix.h"
#include "gui_settings.h"
#include "shader.h"
#include <memory> // for unique_ptr
#include <utility> // for std::pair
#include <mutex> // scope_lock
#include "texture.h"
#include "types.h"

class Camera {
public:
    uint32 image_width = 100;  // Rendered image width in pixel count
    uint32 image_height;      // Rendered image height
    
    Camera(std::string name);
    Camera(std::string name, vec3 center);
    Camera(const Camera& other);
    void setInitalValues();
    void render(const HittableList& world, std::vector<vec4>& image_data_acc, GUISettings& settings);

    void drawRays();

    std::string_view getName() const;
    void setCenterX(float val);
    void setCenterY(float val);
    void setCenterZ(float val);
    float getCenterX();
    float getCenterY();
    float getCenterZ();
    float getFocalLength();
    void setFocalLength(float val);
    point3 getPosition();
    void setPosition(point3 pos);
    bool getCameraMoved() const;
    void setCameraMoved(bool val);
    vec3 getDirection();
    void setDirection(vec3 direction);
    vec3 getUpVector();
    void setUpVector(vec3 direction);
    vec3 getRightVector();
    void setRightVector(vec3 direction);
    matrix4x4 getViewMatrix() const;
    matrix4x4 getProjectionMatrix() const;
    std::shared_ptr<Texture> getBackgroundTexture() const;
    void setBackgroundTexture(std::shared_ptr<Texture> tex);

    void recalculateYawPitch(float& yaw, float& pitch);

    void applyPreset(CameraPreset preset);

    ray createRayFromMousePos(float mouse_x, float mouse_y);

    // Getters used for shader file
    vec3 getPixel00() const;
    vec3 getDeltaU() const;
    vec3 getDeltaV() const;

    void initialize();

    double getSortTime() const; // ms spent sorting rays in the last frame (wavefront with ray sorting only)
    void restartFrames(); // next frames use the same random paths as the first frames again (wavefront only)

private:
    std::string name_;
    GUISettings settings_;
    point3 center_ = point3(0.0f, 0.0f, 1.0f); // Camera center
    float focal_length_;
    point3 pixel00_loc_; // Location of pixel 0, 0
    vec3 pixel_delta_u_; // Offset to pixel to the right
    vec3 pixel_delta_v_; // Offset to pixel below
    bool camera_moved_ = false;
    vec3 camera_direction_;
    vec3 camera_up_;
    vec3 camera_right_;
    matrix4x4 view_matrix_;
    matrix4x4 projection_matrix_;
    std::mutex mutex_render_;

    std::vector<std::pair<ray, bool>> rays_to_trace_intersection_; // second pair tells us if it's hit or miss
    std::shared_ptr<Shader> shader_prog_;
    std::shared_ptr<Texture> background_texture_;


    ray get_ray(uint32 i, uint32 j, vec3 offset) const;

    vec3 sample_square() const;

    color ray_color(const ray& r, int32 depth, const HittableList& world);

    // Wavefront rendering (CPU): all paths go one bounce at a time, so every bounce has one list of rays
    struct PathRay {
        ray r;
        color throughput; // how much of the light found later on this path reaches the pixel
        uint32 pixel;
    };
    std::vector<PathRay> path_rays_;               // rays of the current bounce
    std::vector<std::vector<PathRay>> chunk_rays_; // rays made by each chunk, joined into path_rays_ in chunk order
    std::vector<uint32> chunk_offsets_;
    std::vector<color> path_radiance_;             // light found by the path of each pixel in this frame
    std::vector<uint8> pixel_traced_;
    uint32 frame_index_ = 0; // part of the random seed of every path

    // Ray sorting (wavefront only)
    std::vector<uint64> sort_keys_;   // sort key in the high 32 bits, ray index in the low 32 bits
    std::vector<uint64> sort_temp_;
    std::vector<uint32> sort_counts_; // radix sort bucket counts of every chunk
    std::vector<uint32> sort_digit_starts_;
    struct Bounds { vec3 lo, hi; };
    std::vector<Bounds> chunk_bounds_; // box around the origins of the rays made by every chunk
    double sort_ms_ = 0.0;

    void renderWavefront(const HittableList& world, std::vector<vec4>& image_data_acc);
    void joinChunkRays(uint32 chunk_cnt);
    void sortRays(uint32 bounds_cnt);
    void radixSortKeys(uint32 key_bits);
    color backgroundColor(const ray& r) const;
};

#endif