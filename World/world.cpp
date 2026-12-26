#include "World.h"

namespace {

ChunkLOD lod_for_chunk_distance(int dx, int dy, int dz) {
    return ChunkLOD::LOD0;
    // const int distance = std::max(std::abs(dx), std::max(std::abs(dy), std::abs(dz)));
    // if (distance <= 2) {
    //     return ChunkLOD::LOD0;
    // }
    // if (distance <= 3) {
    //     return ChunkLOD::LOD1;
    // }
    // if (distance <= 5) {
    //     return ChunkLOD::LOD2;
    // }
    // if (distance <= 7) {
    //     return ChunkLOD::LOD3;
    // }
    // if (distance <= 9) {
    //     return ChunkLOD::LOD4;
    // }
    // if (distance <= 11) {
    //     return ChunkLOD::LOD5;
    // }
    // return ChunkLOD::LOD6;
}

bool chunk_is_in_stream_range(ChunkPos pos, int camera_chunk_x, int camera_chunk_y, int camera_chunk_z) {
    const int dx = pos.x - camera_chunk_x;
    const int dz = pos.z - camera_chunk_z;
    const int horizontal_distance = std::max(std::abs(dx), std::abs(dz));
    const bool in_horizontal_range =
        dx * dx + dz * dz <= RENDER_DISTANCE * RENDER_DISTANCE;

    if (!in_horizontal_range) {
        return false;
    }
    if (pos.y == 0) {
        return true;
    }

    const int minimum_y = horizontal_distance > UNDERGROUND_STREAM_DISTANCE
        ? std::max(0, camera_chunk_y - VERTICAL_RENDER_DISTANCE)
        : camera_chunk_y - VERTICAL_RENDER_DISTANCE;
    return pos.y >= minimum_y && pos.y <= camera_chunk_y + VERTICAL_RENDER_DISTANCE;
}

std::size_t hash_mesh_data(const MeshData& mesh_data) {
    std::size_t hash = mesh_data.vertices.size();
    auto combine = [&hash](uint32_t value) {
        hash ^= std::hash<uint32_t>{}(value) + 0x9e3779b9u + (hash << 6) + (hash >> 2);
    };

    for (const Vertex& vertex : mesh_data.vertices) {
        combine(vertex.pos);
        combine(vertex.normal);
        combine(vertex.uv);
        combine(vertex.atlas_tile);
    }
    combine(static_cast<uint32_t>(mesh_data.indices.size()));
    for (uint32_t index : mesh_data.indices) {
        combine(index);
    }
    return hash;
}

bool same_mesh_data(const MeshData& lhs, const MeshData& rhs) {
    if (lhs.vertices.size() != rhs.vertices.size() || lhs.indices != rhs.indices) {
        return false;
    }

    for (std::size_t index = 0; index < lhs.vertices.size(); ++index) {
        const Vertex& left = lhs.vertices[index];
        const Vertex& right = rhs.vertices[index];
        if (left.pos != right.pos || left.normal != right.normal ||
            left.uv != right.uv || left.atlas_tile != right.atlas_tile) {
            return false;
        }
    }
    return true;
}
}

World::World(Renderer& renderer_)
    : renderer(renderer_)
{
    world_data_thread = std::thread(&World::fetch_elevation_tiles, this);
    world_cover_data_thread = std::thread(&World::fetch_world_cover_tiles, this);
    const unsigned int worker_count = std::clamp(
        std::thread::hardware_concurrency(), 1u, MAX_CHUNK_GENERATION_WORKERS
    );
    generation_threads.reserve(worker_count);
    for (unsigned int worker = 0; worker < worker_count; ++worker) {
        generation_threads.emplace_back(&World::generate_chunks, this);
    }
    mesh_update_thread = std::thread(&World::update_chunk_meshes, this);
}

World::~World() {
    {
        std::lock_guard lock(generation_mutex);
        stop_generation = true;
    }
    generation_condition.notify_all();
    for (std::thread& worker : generation_threads) {
        worker.join();
    }

    {
        std::lock_guard lock(terrain_cache_mutex);
        stop_world_data_thread = true;
    }
    elevation_tile_condition.notify_one();
    world_data_thread.join();
    world_cover_tile_condition.notify_one();
    world_cover_data_thread.join();

    {
        std::lock_guard lock(mesh_update_mutex);
        stop_mesh_updates = true;
    }
    mesh_update_condition.notify_one();
    mesh_update_thread.join();

    scene.objects_by_mesh_by_shader.clear();

    std::vector<Mesh> meshes_to_destroy;
    std::unordered_set<Mesh*> destroyed_meshes;
    for (auto& [pos, chunk] : chunks) {
        if (chunk.mesh && destroyed_meshes.insert(chunk.mesh.get()).second) {
            meshes_to_destroy.push_back(std::move(*chunk.mesh));
        }
    }
    renderer.destroy_meshes(std::move(meshes_to_destroy));

    if (player_mesh) {
        renderer.destroy_mesh(*player_mesh);
    }
    if (atlas_texture) {
        renderer.destroy_texture(*atlas_texture);
    }
    if (shader) {
        renderer.destroy_shader(*shader);
    }
}

void World::fetch_elevation_tiles() {
    while (true) {
        ElevationTileCoordinate coord;
        {
            std::unique_lock lock(terrain_cache_mutex);
            elevation_tile_condition.wait(lock, [this] {
                return stop_world_data_thread || !elevation_tile_queue.empty();
            });

            if (stop_world_data_thread && elevation_tile_queue.empty()) {
                return;
            }

            coord = elevation_tile_queue.front();
            elevation_tile_queue.pop();
        }

        ElevationTile tile_data;
        try {
            tile_data = elevation_tile_fetcher.elevation_tile_fetch(ELEVATION_ZOOM, coord.x, coord.y);
        } catch (const std::exception& error) {
            std::cerr << "Failed to load elevation tile " << coord.x << ", " << coord.y
                      << ": " << error.what() << ". Using sea level.\n";
        }

        {
            std::lock_guard lock(terrain_cache_mutex);
            elevation_tiles.emplace(coord, std::move(tile_data));
            requested_elevation_tiles.erase(coord);
        }
        elevation_tile_condition.notify_all();
    }
}

