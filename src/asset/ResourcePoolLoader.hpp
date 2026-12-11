#pragma once

#include <memory>

namespace neurus
{
class AssetPath;
class ResourceManager;

/// Load the resource pool from a project or plugin document without Editor state.
std::unique_ptr<ResourceManager> LoadResourcePool(const AssetPath& document);
}
