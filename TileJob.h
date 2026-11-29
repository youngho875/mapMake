#pragma once
#include "RasterTiles.h"
#include <memory>
namespace mm
{
struct TileJobGroup
{
    std::string key;
    std::vector<Layer> inputs;
};
// Persistent job ownership and conservative change planning. All writes stay in Root().
class TileJob
{
  public:
    TileJob(const std::vector<TileJobGroup> &groups, const TileOptions &options, std::atomic_bool &cancel,
            const std::function<void(const std::string &)> &progress);
    ~TileJob();
    fs::path Root() const;
    fs::path Folder(const std::string &key, size_t index, const std::string &stem);
    fs::path Work(const std::string &key);
    void Finish(bool complete);
    void EnsureLayout(const fs::path &folder, const std::string &layout);
    static bool Reusable(const fs::path &path, int width = 256, int height = 256);
    static bool Empty(const fs::path &path);
    static void MarkEmpty(const fs::path &path);
    static void InvalidateAncestors(const fs::path &folder, int zoom, int64_t x, int64_t y, int minZoom);
    static bool VectorReady(const fs::path &folder);
    static void MarkVectorReady(const fs::path &folder);
    static void Replace(const fs::path &from, const fs::path &to);

  private:
    struct Impl;
    std::unique_ptr<Impl> p;
};
} // namespace mm