void World::fetch_world_cover_tiles() {
    while (true) {
        WorldCoverTileCoordinate coord;
        {
            std::unique_lock lock(terrain_cache_mutex);
            world_cover_tile_condition.wait(lock, [this] {
                return stop_world_data_thread || !world_cover_tile_queue.empty();
            });

            if (stop_world_data_thread && world_cover_tile_queue.empty()) {
                return;
            }

            coord = world_cover_tile_queue.front();
            world_cover_tile_queue.pop();
        }

        WorldCoverTile tile_data;
        try {
            tile_data = world_cover_fetcher.world_cover_tile_fetch(ELEVATION_ZOOM, coord.x, coord.y);
        } catch (const std::exception& error) {
            std::cerr << "Failed to load world cover tile " << coord.x << ", " << coord.y
                      << ": " << error.what() << ". Using elevation-based surface.\n";
        }

        {
            std::lock_guard lock(terrain_cache_mutex);
            world_cover_tiles.emplace(coord, std::move(tile_data));
            requested_world_cover_tiles.erase(coord);
        }
        world_cover_tile_condition.notify_all();
    }
}

void World::generate_chunks() {
    while (true) {
        ChunkPos pos;
        {
            std::unique_lock lock(generation_mutex);
            generation_condition.wait(lock, [this] { // wait for work or end
                return stop_generation || !generation_queue.empty();
            });

            if (stop_generation && generation_queue.empty()) {
                return;
            }

            // get work
            pos = generation_queue.front();
            generation_queue.pop();
        }

        // Data depends only on horizontal position, so reuse it across vertical chunks.
        const auto terrain = get_chunk_terrain_columns(pos.x, pos.z);
        const int camera_chunk_x = generation_camera_chunk_x.load(std::memory_order_relaxed);
        const int camera_chunk_y = generation_camera_chunk_y.load(std::memory_order_relaxed);
        const int camera_chunk_z = generation_camera_chunk_z.load(std::memory_order_relaxed);
        const ChunkLOD lod = lod_for_chunk_distance(
            pos.x - camera_chunk_x,
            pos.y - camera_chunk_y,
            pos.z - camera_chunk_z
        );

        const int horizontal_distance = std::max(
            std::abs(pos.x - camera_chunk_x),
            std::abs(pos.z - camera_chunk_z)
        );
        const int chunk_top = (pos.y + 1) * CHUNK_SIZE_Y;
        if (pos.y * CHUNK_SIZE_Y > terrain->max_height ||
            (horizontal_distance > UNDERGROUND_STREAM_DISTANCE &&
             chunk_top <= terrain->min_height)) {
            std::lock_guard lock(generation_mutex);
            completed_chunks.push({pos, nullptr, lod, {}});
            continue;
        }

        auto chunk = std::make_unique<Chunk>(
            terrain->columns,
            pos.x,
            pos.y,
            pos.z
        );
        MeshData mesh_data = chunk->generate_mesh_data(lod);

        {
            std::lock_guard lock(generation_mutex);
            completed_chunks.push({pos, std::move(chunk), lod, std::move(mesh_data)}); // submit as completed
        }
    }
}

void World::update_chunk_meshes() {
    while (true) {
        MeshUpdate update;
        {
            std::unique_lock lock(mesh_update_mutex);
            mesh_update_condition.wait(lock, [this] {
                return stop_mesh_updates || !mesh_update_queue.empty();
            });

            if (stop_mesh_updates && mesh_update_queue.empty()) {
                return;
            }

            update = std::move(mesh_update_queue.front());
            mesh_update_queue.pop();
        }

        MeshData mesh_data = Chunk::generate_mesh_data(update.blocks, update.lod);
        {
            std::lock_guard lock(mesh_update_mutex);
            completed_mesh_updates.push({
                update.pos,
                update.lod,
                update.revision,
                std::move(mesh_data)
            });
        }
    }
}

float World::get_elevation_height(GeoCoordinate geo) {
    const double latitude = std::clamp(geo.latitude, -85.05112878, 85.05112878);
    const int tile_count = 1 << ELEVATION_ZOOM;

    const double world_x = (geo.longitude + 180.0) / 360.0 * tile_count;
    const double wrapped_world_x = std::fmod(world_x, static_cast<double>(tile_count));
    const double normalized_world_x = wrapped_world_x < 0.0 ? wrapped_world_x + tile_count : wrapped_world_x;
    const double latitude_radians = latitude * PI / 180.0;
    
    const double world_y = (1.0 - std::asinh(std::tan(latitude_radians)) / PI) / 2.0 * tile_count;
    const double pixel_x = normalized_world_x * ElevationTile::SIZE;
    const double pixel_y = world_y * ElevationTile::SIZE;
    
    const int x0 = static_cast<int>(std::floor(pixel_x));
    const int y0 = static_cast<int>(std::floor(pixel_y));
    const float x_fraction = static_cast<float>(pixel_x - x0);
    const float y_fraction = static_cast<float>(pixel_y - y0);
    const int world_pixel_width = tile_count * ElevationTile::SIZE;

    std::unique_lock lock(terrain_cache_mutex);
    auto get_pixel = [this, &lock, world_pixel_width](int x, int y) {
        const int wrapped_x = (x % world_pixel_width + world_pixel_width) % world_pixel_width;
        const int clamped_y = std::clamp(y, 0, world_pixel_width - 1);
        const ElevationTileCoordinate coord{
            wrapped_x / ElevationTile::SIZE,
            clamped_y / ElevationTile::SIZE
        };
        auto it = elevation_tiles.find(coord);
        if (it == elevation_tiles.end()) {
            if (requested_elevation_tiles.insert(coord).second) {
                elevation_tile_queue.push(coord);
                elevation_tile_condition.notify_one();
            }
            elevation_tile_condition.wait(lock, [this, coord] {
                return elevation_tiles.contains(coord);
            });
            it = elevation_tiles.find(coord);
        }
        return it->second.get(
            wrapped_x % ElevationTile::SIZE,
            clamped_y % ElevationTile::SIZE
        );
    };

    const float top_left = get_pixel(x0, y0);
    const float top_right = get_pixel(x0 + 1, y0);
    const float bottom_left = get_pixel(x0, y0 + 1);
    const float bottom_right = get_pixel(x0 + 1, y0 + 1);
    const float top = top_left + (top_right - top_left) * x_fraction;
    const float bottom = bottom_left + (bottom_right - bottom_left) * x_fraction;
    return top + (bottom - top) * y_fraction;
}

