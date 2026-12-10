#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace neurus::plugin
{

enum class ContributionKind
{
	Script,
	Command,
	Pass,
	RenderGraph
};

struct Contribution
{
	ContributionKind kind;
	std::string id;
	std::string label;
	std::string entry;
	std::filesystem::path source;
};

struct PluginDescriptor
{
	std::string name;
	std::string nameSpace;
	std::string version;
	std::string displayName;
	std::filesystem::path packageRoot;
	std::filesystem::path pythonRoot;
	std::filesystem::path configPath;
	std::optional<std::filesystem::path> testsPath;
	std::string testsPattern;
	std::string testsRunner;
	std::string testsMode;
	std::string manifestDigest;
	std::uint64_t generation = 0;
	bool desiredEnabled = false;
	bool activeEnabled = false;
	bool pendingRestart = false;
	std::string diagnostic;
	std::vector<Contribution> contributions;
};

struct CatalogSnapshot
{
	std::uint64_t generation = 0;
	std::string diagnostic;
	std::vector<PluginDescriptor> plugins;
};

struct ResolvedContribution
{
	PluginDescriptor plugin;
	Contribution contribution;
};

} // namespace neurus::plugin
