#include "benchmark.h"
#include "gpu_types.h"
#include <iostream>
#include <fstream>
#include <filesystem>
#include <algorithm>
#include <numeric>
#include <cmath>
#include <ctime>
#include <sstream>

static void printBenchmarkUsage() {
    std::cerr << "Usage: Editor.exe --benchmark --obj <file.obj> [--scale 1] [--method midpoint|sah|binned_sah] [--device cpu|gpu]\n"
                 "                  [--bvh-width 2|4|8] [--max-leaf 2] [--adaptive-leaves off|on] [--traversal-cost 1] [--nearest-first on|off]\n"
                 "                  [--skip-behind-hit on|off] [--node-layout aos|soa|aos_ptr] [--node-align default|64]\n"
                 "                  [--leaf-triangles indexed|packed] [--node-order dfs|bfs|random] [--box-test scalar|simd]\n"
                 "                  [--render-mode pixel|wavefront] [--ray-sort none|octant|morton|both] [--sort-camera-rays off|on]\n"
                 "                  [--view <camera preset>] [--width 1024] [--height 768] [--bounces 3] [--spp 1]\n"
                 "                  [--warmup 10] [--frames 100] [--out ../Benchmarks/results.csv]\n"
                 "                  [--compare <setting>=<value>,<value>,... --rounds 5] (CPU only, e.g. --compare ray-sort=none,octant)\n";
}

// Settings that --compare can switch between frames
static const char* COMPARE_OPTIONS[] = {"method", "bvh-width", "max-leaf", "adaptive-leaves", "traversal-cost", "nearest-first",
                                        "skip-behind-hit", "node-layout", "node-align", "leaf-triangles", "node-order", "box-test",
                                        "render-mode", "ray-sort", "sort-camera-rays", "bounces"};

// Same names as the --method values
static const char* techniqueName(BVHTechnique technique) {
    switch (technique) {
    case BVHTechnique::MIDPOINT_SPLIT: return "midpoint";
    case BVHTechnique::SAH: return "sah";
    case BVHTechnique::BINNED_SAH: return "binned_sah";
    }
    return "unknown";
}

// Same names as the --node-layout values
static const char* nodeLayoutName(NodeLayout layout) {
    switch (layout) {
    case NodeLayout::AOS: return "aos";
    case NodeLayout::SOA: return "soa";
    case NodeLayout::AOS_POINTERS: return "aos_ptr";
    }
    return "unknown";
}

// Same names as the --ray-sort values
static const char* raySortName(RaySort sort) {
    switch (sort) {
    case RaySort::NONE: return "none";
    case RaySort::OCTANT: return "octant";
    case RaySort::MORTON: return "morton";
    case RaySort::OCTANT_MORTON: return "both";
    }
    return "unknown";
}

// Same names as the --node-order values
static const char* nodeOrderName(NodeOrder order) {
    switch (order) {
    case NodeOrder::DEPTH_FIRST: return "dfs";
    case NodeOrder::BREADTH_FIRST: return "bfs";
    case NodeOrder::RANDOM: return "random";
    }
    return "unknown";
}