LandCover World::get_world_cover(GeoCoordinate geo) {
    const ElevationTileCoordinate elevation_tile = geo_to_elevation_tile(geo, ELEVATION_ZOOM);
    const WorldCoverTileCoordinate coord{elevation_tile.x, elevation_tile.y};

    std::unique_lock lock(terrain_cache_mutex);
    auto it = world_cover_tiles.find(coord);
    if (it == world_cover_tiles.end()) {
        if (requested_world_cover_tiles.insert(coord).second) {
            world_cover_tile_queue.push(coord);
            world_cover_tile_condition.notify_one();
        }
        world_cover_tile_condition.wait(lock, [this, coord] {
            return world_cover_tiles.contains(coord);
        });
        it = world_cover_tiles.find(coord);
    }

    const WorldCoverTile& tile = it->second;
    if (tile.width <= 0 || tile.height <= 0 || tile.land_cover.empty()) {
        return LandCover::NoData;
    }

    const ElevationTileCoordinate pixel = geo_to_elevation_tile_pixel(geo, ELEVATION_ZOOM);
    const int pixel_x = std::clamp(pixel.x, 0, tile.width - 1);
    const int pixel_y = std::clamp(pixel.y, 0, tile.height - 1);
    return tile.get_land_cover(pixel_x, pixel_y);
}


TerrainColumn World::generate_terrain_column(int world_x, int world_z) {
    const GeoCoordinate geo = world_to_geo(world_x, world_z);
    
    // Elevation
    const float height_f = get_elevation_height(geo);


    TerrainColumn column;
    column.height = static_cast<int>(std::round(height_f / METERS_PER_WORLD_BLOCK));

    // World cover

    const LandCover land_cover = get_world_cover(geo);

    column.biome = Biome::Plains;
    column.land_cover = land_cover;
    column.surface = BlockType::Grass;
    if (land_cover == LandCover::SnowIce) {
        column.biome = Biome::Tundra;
        column.surface = BlockType::Snow;
    } else if (land_cover == LandCover::BareSparseVegetation) {
        column.biome = Biome::Desert;
        column.surface = BlockType::Sand;
    } else if (land_cover == LandCover::BuiltUp) {
        column.surface = BlockType::Stone;
    } else if (land_cover == LandCover::PermanentWater || column.height <= SEA_LEVEL + 2) {
        column.surface = BlockType::Sand;
    } else if (land_cover == LandCover::TreeCover || land_cover == LandCover::Shrubland) {
        column.biome = Biome::Forest;
    } else if (land_cover == LandCover::NoData && column.height > SEA_LEVEL + 2) {
        column.surface = column.height > CHUNK_SIZE_Y * 0.72f ? BlockType::Snow : BlockType::Grass;
        if (column.surface == BlockType::Snow) {
            column.biome = Biome::Tundra;
        }
    }
    return column;
}

std::shared_ptr<const World::TerrainChunkData> World::get_chunk_terrain_columns(int chunk_x, int chunk_z) {
    const TerrainChunkPos chunk_pos{chunk_x, chunk_z};
    {
        std::unique_lock lock(terrain_columns_mutex);
        terrain_columns_condition.wait(lock, [this, chunk_pos] {
            return !terrain_chunks_generating.contains(chunk_pos);
        });
        if (auto it = terrain_columns.find(chunk_pos); it != terrain_columns.end()) {
            return it->second;
        }
        terrain_chunks_generating.insert(chunk_pos);
    }

    auto terrain = std::make_shared<TerrainChunkData>();
    terrain->columns.resize(CHUNK_SIZE_X * CHUNK_SIZE_Z);
    try {
        for (int x = 0; x < CHUNK_SIZE_X; ++x) {
            for (int z = 0; z < CHUNK_SIZE_Z; ++z) {
                TerrainColumn& column = terrain->columns[x + CHUNK_SIZE_X * z];
                column = generate_terrain_column(
                    chunk_x * CHUNK_SIZE_X + x,
                    chunk_z * CHUNK_SIZE_Z + z
                );
                terrain->max_height = std::max(terrain->max_height, column.height);
                terrain->min_height = std::min(terrain->min_height, column.height);
            }
        }
    } catch (...) {
        {
            std::lock_guard lock(terrain_columns_mutex);
            terrain_chunks_generating.erase(chunk_pos);
        }
        terrain_columns_condition.notify_all();
        throw;
    }

    {
        std::lock_guard lock(terrain_columns_mutex);
        terrain_columns.emplace(chunk_pos, terrain);
        terrain_chunks_generating.erase(chunk_pos);
    }
    terrain_columns_condition.notify_all();
    return terrain;
}

std::shared_ptr<Mesh> World::get_or_create_chunk_mesh(MeshData&& mesh_data) {
    const std::size_t hash = hash_mesh_data(mesh_data);
    auto& candidates = chunk_mesh_cache[hash];
    for (auto candidate = candidates.begin(); candidate != candidates.end();) {
        if (std::shared_ptr<Mesh> mesh = candidate->lock()) {
            if (same_mesh_data(mesh->data, mesh_data)) {
                return mesh;
            }
            ++candidate;
        } else {
            candidate = candidates.erase(candidate);
        }
    }

    std::shared_ptr<Mesh> mesh = std::make_shared<Mesh>(renderer.load_mesh(std::move(mesh_data)));
    candidates.push_back(mesh);
    return mesh;
}

void World::queue_chunk_generation(ChunkPos pos) {
    if (chunks.contains(pos) || requested_chunks.contains(pos)) {
        return;
    }

    // add work
    requested_chunks.insert(pos);
    {
        std::lock_guard lock(generation_mutex);
        generation_queue.push(pos);
    }
    generation_condition.notify_one(); // wake up thread
}

