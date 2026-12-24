#include "camera.h"
#include "transformations.h"
#include "glad/gl.h"
#include <future> // threads
#include <vector>
#include <array>
#include <list>
#include <atomic>
#include <cstdlib>
#include <chrono>
#include <algorithm>

Camera::Camera(std::string name) : name_(name) {}

Camera::Camera(std::string name, vec3 center) : name_(name), center_(center) {}

void Camera::setInitalValues() {
    vec3 cameraTarget = vec3(0.0f, 0.0f, -3.0f);
    camera_direction_ = unit_vector(center_ - cameraTarget);
    camera_up_ = vec3(0.0f, 1.0f, 0.0f);
    camera_right_ = unit_vector(cross(camera_up_, camera_direction_)); // the result is vec3 (1,0,0)
}

void Camera::render(const HittableList& world, std::vector<vec4>& image_data_acc, GUISettings& settings) {
    this->settings_ = settings;
    initialize();

    if (image_data_acc.size() != image_width * image_height) {
        image_data_acc.assign(image_width * image_height, vec4());
    }

    if (camera_moved_ == true) {
        std::fill(image_data_acc.begin(), image_data_acc.end(), vec4());
        camera_moved_ = false;
    }

    if (settings.debug_rays == true && settings.freeze_camera == false) {
        rays_to_trace_intersection_.clear();
    }

    sort_ms_ = 0.0;
    // Wavefront only does material colors, the other color modes and debug rays use the per pixel render below
    if (settings.wavefront && settings.mesh_color == MeshColor::MATERIAL && !settings.debug_rays) {
        renderWavefront(world, image_data_acc);
        return;
    }

    // Computing the number of blocks dynamically
    uint32 block_size = settings.block_size;
    uint32 BLOCKS_X;
    uint32 BLOCKS_Y;
    if (settings_.multithreading == true) {
        BLOCKS_X = (image_width + settings.block_size - 1) / settings.block_size;
        BLOCKS_Y = (image_height + settings.block_size - 1) / settings.block_size;
    } 
    else {
        BLOCKS_X = 1;
        BLOCKS_Y = 1;
        block_size = std::max(image_width, image_height);
    }

    std::vector<std::pair<uint32, uint32>> jobs;
    for (uint32 i = 0; i < BLOCKS_X; i++) {
        for (uint32 j = 0; j < BLOCKS_Y; j++) {
            jobs.push_back({i, j});
        }
    }

    auto render_block = [&]() {
        while (true) {
            std::pair<uint32, uint32> block_id;
            {
                std::scoped_lock lock(mutex_render_);  // Unlock right after this small scope ends
                if (jobs.empty()) break;
                block_id = jobs.back();
                jobs.pop_back();
            }

            uint32 start_x = block_id.first * block_size;
            uint32 start_y = block_id.second * block_size;

            // This will all be called for every frame (like a while loop that executes every frame)
            vec3 offset = sample_square();
            for (uint32 j = start_y; j < std::min(start_y + block_size, uint32(image_height)); j++) {
                //int flipped_j = image_height_ - j - 1;  // Flip the row index
                int flipped_j = j;
                for (uint32 i = start_x; i < std::min(start_x + block_size, uint32(image_width)); i++) {
                    uint32 index_acc = flipped_j * image_width + i;
                    color pixel_color(0.0f, 0.0f, 0.0f);

                    // decides whether to trace current pixel or skip it and go on next
                    double trace_pixel = random_double(0.0f, 1.0f);
                    if (trace_pixel > settings_.trace_percentage) {
                        continue;
                    }

                    ray ra = get_ray(i, j, offset);

                    uint32 step_size = std::max(static_cast<uint32>(10), image_width / 2000); // Adjust step based on resolution
                    if (settings.debug_rays == true && settings.freeze_camera == false && i % step_size == 0 && j % step_size == 0) {
                        std::scoped_lock lock(mutex_render_);
                        rays_to_trace_intersection_.push_back(std::pair(ra, false));  // Save ray on every step size
                    }

                    pixel_color = ray_color(ra, settings_.max_bounces + 1, world);

                    // Last channel represents number of samples
                    image_data_acc[index_acc] += vec4(pixel_color.x(), pixel_color.y(), pixel_color.z(), 1.0f);
                }
            }
        }
    };
    if (settings_.multithreading == true) {
        // Create worker threads
        std::array<std::future<void>, 16> futures;  //  std::thread::hardware_concurrency() = 12 for my PC
        uint32 num_threads = std::min(static_cast<uint32>(16), static_cast<uint32>(std::thread::hardware_concurrency()));
        for (uint32 i = 0; i < num_threads; i++) {
            futures[i] = (std::async(std::launch::async, render_block));
        }

        // Swap + Decrease Count Approach
        int32 last = num_threads - 1;
        while (last >= 0) {
            if (futures[0].wait_for(std::chrono::milliseconds(1)) == std::future_status::ready) {
                std::swap(futures[0], futures[last]);
                last--;
            }
            std::this_thread::yield();
        }
    } 
    else {
        render_block();
    }
}