// Sets one argument with its value. Returns false for an unknown argument, throws if the value is wrong.
static bool setArgument(BenchmarkConfig& config, const std::string& arg, const std::string& value) {
    if (arg == "--obj") config.obj_path = value;
    else if (arg == "--scale") config.scale = std::stof(value);
    else if (arg == "--method") {
        if (value == "midpoint") config.technique = BVHTechnique::MIDPOINT_SPLIT;
        else if (value == "sah") config.technique = BVHTechnique::SAH;
        else if (value == "binned_sah") config.technique = BVHTechnique::BINNED_SAH;
        else throw std::invalid_argument("unknown method");
    }
    else if (arg == "--bvh-width") {
        if (value == "2" || value == "4" || value == "8") config.bvh_width = std::stoul(value);
        else throw std::invalid_argument("unknown BVH width");
    }
    else if (arg == "--max-leaf") {
        config.max_leaf_triangles = std::stoul(value);
        if (config.max_leaf_triangles == 0) throw std::invalid_argument("leaf needs at least 1 triangle");
    }
    else if (arg == "--adaptive-leaves") {
        if (value == "on") config.adaptive_leaves = true;
        else if (value == "off") config.adaptive_leaves = false;
        else throw std::invalid_argument("adaptive leaves must be on or off");
    }
    else if (arg == "--traversal-cost") {
        config.traversal_cost = std::stof(value);
        if (!(config.traversal_cost >= 0.0f)) throw std::invalid_argument("traversal cost can't be negative");
    }
    else if (arg == "--nearest-first") {
        if (value == "on") config.nearest_first = true;
        else if (value == "off") config.nearest_first = false;
        else throw std::invalid_argument("nearest first must be on or off");
    }
    else if (arg == "--skip-behind-hit") {
        if (value == "on") config.skip_behind_hit = true;
        else if (value == "off") config.skip_behind_hit = false;
        else throw std::invalid_argument("skip behind hit must be on or off");
    }
    else if (arg == "--node-layout") {
        if (value == "aos") config.node_layout = NodeLayout::AOS;
        else if (value == "soa") config.node_layout = NodeLayout::SOA;
        else if (value == "aos_ptr") config.node_layout = NodeLayout::AOS_POINTERS;
        else throw std::invalid_argument("node layout must be aos, soa or aos_ptr");
    }
    else if (arg == "--node-align") {
        if (value == "default") config.align_nodes = false;
        else if (value == "64") config.align_nodes = true;
        else throw std::invalid_argument("node align must be default or 64");
    }
    else if (arg == "--node-order") {
        if (value == "dfs") config.node_order = NodeOrder::DEPTH_FIRST;
        else if (value == "bfs") config.node_order = NodeOrder::BREADTH_FIRST;
        else if (value == "random") config.node_order = NodeOrder::RANDOM;
        else throw std::invalid_argument("node order must be dfs, bfs or random");
    }
    else if (arg == "--leaf-triangles") {
        if (value == "indexed") config.packed_leaf_triangles = false;
        else if (value == "packed") config.packed_leaf_triangles = true;
        else throw std::invalid_argument("leaf triangles must be indexed or packed");
    }
    else if (arg == "--box-test") {
        if (value == "scalar") config.simd_box_tests = false;
        else if (value == "simd") config.simd_box_tests = true;
        else throw std::invalid_argument("box test must be scalar or simd");
    }
    else if (arg == "--render-mode") {
        if (value == "pixel") config.wavefront = false;
        else if (value == "wavefront") config.wavefront = true;
        else throw std::invalid_argument("render mode must be pixel or wavefront");
    }
    else if (arg == "--ray-sort") {
        if (value == "none") config.ray_sort = RaySort::NONE;
        else if (value == "octant") config.ray_sort = RaySort::OCTANT;
        else if (value == "morton") config.ray_sort = RaySort::MORTON;
        else if (value == "both") config.ray_sort = RaySort::OCTANT_MORTON;
        else throw std::invalid_argument("ray sort must be none, octant, morton or both");
    }
    else if (arg == "--sort-camera-rays") {
        if (value == "off") config.sort_camera_rays = false;
        else if (value == "on") config.sort_camera_rays = true;
        else throw std::invalid_argument("sort camera rays must be off or on");
    }
    else if (arg == "--device") {
        if (value == "cpu") config.use_gpu = false;
        else if (value == "gpu") config.use_gpu = true;
        else throw std::invalid_argument("unknown device");
    }
    else if (arg == "--view") config.view = value;
    else if (arg == "--width") config.width = std::stoul(value);
    else if (arg == "--height") config.height = std::stoul(value);
    else if (arg == "--bounces") config.bounces = std::stoi(value);
    else if (arg == "--spp") config.spp = std::stoi(value);
    else if (arg == "--warmup") config.warmup_frames = std::stoul(value);
    else if (arg == "--frames") config.frames = std::stoul(value);
    else if (arg == "--out") config.output_file = value;
    else if (arg == "--rounds") {
        config.rounds = std::stoul(value);
        if (config.rounds == 0) throw std::invalid_argument("at least 1 round");
    }
    else if (arg == "--compare") {
        size_t eq = value.find('=');
        if (eq == std::string::npos) throw std::invalid_argument("compare needs setting=values");
        config.compare_option = value.substr(0, eq);
        config.compare_values.clear();
        std::stringstream values(value.substr(eq + 1));
        for (std::string v; std::getline(values, v, ',');) config.compare_values.push_back(v);
    }
    else return false;
    return true;
}