void World::process_completed_chunks() { // on main thread
    GeneratedChunk generated;
    std::size_t uploaded_chunks = 0;
    std::size_t processed_chunks = 0;

    // Bound both uploads and empty results so queue draining cannot stall a frame.
    while (uploaded_chunks < 16 && processed_chunks < 64) {
        {
            std::lock_guard lock(generation_mutex);
            if (completed_chunks.empty()) {
                return;
            }

            // get chunk
            generated = std::move(completed_chunks.front());
            completed_chunks.pop();
        }
        ++processed_chunks;

        requested_chunks.erase(generated.pos);
        if (!generated.chunk || chunks.contains(generated.pos)) {
            continue;
        }

        const int camera_chunk_x = static_cast<int>(std::floor(scene.cam_pos.x / CHUNK_SIZE_X));
        const int camera_chunk_y = static_cast<int>(std::floor(scene.cam_pos.y / CHUNK_SIZE_Y));
        const int camera_chunk_z = static_cast<int>(std::floor(scene.cam_pos.z / CHUNK_SIZE_Z));
        if (!chunk_is_in_stream_range(
                generated.pos, camera_chunk_x, camera_chunk_y, camera_chunk_z)) {
            continue;
        }

        // add to chunk list
        auto [it, inserted] = chunks.emplace(generated.pos, std::move(*generated.chunk));
        if (!inserted) {
            continue;
        }

        // Handle pending block edits for that chunk
        if (auto pending = pending_block_edits.find(generated.pos); pending != pending_block_edits.end()) {
            for (const PendingBlockEdit& edit : pending->second) {
                it->second.set_block(edit.x, edit.y, edit.z, edit.block);
            }
            // Regenerate the mesh
            generated.mesh_data = it->second.generate_mesh_data(generated.lod);
            pending_block_edits.erase(pending); // And remove the pending block edits
        }

        // create mesh and object
        Chunk& chunk = it->second;
        const ChunkLOD desired_lod = lod_for_chunk_distance(
            generated.pos.x - static_cast<int>(std::floor(scene.cam_pos.x / CHUNK_SIZE_X)),
            generated.pos.y - static_cast<int>(std::floor(scene.cam_pos.y / CHUNK_SIZE_Y)),
            generated.pos.z - static_cast<int>(std::floor(scene.cam_pos.z / CHUNK_SIZE_Z))
        );
        chunk.lod = desired_lod;
        if (generated.lod != desired_lod) {
            generated.mesh_data = chunk.generate_mesh_data(desired_lod);
        }
        bool empty_chunk = generated.mesh_data.vertices.empty() || generated.mesh_data.indices.empty();
        if (empty_chunk) {
            chunk.dirty = false;
            continue;
        }


        chunk.mesh = get_or_create_chunk_mesh(std::move(generated.mesh_data));

        chunk.dirty = false;
        chunk.object = std::make_unique<Object>(
            chunk.mesh.get(),
            atlas_material.get(),
            glm::vec3(generated.pos.x * CHUNK_SIZE_X, generated.pos.y * CHUNK_SIZE_Y, generated.pos.z * CHUNK_SIZE_Z),
            glm::vec3(0.0f, 0.0f, 0.0f)
        );
        if (!empty_chunk) {
            scene.add_object_to_scene(chunk.object.get()); // add to world
            chunk.in_scene = true;
        }
        ++uploaded_chunks;
    }
}

