// Map family/scale belong to the data, even when the style XML has no matching layer.
double MergeMapScale(std::string scale)
{
    scale = MergeLower(scale);
    double multiplier = 10000.0; // EAR_5M is the legacy name for 1:50,000.
    if (!scale.empty() && scale.back() == 'k')
    {
        multiplier = 1000.0;
        scale.pop_back();
    }
    else if (!scale.empty() && scale.back() == 'm')
        scale.pop_back();
    char* end = nullptr;
    const double value = std::strtod(scale.c_str(), &end);
    return end != scale.c_str() && *end == '\0' && value > 0 ? value * multiplier : 0;
}

std::string MergeStyleLayerKey(std::string value)
{
    value = MergeLower(value);
    for (const char* suffix : {"_tmk", "_mok", "_jop", "_tsm", "_tsp", "_air1m",
                              "_air2m", "_air250k", "_air500k", "_navykr1", "_navykr2",
                              "_navykr3", "_navykr4", "_navykr5"})
    {
        const std::string end = suffix;
        if (value.size() > end.size() && value.compare(value.size() - end.size(), end.size(), end) == 0)
            value.resize(value.size() - end.size());
    }
    return value;
}

void PackageMergeStyles(const std::vector<MergeGroup>& groups, TileResult& result)
{
    const auto path = result.folder / "map-sources.xml";
    std::unique_ptr<CPLXMLNode, decltype(&CPLDestroyXMLNode)> doc(
        CPLParseXMLFile(path.u8string().c_str()), CPLDestroyXMLNode);
    if (!doc)
        throw std::runtime_error("Cannot read tile map-sources.xml for tree metadata");
    auto root = doc.get();
    while (root && (root->eType != CXT_Element || std::string(root->pszValue) != "MapSources"))
        root = root->psNext;
    if (!root)
        throw std::runtime_error("Missing MapSources root in tile catalog");

    const size_t firstMessage = result.messages.size();
    for (size_t i = 0; i < groups.size(); ++i)
    {
        const auto& group = groups[i];
        const auto id = result.folder.filename().u8string() + "_" + std::to_string(i + 1);
        const auto legacyId = "mvt_" + std::to_string(i + 1);
        auto layer = root->psChild;
        while (layer)
        {
            if (layer->eType == CXT_Element && std::string(layer->pszValue) == "Layer")
            {
                const std::string candidate = CPLGetXMLValue(layer, "id", "");
                if (candidate == id || candidate == legacyId)
                    break;
            }
            layer = layer->psNext;
        }
        if (!layer)
        {
            result.messages.push_back("TREE WARNING: catalog layer missing: " + id + " / " + group.key);
            continue;
        }

        const char* family = group.family == "land" ? u8"육도" : group.family == "air" ? u8"공도" :
                             group.family == "kr" ? u8"해도" : group.family.c_str();
        const double denominator = MergeMapScale(group.scale);
        CPLSetXMLValue(layer, "#family", family);
        CPLSetXMLValue(layer, "LayerName", group.code.c_str());
        CPLSetXMLValue(layer, "Scale", std::to_string(denominator).c_str());
        if (!*CPLGetXMLValue(layer, "Category", ""))
            CPLSetXMLValue(layer, "Category", u8"미분류");
        if (denominator <= 0)
            result.messages.push_back("TREE WARNING: unknown scale: " + group.key);

        std::ostringstream scaleText;
        scaleText << denominator / 10000.0;
        const auto file = fs::path(L"D:/map/styles") /
            ("cop_" + group.family + "_" + scaleText.str() + "_unix.xml");
        try
        {
            if (!fs::exists(file))
            {
                result.messages.push_back("TREE WARNING: style XML missing: " + file.u8string() +
                    " / " + group.key + "; family/scale retained, category=unclassified");
                continue;
            }
            auto profile = LoadCop(file);
            bool found = false, visible = false;
            std::string alias, source, category;
            for (auto& item : profile.layers)
            {
                item.enabled = MergeStyleLayerKey(item.source) == MergeStyleLayerKey(group.code);
                if (!item.enabled)
                    continue;
                item.target = group.code;
                item.manualTarget = true;
                visible = visible || item.visible;
                if (!found)
                {
                    alias = item.alias;
                    source = item.source;
                    category = item.category;
                }
                found = true;
            }
            if (!found)
            {
                result.messages.push_back("TREE WARNING: XML layer not matched: " + group.key +
                    " / " + file.u8string() + "; family/scale retained, category=unclassified");
                continue;
            }

            // Preserve tree metadata even if PNG/SLD packaging subsequently fails.
            CPLSetXMLValue(layer, "#name", (alias.empty() ? group.code : alias).c_str());
            CPLSetXMLValue(layer, "LocalLayerName", source.c_str());
            CPLSetXMLValue(layer, "Category", category.empty() ? u8"미분류" : category.c_str());
            CPLSetXMLValue(layer, "visual", visible ? "true" : "false");
            const auto folder = result.folder / "styles" / std::to_string(i + 1);
            fs::create_directories(folder);
            const auto local = folder / file.filename();
            fs::copy_file(file, local, fs::copy_options::overwrite_existing);
            CPLSetXMLValue(layer, "LocalStyleXML", fs::absolute(local).u8string().c_str());

            CopOptions options;
            options.gssRoot = L"D:/map/styles/GSS";
            options.transparency = 2;
            const auto artifacts = BuildCop({profile}, options);
            fs::path sld;
            for (const auto& artifact : artifacts)
            {
                const auto target = folder / artifact.name;
                fs::create_directories(target.parent_path());
                std::ofstream out(target, std::ios::binary);
                out.write(artifact.content.data(), artifact.content.size());
                if (!out)
                    throw std::runtime_error("Cannot save packaged style: " + target.u8string());
                if (target.extension() == L".sld")
                    sld = target;
            }
            if (!sld.empty())
                CPLSetXMLValue(layer, "StyleSLD", fs::absolute(sld).u8string().c_str());
            result.messages.push_back("STYLE: " + group.key + " -> " + source + " / " + alias + " / " + sld.u8string());
        }
        catch (const std::exception& error)
        {
            result.messages.push_back("TREE WARNING: style packaging failed for " + group.key +
                "; tree metadata retained: " + error.what());
        }
    }
    if (!CPLSerializeXMLTreeToFile(doc.get(), path.u8string().c_str()))
        throw std::runtime_error("Cannot save style mapping XML");
    // Tile generation writes result.txt before style packaging; append this stage explicitly.
    std::ofstream log(result.folder / "result.txt", std::ios::app);
    for (size_t i = firstMessage; i < result.messages.size(); ++i)
        log << result.messages[i] << '\n';
}