// One config for every compared value: the config with the compared setting changed (only the config itself without --compare)
static std::vector<BenchmarkConfig> compareConfigs(const BenchmarkConfig& config) {
    if (config.compare_option.empty()) return {config};
    std::vector<BenchmarkConfig> configs;
    for (const std::string& value : config.compare_values) {
        configs.push_back(config);
        setArgument(configs.back(), "--" + config.compare_option, value);
    }
    return configs;
}

bool parseBenchmarkArgs(int argc, char** argv, BenchmarkConfig& config) {
    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg == "--benchmark") {
            config.enabled = true;
            continue;
        }

        // All other arguments have a value after them
        if (i + 1 >= argc) {
            std::cerr << "ERROR: " << arg << " needs a value\n";
            printBenchmarkUsage();
            return false;
        }
        std::string value = argv[++i];

        try {
            if (!setArgument(config, arg, value)) {
                std::cerr << "ERROR: unknown argument " << arg << "\n";
                printBenchmarkUsage();
                return false;
            }
        }
        catch (const std::exception&) {
            std::cerr << "ERROR: wrong value '" << value << "' for " << arg << "\n";
            printBenchmarkUsage();
            return false;
        }
    }

    if (argc > 1 && !config.enabled) {
        std::cerr << "ERROR: arguments are only used together with --benchmark\n";
        printBenchmarkUsage();
        return false;
    }
    if (config.enabled && (config.obj_path.empty() || config.frames == 0 || config.width == 0 || config.height == 0)) {
        std::cerr << "ERROR: benchmark needs --obj, and frames, width and height must be greater than 0\n";
        printBenchmarkUsage();
        return false;
    }

    // Compare checks
    if (config.compare_option.empty()) {
        if (config.rounds != 1) {
            std::cerr << "ERROR: --rounds is used only with --compare\n";
            return false;
        }
        return true;
    }
    if (std::find(std::begin(COMPARE_OPTIONS), std::end(COMPARE_OPTIONS), config.compare_option) == std::end(COMPARE_OPTIONS)) {
        std::cerr << "ERROR: --compare can't switch '" << config.compare_option << "', it can switch:";
        for (const char* option : COMPARE_OPTIONS) std::cerr << " " << option;
        std::cerr << "\n";
        return false;
    }
    if (config.compare_values.empty()) {
        std::cerr << "ERROR: --compare needs at least one value, e.g. --compare ray-sort=none,octant\n";
        return false;
    }
    for (const std::string& value : config.compare_values) {
        try {
            BenchmarkConfig test = config;
            setArgument(test, "--" + config.compare_option, value);
        }
        catch (const std::exception&) {
            std::cerr << "ERROR: wrong value '" << value << "' for --compare " << config.compare_option << "\n";
            return false;
        }
    }
    if (config.use_gpu) { // GPU times don't jump between runs like CPU times, and GPU render times come a few frames late
        std::cerr << "ERROR: --compare works only with --device cpu\n";
        return false;
    }
    if (config.frames % config.rounds != 0) {
        std::cerr << "ERROR: frames (" << config.frames << ") must be a multiple of rounds (" << config.rounds << ")\n";
        return false;
    }
    if (config.warmup_frames == 0) { // the first frame after a switch is still timed with the old value, or includes the BVH build
        std::cerr << "ERROR: --compare needs at least 1 warmup frame\n";
        return false;
    }
    return true;
}

Benchmark::Benchmark(const BenchmarkConfig& config) : config_(config), values_(compareConfigs(config)) {
    times_.resize(values_.size());
    for (Times& t : times_) {
        t.frame.reserve(config.frames);
        t.render.reserve(config.frames);
        t.sort.reserve(config.frames);
    }
    frames_per_step_ = config.frames / config.rounds;
}

bool Benchmark::takeNewTurn() {
    bool new_turn = new_turn_;
    new_turn_ = false;
    return new_turn;
}

void Benchmark::addFrameTime(double ms) {
    if (isDone()) return;
    if (frames_skipped_ < config_.warmup_frames) frames_skipped_++;
    else if (step_frames_ < frames_per_step_) {
        times_[value_].frame.push_back(ms);
        step_frames_++;
    }
    if (step_frames_ == frames_per_step_ && step_renders_ == frames_per_step_) nextStep();
}