void World::update_chunks() {
    int camera_chunk_x = static_cast<int>(std::floor(scene.cam_pos.x / CHUNK_SIZE_X));
    int camera_chunk_y = static_cast<int>(std::floor(scene.cam_pos.y / CHUNK_SIZE_Y));
    int camera_chunk_z = static_cast<int>(std::floor(scene.cam_pos.z / CHUNK_SIZE_Z));

    const ChunkPos camera_chunk {camera_chunk_x, camera_chunk_y, camera_chunk_z};
    const bool camera_chunk_changed = !has_stream_camera_chunk ||
        camera_chunk != last_stream_camera_chunk;

    if (camera_chunk_changed) {
        last_stream_camera_chunk = camera_chunk;
        has_stream_camera_chunk = true;

        generation_camera_chunk_x.store(camera_chunk_x, std::memory_order_relaxed);
        generation_camera_chunk_y.store(camera_chunk_y, std::memory_order_relaxed);
        generation_camera_chunk_z.store(camera_chunk_z, std::memory_order_relaxed);

        // Discard unsubmitted requests from the previous camera position.
        new_requests.clear();
        next_new_request = 0;

        // Keep queued work that is still useful, dropping work outside the current stream.
        std::queue<ChunkPos> remaining_generation_requests;
        {
            std::lock_guard lock(generation_mutex);
            while (!generation_queue.empty()) {
                const ChunkPos pos = generation_queue.front();
                generation_queue.pop();

                if (chunk_is_in_stream_range(pos, camera_chunk_x, camera_chunk_y, camera_chunk_z)) {
                    remaining_generation_requests.push(pos);
                } else {
                    requested_chunks.erase(pos);
                }
            }
            generation_queue.swap(remaining_generation_requests);
        }

        new_requests.push_back({camera_chunk_x, 0, camera_chunk_z});
        for (int y = camera_chunk_y - VERTICAL_RENDER_DISTANCE; y <= camera_chunk_y + VERTICAL_RENDER_DISTANCE; ++y) {
            if (y != 0) {
                new_requests.push_back({camera_chunk_x, y, camera_chunk_z});
            }
        }

        for (int step = 1; step <= RENDER_DISTANCE; ++step) {
            int min_x = camera_chunk_x - step;
            int max_x = camera_chunk_x + step;
            int min_z = camera_chunk_z - step;
            int max_z = camera_chunk_z + step;

            auto queue_vertical_range = [&](int x, int z) {
                const int dx = x - camera_chunk_x;
                const int dz = z - camera_chunk_z;
                if (dx * dx + dz * dz > RENDER_DISTANCE * RENDER_DISTANCE) {
                    return;
                }

                new_requests.push_back({x, 0, z});
                int start_y = camera_chunk_y - VERTICAL_RENDER_DISTANCE;
                if (step > UNDERGROUND_STREAM_DISTANCE) {
                    start_y = std::max(0, start_y); // dont generate chunks underground
                }

                for (int y = start_y; y <= camera_chunk_y + VERTICAL_RENDER_DISTANCE; ++y) {
                    if (y != 0) {
                        new_requests.push_back({x, y, z});
                    }
                }
            };

            // Bottom row
            for (int x = min_x; x <= max_x; ++x) {
                queue_vertical_range(x, min_z);
            }

            // Top row
            for (int x = min_x; x <= max_x; ++x) {
                queue_vertical_range(x, max_z);
            }

            // Left and right columns, excluding corners
            for (int z = min_z + 1; z < max_z; ++z) {
                queue_vertical_range(min_x, z);
                queue_vertical_range(max_x, z);
            }
        }
    }

    // Queue some new chunk requests
    int requests_this_frame = 0;
    while (next_new_request < new_requests.size() && requests_this_frame < MAX_NEW_REQUESTS_PER_FRAME) {
        queue_chunk_generation(new_requests[next_new_request]);
        next_new_request++;
        requests_this_frame++;
    }

    if (next_new_request == new_requests.size()) {
        new_requests.clear();
        next_new_request = 0;
    }

    process_completed_chunks();


    std::vector<std::shared_ptr<Mesh>> old_meshes;

    if (camera_chunk_changed) {
        for (const auto& [pos, chunk] : chunks) {
            int dx = pos.x - camera_chunk_x;
            int dy = pos.y - camera_chunk_y;
            int dz = pos.z - camera_chunk_z;
            // TODO: make the underground chunk eviction logic work with higher ground levels
            const bool underground_too_far = pos.y < 0 &&
                (std::abs(dx) > UNDERGROUND_STREAM_DISTANCE ||
                 std::abs(dz) > UNDERGROUND_STREAM_DISTANCE);
                 
            if (std::abs(dx) > RENDER_DISTANCE ||
                std::abs(dy) > VERTICAL_RENDER_DISTANCE ||
                std::abs(dz) > RENDER_DISTANCE ||
                underground_too_far) {
                if (queued_chunk_removals.insert(pos).second) {
                    chunk_removal_queue.push(pos);
                }
            }
        }
    }

    std::size_t removals_this_frame = 0;
    std::size_t removal_checks_this_frame = 0;
    const std::size_t max_removal_checks = MAX_CHUNK_REMOVALS_PER_FRAME * 2;
    while (!chunk_removal_queue.empty() &&
           removals_this_frame < MAX_CHUNK_REMOVALS_PER_FRAME &&
           removal_checks_this_frame < max_removal_checks) {
        const ChunkPos pos = chunk_removal_queue.front();
        chunk_removal_queue.pop();
        queued_chunk_removals.erase(pos);
        ++removal_checks_this_frame;

        auto chunk_it = chunks.find(pos);
        if (chunk_it == chunks.end()) {
            continue;
        }

        const int dx = pos.x - camera_chunk_x;
        const int dy = pos.y - camera_chunk_y;
        const int dz = pos.z - camera_chunk_z;
        const bool underground_too_far = pos.y < 0 &&
            (std::abs(dx) > UNDERGROUND_STREAM_DISTANCE ||
             std::abs(dz) > UNDERGROUND_STREAM_DISTANCE);
        if (std::abs(dx) <= RENDER_DISTANCE &&
            std::abs(dy) <= VERTICAL_RENDER_DISTANCE &&
            std::abs(dz) <= RENDER_DISTANCE &&
            !underground_too_far) {
            continue;
        }

        {
            std::lock_guard lock(mesh_update_mutex);
            if (pending_mesh_updates.contains(pos)) {
                if (queued_chunk_removals.insert(pos).second) {
                    chunk_removal_queue.push(pos);
                }
                continue;
            }
        }

        Chunk& chunk = chunk_it->second;
        if (chunk.object && chunk.in_scene) {
            scene.remove_object_from_scene(chunk.object.get());
        }
        if (chunk.mesh) {
            old_meshes.push_back(std::move(chunk.mesh));
        }
        chunks.erase(chunk_it);
        ++removals_this_frame;
    }

    // Queue dirty CPU meshing and apply completed results on the render thread.
    {
        std::lock_guard lock(mesh_update_mutex);
        while (!completed_mesh_updates.empty()) {
            CompletedMeshUpdate completed = std::move(completed_mesh_updates.front());
            completed_mesh_updates.pop();
            pending_mesh_updates.erase(completed.pos);

            auto chunk_it = chunks.find(completed.pos);
            if (chunk_it == chunks.end()) {
                continue;
            }

            Chunk& chunk = chunk_it->second;
            if (chunk.mesh_revision != completed.revision || chunk.lod != completed.lod) {
                continue;
            }

            MeshData mesh_data = std::move(completed.mesh_data);
            bool empty_chunk = mesh_data.vertices.empty() || mesh_data.indices.empty();
            if (chunk.object) {
                if (chunk.in_scene) {
                    scene.remove_object_from_scene(chunk.object.get());
                    chunk.in_scene = false;
                }
            }
            if (chunk.mesh) {
                old_meshes.push_back(std::move(chunk.mesh));
            }

            if (empty_chunk) {
                if (chunk.object) {
                    chunk.object->mesh = nullptr;
                }
                chunk.in_scene = false;
                chunk.dirty = false;
                continue;
            }

            chunk.mesh = get_or_create_chunk_mesh(std::move(mesh_data));
            if (!chunk.object) {
                chunk.object = std::make_unique<Object>(
                    chunk.mesh.get(),
                    atlas_material.get(),
                    glm::vec3(completed.pos.x * CHUNK_SIZE_X, completed.pos.y * CHUNK_SIZE_Y, completed.pos.z * CHUNK_SIZE_Z),
                    glm::vec3(0.0f, 0.0f, 0.0f)
                );
            } else {
                chunk.object->mesh = chunk.mesh.get();
            }
            scene.add_object_to_scene(chunk.object.get());
            chunk.in_scene = true;
            chunk.dirty = false;
        }
    }

    // Update dirty chunks and LOD
    if (camera_chunk_changed || mesh_updates_needed) {
        for (auto& [pos, chunk] : chunks) {
            const ChunkLOD desired_lod = lod_for_chunk_distance(
                pos.x - camera_chunk_x,
                pos.y - camera_chunk_y,
                pos.z - camera_chunk_z
            );
            if (chunk.lod != desired_lod) {
                chunk.lod = desired_lod;
                chunk.dirty = true;
            }
            if (!chunk.dirty)
                continue;

            std::lock_guard lock(mesh_update_mutex);
            if (pending_mesh_updates.contains(pos)) {
                continue;
            }
            pending_mesh_updates.insert(pos);
            mesh_update_queue.push({pos, chunk.lod, chunk.mesh_revision, chunk.copy_blocks()});
            mesh_update_condition.notify_one();
        }
        mesh_updates_needed = false;
    }

    if (camera_chunk_changed) {
        std::lock_guard lock(terrain_columns_mutex);
        for (auto it = terrain_columns.begin(); it != terrain_columns.end();) {
            if (std::abs(it->first.x - camera_chunk_x) > RENDER_DISTANCE ||
                std::abs(it->first.z - camera_chunk_z) > RENDER_DISTANCE) {
                it = terrain_columns.erase(it);
            } else {
                ++it;
            }
        }
    }

    // All new meshes have now been loaded.
    // Now the old Mesh objects can safely be destroyed.
    std::vector<Mesh> meshes_to_destroy;
    for (const std::shared_ptr<Mesh>& mesh : old_meshes) {
        if (mesh.use_count() != 1) {
            continue;
        }

        const std::size_t hash = hash_mesh_data(mesh->data);
        auto cache_entry = chunk_mesh_cache.find(hash);
        if (cache_entry != chunk_mesh_cache.end()) {
            auto& candidates = cache_entry->second;
            candidates.erase(std::remove_if(candidates.begin(), candidates.end(), [&mesh](const std::weak_ptr<Mesh>& candidate) {
                const std::shared_ptr<Mesh> cached_mesh = candidate.lock();
                return !cached_mesh || cached_mesh.get() == mesh.get();
            }), candidates.end());
            if (candidates.empty()) {
                chunk_mesh_cache.erase(cache_entry);
            }
        }

        meshes_to_destroy.push_back(std::move(*mesh));
    }
    renderer.destroy_meshes(std::move(meshes_to_destroy));


    // Frustum culling

    // Approximate the chunk with a bounding sphere.
    const float half_x = CHUNK_SIZE_X * 0.5f;
    const float half_y = CHUNK_SIZE_Y * 0.5f;
    const float half_z = CHUNK_SIZE_Z * 0.5f;
    const float chunk_radius = std::sqrt(half_x * half_x + half_y * half_y + half_z * half_z);

    auto neighbor_face_is_solid = [this](ChunkPos neighbor_pos, ChunkFace face) {
        const auto neighbor = chunks.find(neighbor_pos);
        return neighbor != chunks.end() && neighbor->second.has_fully_solid_face(face);
    };

    for (const auto& [pos, chunk] : chunks) {
        if (!chunk.object) {
            continue;
        }
        if (camera_chunk_changed) {
            continue; // Deactivated this logic, since it only affects underground chunks (which are most of the time, really cheap (greedy meshing))
            // And because it caused huge lag spikes when crossing chunk boundaries

            const bool is_camera_chunk = pos.x == camera_chunk_x &&
                pos.y == camera_chunk_y && pos.z == camera_chunk_z;
            const bool fully_surrounded = !is_camera_chunk &&
                neighbor_face_is_solid({pos.x - 1, pos.y, pos.z}, ChunkFace::PosX) &&
                neighbor_face_is_solid({pos.x + 1, pos.y, pos.z}, ChunkFace::NegX) &&
                neighbor_face_is_solid({pos.x, pos.y - 1, pos.z}, ChunkFace::PosY) &&
                neighbor_face_is_solid({pos.x, pos.y + 1, pos.z}, ChunkFace::NegY) &&
                neighbor_face_is_solid({pos.x, pos.y, pos.z - 1}, ChunkFace::PosZ) &&
                neighbor_face_is_solid({pos.x, pos.y, pos.z + 1}, ChunkFace::NegZ);
            if (fully_surrounded) {
                chunk.object->visible = false;
                continue;
            }
        }

        glm::vec3 chunk_center((pos.x + 0.5f) * CHUNK_SIZE_X, (pos.y + 0.5f) * CHUNK_SIZE_Y, (pos.z + 0.5f) * CHUNK_SIZE_Z);

        glm::vec3 to_chunk = chunk_center - scene.cam_pos;
        // Camera is inside/very close to the chunk.
        if (glm::dot(to_chunk, to_chunk) <= chunk_radius * chunk_radius) {
            chunk.object->visible = true;
            continue;
        }

        chunk.object->visible = sphere_in_frustum(scene.frustum, chunk_center, chunk_radius);
    }
    if (camera_chunk_changed) {
        prefetch_world_data_tiles(camera_chunk_x, camera_chunk_z);
    }
}

