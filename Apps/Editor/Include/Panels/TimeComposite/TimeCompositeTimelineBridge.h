#pragma once

#include "Panels/TimeComposite/TimeCompositeModel.h"

#include <nlohmann/json_fwd.hpp>

#include <string>

namespace GameEngine::Editor
{

/// The file of `model`. It holds each saved field of the model: LoadCompositeModelFromTimelineDocument gives them back. The
/// video tracks and the links of sounds to them are in `editorOnly` objects, which the run time skips.
nlohmann::json SaveTimelineDocumentFromCompositeModel(const TimeCompositeModel& model);

/// Loads `doc` into `outModel`. It refuses a field that it does not know, because the next save would drop that field. When
/// the load fails, `outModel` does not change and `outError` holds the reason.
bool LoadCompositeModelFromTimelineDocument(const nlohmann::json& doc, TimeCompositeModel& outModel,
                                            std::string* outError = nullptr);

} // namespace GameEngine::Editor