// Random seed of one path at one bounce (bounce 0 makes the camera ray). A path gets the same random numbers
// no matter which thread traces it or in which order, so wavefront runs with and without ray sorting trace the same rays
static uint32 pathSeed(uint32 pixel, uint32 frame, uint32 bounce) {
    uint32 h = pixel * 0x9E3779B9u ^ frame * 0x85EBCA6Bu ^ bounce * 0xC2B2AE35u;
    h ^= h >> 16; h *= 0x7FEB352Du;
    h ^= h >> 15; h *= 0x846CA68Bu;
    h ^= h >> 16;
    return h;
}

constexpr uint32 WAVEFRONT_CHUNK = 4096; // rays (or pixels) one thread takes at a time

// Calls work(chunk, begin, end) for every chunk of [0, count), on all threads when multithreading is on
template <typename Work>
static void forEachChunk(uint32 count, uint32 chunk_size, bool multithreading, Work&& work) {
    uint32 chunk_cnt = (count + chunk_size - 1) / chunk_size;
    std::atomic<uint32> next_chunk{0};
    auto worker = [&]() {
        for (uint32 c = next_chunk++; c < chunk_cnt; c = next_chunk++) {
            work(c, c * chunk_size, std::min(count, (c + 1) * chunk_size));
        }
    };
    // Same thread count as the per pixel render, this thread is one of them
    uint32 thread_cnt = multithreading ? std::min(16u, std::max(1u, std::thread::hardware_concurrency())) : 1;
    thread_cnt = std::min(thread_cnt, chunk_cnt);
    std::vector<std::future<void>> helpers;
    for (uint32 t = 1; t < thread_cnt; t++) helpers.push_back(std::async(std::launch::async, worker));
    worker();
    for (std::future<void>& h : helpers) h.get();
}

// Joins the rays made by the chunks into path_rays_, in chunk order
void Camera::joinChunkRays(uint32 chunk_cnt) {
    chunk_offsets_.resize(chunk_cnt);
    uint32 total = 0;
    for (uint32 c = 0; c < chunk_cnt; c++) {
        chunk_offsets_[c] = total;
        total += static_cast<uint32>(chunk_rays_[c].size());
    }
    path_rays_.resize(total);
    forEachChunk(chunk_cnt, 1, settings_.multithreading, [&](uint32 c, uint32, uint32) {
        std::copy(chunk_rays_[c].begin(), chunk_rays_[c].end(), path_rays_.begin() + chunk_offsets_[c]);
    });
}

// Environment texture seen by a ray that hits nothing (same as in ray_color)
color Camera::backgroundColor(const ray& r) const {
    vec3 unit_direction = unit_vector(r.direction());
    float u = (std::atan2(-unit_direction.z(), unit_direction.x()) + pi) / (2 * pi);
    float v = std::acos(-unit_direction.y()) / pi;
    return background_texture_->value(u, v) * settings_.environment_light;
}

