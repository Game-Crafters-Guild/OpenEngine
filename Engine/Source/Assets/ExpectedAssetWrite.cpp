#include "Assets/ExpectedAssetWrite.h"

#include "Assets/AssetManager.h"
#include "FileSystem/FileSystem.h"

namespace GameEngine
{

ExpectedAssetWrite::ExpectedAssetWrite(AssetManager& assets, ExpectedWriteLedger::Registration id)
    : m_Assets(assets), m_Id(id)
{
}

ExpectedAssetWrite::~ExpectedAssetWrite()
{
    m_Assets.RetireExpectedWrite(m_Id);
}

void ExpectedAssetWrite::Report(const std::filesystem::path& written)
{
    std::error_code ec;
    if (!std::filesystem::is_directory(written, ec))
    {
        m_Assets.ReportExpectedWrite(written);
        return;
    }
    // The files behind a link belong to its target.
    if (FileSystem::IsLink(written))
        return;
    for (const std::filesystem::path& file : FileSystem::ListFilesUnder(written))
        m_Assets.ReportExpectedWrite(file);
}

} // namespace GameEngine
