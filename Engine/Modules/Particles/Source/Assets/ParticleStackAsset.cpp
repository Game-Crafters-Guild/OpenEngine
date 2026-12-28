#include "Particles/Assets/ParticleStackAsset.h"

#include "AssetCore/AssetSave.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Particles/ParticleStack/ParticleStackAuthoring.h"
#include "Particles/ParticleStack/ParticleStackBinary.h"
#include "Types/PathUtils.h"

#include <utility>

namespace GameEngine::Particles
{
namespace
{
constexpr int kAuthoringIndent = 2;
} // namespace

ParticleStackAsset::ParticleStackAsset(const GUID& guid, const std::filesystem::path& path)
    : Asset(guid, AssetType::ParticleStack, path)
{
}

bool ParticleStackAsset::Load()
{
    ByteBuffer bytes;
    if (!ReadFileBytesShared(GetPath(), bytes))
    {
        m_Diagnostics = {{"stack", "Cannot read " + PathToNativeUtf8(GetPath())}};
        SetState(AssetState::Failed);
        return false;
    }
    return LoadFromData(bytes);
}

bool ParticleStackAsset::LoadFromData(std::span<const uint8> data)
{
    const bool loaded = Adopt(data);
    m_KeptAfterRefusal = false;
    if (!loaded && m_Compiled)
    {
        // A first load that fails holds no stack; only a reload keeps the last valid one.
        m_Compiled.reset();
    }
    if (loaded)
        KeepSourceContent({reinterpret_cast<const char*>(data.data()), data.size()});
    SetState(loaded ? AssetState::Loaded : AssetState::Failed);
    return loaded;
}

void ParticleStackAsset::Unload()
{
    m_Compiled.reset();
    m_Preview.reset();
    m_Diagnostics.clear();
    m_KeptAfterRefusal = false;
    SetState(AssetState::Unloaded);
}

bool ParticleStackAsset::ReloadFromData(std::span<const uint8> data)
{
    std::shared_ptr<Preview> preview = m_Preview;
    const std::string before = preview ? SerializeParticleStack(*Document(), kAuthoringIndent) : std::string();
    // A refused file keeps the last valid stack running; the asset stays loaded.
    const bool loaded = Adopt(data);
    // The file watcher also reports the save of a person's own edit, which brings no new content.
    if (loaded && preview && SerializeParticleStack(*Document(), kAuthoringIndent) == before)
        KeepPreview(std::move(preview));
    m_KeptAfterRefusal = !loaded;
    // A load that failed before left the state Failed.
    if (loaded)
    {
        KeepSourceContent({reinterpret_cast<const char*>(data.data()), data.size()});
        SetState(AssetState::Loaded);
    }
    return loaded;
}

bool ParticleStackAsset::SetDocument(StackDocument document)
{
    std::shared_ptr<Preview> preview = m_Preview;
    if (!Adopt(std::make_shared<const StackDocument>(std::move(document))))
    {
        m_Preview = std::move(preview);
        return false;
    }
    KeepPreview(std::move(preview));
    return true;
}

void ParticleStackAsset::KeepPreview(std::shared_ptr<Preview> preview)
{
    if (preview && LayOverContent(*preview))
        m_Preview = std::move(preview);
}

bool ParticleStackAsset::LayOverContent(Preview& preview) const
{
    if (!Document())
        return false;
    StackDocument document = *Document();
    preview.Edit(document);
    std::vector<StackDiagnostic> diagnostics;
    auto stack = CompileParticleStack(std::make_shared<const StackDocument>(std::move(document)), diagnostics);
    if (!stack)
        return false;
    preview.Stack = std::move(stack);
    return true;
}

std::shared_ptr<const ParticleStackAsset::Preview> ParticleStackAsset::ShowPreview(
    std::function<void(StackDocument&)> edit)
{
    auto preview = std::make_shared<Preview>(Preview{std::move(edit), nullptr});
    if (!LayOverContent(*preview))
        return nullptr;
    m_Preview = preview;
    return preview;
}

void ParticleStackAsset::EndPreview(const std::shared_ptr<const Preview>& preview)
{
    if (m_Preview == preview)
        m_Preview.reset();
}

SaveResult ParticleStackAsset::Save() const
{
    // An asset without a stack holds nothing of its file.
    if (!Document())
        return NotLoadedSaveResult();
    return ReplaceAssetFile(*this, GetPath(), SerializeParticleStack(*Document(), kAuthoringIndent));
}

bool ParticleStackAsset::CookFile(const std::filesystem::path& file, std::string& error)
{
    ByteBuffer bytes;
    if (!ReadFileBytesShared(file, bytes))
    {
        error = "Cannot read the particle stack";
        return false;
    }
    StackDocument document;
    std::vector<StackDiagnostic> diagnostics;
    if (!LoadParticleStack(bytes, document, diagnostics))
    {
        error = diagnostics.empty() ? "Invalid particle stack" : diagnostics.front().Path + ": " + diagnostics.front().Message;
        return false;
    }
    std::vector<uint8> cooked;
    if (!WriteParticleStackBinary(document, cooked, error))
        return false;
    if (!FileSystem::ReplaceFileContents(file, {reinterpret_cast<const char*>(cooked.data()), cooked.size()}))
    {
        error = "Cannot write the cooked particle stack";
        return false;
    }
    return true;
}

bool ParticleStackAsset::Adopt(std::span<const uint8> bytes)
{
    StackDocument document;
    std::vector<StackDiagnostic> diagnostics;
    if (!LoadParticleStack(bytes, document, diagnostics))
    {
        m_Preview.reset();
        m_Diagnostics = std::move(diagnostics);
        return false;
    }
    return Adopt(std::make_shared<const StackDocument>(std::move(document)));
}

bool ParticleStackAsset::Adopt(std::shared_ptr<const StackDocument> document)
{
    std::vector<StackDiagnostic> diagnostics;
    auto compiled = CompileParticleStack(std::move(document), diagnostics);
    m_Preview.reset();
    m_Diagnostics = std::move(diagnostics);
    if (!compiled)
        return false;
    m_Compiled = std::move(compiled);
    return true;
}

} // namespace GameEngine::Particles
