#include "TilePyramid.h"
#include "TileJob.h"
#include <algorithm>
#include <cpl_string.h>
#include <gdal_priv.h>
#include <memory>
#include <stdexcept>
#include <vector>
namespace mm
{
namespace
{
using Dataset = std::unique_ptr<GDALDataset, decltype(&GDALClose)>;
int Continue(double, const char *, void *argument)
{
    return !static_cast<std::atomic_bool *>(argument)->load();
}
} // namespace
TileWarpProgress::TileWarpProgress(std::atomic_bool &cancel, std::string stage,
                                   std::function<void(const std::string &)> note,
                                   std::function<void(size_t, size_t, uint64_t, uint64_t)> numeric,
                                   size_t file, size_t files, uint64_t done, uint64_t total)
    : cancel_(cancel), stage_(std::move(stage)), note_(std::move(note)), numeric_(std::move(numeric)),
      file_(file), files_(files), done_(done), total_(total)
{
}
int TileWarpProgress::Callback(double fraction, const char *, void *context)
{
    auto &p = *static_cast<TileWarpProgress *>(context);
    if (p.cancel_)
        return 0;
    const auto now = std::chrono::steady_clock::now();
    if (now - p.last_ < std::chrono::milliseconds(200) && fraction < 1)
        return 1;
    p.last_ = now;
    try
    {
        fraction = std::clamp(fraction, 0., 1.);
        if (p.note_)
            p.note_(p.stage_ + " / warp " + std::to_string(int(fraction * 100)) + "%");
        if (p.numeric_)
            p.numeric_(p.file_, p.files_, p.done_ * 1000 + uint64_t(fraction * 1000), p.total_ * 1000);
    }
    catch (...)
    {
        return 0;
    }
    return 1;
}
GDALDataset *BuildParentTile(const std::filesystem::path &cache, int zoom, int64_t x, int64_t y,
                             std::atomic_bool &cancel)
{
    std::vector<unsigned char> rgba(256 * 256 * 4, 0);
    for (int cy = 0; cy < 2; ++cy)
        for (int cx = 0; cx < 2; ++cx)
        {
            if (cancel)
                return nullptr;
            const auto path = cache / std::to_string(zoom + 1) / std::to_string(x * 2 + cx) /
                              (std::to_string(y * 2 + cy) + ".png");
            if (!std::filesystem::exists(path))
                continue; // Child is wholly outside source coverage.
            Dataset child(static_cast<GDALDataset *>(GDALOpen(path.u8string().c_str(), GA_ReadOnly)),
                          GDALClose);
            if (!child || child->GetRasterXSize() != 256 || child->GetRasterYSize() != 256)
                throw std::runtime_error("Cannot read pyramid child: " + path.u8string());
            const int bands = child->GetRasterCount();
            if (bands < 1 || bands > 4)
                throw std::runtime_error("Invalid pyramid child band count");
            std::vector<unsigned char> pixels(256 * 256 * 4, 255);
            for (int channel = 0; channel < 4; ++channel)
            {
                int band = channel < 3 ? (bands <= 2 ? 1 : channel + 1)
                                       : (bands == 2   ? 2
                                          : bands == 4 ? 4
                                                       : 0);
                if (band &&
                    child->GetRasterBand(band)->RasterIO(GF_Read, 0, 0, 256, 256, pixels.data() + channel,
                                                         256, 256, GDT_Byte, 4, 256 * 4) != CE_None)
                    throw std::runtime_error("Cannot read pyramid pixels");
            }
            for (int row = 0; row < 128; ++row)
            {
                if (cancel)
                    return nullptr;
                for (int col = 0; col < 128; ++col)
                {
                    unsigned alpha = 0, colors[3] = {};
                    for (int dy = 0; dy < 2; ++dy)
                        for (int dx = 0; dx < 2; ++dx)
                        {
                            const auto pixel = &pixels[((row * 2 + dy) * 256 + col * 2 + dx) * 4];
                            alpha += pixel[3];
                            for (int c = 0; c < 3; ++c)
                                colors[c] += unsigned(pixel[c]) * pixel[3];
                        }
                    auto output = &rgba[((row + cy * 128) * 256 + col + cx * 128) * 4];
                    if (alpha)
                    {
                        // Average premultiplied colour: transparent pixels never add a black fringe.
                        for (int c = 0; c < 3; ++c)
                            output[c] = static_cast<unsigned char>((colors[c] + alpha / 2) / alpha);
                        output[3] = static_cast<unsigned char>(std::max(1u, (alpha + 2) / 4));
                    }
                }
            }
        }
    Dataset parent(GetGDALDriverManager()->GetDriverByName("MEM")->Create("", 256, 256, 4, GDT_Byte, nullptr),
                   GDALClose);
    if (!parent)
        throw std::runtime_error("Cannot allocate parent tile");
    for (int band = 1; band <= 4; ++band)
    {
        parent->GetRasterBand(band)->SetColorInterpretation(
            static_cast<GDALColorInterp>(GCI_RedBand + band - 1));
        if (parent->GetRasterBand(band)->RasterIO(GF_Write, 0, 0, 256, 256, rgba.data() + band - 1, 256, 256,
                                                  GDT_Byte, 4, 256 * 4) != CE_None)
            throw std::runtime_error("Cannot write parent pixels");
    }
    return parent.release();
}
void SavePyramidCache(GDALDataset *tile, const std::filesystem::path &path, std::atomic_bool &cancel)
{
    std::filesystem::create_directories(path.parent_path());
    auto partial = path;
    partial += ".partial";
    char *options[] = {const_cast<char *>("ZLEVEL=1"), nullptr};
    Dataset saved(GetGDALDriverManager()->GetDriverByName("PNG")->CreateCopy(
                      partial.u8string().c_str(), tile, FALSE, options, Continue, &cancel),
                  GDALClose);
    if (!saved || cancel)
    {
        saved.reset();
        std::error_code ignored;
        std::filesystem::remove(partial, ignored);
        if (cancel)
            return;
        throw std::runtime_error("Cannot save lossless pyramid cache");
    }
    saved.reset();
    TileJob::Replace(partial, path);
}
} // namespace mm
