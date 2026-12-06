#include "SplineRecipes/RecipeValidation.h"

#include "Logger/Logger.h"

namespace GameEngine::SplineRecipes
{

bool ReportRecipeValidation(const std::vector<std::string>& validation,
                            std::string_view entityName, ECS::EntityHandle entity,
                            std::vector<std::string>& loggedValidation)
{
    if (validation == loggedValidation)
        return false;
    loggedValidation = validation;
    for (const std::string& message : validation)
    {
        if (entityName.empty())
            Logger::Log::Warning("{} (entity {})", message, entity.ToString());
        else
            Logger::Log::Warning("{} ('{}', entity {})", message, entityName, entity.ToString());
    }
    return !validation.empty();
}

} // namespace GameEngine::SplineRecipes