void World::prefetch_world_data_tiles(int camera_chunk_x, int camera_chunk_z) {
    bool added_elevation_tiles = false;
    bool added_world_cover_tiles = false;
    // Fetch both datasets for every tile within the render distance of the camera.
    for (int dx = -RENDER_DISTANCE; dx <= RENDER_DISTANCE; ++dx) {
        for (int dz = -RENDER_DISTANCE; dz <= RENDER_DISTANCE; ++dz) {
            int chunk_x = camera_chunk_x + dx;
            int chunk_z = camera_chunk_z + dz;
            const GeoCoordinate geo = world_to_geo(chunk_x * CHUNK_SIZE_X, chunk_z * CHUNK_SIZE_Z);
            const ElevationTileCoordinate elevation_tile = geo_to_elevation_tile(geo, ELEVATION_ZOOM);
            const WorldCoverTileCoordinate world_cover_tile{elevation_tile.x, elevation_tile.y};
            {
                std::lock_guard lock(terrain_cache_mutex);
                 // If not already downloaded
                if (!elevation_tiles.contains(elevation_tile) &&
                    requested_elevation_tiles.insert(elevation_tile).second) {
                    elevation_tile_queue.push(elevation_tile);
                    added_elevation_tiles = true;
                }
                if (!world_cover_tiles.contains(world_cover_tile) &&
                    requested_world_cover_tiles.insert(world_cover_tile).second) {
                    world_cover_tile_queue.push(world_cover_tile);
                    added_world_cover_tiles = true;
                }
            }
        }
    }
    if (added_elevation_tiles) {
        elevation_tile_condition.notify_one();
    }
    if (added_world_cover_tiles) {
        world_cover_tile_condition.notify_one();
    }
}

