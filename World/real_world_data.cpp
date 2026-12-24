#include "real_world_data.h"

#define STB_IMAGE_IMPLEMENTATION
#include <stb_image/stb_image.h>
#include <tiffio.h>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace {
struct TiffMemoryFile {
    const std::vector<uint8_t>& header;
    std::vector<uint8_t> data_range;
    toff_t range_offset = 0;
    toff_t file_size = 0;
    toff_t position = 0;
};

tmsize_t tiff_read(thandle_t handle, void* buffer, tmsize_t size) {
    auto& file = *static_cast<TiffMemoryFile*>(handle);
    const uint8_t* source = nullptr;
    toff_t available = 0;
    if (file.position < file.header.size()) {
        source = file.header.data() + file.position;
        available = file.header.size() - file.position;
    } else if (file.position >= file.range_offset &&
               file.position - file.range_offset < file.data_range.size()) {
        const toff_t range_position = file.position - file.range_offset;
        source = file.data_range.data() + range_position;
        available = file.data_range.size() - range_position;
    } else {
        return 0;
    }

    const tmsize_t count = static_cast<tmsize_t>(std::min(static_cast<toff_t>(size), available));
    std::memcpy(buffer, source, static_cast<size_t>(count));
    file.position += static_cast<toff_t>(count);
    return count;
}

tmsize_t tiff_write(thandle_t, void*, tmsize_t) {
    return 0;
}

toff_t tiff_seek(thandle_t handle, toff_t offset, int whence) {
    auto& file = *static_cast<TiffMemoryFile*>(handle);
    const toff_t size = file.file_size;
    toff_t position = file.position;
    if (whence == SEEK_SET) {
        position = offset;
    } else if (whence == SEEK_CUR) {
        position += offset;
    } else if (whence == SEEK_END) {
        position = size + offset;
    } else {
        return static_cast<toff_t>(-1);
    }

    if (position > size) {
        return static_cast<toff_t>(-1);
    }
    file.position = position;
    return position;
}

int tiff_close(thandle_t) {
    return 0;
}

toff_t tiff_size(thandle_t handle) {
    return static_cast<TiffMemoryFile*>(handle)->file_size;
}

int tiff_map(thandle_t, void**, toff_t*) {
    return 0;
}

void tiff_unmap(thandle_t, void*, toff_t) {}

size_t read_content_range(char* contents, size_t size, size_t nmemb, void* userp) {
    const size_t total = size * nmemb;
    std::string line(contents, total);
    std::transform(line.begin(), line.end(), line.begin(), [](unsigned char character) {
        return static_cast<char>(std::tolower(character));
    });
    const size_t slash = line.find('/');
    if (line.rfind("content-range:", 0) == 0 && slash != std::string::npos) {
        try {
            *static_cast<uint64_t*>(userp) = std::stoull(line.substr(slash + 1));
        } catch (...) {
            return 0;
        }
    }
    return total;
}

double tile_y_to_latitude(double tile_y, int zoom) {
    const double n = static_cast<double>(1 << zoom);
    return std::atan(std::sinh(PI * (1.0 - 2.0 * tile_y / n))) * 180.0 / PI;
}
}

ElevationTileFetcher::ElevationTileFetcher() {
    curl = curl_easy_init();

    if (!curl)
        throw std::runtime_error("curl_easy_init failed");
}

ElevationTileFetcher::~ElevationTileFetcher() {
    curl_easy_cleanup(curl);
}

size_t ElevationTileFetcher::write_callback(void* contents, size_t size, size_t nmemb, void* userp) {
    auto* buffer = static_cast<std::vector<uint8_t>*>(userp);
    const size_t total = size * nmemb;

    const auto* bytes = static_cast<const uint8_t*>(contents);
    buffer->insert( buffer->end(), bytes, bytes + total);

    return total;
}

WorldCoverFetcher::WorldCoverFetcher() {
    curl = curl_easy_init();
    if (!curl) {
        throw std::runtime_error("curl_easy_init failed");
    }
}

WorldCoverFetcher::~WorldCoverFetcher() {
    curl_easy_cleanup(curl);
}

