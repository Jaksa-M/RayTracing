#include "obj_loader.h"

#define TINYOBJLOADER_IMPLEMENTATION
#define TINYOBJLOADER_DONOT_INCLUDE_MAPBOX_EARCUT
#define TINYOBJLOADER_USE_MAPBOX_EARCUT
#include <array> // when we use donot_include macro, we need to include this
#include "tinyobjloader/earcut.hpp" // used for better triangulation of polygons
#include "tinyobjloader/tiny_obj_loader.h"

#include "context.h"
#include "mesh_buffer_manager.h"
#include "gui_settings.h"
#include "bvh_manager.h"
#include "RTMesh.h"
#include "texture.h"
#include "texture_loader.h"
#include <cassert> // assert
#include "texture_utility.h"

struct Subshape {
    int32 material_id;
    std::vector<tinyobj::index_t> tri_indices;
};

ObjLoader::ObjLoader(std::string file) : file_(fs::path(file)) {}

bool ObjLoader::load(Context& context) {
    tinyobj::ObjReaderConfig reader_config;
    reader_config.triangulate = true;
    reader_config.mtl_search_path = "";  // Path to material files

    tinyobj::ObjReader reader;

    if (!reader.ParseFromFile(file_.string(), reader_config)) {
        if (!reader.Error().empty()) {
            std::cerr << "TinyObjReader: " << reader.Error();
        }
        return false;
    }

    if (!reader.Warning().empty()) {
        //std::cout << "TinyObjReader: " << reader.Warning();
        //return false;
    }

    auto& attrib = reader.GetAttrib();
    auto& shapes = reader.GetShapes();

    for (auto& mat : reader.GetMaterials()) {
        std::shared_ptr<Material> material;
        std::shared_ptr<Texture> roughness_tex;
        std::shared_ptr<Texture> normal_map_tex;
        std::shared_ptr<Texture> emissive_tex;
        std::shared_ptr<Texture> diffuse_tex;

        if (!mat.bump_texname.empty()) {
            fs::path normal_map_texture_path = file_.parent_path() / mat.bump_texname;
            TextureLoader normal_map_tex_loader(normal_map_texture_path.string());
            if (!normal_map_tex_loader.load(false)) {
                std::cerr << "ERROR: Could not load specular texture file '" << normal_map_texture_path << "'.\n";
            } 
            else {
                TexDescription desc(normal_map_tex_loader.getImageWidth(), normal_map_tex_loader.getImageHeight(), normal_map_tex_loader.getFormat());
                normal_map_tex = std::make_shared<Texture>(normal_map_tex_loader.getData(), desc);
            }
        }
        if (!mat.specular_texname.empty()) {
            fs::path specular_texture_path = file_.parent_path() / mat.specular_texname;
            TextureLoader spec_tex_loader(specular_texture_path.string());
            if (!spec_tex_loader.load()) {
                std::cerr << "ERROR: Could not load specular texture file '" << specular_texture_path << "'.\n";
            } 
            else {
                TexDescription desc(spec_tex_loader.getImageWidth(), spec_tex_loader.getImageHeight(), spec_tex_loader.getFormat());
                roughness_tex = std::make_shared<Texture>(spec_tex_loader.getData(), desc);

                // We need to invert R pixel for correct roughness
                std::span<unsigned char> pixels = roughness_tex->getData();
                for (uint32 i = 0; i < pixels.size(); i += getChannelCount(roughness_tex->getFormat())) {
                    pixels[i] = 255 - pixels[i];  // we only need to invert first color
                }
            }
        }
        if (!mat.emissive_texname.empty()) {
            fs::path emissive_texture_path = file_.parent_path() / mat.emissive_texname;
            TextureLoader emissive_tex_loader(emissive_texture_path.string());
            if (!emissive_tex_loader.load(false)) {
                std::cerr << "ERROR: Could not load emissive texture file '" << emissive_texture_path << "'.\n";
            }
            else {
                TexDescription desc(emissive_tex_loader.getImageWidth(), emissive_tex_loader.getImageHeight(), emissive_tex_loader.getFormat());
                emissive_tex = std::make_shared<Texture>(emissive_tex_loader.getData(), desc);
            }
        }
        else {
            vec3 emission_color(mat.emission[0], mat.emission[1], mat.emission[2]);
            if (emission_color.length_squared() > 0.0001f) {
                emissive_tex = std::make_shared<Texture>(emission_color);
            }
        }
        if (!mat.diffuse_texname.empty()) {
            fs::path texture_path = file_.parent_path() / mat.diffuse_texname;
            TextureLoader tex_loader(texture_path.string());
            if (!tex_loader.load()) {
                std::cerr << "ERROR: Could not load texture file '" << texture_path << "'.\n";
            }
            TexDescription desc(tex_loader.getImageWidth(), tex_loader.getImageHeight(), tex_loader.getFormat());
            std::shared_ptr<Texture> tex = std::make_shared<Texture>(tex_loader.getData(), desc);

            if (roughness_tex != nullptr) {
                if (emissive_tex) material = std::make_shared<Metal>(tex, roughness_tex, normal_map_tex, emissive_tex);
                else material = std::make_shared<Metal>(tex, roughness_tex, normal_map_tex);
            } 
            else {
                if (emissive_tex) material = std::make_shared<Lambertian>(tex, normal_map_tex, emissive_tex);
                else material = std::make_shared<Lambertian>(tex, normal_map_tex);
            }
        } else {
            vec3 diffuse_color(mat.diffuse[0], mat.diffuse[1], mat.diffuse[2]);
            if (diffuse_color.length_squared() > 0.0001f) { // diffuse color is specified
                diffuse_tex = std::make_shared<Texture>(diffuse_color);
                if (emissive_tex) material = std::make_shared<Lambertian>(diffuse_tex, nullptr, emissive_tex);
                else material = std::make_shared<Lambertian>(diffuse_tex);
            }
            else if (emissive_tex) {
                material = std::make_shared<Emissive>(emissive_tex);
            } 
            else { // If both emissive and diffuse don't exist, we create Lambertian with color(0,0,0)
                material = std::make_shared<Lambertian>(vec3(0.0f, 0.0f, 0.0f));
            }
        }
        materials_.push_back(material);
    }

    // Adding dummy material in case when material index is -1
    std::shared_ptr<Material> mat = std::make_shared<Lambertian>(color(1.0f, 0.0f, 1.0f)); // magenta
    materials_.push_back(mat);
    int32 dummy_index = static_cast<int32>(materials_.size() - 1);

    std::vector<Subshape> all_shapes;
    for (uint32 s = 0; s < shapes.size(); s++) {
        std::vector<int32> unique_mat_ids = shapes[s].mesh.material_ids;
        std::sort(unique_mat_ids.begin(), unique_mat_ids.end());
        unique_mat_ids.erase(std::unique(unique_mat_ids.begin(), unique_mat_ids.end()), unique_mat_ids.end());

        for (int32& id : unique_mat_ids) {
            if (id == -1) {
                id = dummy_index;  // Assign default material ID (0 in our case)
            } 
            else break;
        }

        // Take the highest material_id to set the vector size properly
        int32 max_material_id = unique_mat_ids.empty() ? 0 : unique_mat_ids.back();
        std::vector<Subshape> subshapes(max_material_id + 1);

        for (int32 material_id : unique_mat_ids) {
            subshapes[material_id].material_id = material_id;
        }
        for (uint32 i = 0; i < shapes[s].mesh.material_ids.size(); i++) {
            int material_id = shapes[s].mesh.material_ids[i];
            if (material_id == -1) material_id = dummy_index;
            subshapes[material_id].tri_indices.push_back(shapes[s].mesh.indices[i * 3 + 0]);
            subshapes[material_id].tri_indices.push_back(shapes[s].mesh.indices[i * 3 + 1]);
            subshapes[material_id].tri_indices.push_back(shapes[s].mesh.indices[i * 3 + 2]);
        }
        for (const Subshape& subshape : subshapes) {
            if (subshape.tri_indices.empty() == false) { // Avoid pushing empty subshapes
                all_shapes.push_back(subshape);
            }
        }
    }

    // Loading materials
    for (uint32 s = 0; s < all_shapes.size(); s++) {
        materials_indices_.push_back(all_shapes[s].material_id);
    }

    std::vector<uint32> indices;
    std::vector<float> vertices;
    std::vector<float> vertex_normals;
    std::vector<float> uv;
    std::unordered_map<uint64, uint32> vertex_map;
    for (uint32 s = 0; s < all_shapes.size(); s++) {
        indices.clear();
        vertices.clear();
        vertex_normals.clear();
        uv.clear();
        vertex_map.clear();
        uint32 new_index = 0;

        for (uint32 i = 0; i < all_shapes[s].tri_indices.size(); i++) {
            const tinyobj::index_t& index = all_shapes[s].tri_indices[i];

            // Ensure indices fit within 21 bits
            assert(index.vertex_index <= 0x1FFFFF);
            assert(index.normal_index <= 0x1FFFFF);
            assert(index.texcoord_index <= 0x1FFFFF);

            // Create a unique key using 21 bits for each index
            uint64 key = (static_cast<uint64>(index.vertex_index) & 0x1FFFFF) |
                                ((static_cast<uint64>(index.normal_index) & 0x1FFFFF) << 21) |
                                ((static_cast<uint64>(index.texcoord_index) & 0x1FFFFF) << 42);

            // If vertex is already mapped, reuse the mapped index
            if (vertex_map.count(key)) {
                indices.push_back(vertex_map[key]);
            } else {
                // Map old key to new index
                vertex_map[key] = new_index++;
                indices.push_back(vertex_map[key]);

                std::size_t v_offset = index.vertex_index * 3;
                vertices.push_back(attrib.vertices[v_offset]);
                vertices.push_back(attrib.vertices[v_offset + 1]);
                vertices.push_back(attrib.vertices[v_offset + 2]);

                std::size_t n_offset;
                if (index.normal_index >= 0) {
                    n_offset = index.normal_index * 3;
                    vertex_normals.push_back(attrib.normals[n_offset]);
                    vertex_normals.push_back(attrib.normals[n_offset + 1]);
                    vertex_normals.push_back(attrib.normals[n_offset + 2]);
                }

                std::size_t t_offset;
                if (index.texcoord_index >= 0) {
                    t_offset = index.texcoord_index * 2;
                    uv.push_back(attrib.texcoords[t_offset]);
                    uv.push_back(attrib.texcoords[t_offset + 1]);
                } else {
                    uv.push_back(0.0f);
                    uv.push_back(0.0f);
                }
            }
        }

        if (vertex_normals.empty()) { // Case when index.normal_index = -1, we have to calculate vertex normals manually
            std::vector<vec3> temp_normals(vertices.size() / 3, vec3(0.0f));
            
            // Loop through each face and accumulate normals
            for (uint32 i = 0; i < indices.size(); i += 3) {
                uint32 i0 = indices[i];
                uint32 i1 = indices[i + 1];
                uint32 i2 = indices[i + 2];
            
                vec3 v0(vertices[i0 * 3], vertices[i0 * 3 + 1], vertices[i0 * 3 + 2]);
                vec3 v1(vertices[i1 * 3], vertices[i1 * 3 + 1], vertices[i1 * 3 + 2]);
                vec3 v2(vertices[i2 * 3], vertices[i2 * 3 + 1], vertices[i2 * 3 + 2]);
            
                // Compute the face normal
                vec3 face_cross = cross(v1 - v0, v2 - v0);
                if (face_cross.length_squared() == 0.0f) continue; // zero-area triangle has no normal (would be NaN)
                vec3 normal = unit_vector(face_cross);

                // Accumulate normals
                temp_normals[i0] += normal;
                temp_normals[i1] += normal;
                temp_normals[i2] += normal;
            }

            // Normalize accumulated normals (zero stays zero, the material then uses the face normal)
            for (const vec3& n : temp_normals) {
                vec3 normalized_n = n.length_squared() > 0.0f ? unit_vector(n) : vec3(0.0f);
                vertex_normals.push_back(normalized_n.x());
                vertex_normals.push_back(normalized_n.y());
                vertex_normals.push_back(normalized_n.z());
            }
        }

        std::vector<Attribute> attributes;
        attributes.push_back(Attribute(AttributeType::Position, vertices));
        attributes.push_back(Attribute(AttributeType::Normal, vertex_normals));
        attributes.push_back(Attribute(AttributeType::UV, uv));

        std::size_t mesh_handle = context.mesh_buf_manager->addToBuffer(attributes, indices);

        if (!context.settings->use_tiny_bvh) {
            context.bvh_manager->buildBLAS(context.mesh_buf_manager, mesh_handle);
        }
        meshes_.push_back(mesh_handle);
    }
    return true;
}