void Benchmark::addRenderTime(double ms, double sort_ms) {
    if (isDone()) return;
    if (renders_skipped_ < config_.warmup_frames) renders_skipped_++;
    else if (step_renders_ < frames_per_step_) {
        times_[value_].render.push_back(ms);
        times_[value_].sort.push_back(sort_ms);
        step_renders_++;
    }
    if (step_frames_ == frames_per_step_ && step_renders_ == frames_per_step_) nextStep();
}

// Values go forward in even rounds and backward in odd rounds (A B C, C B A, ...), so a slow change of CPU speed hits all of them equally
void Benchmark::nextStep() {
    step_++;
    frames_skipped_ = renders_skipped_ = step_frames_ = step_renders_ = 0;
    if (config_.compare_option.empty()) return; // one value, measuring is done
    uint32 value_cnt = static_cast<uint32>(values_.size());
    value_ = 0; // after the last round, rows are counted and written starting from the first value
    if (step_ < value_cnt * config_.rounds) {
        uint32 round = step_ / value_cnt, pos = step_ % value_cnt;
        value_ = round % 2 == 0 ? pos : value_cnt - 1 - pos;
    }
    new_turn_ = true;
}

bool Benchmark::isDone() const {
    return step_ >= values_.size() * config_.rounds;
}

bool Benchmark::nextResult() {
    if (value_ + 1 >= values_.size()) return false;
    value_++;
    new_turn_ = true;
    return true;
}

static double average(const std::vector<double>& values) {
    return std::accumulate(values.begin(), values.end(), 0.0) / values.size();
}

static double median(std::vector<double> values) { // copy, because it gets sorted
    std::sort(values.begin(), values.end());
    size_t n = values.size();
    return n % 2 == 1 ? values[n / 2] : (values[n / 2 - 1] + values[n / 2]) / 2.0;
}

static double standardDeviation(const std::vector<double>& values) {
    double avg = average(values);
    double sum = 0.0;
    for (double v : values) sum += (v - avg) * (v - avg);
    return std::sqrt(sum / values.size());
}

