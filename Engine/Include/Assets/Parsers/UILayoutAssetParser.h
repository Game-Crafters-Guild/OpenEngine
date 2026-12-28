#pragma once

#include "Assets/ParserRegistry.h"
#include "UI/Assets/UILayoutAsset.h"

namespace GameEngine
{

// UI Layout Asset Parser - handles .xml (sniffed), .uxml, .xaml.
class UILayoutAssetParser final : public AssetParser
{
  public:
    AssetType GetAssetType() const override { return AssetType::UILayout; }

    std::vector<std::string> GetSupportedExtensions() const override { return {".xml", ".uxml", ".xaml"}; }

    // An .xml file is a layout when its first start tag names a UI element; .uxml and .xaml by extension.
    bool CanParse(const std::filesystem::path& filePath) const override;

    AssetParseResult Parse(const AssetMetadata& metadata [[maybe_unused]],
                           [[maybe_unused]] AssetManager& assetManager) override
    {
        auto asset = std::make_shared<UILayoutAsset>(metadata.Guid, metadata.Path);
        return AssetParseResult(asset);
    }

    std::string GetName() const override { return "UILayoutAssetParser"; }

    int GetPriority() const override { return 100; }

    // Walk the layout XML and emit UILayoutStyle edges for every
    // `style="path/to.css"` attribute, plus `Other` edges for every
    // `layout="path/to.uxml"` sub-layout reference. References are
    // path-form (relative to the same mount); the registry resolves them
    // at query time.
    bool ExtractDependencies(const GUID& referrer,
                             const AssetMetadata& metadata,
                             DepEdgeSink& sink) const override;

    // The `style` attribute values of a layout's text that are inline CSS: a value that holds ':', as the
    // layout reader applies it. The scan is as loose as the edge scan.
    static std::vector<std::string> FindInlineStyles(std::string_view body);
};

} // namespace GameEngine