// Spreads the 9 bits of v so that bit i goes to bit 3i (Morton code part of one axis)
static uint32 spreadBits9(uint32 v) {
    v &= 0x1FF;
    v = (v | (v << 16)) & 0x030000FF;
    v = (v | (v << 8)) & 0x0300F00F;
    v = (v | (v << 4)) & 0x030C30C3;
    v = (v | (v << 2)) & 0x09249249;
    return v;
}

// Sorts the rays of this bounce by octant of the direction and/or Morton code of the origin. Only the (key, index) pairs
// are sorted, the rays stay where they are and are traced in the order of the indices. The sort is stable,
// so rays with the same key keep the order they had. Everything here counts as sort time
void Camera::sortRays(uint32 bounds_cnt) {
    auto start = std::chrono::steady_clock::now();
    const uint32 ray_cnt = static_cast<uint32>(path_rays_.size());
    const bool mt = settings_.multithreading;
    const bool octant = settings_.ray_sort == RaySort::OCTANT || settings_.ray_sort == RaySort::OCTANT_MORTON;
    const bool morton = settings_.ray_sort == RaySort::MORTON || settings_.ray_sort == RaySort::OCTANT_MORTON;

    // Morton codes use a 512 x 512 x 512 grid over the box around all origins of this bounce
    // (the chunks that made the rays already found the box around their origins)
    vec3 lo(0.0f), scale(0.0f);
    if (morton) {
        Bounds all = chunk_bounds_[0];
        for (uint32 c = 1; c < bounds_cnt; c++) {
            all.lo = vec3::minVec(all.lo, chunk_bounds_[c].lo);
            all.hi = vec3::maxVec(all.hi, chunk_bounds_[c].hi);
        }
        lo = all.lo;
        for (uint32 a = 0; a < 3; a++) {
            float extent = all.hi[a] - all.lo[a];
            scale[a] = extent > 0.0f ? 512.0f / extent : 0.0f; // all origins equal (camera rays): every code is 0
        }
    }

    // Key: octant (3 bits) above the Morton code (27 bits), ray index in the low 32 bits
    sort_keys_.resize(ray_cnt);
    forEachChunk(ray_cnt, WAVEFRONT_CHUNK, mt, [&](uint32, uint32 begin, uint32 end) {
        for (uint32 k = begin; k < end; k++) {
            const ray& r = path_rays_[k].r;
            uint32 key = 0;
            if (morton) {
                const point3& o = r.origin();
                uint32 x = std::min(511u, static_cast<uint32>((o.x() - lo.x()) * scale.x()));
                uint32 y = std::min(511u, static_cast<uint32>((o.y() - lo.y()) * scale.y()));
                uint32 z = std::min(511u, static_cast<uint32>((o.z() - lo.z()) * scale.z()));
                key = spreadBits9(x) | spreadBits9(y) << 1 | spreadBits9(z) << 2;
            }
            if (octant) {
                const vec3& d = r.direction();
                uint32 oct = uint32(d.x() < 0.0f) | uint32(d.y() < 0.0f) << 1 | uint32(d.z() < 0.0f) << 2;
                key |= oct << (morton ? 27 : 0);
            }
            sort_keys_[k] = uint64(key) << 32 | k;
        }
    });
    radixSortKeys(octant ? (morton ? 30 : 3) : 27);

    sort_ms_ += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

// Stable radix sort of sort_keys_ by the lowest key_bits of their high 32 bits, at most 11 bits per pass.
// In every pass each chunk counts its digits, then writes its keys right after the same digits of the chunks before it
void Camera::radixSortKeys(uint32 key_bits) {
    const uint32 key_cnt = static_cast<uint32>(sort_keys_.size());
    const uint32 chunk_cnt = (key_cnt + WAVEFRONT_CHUNK - 1) / WAVEFRONT_CHUNK;
    const bool mt = settings_.multithreading;
    const uint32 pass_cnt = (key_bits + 10) / 11;
    const uint32 digit_bits = (key_bits + pass_cnt - 1) / pass_cnt;
    const uint32 bucket_cnt = 1u << digit_bits;
    sort_temp_.resize(key_cnt);
    sort_counts_.resize(chunk_cnt * bucket_cnt);

    for (uint32 pass = 0; pass < pass_cnt; pass++) {
        const uint32 shift = 32 + pass * digit_bits;
        forEachChunk(key_cnt, WAVEFRONT_CHUNK, mt, [&](uint32 c, uint32 begin, uint32 end) {
            uint32* counts = &sort_counts_[c * bucket_cnt];
            std::fill(counts, counts + bucket_cnt, 0u);
            for (uint32 k = begin; k < end; k++) counts[(sort_keys_[k] >> shift) & (bucket_cnt - 1)]++;
        });
        // Counts become write positions: digit 0 of all chunks first, then digit 1 and so on.
        // Goes through the counts row by row (chunk by chunk), jumping down the columns is slow for many buckets
        sort_digit_starts_.assign(bucket_cnt, 0);
        for (uint32 c = 0; c < chunk_cnt; c++) {
            for (uint32 d = 0; d < bucket_cnt; d++) sort_digit_starts_[d] += sort_counts_[c * bucket_cnt + d];
        }
        // All keys have the same digit (e.g. Morton codes of camera rays, they all start at the camera): nothing to move
        if (std::find(sort_digit_starts_.begin(), sort_digit_starts_.end(), key_cnt) != sort_digit_starts_.end()) continue;
        uint32 offset = 0;
        for (uint32 d = 0; d < bucket_cnt; d++) {
            uint32 cnt = sort_digit_starts_[d];
            sort_digit_starts_[d] = offset;
            offset += cnt;
        }
        for (uint32 c = 0; c < chunk_cnt; c++) {
            for (uint32 d = 0; d < bucket_cnt; d++) {
                uint32 cnt = sort_counts_[c * bucket_cnt + d];
                sort_counts_[c * bucket_cnt + d] = sort_digit_starts_[d];
                sort_digit_starts_[d] += cnt;
            }
        }
        forEachChunk(key_cnt, WAVEFRONT_CHUNK, mt, [&](uint32 c, uint32 begin, uint32 end) {
            uint32* positions = &sort_counts_[c * bucket_cnt];
            for (uint32 k = begin; k < end; k++) {
                uint64 key = sort_keys_[k];
                sort_temp_[positions[(key >> shift) & (bucket_cnt - 1)]++] = key;
            }
        });
        sort_keys_.swap(sort_temp_);
    }
}

double Camera::getSortTime() const { return sort_ms_; }

void Camera::restartFrames() { frame_index_ = 0; }

// Wavefront render: first the camera rays of all pixels, then all rays of bounce 1, bounce 2 and so on.
// Gives the same result as ray_color: light = emission + attenuation * (light of the next ray)
void Camera::renderWavefront(const HittableList& world, std::vector<vec4>& image_data_acc) {
    constexpr uint32 CHUNK_SIZE = WAVEFRONT_CHUNK;
    const uint32 pixel_cnt = image_width * image_height;
    const bool mt = settings_.multithreading;
    frame_index_++;

    path_radiance_.assign(pixel_cnt, color(0.0f, 0.0f, 0.0f));
    pixel_traced_.assign(pixel_cnt, 0);

    // Camera rays, block by block (same blocks as the per pixel render), so the unsorted order is as coherent as there
    const uint32 block_size = settings_.block_size;
    const uint32 blocks_x = (image_width + block_size - 1) / block_size;
    const uint32 block_cnt = blocks_x * ((image_height + block_size - 1) / block_size);
    const uint32 blocks_per_chunk = std::max(1u, CHUNK_SIZE / (block_size * block_size));
    uint32 chunk_cnt = (block_cnt + blocks_per_chunk - 1) / blocks_per_chunk;
    if (chunk_rays_.size() < chunk_cnt) chunk_rays_.resize(chunk_cnt);
    if (chunk_bounds_.size() < chunk_cnt) chunk_bounds_.resize(chunk_cnt);
    forEachChunk(block_cnt, blocks_per_chunk, mt, [&](uint32 c, uint32 first_block, uint32 end_block) {
        std::vector<PathRay>& out = chunk_rays_[c];
        out.clear();
        chunk_bounds_[c] = {center_, center_}; // all camera rays start at the camera
        for (uint32 b = first_block; b < end_block; b++) {
            uint32 start_x = (b % blocks_x) * block_size;
            uint32 start_y = (b / blocks_x) * block_size;
            for (uint32 j = start_y; j < std::min(start_y + block_size, image_height); j++) {
                for (uint32 i = start_x; i < std::min(start_x + block_size, image_width); i++) {
                    uint32 p = j * image_width + i;
                    std::srand(pathSeed(p, frame_index_, 0));
                    if (random_double(0.0f, 1.0f) > settings_.trace_percentage) continue; // same pixel skipping as the per pixel render
                    pixel_traced_[p] = 1;
                    out.push_back({get_ray(i, j, sample_square()), color(1.0f, 1.0f, 1.0f), p});
                }
            }
        }
    });
    joinChunkRays(chunk_cnt);

    // One bounce at a time: trace every ray, add the light it finds, and keep its scattered ray for the next bounce.
    // Every pixel has at most one ray in a bounce, so only one thread writes its radiance
    for (int32 bounce = 0; bounce <= settings_.max_bounces && !path_rays_.empty(); bounce++) {
        bool last = bounce == settings_.max_bounces; // the last rays add their light but don't scatter any more
        // Sorted: rays are traced in the order of the sorted indices
        bool sorted = settings_.ray_sort != RaySort::NONE && (bounce > 0 || settings_.sort_camera_rays);
        if (sorted) sortRays(chunk_cnt);
        uint32 ray_cnt = static_cast<uint32>(path_rays_.size());
        chunk_cnt = (ray_cnt + CHUNK_SIZE - 1) / CHUNK_SIZE;
        if (chunk_rays_.size() < chunk_cnt) chunk_rays_.resize(chunk_cnt);
        if (chunk_bounds_.size() < chunk_cnt) chunk_bounds_.resize(chunk_cnt);
        forEachChunk(ray_cnt, CHUNK_SIZE, mt, [&](uint32 c, uint32 begin, uint32 end) {
            std::vector<PathRay>& out = chunk_rays_[c];
            out.clear();
            Bounds origins{vec3(float_max), vec3(-float_max)}; // box around the origins of the new rays, for Morton codes
            for (uint32 k = begin; k < end; k++) {
                const PathRay& path = path_rays_[sorted ? static_cast<uint32>(sort_keys_[k]) : k];
                std::srand(pathSeed(path.pixel, frame_index_, bounce + 1));
                HitRecord rec;
                if (!world.hit(path.r, interval(0.001f, float_max), rec)) {
                    path_radiance_[path.pixel] += path.throughput * backgroundColor(path.r);
                    continue;
                }
                path_radiance_[path.pixel] += path.throughput * rec.mat->emitted(rec);
                ray scattered;
                color attenuation;
                if (!last && rec.mat->scatter(path.r, rec, attenuation, scattered, settings_)) {
                    out.push_back({scattered, path.throughput * attenuation, path.pixel});
                    origins.lo = vec3::minVec(origins.lo, scattered.origin());
                    origins.hi = vec3::maxVec(origins.hi, scattered.origin());
                }
            }
            chunk_bounds_[c] = origins;
        });
        joinChunkRays(chunk_cnt);
    }

    // Every traced pixel gets one sample
    forEachChunk(pixel_cnt, CHUNK_SIZE, mt, [&](uint32, uint32 begin, uint32 end) {
        for (uint32 p = begin; p < end; p++) {
            if (!pixel_traced_[p]) continue;
            const color& light = path_radiance_[p];
            image_data_acc[p] += vec4(light.x(), light.y(), light.z(), 1.0f);
        }
    });
}

void Camera::initialize() {
    // Determine viewport dimensions.
    focal_length_ = 1.0f;

    float viewport_height = 2.0f;
    float viewport_width = viewport_height * (float(image_width) / image_height);

    // Calculate the vectors across the horizontal and down the vertical viewport edges.
    vec3 viewport_u = camera_right_ * viewport_width;
    vec3 viewport_v = camera_up_ * viewport_height;

    // Calculate the horizontal and vertical delta vectors from pixel to pixel.
    pixel_delta_u_ = viewport_u / static_cast<float>(image_width);
    pixel_delta_v_ = viewport_v / static_cast<float>(image_height);

    // Calculate the location of the upper left pixel.
    vec3 viewport_upper_left = center_ - camera_direction_ * focal_length_ - viewport_u / 2.0f - viewport_v / 2.0f;
    pixel00_loc_ = viewport_upper_left + 0.5f * (pixel_delta_u_ + pixel_delta_v_);

    view_matrix_ = transformation::makeViewMatrix(camera_direction_, camera_right_, -camera_up_, center_);
    projection_matrix_ = transformation::makeInfinitePerspectiveMatrix(0.1f, vec3(viewport_width, viewport_height, 0.0f), vec3(0.0f, 0.0f, 0.0f), focal_length_);
}

ray Camera::get_ray(uint32 i, uint32 j, vec3 offset) const {
    // Construct a camera ray originating from the origin and directed at randomly sampled point around the pixel location i, j.

    vec3 pixel_sample = pixel00_loc_
        + ((i + offset.x()) * pixel_delta_u_)
        + ((j + offset.y()) * pixel_delta_v_);

    vec3 ray_origin = center_;
    vec3 ray_direction = pixel_sample - ray_origin;

    return ray(ray_origin, unit_vector(ray_direction));
}

vec3 Camera::sample_square() const {
    // Returns the vector to a random point in the [-.5,-.5]-[+.5,+.5] unit square.
    return vec3(random_double() - 0.5f, random_double() - 0.5f, 0.0f);
}

color Camera::ray_color(const ray& r, int32 depth, const HittableList& world) {
    // If we've exceeded the ray bounce limit, no more light is gathered.
    if (depth <= 0) return color(0.0f, 0.0f, 0.0f);

    HitRecord rec;

    // Variables can't be declared inside switch case
    vec3 unit_direction;
    float u, v;

    switch (settings_.mesh_color) {
        case MeshColor::MATERIAL:
        case MeshColor::SHADING_NORMAL:
        case MeshColor::UV:
        case MeshColor::ROUGHNESS:
            // If we've exceeded the ray bounce limit, no more light is gathered.
            if (depth <= 0) return color(0.0f, 0.0f, 0.0f);

            if (world.hit(r, interval(0.001f, float_max), rec)) {
                ray scattered;
                color attenuation;
                color color_from_emission = rec.mat->emitted(rec);
                if (rec.mat->scatter(r, rec, attenuation, scattered, settings_)) {
                    if (settings_.debug_rays == true) {
                        std::scoped_lock lock(mutex_render_);
                        if (rays_to_trace_intersection_.empty() == false) {
                            rays_to_trace_intersection_.back().second = true;
                        }
                    }
                    
                    if (settings_.mesh_color == MeshColor::MATERIAL) {
                        return color_from_emission + attenuation * ray_color(scattered, depth - 1, world);
                        // TODO: figure out why the formula below results in the same image, and the one below should be correct.
                        //return color_from_emission * attenuation + attenuation * ray_color(scattered, depth - 1, world);
                    } else {
                        return attenuation; // used for uv/shading normal views
                    }
                }
                return color_from_emission;
            }
            // No object hit -> Use texture as background
            unit_direction = unit_vector(r.direction());

            // Convert unit_direction (x, y, z) to spherical coordinates (u, v)
            u = (std::atan2(-unit_direction.z(), unit_direction.x()) + pi) / (2 * pi);
            v = std::acos(-unit_direction.y()) / pi;

            return background_texture_->value(u, v) * settings_.environment_light;


            //// Background gradient if no object is hit
            //unit_direction = unit_vector(r.direction());
            //a = 0.5f * (unit_direction.y() + 1.0f);
            //return (1.0f - a) * color(1.0f, 1.0f, 1.0f) + a * color(0.5f, 0.7f, 1.0f);
            
        case MeshColor::GEOMETRIC_NORMAL: // Showing colors based on geometric normals
            if (world.hit(r, interval(0.001f, float_max), rec)) {
                return vec3(std::abs(rec.face_normal.x()), std::abs(rec.face_normal.y()), std::abs(rec.face_normal.z()));
            }
            return vec3(0.0f, 0.0f, 0.0f);

        //case MeshColor::SHADING_NORMAL:  // Showing colors based on shading normals
        //    /*if (world.hit(r, interval(0.001f, infinity), rec)) {
        //        return rec.face_normal_ * 0.5 + vec3(0.5f, 0.5f, 0.5f);
        //    }
        //    return vec3(0.0f, 0.0f, 0.0f);*/
        //    if (world.hit(r, interval(0.001f, float_max), rec)) {
        //        return vec3(std::abs(rec.shading_normal.x()), std::abs(rec.shading_normal.y()), std::abs(rec.shading_normal.z()));
        //        //return vec3(
        //        //    std::max(0.0f, rec.shading_normal_.x()),
        //        //    std::max(0.0f, rec.shading_normal_.y()),
        //        //    std::max(0.0f, rec.shading_normal_.z())
        //        //);
        //    }
        //    return vec3(0.0f, 0.0f, 0.0f);

        case MeshColor::DEPTH: // Showing colors based on the depth
            if (world.hit(r, interval(0.001f, float_max), rec)) {
                float tt = rec.t / 100.0f;
                return vec3(tt, tt, tt);
            }
            return vec3(0.0f, 0.0f, 0.0f);

        //case MeshColor::UV:
        //    if (world.hit(r, interval(0.001f, float_max), rec)) {
        //        // Ensure UV coordinates are in range [0, 1]
        //        float u = std::fmod(std::abs(rec.u), 1.0f);
        //        float v = std::fmod(std::abs(rec.v), 1.0f);

        //        // Map UV to colors (U -> Red, V -> Green)
        //        return color(u, v, 0.0f);
        //    }
        //    return color(0.0f, 0.0f, 0.0f);
    }

    // Won't happen but here to surpass warning
    return color(0.0f, 0.0f, 0.0f);
}

void Camera::drawRays() {
    if (settings_.freeze_camera == true) {
        if (!shader_prog_) {
            shader_prog_ = std::make_unique<Shader>("../ShaderFiles/shader_bounding_box.vs.txt", "../ShaderFiles/shader_bounding_box.fs.txt");
        }

        // Intialize shader
        shader_prog_->bind();
        shader_prog_->setMat4("view", getViewMatrix().asPointer());
        shader_prog_->setMat4("projection", getProjectionMatrix().asPointer());
        shader_prog_->setMat4("model_matrix", matrix4x4().asPointer()); // We don't use it here, so it's set to identity matrix

        // Draw those selected rays
        for (int i = 0; i < rays_to_trace_intersection_.size(); i++) {
            if (rays_to_trace_intersection_[i].second == true) {
                vec3 color = vec3(0.0f, 1.0f, 0.0f); // Green
                shader_prog_->setVec3("color", color.asPointer());
            }
            else {
                continue;
                vec3 color = vec3(1.0f, 0.0f, 0.0f); // Red
                shader_prog_->setVec3("color", color.asPointer());
            }

            vec3 origin = rays_to_trace_intersection_[i].first.origin();
            vec3 direction = unit_vector(rays_to_trace_intersection_[i].first.direction());

            // Define the start and end points of the ray
            std::vector<float> vertices = {
                origin.x(), origin.y(), origin.z(),  // Ray start (camera origin)
                origin.x() + direction.x() * 3.0f,  // Extend ray in its direction
                origin.y() + direction.y() * 3.0f,
                origin.z() + direction.z() * 3.0f
            };

            // Create and bind VAO/VBO
            GLuint VAO, VBO;
            glGenVertexArrays(1, &VAO);
            glGenBuffers(1, &VBO);
            glBindVertexArray(VAO);
            glBindBuffer(GL_ARRAY_BUFFER, VBO);
            glBufferData(GL_ARRAY_BUFFER, vertices.size() * sizeof(float), vertices.data(), GL_STATIC_DRAW);

            // Define vertex attributes
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void*)0);
            glEnableVertexAttribArray(0);

            // Draw the ray
            glLineWidth(1.0f); // Set the line width to 1 pixel
            glBindVertexArray(VAO);
            glDrawArrays(GL_LINES, 0, 2);

            // Cleanup
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            glBindVertexArray(0);
            glDeleteBuffers(1, &VBO);
            glDeleteVertexArrays(1, &VAO);
        }
        shader_prog_->unbind();
    }    
}