void World::setup() {
    
    std::cout << "Loading resources...\n";
    player_mesh = std::make_unique<Mesh>(
        renderer.load_mesh(generate_player_mesh())
    );

    atlas_texture = std::make_unique<Texture>(
        renderer.load_texture("assets/blocks.ktx")
    );
    std::cout << "Loading shader...\n";
    shader = std::make_unique<Shader>(
        renderer.load_shader("assets/shader.slang")
    );

    std::cout << "Creating material...\n";

    atlas_material = std::make_unique<Material>(
        atlas_texture.get(),
        shader.get()
    );

    std::cout << "Configuring scene..\n";
    scene.cam_pos = glm::vec3(18.0f, 1250.0f, 42.0f);
    scene.light_pos = glm::vec3(-80.0f, 140.0f, 40.0f);
    scene.clear_color = glm::vec4(0.10f, 0.20f, 0.32f, 1.0f);
    scene.far_plane = static_cast<float>((RENDER_DISTANCE + 2) * 2 * CHUNK_SIZE_X);

    update_chunks();
}

void World::update(float delta_time) {
    update_chunks();
    const ElevationTileCoordinate camera_tile = geo_to_elevation_tile(
        world_to_geo(static_cast<int>(scene.cam_pos.x), static_cast<int>(scene.cam_pos.z)),
        ELEVATION_ZOOM
    );
    std::vector<ElevationTileCoordinate> tiles_to_remove;
    std::lock_guard lock(terrain_cache_mutex);
    for (const auto& [coord, tile] : elevation_tiles) {
        const int dx = coord.x - camera_tile.x;
        const int dz = coord.y - camera_tile.y;
        if (std::abs(dx) > ELEVATION_TILE_CACHE_DISTANCE || std::abs(dz) > ELEVATION_TILE_CACHE_DISTANCE) {
            tiles_to_remove.push_back(coord);
        }
    }

    for (const ElevationTileCoordinate& coord : tiles_to_remove) {
        elevation_tiles.erase(coord);
    }

    std::vector<WorldCoverTileCoordinate> world_cover_tiles_to_remove;
    for (const auto& [coord, tile] : world_cover_tiles) {
        const int dx = coord.x - camera_tile.x;
        const int dy = coord.y - camera_tile.y;
        if (std::abs(dx) > ELEVATION_TILE_CACHE_DISTANCE || std::abs(dy) > ELEVATION_TILE_CACHE_DISTANCE) {
            world_cover_tiles_to_remove.push_back(coord);
        }
    }
    for (const WorldCoverTileCoordinate& coord : world_cover_tiles_to_remove) {
        world_cover_tiles.erase(coord);
    }
}

Scene& World::get_scene() {
    return scene;
}

BlockType World::get_block(int x, int y, int z) {
    const int chunk_x = static_cast<int>(std::floor(static_cast<float>(x) / CHUNK_SIZE_X));
    const int chunk_y = static_cast<int>(std::floor(static_cast<float>(y) / CHUNK_SIZE_Y));
    const int chunk_z = static_cast<int>(std::floor(static_cast<float>(z) / CHUNK_SIZE_Z));

    const int block_x = x - chunk_x * CHUNK_SIZE_X;
    const int block_y = y - chunk_y * CHUNK_SIZE_Y;
    const int block_z = z - chunk_z * CHUNK_SIZE_Z;

    const ChunkPos pos {chunk_x, chunk_y, chunk_z};

    // Due to multithreading chunk may not exist yet, so we return air if it doesn't exist
    if (!chunks.contains(pos)) {
        return BlockType::Air;
    }
    Chunk& chunk = chunks.at(pos);
    return chunk.get_block(block_x, block_y, block_z);
}

void World::set_block(int x, int y, int z, BlockType block) {
    const int chunk_x = static_cast<int>(std::floor(
        static_cast<float>(x) / CHUNK_SIZE_X
    ));
    const int chunk_y = static_cast<int>(std::floor(
        static_cast<float>(y) / CHUNK_SIZE_Y
    ));
    const int chunk_z = static_cast<int>(std::floor(
        static_cast<float>(z) / CHUNK_SIZE_Z
    ));

    const int block_x = x - chunk_x * CHUNK_SIZE_X;
    const int block_y = y - chunk_y * CHUNK_SIZE_Y;
    const int block_z = z - chunk_z * CHUNK_SIZE_Z;

    const ChunkPos pos {chunk_x, chunk_y, chunk_z};

    if (!chunks.contains(pos)) {
        auto& pending_edits = pending_block_edits[pos]; // get existing PendingBlockEdits for that chunk
        // Check if tthere already is an existing PendingBlockEdit for that position
        auto existing = std::find_if(pending_edits.begin(), pending_edits.end(),
            [block_x, block_y, block_z](const PendingBlockEdit& edit) {
                return edit.x == block_x && edit.y == block_y && edit.z == block_z;
            });
        if (existing != pending_edits.end()) {
            existing->block = block; // if yes replace it
        } else {
            pending_edits.push_back({block_x, block_y, block_z, block}); // if no add a new one
        }
        return;
    }

    Chunk& chunk = chunks.at(pos);
    chunk.set_block(block_x, block_y, block_z, block);
    mesh_updates_needed = true;

    auto mark_neighbor_dirty = [this](ChunkPos neighbor_pos) {
        if (auto neighbor = chunks.find(neighbor_pos); neighbor != chunks.end()) {
            neighbor->second.dirty = true;
            mesh_updates_needed = true;
        }
    };

    if (block_x == 0) {
        mark_neighbor_dirty({chunk_x - 1, chunk_y, chunk_z});
    }
    if (block_x == CHUNK_SIZE_X - 1) {
        mark_neighbor_dirty({chunk_x + 1, chunk_y, chunk_z});
    }
    if (block_y == 0) {
        mark_neighbor_dirty({chunk_x, chunk_y - 1, chunk_z});
    }
    if (block_y == CHUNK_SIZE_Y - 1) {
        mark_neighbor_dirty({chunk_x, chunk_y + 1, chunk_z});
    }
    if (block_z == 0) {
        mark_neighbor_dirty({chunk_x, chunk_y, chunk_z - 1});
    }
    if (block_z == CHUNK_SIZE_Z - 1) {
        mark_neighbor_dirty({chunk_x, chunk_y, chunk_z + 1});
    }
}