ElevationTile ElevationTileFetcher::elevation_tile_fetch(int zoom, int tile_x, int tile_y) {
    std::vector<uint8_t> png_data;
    const std::string url =
        "https://s3.amazonaws.com/"
        "elevation-tiles-prod/terrarium/" +
        std::to_string(zoom) + "/" +
        std::to_string(tile_x) + "/" +
        std::to_string(tile_y) + ".png";

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &png_data);

    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Voxel-Earth/0.0");
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);

    CURLcode result = curl_easy_perform(curl);
    long response_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);

    if (result != CURLE_OK) {
        throw std::runtime_error(curl_easy_strerror(result));
    }

    if (response_code != 200) {
        throw std::runtime_error("HTTP error " + std::to_string(response_code));
    }

    // Decode PNG
    int width;
    int height;
    int channels;

    unsigned char* pixels = stbi_load_from_memory(
        png_data.data(),
        static_cast<int>(png_data.size()),
        &width,
        &height,
        &channels,
        3
    );

    if (!pixels) {
        throw std::runtime_error("Failed to decode elevation PNG");
    }

    if (width != 256 || height != 256) {
        stbi_image_free(pixels);

        throw std::runtime_error("Elevation tile isn't 256x256");
    }

    ElevationTile tile;
    for (int y = 0; y < 256; ++y) {
        for (int x = 0; x < 256; ++x) {
            const int index = (y * 256 + x) * 3;

            const int r = pixels[index + 0];
            const int g = pixels[index + 1];
            const int b = pixels[index + 2];

            // Mapzen Terrarium format.
            const float elevation = r * 256.0f + g + b / 256.0f - 32768.0f;
            tile.height[y * 256 + x] = elevation;
        }
    }

    stbi_image_free(pixels);
    return tile;
}

GeoCoordinate world_to_geo(int x, int z) {
    const double east_meters = x * METERS_PER_WORLD_BLOCK;
    const double north_meters = -z * METERS_PER_WORLD_BLOCK;
    constexpr double earth_radius = 6378137.0;

    const double latitude = WORLD_ORIGIN_LAT + north_meters / earth_radius * 180.0 / PI;
    const double longitude = WORLD_ORIGIN_LON + east_meters / (earth_radius * std::cos(WORLD_ORIGIN_LAT * PI / 180.0)) * 180.0 / PI;

    return { latitude, longitude };
}

ElevationTileCoordinate geo_to_elevation_tile(GeoCoordinate coord, int zoom) {
    const double latitude = std::clamp(coord.latitude, -85.05112878, 85.05112878);
    const int n = 1 << zoom;

    const double world_x = (coord.longitude + 180.0) / 360.0 * n;
    const double wrapped_x = std::fmod(world_x, static_cast<double>(n));
    const double x = wrapped_x < 0.0 ? wrapped_x + n : wrapped_x;
    const double lat_rad = latitude * PI / 180.0;
    const double y = (1.0 - std::asinh(std::tan(lat_rad)) / PI) / 2.0 * n;

    return { static_cast<int>(std::floor(x)), static_cast<int>(std::floor(y)) };
}

ElevationTileCoordinate geo_to_elevation_tile_pixel(GeoCoordinate coord, int zoom) {
    const double latitude = std::clamp(coord.latitude, -85.05112878, 85.05112878);
    const int n = 1 << zoom;

    const double world_x = (coord.longitude + 180.0) / 360.0 * n;
    const double wrapped_x = std::fmod(world_x, static_cast<double>(n));
    const double x = wrapped_x < 0.0 ? wrapped_x + n : wrapped_x;
    const double lat_rad = latitude * PI / 180.0;
    const double y = (1.0 - std::asinh(std::tan(lat_rad)) / PI) / 2.0 * n;

    const int tile_x = static_cast<int>(std::floor(x));
    const int tile_y = static_cast<int>(std::floor(y));
    const int pixel_x = std::clamp(static_cast<int>((x - tile_x) * ElevationTile::SIZE), 0, ElevationTile::SIZE - 1);
    const int pixel_y = std::clamp(static_cast<int>((y - tile_y) * ElevationTile::SIZE), 0, ElevationTile::SIZE - 1);
    return { pixel_x, pixel_y };
}

// The dataset uses 3° * 3° tiles (lower left corner)
int world_cover_tile_lat(double latitude) {
    return static_cast<int>(std::floor(latitude / 3.0) * 3.0);
}

int world_cover_tile_lon(double longitude) {
    return static_cast<int>(std::floor(longitude / 3.0) * 3.0);
}

static std::string latitude_prefix(int lat) {
    return lat >= 0 ? "N" : "S";
}

static std::string longitude_prefix(int lon) {
    return lon >= 0 ? "E" : "W";
}

std::string make_world_cover_tile_name(int tile_lat, int tile_lon) {
    std::string name;


    name.append(latitude_prefix(tile_lat)); // append the latitude
    name.append(std::to_string(std::abs(tile_lat))); // absolute value, since sign is in the prefix

    name.append(longitude_prefix(tile_lon));
    int abs_tile_lon = std::abs(tile_lon);
    
    if (abs_tile_lon < 100) { // if longitude only has two digits
        name.append("0"); //  make the third a 0
    }
    name.append(std::to_string(std::abs(tile_lon))); // absolute value, since sign is in the prefix
   

    return name;
}

