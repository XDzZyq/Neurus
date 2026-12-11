#include "plugin/PluginManager.hpp"

#include "platform/PlatformProcess.hpp"
#include "platform/PlatformPaths.hpp"
#include "platform/PlatformFile.hpp"
#include "plugin/neurus_plugin_config.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

namespace neurus::plugin
{
namespace
{

using Json = nlohmann::json;

class EnvironmentLock
{
public:
	explicit EnvironmentLock(const std::filesystem::path& environment)
		: m_path(std::filesystem::weakly_canonical(environment).parent_path() /
		         ".plugin-dependency-lock")
	{
		for (int attempt = 0; attempt < 6000; ++attempt)
		{
			std::error_code error;
			if (std::filesystem::create_directory(m_path, error))
			{
				std::string writeError;
				const auto now = std::chrono::duration<double>(
					std::chrono::system_clock::now().time_since_epoch()).count();
				if (!platform::WriteOwnerOnlyFile(m_path / "owner.json",
					Json{{"pid", CurrentProcessId()}, {"time", now}}.dump(), writeError))
				{
					std::filesystem::remove_all(m_path, error);
					throw std::runtime_error("Cannot record environment lock owner: " + writeError);
				}
				return;
			}
			if (error && error != std::errc::file_exists)
				throw std::runtime_error("Cannot acquire environment lock: " + error.message());
			std::ifstream ownerFile(m_path / "owner.json");
			if (ownerFile)
			{
				try
				{
					Json owner;
					ownerFile >> owner;
					const auto now = std::chrono::duration<double>(
						std::chrono::system_clock::now().time_since_epoch()).count();
					if (now - owner.value("time", now) > 60 &&
					    !IsProcessAlive(owner.value("pid", 0)))
						std::filesystem::remove_all(m_path, error);
				}
				catch (const Json::exception&)
				{
					// A concurrent owner may still be writing its record.
				}
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
		throw std::runtime_error("Timed out waiting for shared Python environment lock.");
	}

	~EnvironmentLock()
	{
		std::error_code error;
		std::filesystem::remove_all(m_path, error);
	}

	EnvironmentLock(const EnvironmentLock&) = delete;
	EnvironmentLock& operator=(const EnvironmentLock&) = delete;

private:
	std::filesystem::path m_path;
};

ContributionKind ReadKind(const std::string& value)
{
	if (value == "script")
		return ContributionKind::Script;
	if (value == "command")
		return ContributionKind::Command;
	if (value == "pass")
		return ContributionKind::Pass;
	if (value == "render_graph")
		return ContributionKind::RenderGraph;
	throw std::runtime_error("Unknown plugin contribution kind: " + value);
}

bool SafeNamespace(const std::string& value)
{
	if (value.empty() || !((value.front() >= 'a' && value.front() <= 'z') ||
	                     (value.front() >= 'A' && value.front() <= 'Z') || value.front() == '_'))
		return false;
	return std::all_of(value.begin(), value.end(), [](char character)
	{
		return (character >= 'a' && character <= 'z') ||
		       (character >= 'A' && character <= 'Z') ||
		       (character >= '0' && character <= '9') || character == '_';
	});
}

std::string FoldProvider(std::string value)
{
	for (char& character : value)
	{
		if (character >= 'A' && character <= 'Z')
			character = static_cast<char>(character - 'A' + 'a');
	}
	return value;
}

bool SafeVersion(const std::string& value)
{
	if (value.empty() || value.front() < '0' || value.front() > '9')
		return false;
	return std::all_of(value.begin(), value.end(), [](char character)
	{
		return (character >= 'a' && character <= 'z') ||
		       (character >= 'A' && character <= 'Z') ||
		       (character >= '0' && character <= '9') ||
		       character == '.' || character == '_' || character == '+' || character == '-';
	});
}

bool SafeDigest(const std::string& value)
{
	return value.size() == 64 && std::all_of(value.begin(), value.end(), [](char character)
	{
		return (character >= '0' && character <= '9') ||
		       (character >= 'a' && character <= 'f');
	});
}

PluginDescriptor ReadDescriptor(const Json& value)
{
	PluginDescriptor descriptor;
	descriptor.name = value.at("name").get<std::string>();
	descriptor.nameSpace = value.at("namespace").get<std::string>();
	descriptor.version = value.at("version").get<std::string>();
	descriptor.displayName = value.at("display_name").get<std::string>();
	descriptor.packageRoot = value.at("package_root").get<std::string>();
	descriptor.pythonRoot = value.at("python_root").get<std::string>();
	descriptor.configPath = value.at("config_path").get<std::string>();
	if (value.contains("tests") && value["tests"].is_object() && !value["tests"].empty())
	{
		const auto& tests = value["tests"];
		descriptor.testsPath = tests.value("path", "tests");
		descriptor.testsPattern = tests.value("pattern", "test_*.py");
		descriptor.testsRunner = tests.value("runner", "unittest");
		descriptor.testsMode = tests.value("mode", "host");
	}
	descriptor.manifestDigest = value.at("manifest_digest").get<std::string>();
	descriptor.generation = value.at("generation").get<std::uint64_t>();
	descriptor.desiredEnabled = value.at("desired_enabled").get<bool>();
	descriptor.activeEnabled = value.at("active_enabled").get<bool>();
	descriptor.pendingRestart = value.at("pending_restart").get<bool>();
	descriptor.diagnostic = value.value("diagnostic", "");
	for (const auto& item : value.at("contributions"))
	{
		Contribution contribution;
		contribution.kind = ReadKind(item.at("kind").get<std::string>());
		contribution.id = item.at("id").get<std::string>();
		contribution.label = item.value("label", contribution.id);
		contribution.entry = item.value("entry", "");
		contribution.source = item.value("source", "");
		descriptor.contributions.push_back(std::move(contribution));
	}
	return descriptor;
}

Json Invoke(const PluginPaths& paths, const std::vector<std::string>& arguments)
{
	std::vector<std::string> args = {"-I", paths.helperScript.string(),
		"--store", paths.storeRoot.string(), "--environment", paths.environmentRoot.string(),
		"--cli", paths.cliExecutable.string()};
	args.insert(args.end(), arguments.begin(), arguments.end());
	const bool validation = !arguments.empty() &&
		(arguments.front() == "validate" || arguments.front() == "install" ||
		 arguments.front() == "update" || arguments.front() == "enable" ||
		 arguments.front() == "apply-pending");
	const auto result = RunCapturedProcess(paths.pythonExecutable, args,
	                                      validation ? std::chrono::hours(4)
	                                                 : std::chrono::minutes(20),
	                                      4 * 1024 * 1024);
	if (result.timedOut)
		throw std::runtime_error("Plugin helper timed out.");
	try
	{
		Json output = Json::parse(result.output);
		if (!output.is_object() || !output.contains("ok"))
			throw std::runtime_error("Plugin helper returned an invalid response.");
		return output;
	}
	catch (const Json::exception& error)
	{
		throw std::runtime_error("Plugin helper response could not be parsed: " +
		                         std::string(error.what()) + " " + result.error);
	}
}

} // namespace

PluginPaths DefaultPluginPaths()
{
	const std::string overrideRoot = EnvironmentValue("NEURUS_PLUGIN_ROOT");
	const auto executableDirectory = CurrentExecutablePath().parent_path();
	auto helper = executableDirectory / "res" / "plugin" / "host_installer.py";
	std::error_code error;
	if (!std::filesystem::is_regular_file(helper, error))
		helper = executableDirectory.parent_path() / "res" / "plugin" / "host_installer.py";
	return {overrideRoot.empty() ? NeurusConfigDirectory() / "plugins"
	                             : std::filesystem::path(overrideRoot),
	        NEURUS_PLUGIN_PYTHON_EXECUTABLE,
	        helper,
	        NEURUS_PLUGIN_ENVIRONMENT,
	        NEURUS_PLUGIN_CLI_EXECUTABLE};
}

PluginManager::PluginManager(PluginPaths paths) : m_paths(std::move(paths))
{
	Refresh();
}

PluginManager::~PluginManager()
{
	EndRuntimeLease();
}

void PluginManager::BeginRuntimeLease()
{
	if (!m_leasePath.empty())
		return;
	EnvironmentLock lock(m_paths.environmentRoot);
	const auto leaseRoot = std::filesystem::weakly_canonical(m_paths.environmentRoot).parent_path() /
		".plugin-runtime-leases";
	std::filesystem::create_directories(leaseRoot);
	for (int attempt = 0; attempt < 20; ++attempt)
	{
		const auto nonce = std::chrono::high_resolution_clock::now().time_since_epoch().count();
		const auto path = leaseRoot / (std::to_string(CurrentProcessId()) + "-" +
		                              std::to_string(nonce + attempt) + ".json");
		if (platform::CreateExclusiveFile(path,
			Json{{"pid", CurrentProcessId()}, {"created", nonce}}.dump()))
		{
			m_leasePath = path;
			return;
		}
	}
	throw std::runtime_error("Cannot create shared Python environment lease.");
}

void PluginManager::EndRuntimeLease()
{
	if (m_leasePath.empty())
		return;
	std::error_code error;
	std::filesystem::remove(m_leasePath, error);
	m_leasePath.clear();
}

CatalogSnapshot PluginManager::Snapshot() const
{
	return m_snapshot;
}

std::optional<ResolvedContribution> PluginManager::Find(const std::string& nameSpace,
	                                                       ContributionKind kind,
	                                                       const std::string& id) const
{
	for (const auto& descriptor : m_snapshot.plugins)
	{
		if (descriptor.nameSpace != nameSpace || !descriptor.activeEnabled)
			continue;
		for (const auto& contribution : descriptor.contributions)
		{
			if (contribution.kind == kind && contribution.id == id)
				return ResolvedContribution{descriptor, contribution};
		}
	}
	return std::nullopt;
}

std::optional<PluginDescriptor> PluginManager::Info(const std::string& nameSpace) const
{
	for (const auto& descriptor : m_snapshot.plugins)
	{
		if (descriptor.nameSpace == nameSpace)
			return descriptor;
	}
	return std::nullopt;
}

LifecycleResult PluginManager::Run(const std::vector<std::string>& arguments, bool refresh)
{
	try
	{
		const Json response = Invoke(m_paths, arguments);
		LifecycleResult result;
		result.success = response.at("ok").get<bool>();
		result.code = response.value("code", result.success ? "ok" : "failed");
		result.message = response.value("message", "");
		result.reportJson = response.dump();
		if (refresh && (result.success || result.code == "dependency_install_failed" ||
		                result.code == "dependency_unhealthy"))
			Refresh();
		return result;
	}
	catch (const std::exception& error)
	{
		if (refresh)
			Refresh();
		return {false, "helper_error", error.what(), {}};
	}
}

LifecycleResult PluginManager::Install(const std::filesystem::path& source)
{
	return Run({"install", source.string()}, true);
}

LifecycleResult PluginManager::Update(const std::string& nameSpace,
	                                  const std::filesystem::path& source)
{
	return Run({"update", nameSpace, source.string()}, true);
}

LifecycleResult PluginManager::Enable(const std::string& nameSpace)
{
	return Run({"enable", nameSpace}, true);
}

LifecycleResult PluginManager::Disable(const std::string& nameSpace)
{
	return Run({"disable", nameSpace}, true);
}

LifecycleResult PluginManager::Uninstall(const std::string& nameSpace)
{
	return Run({"uninstall", nameSpace}, true);
}

LifecycleResult PluginManager::Sync()
{
	return Run({"sync"}, true);
}

LifecycleResult PluginManager::Validate(const std::filesystem::path& source, bool staticOnly)
{
	return Run({"validate", source.string(), staticOnly ? "--static-only" : "--full"}, false);
}

LifecycleResult PluginManager::Schedule(const std::string& action,
	                                    const std::string& nameSpace,
	                                    const std::filesystem::path& source)
{
	return Run({"schedule", action, nameSpace, source.string()}, true);
}

LifecycleResult PluginManager::ApplyPending()
{
	return Run({"apply-pending"}, true);
}

void PluginManager::Refresh()
{
	CatalogSnapshot next;
	const auto registryPath = m_paths.storeRoot / "registry.json";
	if (!std::filesystem::exists(registryPath))
	{
		m_snapshot = std::move(next);
		return;
	}
	std::ifstream file(registryPath, std::ios::binary);
	if (!file)
	{
		m_snapshot.diagnostic = "Cannot open plugin registry: " + registryPath.string();
		for (auto& descriptor : m_snapshot.plugins)
			descriptor.activeEnabled = false;
		return;
	}
	bool environmentHealthy = true;
	std::string environmentDiagnostic;
	const auto healthPath = std::filesystem::weakly_canonical(m_paths.environmentRoot).parent_path() /
		".plugin-env-health.json";
	if (std::filesystem::is_regular_file(healthPath))
	{
		try
		{
			std::ifstream healthFile(healthPath, std::ios::binary);
			Json health;
			healthFile >> health;
			environmentHealthy = health.at("healthy").get<bool>();
			environmentDiagnostic = health.value("diagnostic", "");
		}
		catch (const std::exception& error)
		{
			environmentHealthy = false;
			environmentDiagnostic = "Cannot read shared Python environment health: " +
				std::string(error.what());
		}
	}
	if (!environmentHealthy)
		next.diagnostic = "Shared Python environment needs repair: " + environmentDiagnostic;
	Json registry;
	try
	{
		file >> registry;
		if (registry.at("schema_version") != 1)
			throw std::runtime_error("Unsupported plugin registry schema.");
		next.generation = registry.at("generation").get<std::uint64_t>();
		std::unordered_set<std::string> providers;
		for (auto it = registry.at("plugins").begin(); it != registry.at("plugins").end(); ++it)
		{
			if (!providers.insert(FoldProvider(it.key())).second)
				throw std::runtime_error("Installed providers collide by case.");
		}
		for (auto it = registry.at("plugins").begin(); it != registry.at("plugins").end(); ++it)
		{
			try
			{
				const Json& record = it.value();
				const Json& manifest = record.at("manifest");
				const auto nameSpace = manifest.at("namespace").get<std::string>();
				const auto version = manifest.at("version").get<std::string>();
				const auto digest = manifest.at("manifest_digest").get<std::string>();
				if (!SafeNamespace(nameSpace) || !SafeVersion(version) || !SafeDigest(digest) ||
				    it.key() != nameSpace)
					throw std::runtime_error("Unsafe provider or package identity.");
				const auto root = m_paths.storeRoot / nameSpace / "versions" / version / digest;
				Json descriptor = manifest;
				descriptor["package_root"] = root.string();
				descriptor["python_root"] = (root / manifest.at("python_root").get<std::string>()).string();
				descriptor["config_path"] = (m_paths.storeRoot / nameSpace / "config.jsonc").string();
				descriptor["generation"] = record.at("generation");
				descriptor["desired_enabled"] = record.at("enabled");
				descriptor["active_enabled"] = record.at("enabled");
				descriptor["pending_restart"] = record.value("pending_restart", false);
				descriptor["diagnostic"] = record.value("diagnostic", "");
				auto parsed = ReadDescriptor(descriptor);
				if (!std::filesystem::is_regular_file(root / "manifest.json"))
				{
					parsed.activeEnabled = false;
					parsed.diagnostic = "Installed package version is missing.";
				}
				if (!environmentHealthy && !manifest.at("dependencies").empty())
				{
					parsed.activeEnabled = false;
					parsed.diagnostic = "Shared Python environment needs repair: " + environmentDiagnostic;
				}
				next.plugins.push_back(std::move(parsed));
			}
			catch (const std::exception& error)
			{
				PluginDescriptor unavailable;
				unavailable.nameSpace = it.key();
				unavailable.diagnostic = error.what();
				next.plugins.push_back(std::move(unavailable));
			}
		}
	}
	catch (const std::exception& error)
	{
		m_snapshot.diagnostic = "Invalid plugin registry: " + std::string(error.what());
		for (auto& descriptor : m_snapshot.plugins)
			descriptor.activeEnabled = false;
		return;
	}
	for (const auto& previous : m_snapshot.plugins)
	{
		if (m_seenPython.contains(previous.nameSpace) &&
		    std::none_of(next.plugins.begin(), next.plugins.end(),
			[&previous](const PluginDescriptor& current)
			{
				return current.nameSpace == previous.nameSpace;
			}))
		{
			const bool hasPython = std::any_of(previous.contributions.begin(), previous.contributions.end(),
				[](const Contribution& contribution)
				{
					return contribution.kind == ContributionKind::Script ||
					       contribution.kind == ContributionKind::Command;
				});
			if (hasPython)
				m_restartRequired.insert(previous.nameSpace);
		}
	}
	for (auto& descriptor : next.plugins)
	{
		const bool descriptorHasPython = std::any_of(descriptor.contributions.begin(),
			descriptor.contributions.end(), [](const Contribution& contribution)
			{
				return contribution.kind == ContributionKind::Script ||
				       contribution.kind == ContributionKind::Command;
			});
		if (descriptor.activeEnabled && descriptorHasPython)
			m_seenPython.insert(descriptor.nameSpace);
		for (const auto& previous : m_snapshot.plugins)
		{
			if (previous.nameSpace != descriptor.nameSpace ||
			    previous.manifestDigest == descriptor.manifestDigest)
				continue;
			const bool hasPython = std::any_of(previous.contributions.begin(), previous.contributions.end(),
				[](const Contribution& contribution)
				{
					return contribution.kind == ContributionKind::Script ||
					       contribution.kind == ContributionKind::Command;
				});
			if (hasPython)
				m_restartRequired.insert(descriptor.nameSpace);
		}
		if (m_restartRequired.contains(descriptor.nameSpace))
		{
			descriptor.pendingRestart = true;
			descriptor.activeEnabled = false;
		}
	}
	m_snapshot = std::move(next);
}

namespace
{
std::filesystem::path ResolvePackagePath(const std::filesystem::path& packageRoot,
	                                     const std::filesystem::path& relativePath, bool directory)
{
	if (relativePath.empty() || relativePath.is_absolute() || relativePath.has_root_name())
		throw std::runtime_error("Plugin asset path must be relative.");
	for (const auto& part : relativePath)
	{
		if (part == ".." || part == ".")
			throw std::runtime_error("Plugin asset path may not contain traversal.");
	}
	std::error_code error;
	const auto root = std::filesystem::canonical(packageRoot, error);
	if (error)
		throw std::runtime_error("Plugin package root is unavailable.");
	const auto resolved = std::filesystem::canonical(root / relativePath, error);
	if (error)
		throw std::runtime_error("Plugin asset is unavailable.");
	auto rootIt = root.begin();
	auto pathIt = resolved.begin();
	for (; rootIt != root.end() && pathIt != resolved.end(); ++rootIt, ++pathIt)
	{
		if (*rootIt != *pathIt)
			throw std::runtime_error("Plugin asset escapes its package root.");
	}
	if (rootIt != root.end())
		throw std::runtime_error("Plugin asset escapes its package root.");
	if (directory ? !std::filesystem::is_directory(resolved)
	              : !std::filesystem::is_regular_file(resolved))
		throw std::runtime_error("Plugin asset has an unexpected file type.");
	return resolved;
}
} // namespace

std::filesystem::path PluginManager::ResolveAssetPath(
	const std::filesystem::path& packageRoot, const std::filesystem::path& relativePath)
{
	return ResolvePackagePath(packageRoot, relativePath, false);
}

std::filesystem::path PluginManager::ResolveDirectoryPath(
	const std::filesystem::path& packageRoot, const std::filesystem::path& relativePath)
{
	return ResolvePackagePath(packageRoot, relativePath, true);
}

} // namespace neurus::plugin