std::span<const std::shared_ptr<Material>> ObjLoader::getMaterials() const {
    return materials_;
}

std::span<const int32> ObjLoader::getMaterialsIndices() const {
    return materials_indices_;
}

std::span<MeshHandle> ObjLoader::getMeshes() {
    return meshes_;
}

bool ObjLoader::loadAsSingleMesh(Context& context) {
    tinyobj::ObjReaderConfig reader_config;
    reader_config.triangulate = true;
    reader_config.mtl_search_path = "";  // Path to material files

    tinyobj::ObjReader reader;

    if (!reader.ParseFromFile(file_.string(), reader_config)) {
        if (!reader.Error().empty()) {
            std::cerr << "TinyObjReader: " << reader.Error();
        }
        return false;
    }

    auto& attrib = reader.GetAttrib();
    auto& shapes = reader.GetShapes();

    std::vector<uint32> indices;
    std::vector<float> vertices;
    std::vector<float> vertex_normals;
    std::vector<float> uv;
    std::unordered_map<uint64, uint32> vertex_map;
    bool missing_normals = false; // if any vertex has no normal, normals are calculated for the whole mesh
    uint32 new_index = 0;

    // All triangles of all shapes go into the same index/vertex arrays (same vertex deduplication as in load())
    for (const tinyobj::shape_t& shape : shapes) {
        for (const tinyobj::index_t& index : shape.mesh.indices) {
            // Ensure indices fit within 21 bits
            assert(index.vertex_index <= 0x1FFFFF);
            assert(index.normal_index <= 0x1FFFFF);
            assert(index.texcoord_index <= 0x1FFFFF);

            // Create a unique key using 21 bits for each index
            uint64 key = (static_cast<uint64>(index.vertex_index) & 0x1FFFFF) |
                         ((static_cast<uint64>(index.normal_index) & 0x1FFFFF) << 21) |
                         ((static_cast<uint64>(index.texcoord_index) & 0x1FFFFF) << 42);

            // If vertex is already mapped, reuse the mapped index
            if (auto it = vertex_map.find(key); it != vertex_map.end()) {
                indices.push_back(it->second);
                continue;
            }
            vertex_map[key] = new_index;
            indices.push_back(new_index++);

            std::size_t v_offset = index.vertex_index * 3;
            vertices.push_back(attrib.vertices[v_offset]);
            vertices.push_back(attrib.vertices[v_offset + 1]);
            vertices.push_back(attrib.vertices[v_offset + 2]);

            if (index.normal_index >= 0) {
                std::size_t n_offset = index.normal_index * 3;
                vertex_normals.push_back(attrib.normals[n_offset]);
                vertex_normals.push_back(attrib.normals[n_offset + 1]);
                vertex_normals.push_back(attrib.normals[n_offset + 2]);
            } else {
                missing_normals = true;
                vertex_normals.insert(vertex_normals.end(), {0.0f, 0.0f, 0.0f}); // placeholder, calculated below
            }

            if (index.texcoord_index >= 0) {
                std::size_t t_offset = index.texcoord_index * 2;
                uv.push_back(attrib.texcoords[t_offset]);
                uv.push_back(attrib.texcoords[t_offset + 1]);
            } else {
                uv.push_back(0.0f);
                uv.push_back(0.0f);
            }
        }
    }

    if (indices.empty()) return false;

    if (missing_normals) { // Calculating vertex normals from face normals (same as in load())
        std::vector<vec3> temp_normals(vertices.size() / 3, vec3(0.0f));
        for (uint32 i = 0; i < indices.size(); i += 3) {
            uint32 i0 = indices[i];
            uint32 i1 = indices[i + 1];
            uint32 i2 = indices[i + 2];

            vec3 v0(vertices[i0 * 3], vertices[i0 * 3 + 1], vertices[i0 * 3 + 2]);
            vec3 v1(vertices[i1 * 3], vertices[i1 * 3 + 1], vertices[i1 * 3 + 2]);
            vec3 v2(vertices[i2 * 3], vertices[i2 * 3 + 1], vertices[i2 * 3 + 2]);

            vec3 normal = unit_vector(cross(v1 - v0, v2 - v0));
            temp_normals[i0] += normal;
            temp_normals[i1] += normal;
            temp_normals[i2] += normal;
        }
        for (uint32 i = 0; i < temp_normals.size(); i++) {
            vec3 normalized_n = unit_vector(temp_normals[i]);
            vertex_normals[i * 3 + 0] = normalized_n.x();
            vertex_normals[i * 3 + 1] = normalized_n.y();
            vertex_normals[i * 3 + 2] = normalized_n.z();
        }
    }

    std::vector<Attribute> attributes;
    attributes.push_back(Attribute(AttributeType::Position, vertices));
    attributes.push_back(Attribute(AttributeType::Normal, vertex_normals));
    attributes.push_back(Attribute(AttributeType::UV, uv));

    MeshHandle mesh_handle = context.mesh_buf_manager->addToBuffer(attributes, indices);

    if (!context.settings->use_tiny_bvh) {
        context.bvh_manager->buildBLAS(context.mesh_buf_manager, mesh_handle);
    }
    meshes_.push_back(mesh_handle);
    return true;
}

