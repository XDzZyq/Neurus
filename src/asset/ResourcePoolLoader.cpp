#include "asset/ResourcePoolLoader.hpp"

#include "asset/Project.hpp"
#include "asset/ResourceManager.hpp"
#include "asset/components/ResourceComponent.hpp"

namespace neurus
{

std::unique_ptr<ResourceManager> LoadResourcePool(const AssetPath& document)
{
	auto resources = std::make_unique<ResourceManager>();
	project::Project project;
	project.Register<project::ResourceComponent>(*resources);
	project.Load(document);
	return resources;
}

} // namespace neurus