std::string_view Camera::getName() const { return name_; }

void Camera::setCenterX(float val) { center_.setX(val); }

void Camera::setCenterY(float val) { center_.setY(val); }

void Camera::setCenterZ(float val) { center_.setZ(val); }

float Camera::getCenterX() { return center_.x(); }

float Camera::getCenterY() { return center_.y(); }

float Camera::getCenterZ() { return center_.z(); }

float Camera::getFocalLength() { return focal_length_; }

void Camera::setFocalLength(float val) { focal_length_ = val; }

point3 Camera::getPosition() { return center_; }

void Camera::setPosition(point3 pos) { center_ = pos; }

bool Camera::getCameraMoved() const { return camera_moved_; }

void Camera::setCameraMoved(bool val) {
    camera_moved_ = val;
}

vec3 Camera::getDirection() { return camera_direction_; }

void Camera::setDirection(vec3 direction) { camera_direction_ = direction; }

vec3 Camera::getUpVector() { return camera_up_; }

void Camera::setUpVector(vec3 direction) { camera_up_ = direction; }

vec3 Camera::getRightVector() { return camera_right_; }

void Camera::setRightVector(vec3 direction) { camera_right_ = direction; }

matrix4x4 Camera::getViewMatrix() const { return view_matrix_; }

matrix4x4 Camera::getProjectionMatrix() const { return projection_matrix_; }

