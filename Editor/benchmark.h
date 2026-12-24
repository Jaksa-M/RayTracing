#ifndef BENCHMARK_H
#define BENCHMARK_H

#include <string>
#include <vector>
#include "types.h"
#include "ui_types.h"
#include "bvh_types.h"
#include "traversal_stats.h"

// Settings of one benchmark run, read from command line arguments
struct BenchmarkConfig {
    bool enabled = false; // true only when Editor is started with --benchmark
    std::string obj_path;
    float scale = 1.0f;
    BVHTechnique technique = BVHTechnique::SAH;
    uint32 bvh_width = 2;
    uint32 max_leaf_triangles = 2;
    bool adaptive_leaves = false;
    float traversal_cost = 1.0f; // SAH node cost, testing a triangle costs 1
    bool nearest_first = true;
    bool skip_behind_hit = true;
    NodeLayout node_layout = NodeLayout::AOS; // CPU node layout: AoS, SoA (BVH4/BVH8) or AoS with pointers
    NodeOrder node_order = NodeOrder::DEPTH_FIRST; // order of BLAS nodes in memory
    bool align_nodes = false; // CPU BVH4/BVH8 nodes start at a 64-byte boundary
    bool packed_leaf_triangles = false; // CPU leaf triangles through the index buffer, or packed in leaf order
    bool simd_box_tests = false; // CPU BVH4/BVH8 child boxes tested one by one, or all at once with SSE/AVX
    bool wavefront = false; // CPU traces whole pixel paths, or one bounce of all pixels at a time
    RaySort ray_sort = RaySort::NONE; // wavefront only: how the rays of every bounce are sorted
    bool sort_camera_rays = false; // wavefront only: camera rays are sorted too
    bool use_gpu = false;
    std::string view; // name of a camera preset, empty means the initial camera of the scene
    uint32 width = 1024;
    uint32 height = 768;
    int32 bounces = 3;
    int32 spp = 1; // samples per pixel, used only on GPU
    uint32 warmup_frames = 10; // rendered, but not measured
    uint32 frames = 100; // measured frames
    std::string output_file = "../Benchmarks/results.csv";

    // Compare (CPU only): one setting is measured with several values in one process, in turns, so all values get the same CPU speed.
    // Example: --compare ray-sort=none,octant,morton,both --rounds 5. Every value gets its own row.
    std::string compare_option; // name of the setting without "--", empty means no compare
    std::vector<std::string> compare_values;
    uint32 rounds = 1; // every value is measured this many times, frames are split between the rounds
};

// Fills config from command line arguments. Returns false (and prints why) if an argument is wrong.
bool parseBenchmarkArgs(int argc, char** argv, BenchmarkConfig& config);

// Collects frame and render times of one benchmark run and appends the result to a CSV file
class Benchmark {
public:
    explicit Benchmark(const BenchmarkConfig& config);

    // Settings of the value that is measured now (or counted and written at the end). Same as the config without --compare
    const BenchmarkConfig& config() const { return values_[value_]; }
    // --compare only: true once when a new turn starts (a value in a round, or counting a row), the Editor then applies config()
    // and starts the frames again, so every value traces the same frames
    bool takeNewTurn();

    void addFrameTime(double ms); // whole frame, called every frame
    void addRenderTime(double ms, double sort_ms = 0.0); // only ray tracing, CPU gives it every frame, GPU when its timer result is ready.
                                                         // sort_ms is the part of it spent sorting rays (CPU wavefront)
    bool isDone() const; // true when all values have all measured frames

    bool writeResult(const BLASStats& blas_stats, uint32 triangle_cnt, uint32 width, uint32 height,
                     const TraversalCounts& traversal) const; // row of config(), traversal is counted in an extra frame after the timed ones
    bool nextResult(); // after writeResult: switches to the next value to count and write, false when all rows are written

private:
    void nextStep(); // called when the measured frames of one value in one round are done

    struct Times {
        std::vector<double> frame;
        std::vector<double> render;
        std::vector<double> sort; // same frames as render
    };

    const BenchmarkConfig& config_;
    std::vector<BenchmarkConfig> values_; // one config for every compared value (only one without --compare)
    std::vector<Times> times_; // measured times of every value
    uint32 value_ = 0; // value in use
    bool new_turn_ = false;
    uint32 step_ = 0; // turns done so far, one turn = one value in one round
    uint32 frames_per_step_ = 0;
    uint32 frames_skipped_ = 0; // warmup frames of this turn that were skipped so far
    uint32 renders_skipped_ = 0;
    uint32 step_frames_ = 0; // measured frames of this turn
    uint32 step_renders_ = 0;
};

#endif