glm::vec3 correct_player_object_position(glm::vec3 position) {
    position.y -= 2 * player_height;
    position.x -= 2 * player_half_width;
    
    return position;
}

void World::add_player_object(uint32_t player_id, glm::vec3 position) {
    position = correct_player_object_position(position);
    // Create a new player object and add it to the scene
    auto player_object = std::make_unique<Object>(
        player_mesh.get(),
        atlas_material.get(),
        position,
        glm::vec3(0.0f, 0.0f, 0.0f)
    );
    scene.add_object_to_scene(player_object.get());
    player_objects.push_back({player_id, std::move(player_object)});
}

void World::update_player_object(uint32_t player_id, glm::vec3 position) {
    position = correct_player_object_position(position);
    // Find the player object with the given ID and update its position
    for (auto& player : player_objects) {
        if (player.player_id == player_id) {
            player.object->position = position;
            return;
        }
    }
}
void World::remove_player_object(uint32_t player_id) {
    // Find the player object with the given ID and remove it from the scene
    for (auto it = player_objects.begin(); it != player_objects.end(); ++it) {
        if (it->player_id == player_id) {
            scene.remove_object_from_scene(it->object.get());
            player_objects.erase(it);
            return;
        }
    }
}


MeshData generate_player_mesh() {
    MeshData mesh_data;

    BlockTexture top_block = get_block_texture(BlockType::Grass);
    BlockTexture bottom_block = get_block_texture(BlockType::Dirt);

    const AtlasTile bottom_side = bottom_block.side;
    const AtlasTile bottom_top  = bottom_block.top;
    const AtlasTile bottom_bottom = bottom_block.bottom;

    const AtlasTile top_side = top_block.side;
    const AtlasTile top_top  = top_block.top;
    const AtlasTile top_bottom = top_block.bottom;

    auto add_face_quad = [&](const glm::uvec3& v0, const glm::uvec3& v1, const glm::uvec3& v2, const glm::uvec3& v3,
                             PackedNormal normal, AtlasTile tile) {
        
        const uint32_t start = static_cast<uint32_t>(mesh_data.vertices.size());
        const uint32_t packed_normal = static_cast<uint32_t>(normal);
        const uint32_t packed_tile = pack_atlas_tile(tile.x, tile.y);

        mesh_data.vertices.push_back({pack_pos(v0.x, v0.y, v0.z), packed_normal, pack_uv(0, 0), packed_tile});
        mesh_data.vertices.push_back({pack_pos(v1.x, v1.y, v1.z), packed_normal, pack_uv(1, 0), packed_tile});
        mesh_data.vertices.push_back({pack_pos(v2.x, v2.y, v2.z), packed_normal, pack_uv(1, 1), packed_tile});
        mesh_data.vertices.push_back({pack_pos(v3.x, v3.y, v3.z), packed_normal, pack_uv(0, 1), packed_tile});

        mesh_data.indices.push_back(start + 0);
        mesh_data.indices.push_back(start + 1);
        mesh_data.indices.push_back(start + 2);

        mesh_data.indices.push_back(start + 2);
        mesh_data.indices.push_back(start + 3);
        mesh_data.indices.push_back(start + 0);
    };

    auto add_cube = [&](uint32_t y0, AtlasTile side, AtlasTile top, AtlasTile bottom, bool include_bottom) {
        const uint32_t x0 = 0;
        const uint32_t x1 = 1;
        const uint32_t z0 = 0;
        const uint32_t z1 = 1;
        const uint32_t y1 = y0 + 1;

        // -X
        add_face_quad({x0, y0, z1}, {x0, y0, z0},
            {x0, y1, z0}, {x0, y1, z1},
            PackedNormal::NegX, side);

        // +X
        add_face_quad({x1, y0, z0}, {x1, y0, z1},
            {x1, y1, z1}, {x1, y1, z0},
            PackedNormal::PosX, side);

        // -Z
        add_face_quad({x1, y0, z0}, {x0, y0, z0},
            {x0, y1, z0}, {x1, y1, z0},
            PackedNormal::NegZ, side);

        // +Z
        add_face_quad({x0, y0, z1}, {x1, y0, z1},
            {x1, y1, z1}, {x0, y1, z1},
            PackedNormal::PosZ, side);

        // Bottom
        // Don't generate this for the top cube because it touches the top face of the bottom cube.
        if (include_bottom) {
            add_face_quad({x0, y0, z0}, {x1, y0, z0},
                {x1, y0, z1}, {x0, y0, z1},
                PackedNormal::NegY, bottom);
        }

        // Top
        add_face_quad({x0, y1, z1}, {x1, y1, z1},
            {x1, y1, z0}, {x0, y1, z0},
            PackedNormal::PosY, top);
    };

    add_cube(0, bottom_side, bottom_top, bottom_bottom, true);
    add_cube(1, top_side, top_top, top_bottom, false); // no internal bottom face

    return mesh_data;
}