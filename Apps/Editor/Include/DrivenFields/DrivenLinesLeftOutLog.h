#pragma once

#include "Scene/DrivenFields.h"
#include "Types/FlatSet.h"

#include <filesystem>
#include <span>
#include <string>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Editor
{

/// The log line that names the lines a save of a document left out because another component sets their fields,
/// once for each document in a session. For example: Saved "Main.scene" without 2 lines that Sky Environment "Sky"
/// sets each frame: Light.color and Transform.rotation of "Sun".
class DrivenLinesLeftOutLog
{
  public:
    /// Logs the lines that the save of `document` left out, when it left out a line and the log has not named
    /// `document` before.
    void OnDocumentSaved(const std::filesystem::path& document, const ECS::World& world,
                         std::span<const Scene::DrivenLineLeftOut> lines);

  private:
    // The path text of each document that the log has named. Two spellings of one file are two documents.
    FlatSet<std::string> m_LoggedDocuments;
};

} // namespace GameEngine::Editor
