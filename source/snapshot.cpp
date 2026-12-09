#include "snapshot.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <jpeglib.h>
#include <sys/stat.h>

namespace snapshot {

namespace {

inline uint8_t clampByte(int v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return static_cast<uint8_t>(v);
}

std::string sanitizeFilename(const std::string& name) {
    std::string out;
    out.reserve(name.size());
    for (unsigned char c : name) {
        if (std::isalnum(c)) out.push_back(static_cast<char>(c));
        else if (c == ' ' || c == '-' || c == '_') out.push_back('_');
        if (out.size() >= 24) break;
    }
    return out.empty() ? "cam" : out;
}

} // namespace

bool saveYuv420pAsJpeg(int width,
                       int height,
                       const std::vector<uint8_t>& yBuf,
                       const std::vector<uint8_t>& uBuf,
                       const std::vector<uint8_t>& vBuf,
                       const std::string& cameraName,
                       std::string& outPath) {
    if (width < 16 || height < 16 || (width & 1) || (height & 1)) return false;
    const std::size_t needY = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    const int uvW = width / 2;
    const std::size_t needUV = static_cast<std::size_t>(uvW) * static_cast<std::size_t>(height / 2);
    if (yBuf.size() < needY || uBuf.size() < needUV || vBuf.size() < needUV) return false;

    mkdir("sdmc:/switch", 0777);
    mkdir("sdmc:/switch/fns-dvr", 0777);
    mkdir(kSnapshotDir, 0777);

    std::time_t now = std::time(nullptr);
    std::tm t{};
    localtime_r(&now, &t);

    char filename[192];
    std::snprintf(filename, sizeof(filename), "%s/FNS_%04d%02d%02d_%02d%02d%02d_%s.jpg",
                  kSnapshotDir,
                  t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
                  t.tm_hour, t.tm_min, t.tm_sec,
                  sanitizeFilename(cameraName).c_str());

    FILE* fp = std::fopen(filename, "wb");
    if (!fp) return false;

    jpeg_compress_struct cinfo{};
    jpeg_error_mgr jerr{};
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);
    jpeg_stdio_dest(&cinfo, fp);

    cinfo.image_width = static_cast<JDIMENSION>(width);
    cinfo.image_height = static_cast<JDIMENSION>(height);
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;

    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, 90, TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    std::vector<uint8_t> rowRgb(static_cast<std::size_t>(width) * 3);
    JSAMPROW rowPtr[1] = {rowRgb.data()};

    for (int y = 0; y < height; ++y) {
        const uint8_t* yRow = yBuf.data() + static_cast<std::size_t>(y) * width;
        const uint8_t* uRow = uBuf.data() + static_cast<std::size_t>(y / 2) * uvW;
        const uint8_t* vRow = vBuf.data() + static_cast<std::size_t>(y / 2) * uvW;

        for (int x = 0; x < width; ++x) {
            int Y = static_cast<int>(yRow[x]) - 16;
            int U = static_cast<int>(uRow[x / 2]) - 128;
            int V = static_cast<int>(vRow[x / 2]) - 128;

            int c = 298 * Y + 128;
            rowRgb[static_cast<std::size_t>(x) * 3 + 0] = clampByte((c + 409 * V) >> 8);
            rowRgb[static_cast<std::size_t>(x) * 3 + 1] = clampByte((c - 100 * U - 208 * V) >> 8);
            rowRgb[static_cast<std::size_t>(x) * 3 + 2] = clampByte((c + 516 * U) >> 8);
        }
        jpeg_write_scanlines(&cinfo, rowPtr, 1);
    }

    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    std::fclose(fp);

    outPath = filename;
    return true;
}

} // namespace snapshot
