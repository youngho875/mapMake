#include "TileJob.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cpl_conv.h>
#include <cpl_minixml.h>
#include <fstream>
#include <gdal_alg.h>
#include <gdal_priv.h>
#include <gdalwarper.h>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <windows.h>
#include <tlhelp32.h>

namespace mm
{
namespace
{
constexpr double World = 20037508.342789244;
using Tree = std::unique_ptr<CPLXMLNode, decltype(&CPLDestroyXMLNode)>;
struct InputState
{
    std::string path, stamp, geometry;
    std::array<double, 4> bounds{};
    bool bounded = false;
};
struct GroupState
{
    std::string key, folder;
    std::map<std::string, InputState> inputs;
    bool full = false;
    std::vector<std::array<double, 4>> dirty;
};
std::string Key(const fs::path &path)
{
    return fs::absolute(path).lexically_normal().u8string();
}
std::string Hash(const std::string &value)
{
    uint64_t hash = 14695981039346656037ULL;
    for (unsigned char c : value)
    {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    std::ostringstream out;
    out << std::hex << hash;
    return out.str();
}
std::string FileStamp(const fs::path &path)
{
    std::error_code error;
    if (!fs::is_regular_file(path, error))
        return "missing";
    auto size = fs::file_size(path, error);
    if (error)
        throw std::runtime_error("Cannot stat source: " + path.u8string());
    auto time = fs::last_write_time(path, error);
    if (error)
        throw std::runtime_error("Cannot date source: " + path.u8string());
    return std::to_string(size) + ":" + std::to_string(time.time_since_epoch().count());
}
void CheckCancel(std::atomic_bool &cancel)
{
    if (cancel)
        throw std::runtime_error("Tile job cancelled");
}
void Attribute(CPLXMLNode *node, const char *key, const std::string &value)
{
    CPLSetXMLValue(node, (std::string("#") + key).c_str(), value.c_str());
}
std::string Value(CPLXMLNode *node, const char *key)
{
    return CPLGetXMLValue(node, key, "");
}
std::string SettingsSignature(const TileOptions &o)
{
    std::ostringstream s;
    s.imbue(std::locale::classic());
    s << std::setprecision(17);
    s << "tile-job-v1;" << o.minZoom << ';' << o.maxZoom << ';' << o.fallbackEpsg << ';' << o.jpeg << ';'
      << o.autoZoom << ';' << o.merge << ';' << o.elevation << ';' << o.terrainRgb << ';' << o.targetScale
      << ';' << o.maxTiles << ';' << GDALVersionInfo("RELEASE_NAME");
    return s.str();
}
InputState Inspect(const Layer &layer, const TileOptions &options, std::atomic_bool &cancel)
{
    CheckCancel(cancel);
    InputState state;
    state.path = Key(layer.local);
    const bool raster = layer.type == "RASTER";
    auto dataset = std::unique_ptr<GDALDataset, decltype(&GDALClose)>(
        static_cast<GDALDataset *>(GDALOpenEx(layer.local.u8string().c_str(),
                                              raster ? GDAL_OF_RASTER : GDAL_OF_VECTOR, nullptr, nullptr,
                                              nullptr)),
        GDALClose);
    if (!dataset)
        throw std::runtime_error("Cannot inspect source for resumable job: " + state.path);
    std::set<fs::path> dependencies{layer.local};
    char **files = dataset->GetFileList();
    for (int i = 0; files && files[i]; ++i)
        dependencies.insert(fs::u8path(files[i]));
    CSLDestroy(files);
    if (!raster)
        for (auto ext : {".shp", ".shx", ".dbf", ".prj", ".cpg", ".qix"})
        {
            auto path = layer.local;
            path.replace_extension(ext);
            dependencies.insert(path);
        }
    if (!layer.localStyleXml.empty())
        dependencies.insert(fs::u8path(layer.localStyleXml));
    if (!layer.sldFile.empty())
        dependencies.insert(fs::u8path(layer.sldFile));
    std::ostringstream stamp;
    stamp << layer.name << '|' << layer.rgb << '|' << layer.epsg << '|' << layer.displayName << '|'
          << layer.category << '|' << layer.family << '|' << layer.displayScale << '|' << layer.visible;
    for (const auto &file : dependencies)
    {
        CheckCancel(cancel);
        stamp << '\n' << Key(file) << '=' << FileStamp(file);
    }
    state.stamp = Hash(stamp.str());
    if (raster)
    {
        double geo[6];
        if (dataset->GetGeoTransform(geo) != CE_None)
            throw std::runtime_error("Missing georeferencing: " + state.path);
        std::ostringstream geometry;
        geometry.imbue(std::locale::classic());
        geometry << std::setprecision(17);
        geometry << dataset->GetRasterXSize() << ',' << dataset->GetRasterYSize() << ','
                 << dataset->GetRasterCount() << ',';
        for (double value : geo)
            geometry << value << ',';
        geometry << dataset->GetProjectionRef();
        bool byteOnly = true;
        for (int b = 1; b <= dataset->GetRasterCount(); ++b)
        {
            auto band = dataset->GetRasterBand(b);
            int present = 0;
            geometry << ',' << band->GetRasterDataType() << ',' << band->GetNoDataValue(&present) << ','
                     << present;
            geometry << ',' << band->GetScale(&present) << ',' << present;
            geometry << ',' << band->GetOffset(&present) << ',' << present << ',' << band->GetUnitType();
            byteOnly = byteOnly && band->GetRasterDataType() == GDT_Byte;
            if (auto table = band->GetColorTable())
                for (int i = 0; i < table->GetColorEntryCount(); ++i)
                {
                    const auto e = table->GetColorEntry(i);
                    geometry << ',' << e->c1 << ',' << e->c2 << ',' << e->c3 << ',' << e->c4;
                }
        }
        state.geometry = Hash(geometry.str());
        char **args = nullptr;
        args = CSLSetNameValue(args, "DST_SRS", "EPSG:3857");
        if (!dataset->GetSpatialRef() && options.fallbackEpsg > 0)
            args = CSLSetNameValue(args, "SRC_SRS", ("EPSG:" + std::to_string(options.fallbackEpsg)).c_str());
        void *transform = GDALCreateGenImgProjTransformer2(dataset.get(), nullptr, args);
        CSLDestroy(args);
        int width = 0, height = 0;
        if (transform)
        {
            state.bounded = GDALSuggestedWarpOutput2(dataset.get(), GDALGenImgProjTransform, transform, geo,
                                                     &width, &height, state.bounds.data(), 0) == CE_None;
            GDALDestroyGenImgProjTransformer(transform);
        }
        for (double value : state.bounds)
            if (!std::isfinite(value))
                state.bounded = false;
        if (!byteOnly && !options.terrainRgb)
            state.bounded = false;
    }
    return state;
}
bool Digits(const std::string &value)
{
    return !value.empty() && value.find_first_not_of("0123456789") == std::string::npos;
}
bool Inside(const fs::path &root, const fs::path &path)
{
    auto relative = path.lexically_relative(root);
    return !relative.empty() && !relative.is_absolute() && *relative.begin() != L"..";
}
void AtomicXml(CPLXMLNode *root, const fs::path &path)
{
    char *text = CPLSerializeXMLTree(root);
    if (!text)
        throw std::runtime_error("Cannot serialize tile job");
    std::unique_ptr<char, decltype(&CPLFree)> owner(text, CPLFree);
    auto temporary = path;
    temporary += L".tmp";
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    out << text;
    out.close();
    if (!out)
        throw std::runtime_error("Cannot save tile job: " + path.u8string());
    TileJob::Replace(temporary, path);
}
void RemoveTile(const fs::path &path)
{
    std::error_code error;
    fs::remove(path, error);
    if (error)
        throw std::runtime_error("Cannot invalidate tile: " + path.u8string());
    auto empty = path;
    empty += L".empty";
    fs::remove(empty, error);
    if (error)
        throw std::runtime_error("Cannot invalidate empty tile record");
}
std::string DirectoryDigest(const fs::path &folder)
{
    std::vector<fs::path> paths;
    if (!fs::exists(folder))
        return {};
    for (auto &entry : fs::recursive_directory_iterator(folder))
    {
        if (entry.is_symlink())
            throw std::runtime_error("Unexpected link in tile output");
        if (entry.is_regular_file() && entry.path().filename() != L".complete")
            paths.push_back(entry.path());
    }
    std::sort(paths.begin(), paths.end());
    uint64_t hash = 14695981039346656037ULL;
    for (const auto &path : paths)
    {
        for (unsigned char c : path.lexically_relative(folder).u8string())
        {
            hash ^= c;
            hash *= 1099511628211ULL;
        }
        std::ifstream in(path, std::ios::binary);
        char buffer[65536];
        while (in)
        {
            in.read(buffer, sizeof(buffer));
            for (std::streamsize i = 0; i < in.gcount(); ++i)
            {
                hash ^= (unsigned char)buffer[i];
                hash *= 1099511628211ULL;
            }
        }
        if (!in.eof())
            throw std::runtime_error("Cannot read tile for completion check");
    }
    return std::to_string(paths.size()) + ":" + std::to_string(hash);
}
} // namespace
struct TileJob::Impl
{
    fs::path root;
    HANDLE lock = INVALID_HANDLE_VALUE;
    std::string settings;
    bool invalidated = true, complete = false;
    std::vector<TileJobGroup> sources;
    TileOptions options;
    std::map<std::string, GroupState> groups;
    ~Impl()
    {
        if (lock != INVALID_HANDLE_VALUE)
            CloseHandle(lock);
    }
    void Save()
    {
        Tree document(CPLCreateXMLNode(nullptr, CXT_Element, "TileJob"), CPLDestroyXMLNode);
        auto top = document.get();
        Attribute(top, "version", "1");
        Attribute(top, "settings", settings);
        Attribute(top, "invalidated", invalidated ? "1" : "0");
        Attribute(top, "complete", complete ? "1" : "0");
        for (auto &entry : groups)
        {
            const auto &group = entry.second;
            auto node = CPLCreateXMLNode(top, CXT_Element, "Group");
            Attribute(node, "key", group.key);
            Attribute(node, "folder", group.folder);
            Attribute(node, "full", group.full ? "1" : "0");
            for (auto &source : group.inputs)
            {
                const auto &state = source.second;
                auto input = CPLCreateXMLNode(node, CXT_Element, "Input");
                Attribute(input, "path", state.path);
                Attribute(input, "stamp", state.stamp);
                Attribute(input, "geometry", state.geometry);
                Attribute(input, "bounded", state.bounded ? "1" : "0");
                for (int i = 0; i < 4; ++i)
                {
                    std::ostringstream v;
                    v.imbue(std::locale::classic());
                    v << std::setprecision(17) << state.bounds[i];
                    Attribute(input, ("b" + std::to_string(i)).c_str(), v.str());
                }
            }
            for (const auto &bounds : group.dirty)
            {
                auto dirty = CPLCreateXMLNode(node, CXT_Element, "Dirty");
                for (int i = 0; i < 4; ++i)
                {
                    std::ostringstream v;
                    v.imbue(std::locale::classic());
                    v << std::setprecision(17) << bounds[i];
                    Attribute(dirty, ("b" + std::to_string(i)).c_str(), v.str());
                }
            }
        }
        AtomicXml(top, root / "tile-job.xml");
    }
    void Load()
    {
        Tree document(CPLParseXMLFile((root / "tile-job.xml").u8string().c_str()), CPLDestroyXMLNode);
        auto top = document.get();
        while (top && std::string(top->pszValue) != "TileJob")
            top = top->psNext;
        if (!top || Value(top, "version") != "1")
            throw std::runtime_error("Unsupported or damaged tile-job.xml");
        settings = Value(top, "settings");
        invalidated = Value(top, "invalidated") == "1";
        complete = Value(top, "complete") == "1";
        for (auto node = top->psChild; node; node = node->psNext)
        {
            if (node->eType != CXT_Element || std::string(node->pszValue) != "Group")
                continue;
            GroupState group;
            group.key = Value(node, "key");
            group.folder = Value(node, "folder");
            group.full = Value(node, "full") == "1";
            if (!group.folder.empty() &&
                (group.folder.rfind("g_", 0) != 0 || !Inside(root, root / fs::u8path(group.folder)) ||
                 fs::u8path(group.folder).has_parent_path()))
                throw std::runtime_error("Unsafe folder in tile job manifest");
            for (auto child = node->psChild; child; child = child->psNext)
            {
                if (child->eType != CXT_Element)
                    continue;
                std::array<double, 4> bounds{};
                for (int i = 0; i < 4; ++i)
                    bounds[i] = CPLAtof(Value(child, ("b" + std::to_string(i)).c_str()).c_str());
                for (double value : bounds)
                    if (!std::isfinite(value))
                        throw std::runtime_error("Invalid job bounds");
                if (std::string(child->pszValue) == "Input")
                {
                    InputState state;
                    state.path = Value(child, "path");
                    state.stamp = Value(child, "stamp");
                    state.geometry = Value(child, "geometry");
                    state.bounded = Value(child, "bounded") == "1";
                    state.bounds = bounds;
                    group.inputs[state.path] = state;
                }
                else if (std::string(child->pszValue) == "Dirty")
                    group.dirty.push_back(bounds);
            }
            if (group.key.empty() || groups.count(group.key))
                throw std::runtime_error("Duplicate or empty group key");
            groups[group.key] = std::move(group);
        }
    }
    void Invalidate(std::atomic_bool &cancel, const std::function<void(const std::string &)> &progress)
    {
        if (invalidated)
            return;
        for (auto &entry : groups)
        {
            auto &group = entry.second;
            CheckCancel(cancel);
            if (group.folder.empty())
                continue;
            const auto folder = root / fs::u8path(group.folder);
            if (GetFileAttributesW(folder.c_str()) != INVALID_FILE_ATTRIBUTES &&
                (GetFileAttributesW(folder.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT))
                throw std::runtime_error("Linked output directory is not supported");
            if (!fs::exists(folder))
                continue;
            if (group.full)
            {
                for (const auto &file : fs::recursive_directory_iterator(folder))
                    if (GetFileAttributesW(file.path().c_str()) & FILE_ATTRIBUTE_REPARSE_POINT)
                        throw std::runtime_error("Linked tile outputs are not supported");
                progress("Rebuilding changed group: " + group.key);
                fs::remove_all(folder);
                continue;
            }
            if (group.dirty.empty())
                continue;
            progress("Invalidating affected raster tiles: " + group.key);
            std::vector<fs::path> remove;
            for (auto &file : fs::recursive_directory_iterator(folder))
            {
                CheckCancel(cancel);
                if (file.is_symlink())
                    throw std::runtime_error("Linked tile outputs are not supported");
                if (!file.is_regular_file())
                    continue;
                auto rel = file.path().lexically_relative(folder);
                std::vector<std::string> parts;
                for (auto part : rel)
                    parts.push_back(part.u8string());
                if (parts.size() == 4 && parts[0] == ".pyramid-cache")
                    parts.erase(parts.begin());
                if (parts.size() != 3 || !Digits(parts[0]) || !Digits(parts[1]))
                    continue;
                const auto dot = parts[2].find('.');
                const auto ys = parts[2].substr(0, dot);
                if (!Digits(ys))
                    continue;
                const int z = std::stoi(parts[0]);
                if (z < 0 || z > 24)
                    continue;
                const double span = 2 * World / (1LL << z), x = std::stod(parts[1]), y = std::stod(ys);
                const double left = -World + x * span, right = left + span, top = World - y * span,
                             bottom = top - span;
                for (const auto &b : group.dirty)
                    if (right >= b[0] - span && left <= b[2] + span && top >= b[1] - span &&
                        bottom <= b[3] + span)
                    {
                        remove.push_back(file.path());
                        break;
                    }
            }
            for (const auto &path : remove)
            {
                CheckCancel(cancel);
                fs::remove(path);
            }
        }
        invalidated = true;
        Save();
    }
};

TileJob::TileJob(const std::vector<TileJobGroup> &groups, const TileOptions &options,
                 std::atomic_bool &cancel, const std::function<void(const std::string &)> &progress)
    : p(std::make_unique<Impl>())
{
    p->sources = groups;
    p->options = options;
    const bool fresh = options.runMode == TileRunMode::NewJob;
    if (options.runMode == TileRunMode::ImportLegacy)
        throw std::runtime_error("Legacy output has no source/settings record. Create a new resumable job.");
    p->root = fs::absolute(options.output).lexically_normal();
    if (fresh)
    {
        const std::string prefix =
            options.elevation ? "dem_" : (groups.front().inputs.front().type == "RASTER" ? "xyz_" : "mvt_");
        p->root /= prefix + std::to_string(std::chrono::system_clock::now().time_since_epoch().count());
        fs::create_directories(p->root.parent_path());
        if (!fs::create_directory(p->root))
            throw std::runtime_error("Cannot create unique tile job");
    }
    else if (!fs::is_regular_file(p->root / "tile-job.xml"))
        throw std::runtime_error(
            "Select the job folder containing tile-job.xml. Old output cannot be safely resumed.");
    if (GetFileAttributesW(p->root.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT)
        throw std::runtime_error("Linked output folders are not supported");
    p->lock = CreateFileW((p->root / L".tile-job.lock").c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                          OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (p->lock == INVALID_HANDLE_VALUE)
        throw std::runtime_error("Tile job is already running or not writable");
    if (!fresh)
    {
        p->Load();
        p->Invalidate(cancel, progress);
    }
    std::map<std::string, GroupState> current;
    for (const auto &group : groups)
    {
        CheckCancel(cancel);
        progress("Checking source changes: " + group.key);
        auto &state = current[group.key];
        state.key = group.key;
        for (const auto &layer : group.inputs)
        {
            auto input = Inspect(layer, options, cancel);
            state.inputs.emplace(input.path, std::move(input));
        }
    }
    const auto settings = SettingsSignature(options);
    bool changed = !fresh && settings != p->settings;
    for (auto &entry : current)
    {
        auto previous = p->groups.find(entry.first);
        auto &now = entry.second;
        if (previous == p->groups.end())
        {
            now.full = true;
            changed = true;
            continue;
        }
        const auto &old = previous->second;
        now.folder = old.folder;
        now.full = settings != p->settings || old.inputs.size() != now.inputs.size();
        for (const auto &input : now.inputs)
        {
            auto before = old.inputs.find(input.first);
            if (before == old.inputs.end())
            {
                now.full = true;
                continue;
            }
            if (before->second.stamp == input.second.stamp &&
                before->second.geometry == input.second.geometry)
                continue;
            changed = true;
            // Changed sample normalization, source-grid DEM and vector groups need a full group rebuild.
            if (options.elevation || before->second.geometry != input.second.geometry ||
                !before->second.bounded || !input.second.bounded)
                now.full = true;
            else
            {
                now.dirty.push_back(before->second.bounds);
                now.dirty.push_back(input.second.bounds);
            }
        }
        changed = changed || now.full;
    }
    for (const auto &old : p->groups)
        if (!current.count(old.first))
            changed = true;
    if (!fresh && options.runMode == TileRunMode::Resume && changed)
        throw std::runtime_error(
            "Sources or settings changed. Select Update changed data instead of Resume.");
    // Preserve deleted groups only through invalidation so their stale tiles are removed.
    for (auto old : p->groups)
        if (!current.count(old.first))
        {
            old.second.inputs.clear();
            old.second.full = true;
            old.second.dirty.clear();
            current.emplace(old.first, std::move(old.second));
        }
    p->groups = std::move(current);
    p->settings = settings;
    p->complete = false;
    p->invalidated = fresh || !changed;
    p->Save();
    p->Invalidate(cancel, progress);
    for (auto it = p->groups.begin(); it != p->groups.end();)
        if (it->second.inputs.empty())
            it = p->groups.erase(it);
        else
            ++it;
    for (auto &entry : p->groups)
    {
        entry.second.full = false;
        entry.second.dirty.clear();
    }
    p->Save();
}
TileJob::~TileJob() = default;
fs::path TileJob::Root() const
{
    return p->root;
}
fs::path TileJob::Folder(const std::string &key, size_t index, const std::string &stem)
{
    auto found = p->groups.find(key);
    if (found == p->groups.end())
        throw std::runtime_error("Unknown tile job group: " + key);
    auto &group = found->second;
    if (group.folder.empty())
    {
        std::string safe = stem;
        for (auto &c : safe)
            if ((unsigned char)c < 32 || std::string("<>:\"/\\|?*").find(c) != std::string::npos)
                c = '_';
        group.folder = "g_" + Hash(key) + "_" + safe;
        p->Save();
    }
    return p->root / fs::u8path(group.folder);
}
fs::path TileJob::Work(const std::string &key)
{
    auto path = p->root / ".work" / Hash(key);
    fs::create_directories(path);
    return path;
}
void TileJob::Finish(bool complete)
{
    p->complete = false;
    if (complete)
    {
        std::atomic_bool cancel(false);
        for (const auto &group : p->sources)
            for (const auto &source : group.inputs)
            {
                auto now = Inspect(source, p->options, cancel);
                const auto &before = p->groups.at(group.key).inputs.at(now.path);
                if (now.stamp != before.stamp || now.geometry != before.geometry)
                {
                    p->Save();
                    throw std::runtime_error(
                        "Source changed during generation. Run Update changed data before using this job.");
                }
            }
        p->complete = true;
    }
    p->Save();
}
void TileJob::EnsureLayout(const fs::path &folder, const std::string &layout)
{
    const auto path = folder / ".layout";
    std::ifstream in(path);
    std::string old;
    std::getline(in, old);
    in.close();
    if (old == layout)
        return;
    if (fs::exists(folder))
        fs::remove_all(folder);
    fs::create_directories(folder);
    auto tmp = path;
    tmp += ".tmp";
    std::ofstream out(tmp);
    out << layout << '\n';
    out.close();
    if (!out)
        throw std::runtime_error("Cannot store group layout");
    Replace(tmp, path);
}
void TileJob::Replace(const fs::path &from, const fs::path &to)
{
    if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        throw std::runtime_error("Cannot publish file: " + to.u8string());
}
bool TileJob::Reusable(const fs::path &path, int width, int height)
{
    if (!fs::is_regular_file(path))
        return false;
    CPLPushErrorHandler(CPLQuietErrorHandler);
    auto ds = std::unique_ptr<GDALDataset, decltype(&GDALClose)>(
        static_cast<GDALDataset *>(
            GDALOpenEx(path.u8string().c_str(), GDAL_OF_RASTER, nullptr, nullptr, nullptr)),
        GDALClose);
    bool valid =
        ds && ds->GetRasterXSize() == width && ds->GetRasterYSize() == height && ds->GetRasterCount() > 0;
    if (valid)
    {
        std::vector<double> pixels(size_t(width) * height);
        for (int band = 1; band <= ds->GetRasterCount() && valid; ++band)
            valid = ds->GetRasterBand(band)->RasterIO(GF_Read, 0, 0, width, height, pixels.data(), width,
                                                      height, GDT_Float64, 0, 0) == CE_None;
    }
    ds.reset();
    CPLPopErrorHandler();
    return valid;
}
bool TileJob::Empty(const fs::path &path)
{
    auto marker = path;
    marker += L".empty";
    std::ifstream in(marker);
    std::string value;
    std::getline(in, value);
    return value == "empty-v1" && !fs::exists(path);
}
void TileJob::MarkEmpty(const fs::path &path)
{
    RemoveTile(path);
    fs::create_directories(path.parent_path());
    auto marker = path;
    marker += L".empty";
    auto tmp = marker;
    tmp += L".tmp";
    std::ofstream out(tmp);
    out << "empty-v1\n";
    out.close();
    if (!out)
        throw std::runtime_error("Cannot record empty tile");
    Replace(tmp, marker);
}
void TileJob::InvalidateAncestors(const fs::path &folder, int zoom, int64_t x, int64_t y, int minZoom)
{
    for (int z = zoom - 1; z >= minZoom; --z)
    {
        x /= 2;
        y /= 2;
        auto relative = fs::path(std::to_string(z)) / std::to_string(x) / std::to_string(y);
        for (auto ext : {".png", ".jpg"})
        {
            auto path = folder / relative;
            path += ext;
            RemoveTile(path);
        }
        auto cache = folder / ".pyramid-cache" / relative;
        cache += ".png";
        RemoveTile(cache);
    }
}
bool TileJob::VectorReady(const fs::path &folder)
{
    std::ifstream in(folder / ".complete");
    std::string expected;
    std::getline(in, expected);
    return !expected.empty() && expected == DirectoryDigest(folder);
}
void TileJob::MarkVectorReady(const fs::path &folder)
{
    auto digest = DirectoryDigest(folder);
    auto tmp = folder / ".complete.tmp";
    std::ofstream out(tmp);
    out << digest << '\n';
    out.close();
    if (!out)
        throw std::runtime_error("Cannot mark vector group complete");
    Replace(tmp, folder / ".complete");
}
} // namespace mm