bool Benchmark::writeResult(const BLASStats& blas_stats, uint32 triangle_cnt, uint32 width, uint32 height,
                            const TraversalCounts& traversal) const {
    std::filesystem::path path(config_.output_file);
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path());
    bool write_header = !std::filesystem::exists(path) || std::filesystem::file_size(path) == 0;

    const std::string header = "date,obj,triangles,method,bvh_width,max_leaf_triangles,adaptive_leaves,traversal_cost,nearest_first,skip_behind_hit,node_layout,node_align,leaf_triangles,node_order,box_test,render_mode,ray_sort,sort_camera_rays,device,view,width,height,bounces,spp,warmup_frames,frames,compare,rounds,"
                               "build_time_ms,blas_count,nodes,leaves,size_mb_cpu,size_mb_gpu,max_depth,avg_leaf_triangles,sah_cost,"
                               "wide_nodes,wide_avg_children,wide_max_depth,wide_size_mb_cpu,wide_size_mb_gpu,collapse_ms,"
                               "render_ms_avg,render_ms_median,render_ms_min,render_ms_max,render_ms_stddev,frame_ms_avg,sort_ms_avg,sort_ms_median,"
                               "rays_per_frame,nodes_per_ray,box_tests_per_ray,triangle_tests_per_ray,mrays_per_s";

    // A file with other columns (made by an older Editor) would get mixed rows
    if (!write_header) {
        std::ifstream existing(path);
        std::string existing_header;
        std::getline(existing, existing_header);
        if (existing_header != header) {
            std::cerr << "ERROR: " << config_.output_file << " has different columns, use a new file with --out\n";
            return false;
        }
    }

    std::ofstream file(path, std::ios::app);
    if (!file) {
        std::cerr << "ERROR: could not open benchmark output file " << config_.output_file << "\n";
        return false;
    }

    if (write_header) file << header << "\n";

    char date[32];
    std::time_t now = std::time(nullptr);
    std::tm local_time;
    localtime_s(&local_time, &now);
    std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &local_time);

    const BenchmarkConfig& c = config(); // settings of the value this row is for
    const Times& t = times_[value_];
    auto [render_min, render_max] = std::minmax_element(t.render.begin(), t.render.end());
    double mb = 1024.0 * 1024.0;
    bool pointers = c.node_layout == NodeLayout::AOS_POINTERS; // pointer nodes are bigger and are never aligned
    bool simd = c.simd_box_tests && !c.use_gpu && c.bvh_width != 2; // only CPU BVH4/BVH8 have SIMD box tests
    bool wavefront = c.wavefront && !c.use_gpu; // GPU always traces per pixel
    RaySort ray_sort = wavefront ? c.ray_sort : RaySort::NONE; // only wavefront sorts rays

    // Wide BLAS columns are empty for the binary BLAS
    std::string wide_columns = ",,,,,";
    if (c.bvh_width != 2) {
        const WideBLASStats& wide = c.bvh_width == 4 ? blas_stats.bvh4 : blas_stats.bvh8;
        size_t node_size = cpuBLASNodeSize(c.bvh_width, pointers);
        std::ostringstream ss;
        ss << wide.node_cnt << ","
           << (wide.node_cnt ? double(wide.child_cnt) / wide.node_cnt : 0.0) << ","
           << wide.max_depth << ","
           << wide.node_cnt * node_size / mb << ","
           << wide.node_cnt * c.bvh_width * sizeof(GPUWideBLASChild) / mb << ","
           << wide.collapse_time_ms;
        wide_columns = ss.str();
    }

    file << date << ","
         << c.obj_path << ","
         << triangle_cnt << ","
         << techniqueName(c.technique) << ","
         << c.bvh_width << ","
         << c.max_leaf_triangles << ","
         << (c.adaptive_leaves ? "on" : "off") << ","
         << c.traversal_cost << ","
         << (c.nearest_first ? "on" : "off") << ","
         << (c.skip_behind_hit ? "on" : "off") << ","
         << nodeLayoutName(c.node_layout) << ","
         << (c.align_nodes && !pointers ? "64" : "default") << ","
         << (c.packed_leaf_triangles ? "packed" : "indexed") << ","
         << nodeOrderName(c.node_order) << ","
         << (simd ? "simd" : "scalar") << ","
         << (wavefront ? "wavefront" : "pixel") << ","
         << raySortName(ray_sort) << ","
         << (ray_sort != RaySort::NONE && c.sort_camera_rays ? "on" : "off") << ","
         << (c.use_gpu ? "gpu" : "cpu") << ","
         << (c.view.empty() ? "initial" : c.view) << ","
         << width << "," << height << ","
         << c.bounces << "," << c.spp << ","
         << c.warmup_frames << "," << c.frames << ","
         << (c.compare_option.empty() ? "none" : c.compare_option) << "," << c.rounds << ","
         << blas_stats.build_time_ms << ","
         << blas_stats.blas_cnt << ","
         << blas_stats.node_cnt << ","
         << blas_stats.leaf_cnt << ","
         << blas_stats.node_cnt * cpuBLASNodeSize(2, pointers) / mb << ","
         << blas_stats.node_cnt * sizeof(GPUBLASNode) / mb << ","
         << blas_stats.max_depth << ","
         << (blas_stats.leaf_cnt ? double(blas_stats.leaf_triangle_cnt) / blas_stats.leaf_cnt : 0.0) << ","
         << (blas_stats.blas_cnt ? blas_stats.sah_cost_sum / blas_stats.blas_cnt : 0.0) << ","
         << wide_columns << ","
         << average(t.render) << ","
         << median(t.render) << ","
         << *render_min << ","
         << *render_max << ","
         << standardDeviation(t.render) << ","
         << average(t.frame) << ","
         << average(t.sort) << ","
         << median(t.sort) << ","
         << traversal.rays << ",";
    if (c.use_gpu) { // nodes, boxes and triangles are counted only on GPU, CPU rows leave them empty
        file << traversal.perRay(traversal.nodes) << ","
             << traversal.perRay(traversal.box_tests) << ","
             << traversal.perRay(traversal.triangle_tests) << ",";
    } else {
        file << ",,,";
    }
    file << traversal.rays / (average(t.render) * 1000.0) << "\n"; // rays of one frame / timed render time, in millions per second

    std::cout << "Benchmark done: " << (c.compare_option.empty() ? "" : c.compare_option + " " + config_.compare_values[value_] + ": ")
              << "render " << average(t.render) << " ms (avg of " << c.frames << " frames), result written to " << c.output_file << std::endl;
    return true;
}