size_t WorldCoverFetcher::write_callback(void* contents, size_t size, size_t nmemb, void* userp) {
    auto* buffer = static_cast<std::vector<uint8_t>*>(userp);
    // counts
    const size_t total = size * nmemb;
    const auto* bytes = static_cast<const uint8_t*>(contents);
    
    buffer->insert(buffer->end(), bytes, bytes + total); // actual write
    return total;
}

// See https://esa-worldcover.s3.eu-central-1.amazonaws.com/v100/2020/docs/WorldCover_PUM_V1.0.pdf#%5B%7B%22num%22%3A33%2C%22gen%22%3A0%7D%2C%7B%22name%22%3A%22XYZ%22%7D%2C70%2C770%2C0%5D
// at 3.1 (page 11)
WorldCoverTile WorldCoverFetcher::world_cover_tile_fetch(int zoom, int tile_x, int tile_y) {
    const double tiles_per_axis = static_cast<double>(1 << zoom);
    const double west = static_cast<double>(tile_x) / tiles_per_axis * 360.0 - 180.0;
    const double east = static_cast<double>(tile_x + 1) / tiles_per_axis * 360.0 - 180.0;
    const double north = tile_y_to_latitude(tile_y, zoom);
    const double south = tile_y_to_latitude(tile_y + 1.0, zoom);
    const int tile_lat = world_cover_tile_lat((north + south) * 0.5);
    const int tile_lon = world_cover_tile_lon((west + east) * 0.5);
    const std::string tile = make_world_cover_tile_name(tile_lat, tile_lon);

    const std::string filename =
        std::string("https://esa-worldcover.s3.eu-central-1.amazonaws.com/") +
        "v200/2021/map/" + // I guess needed to get the correct version; see Terrascope with Python example here: https://esa-worldcover.org/en/data-access
        "ESA_WorldCover_10m_2021_v200_" + // this is the 10 m resolution ESA WorldCover // we want the data from 2021 and version v200
        tile +
        "_Map.tif";

    constexpr toff_t HEADER_SIZE = 2 * 1024 * 1024;
    auto download_range = [this, &filename](toff_t start, toff_t end, uint64_t& file_size) {
        std::vector<uint8_t> bytes;
        const std::string range = std::to_string(start) + "-" + std::to_string(end);
        curl_easy_setopt(curl, CURLOPT_URL, filename.c_str());
        curl_easy_setopt(curl, CURLOPT_RANGE, range.c_str());
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &write_callback);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &bytes);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, &read_content_range);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &file_size);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "Voxel-Earth/0.0");
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);

        const CURLcode result = curl_easy_perform(curl);
        long response_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);
        curl_easy_setopt(curl, CURLOPT_RANGE, nullptr);
        if (result != CURLE_OK) {
            throw std::runtime_error(curl_easy_strerror(result));
        }
        if (response_code != 206) {
            throw std::runtime_error("HTTP range request returned " + std::to_string(response_code));
        }
        if (bytes.size() != end - start + 1) {
            throw std::runtime_error("Incomplete land cover range response");
        }
        return bytes;
    };

    if (cached_filename != filename) {
        uint64_t file_size = 0;
        cached_header = download_range(0, HEADER_SIZE - 1, file_size);
        if (file_size == 0 || cached_header.size() < HEADER_SIZE) {
            throw std::runtime_error("Invalid land cover GeoTIFF range metadata");
        }
        cached_filename = filename;
        cached_file_size = file_size;
    }

    TiffMemoryFile memory_file{cached_header, {}, 0, cached_file_size};
    std::unique_ptr<TIFF, decltype(&TIFFClose)> tiff(
        TIFFClientOpen(
            filename.c_str(), "r", &memory_file,
            &tiff_read, &tiff_write, &tiff_seek, &tiff_close, &tiff_size,
            &tiff_map, &tiff_unmap
        ),
        &TIFFClose
    );
    if (!tiff) {
        throw std::runtime_error("Failed to open downloaded land cover GeoTIFF");
    }

    uint32_t width = 0;
    uint32_t height = 0;
    uint16_t bits_per_sample = 0;
    uint16_t samples_per_pixel = 0;
    uint16_t sample_format = SAMPLEFORMAT_UINT;
    if (!TIFFGetField(tiff.get(), TIFFTAG_IMAGEWIDTH, &width) ||
        !TIFFGetField(tiff.get(), TIFFTAG_IMAGELENGTH, &height) ||
        !TIFFGetField(tiff.get(), TIFFTAG_BITSPERSAMPLE, &bits_per_sample) ||
        !TIFFGetField(tiff.get(), TIFFTAG_SAMPLESPERPIXEL, &samples_per_pixel) ||
        !TIFFGetFieldDefaulted(tiff.get(), TIFFTAG_SAMPLEFORMAT, &sample_format) ||
        bits_per_sample != 8 || samples_per_pixel != 1 || sample_format != SAMPLEFORMAT_UINT) {
        throw std::runtime_error("Unsupported land cover GeoTIFF format");
    }

    uint32_t tile_width = 0;
    uint32_t tile_height = 0;
    toff_t* tile_offsets = nullptr;
    toff_t* tile_byte_counts = nullptr;
    if (!TIFFGetField(tiff.get(), TIFFTAG_TILEWIDTH, &tile_width) ||
        !TIFFGetField(tiff.get(), TIFFTAG_TILELENGTH, &tile_height) ||
        !TIFFGetField(tiff.get(), TIFFTAG_TILEOFFSETS, &tile_offsets) ||
        !TIFFGetField(tiff.get(), TIFFTAG_TILEBYTECOUNTS, &tile_byte_counts)) {
        throw std::runtime_error("GeoTIFF tile index is unavailable");
    }

    const int source_x0 = std::clamp(static_cast<int>(std::floor((west - tile_lon) / 3.0 * width)), 0, static_cast<int>(width) - 1);
    const int source_x1 = std::clamp(static_cast<int>(std::ceil((east - tile_lon) / 3.0 * width)) - 1, source_x0, static_cast<int>(width) - 1);
    const int source_y0 = std::clamp(static_cast<int>(std::floor((tile_lat + 3.0 - north) / 3.0 * height)), 0, static_cast<int>(height) - 1);
    const int source_y1 = std::clamp(static_cast<int>(std::ceil((tile_lat + 3.0 - south) / 3.0 * height)) - 1, source_y0, static_cast<int>(height) - 1);

    toff_t range_start = cached_file_size;
    toff_t range_end = 0;
    for (uint32_t y = static_cast<uint32_t>(source_y0) / tile_height * tile_height;
         y <= static_cast<uint32_t>(source_y1); y += tile_height) {
        for (uint32_t x = static_cast<uint32_t>(source_x0) / tile_width * tile_width;
             x <= static_cast<uint32_t>(source_x1); x += tile_width) {
            const uint32_t index = TIFFComputeTile(tiff.get(), x, y, 0, 0);
            range_start = std::min(range_start, tile_offsets[index]);
            range_end = std::max(range_end, tile_offsets[index] + tile_byte_counts[index] - 1);
        }
    }

    uint64_t ignored_file_size = 0;
    memory_file.range_offset = range_start;
    memory_file.data_range = download_range(range_start, range_end, ignored_file_size);

    WorldCoverTile tile_data;
    tile_data.width = 256;
    tile_data.height = 256;
    tile_data.land_cover.resize(256 * 256, static_cast<uint8_t>(LandCover::NoData));
    std::unordered_map<uint32_t, std::vector<uint8_t>> decoded_tiles;
    for (int output_y = 0; output_y < 256; ++output_y) {
        const double latitude = tile_y_to_latitude(tile_y + (output_y + 0.5) / 256.0, zoom);
        for (int output_x = 0; output_x < 256; ++output_x) {
            const double longitude = (tile_x + (output_x + 0.5) / 256.0) / tiles_per_axis * 360.0 - 180.0;
            if (world_cover_tile_lat(latitude) != tile_lat || world_cover_tile_lon(longitude) != tile_lon) {
                continue;
            }

            const int source_x = std::clamp(static_cast<int>((longitude - tile_lon) / 3.0 * width), 0, static_cast<int>(width) - 1);
            const int source_y = std::clamp(static_cast<int>((tile_lat + 3.0 - latitude) / 3.0 * height), 0, static_cast<int>(height) - 1);
            const uint32_t block_x = static_cast<uint32_t>(source_x) / tile_width * tile_width;
            const uint32_t block_y = static_cast<uint32_t>(source_y) / tile_height * tile_height;
            const uint32_t index = TIFFComputeTile(tiff.get(), block_x, block_y, 0, 0);
            auto [block, inserted] = decoded_tiles.try_emplace(index);
            if (inserted) {
                block->second.resize(static_cast<size_t>(tile_width) * tile_height);
                if (TIFFReadTile(tiff.get(), block->second.data(), block_x, block_y, 0, 0) < 0) {
                    throw std::runtime_error("Failed to read cropped land cover data");
                }
            }
            const size_t source_index = static_cast<size_t>(source_y - static_cast<int>(block_y)) * tile_width +
                                        source_x - static_cast<int>(block_x);
            tile_data.land_cover[output_y * 256 + output_x] = block->second[source_index];
        }
    }

    std::cout << "Fetched land cover tile " << tile << " for elevation tile " << tile_x << ", " << tile_y
              << " (" << memory_file.data_range.size() << " bytes of raster data)" << std::endl;
    return tile_data;
}