std::shared_ptr<Texture> Camera::getBackgroundTexture() const { return background_texture_; }

void Camera::setBackgroundTexture(std::shared_ptr<Texture> tex) { background_texture_ = tex; }

void Camera::recalculateYawPitch(float& yaw, float& pitch) {
    vec3 direction = getDirection();
    yaw = radians_to_degrees(atan2(direction.z(), direction.x()));
    pitch = radians_to_degrees(asin(direction.y()));
}

void Camera::applyPreset(CameraPreset preset) {
    camera_direction_ = preset.dir;
    camera_right_ = preset.right;
    camera_up_ = preset.up;
    center_ = preset.pos;
    focal_length_ = preset.focal_len;
}

ray Camera::createRayFromMousePos(float mouse_x, float mouse_y) {
    float u = mouse_x / image_width;
    float v = mouse_y / image_height;
    float pixel_x = u * image_width;
    float pixel_y = (1.0f - v) * image_height;  // flip Y

    // Compute the sampled point on the view plane
    vec3 pixel_sample = pixel00_loc_ + (pixel_x * pixel_delta_u_) + (pixel_y * pixel_delta_v_);

    vec3 ray_origin = center_;
    vec3 ray_direction = pixel_sample - ray_origin;

    return ray(ray_origin, unit_vector(ray_direction));
}

vec3 Camera::getPixel00() const {
    return pixel00_loc_;
}

vec3 Camera::getDeltaU() const {
    return pixel_delta_u_;
}

vec3 Camera::getDeltaV() const {
    return pixel_delta_v_;
}
