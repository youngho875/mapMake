#pragma once
#include <filesystem>
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <chrono>
class GDALDataset;
namespace mm
{
class TileWarpProgress
{
  public:
    TileWarpProgress(std::atomic_bool &cancel, std::string stage,
                     std::function<void(const std::string &)> note,
                     std::function<void(size_t, size_t, uint64_t, uint64_t)> numeric, size_t file,
                     size_t files, uint64_t done, uint64_t total);
    static int Callback(double fraction, const char *, void *context);

  private:
    std::atomic_bool &cancel_;
    std::string stage_;
    std::function<void(const std::string &)> note_;
    std::function<void(size_t, size_t, uint64_t, uint64_t)> numeric_;
    size_t file_, files_;
    uint64_t done_, total_;
    std::chrono::steady_clock::time_point last_;
};
// Caller owns the returned MEM dataset and must GDALClose it.
GDALDataset *BuildParentTile(const std::filesystem::path &cache, int zoom, int64_t x, int64_t y,
                             std::atomic_bool &cancel);
void SavePyramidCache(GDALDataset *tile, const std::filesystem::path &path, std::atomic_bool &cancel);
} // namespace mm
