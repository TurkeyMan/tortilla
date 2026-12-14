#pragma once

// The notification carries no paths. The extension rereads the recent list
// from Tortilla through its private service when a log opens.
#define TORTILLA_REPOSITORIES_CHANGED "org.tortilla.Tortilla.repositoriesChanged"

#ifdef __cplusplus
#include <string>
namespace tortilla
{
std::string finder_repositories();
void manage_finder_extension();
}
#endif
