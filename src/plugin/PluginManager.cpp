#include "plugin/PluginManager.hpp"

#include "platform/PlatformProcess.hpp"
#include "platform/PlatformPaths.hpp"
#include "platform/PlatformFile.hpp"
#include "plugin/neurus_plugin_config.hpp"
#include "plugin/resource_types.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <limits>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

namespace neurus::plugin
{
namespace
{

using Json = nlohmann::json;
using Document = nlohmann::ordered_json;

std::string Utf8Path(const std::filesystem::path& path)
{
	const auto encoded = path.u8string();
	return {encoded.begin(), encoded.end()};
}

std::filesystem::path FromUtf8(const std::string& value)
{
	return std::filesystem::path(std::u8string(value.begin(), value.end()));
}

std::vector<int> VersionParts(const std::string& text)
{
	if (text.empty() || text.back() == '.')
		throw std::runtime_error("Invalid provider version: " + text);
	std::vector<int> parts;
	std::size_t start = 0;
	while (start < text.size())
	{
		const auto end = text.find('.', start);
		const auto part = text.substr(start, end == std::string::npos ? end : end - start);
		if (part.empty() || !std::all_of(part.begin(), part.end(), [](unsigned char c) { return c >= '0' && c <= '9'; }))
			throw std::runtime_error("Invalid provider version: " + text);
		const auto digits = part.find_first_not_of('0');
		const auto normalized = digits == std::string::npos ? std::string("0") : part.substr(digits);
		if (normalized.size() > 10 || (normalized.size() == 10 && normalized > "2147483647"))
			throw std::runtime_error("Invalid provider version: " + text);
		parts.push_back(std::stoi(normalized));
		if (end == std::string::npos) break;
		start = end + 1;
	}
	return parts;
}

bool MatchesVersion(const std::string& version, const std::string& range)
{
	const auto actual = VersionParts(version);
	std::size_t start = 0;
	bool allMatch = true;
	if (range.empty()) throw std::runtime_error("Empty provider constraint");
	while (start < range.size())
	{
		const auto end = range.find(',', start);
		const auto clause = range.substr(start, end == std::string::npos ? end : end - start);
		const auto first = clause.find_first_not_of(" \t");
		if (first == std::string::npos) throw std::runtime_error("Invalid provider constraint: " + range);
		const auto trimmed = clause.substr(first, clause.find_last_not_of(" \t") - first + 1);
		std::string op;
		for (const auto* candidate : {">=", "<=", "==", "!=", "~=", ">", "<"})
			if (trimmed.starts_with(candidate)) { op = candidate; break; }
		if (op.empty()) throw std::runtime_error("Invalid provider constraint: " + range);
		auto raw = trimmed.substr(op.size());
		const auto number = raw.find_first_not_of(" \t");
		if (number == std::string::npos) throw std::runtime_error("Invalid provider constraint: " + range);
		raw = raw.substr(number);
		while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) raw.pop_back();
		const auto expected = VersionParts(raw);
		auto left = actual, right = expected;
		left.resize(std::max(left.size(), right.size()));
		right.resize(left.size());
		const bool match = op == ">=" ? left >= right : op == "<=" ? left <= right :
			op == "==" ? left == right : op == "!=" ? left != right :
			op == ">" ? left > right : op == "<" ? left < right :
			left >= right && (expected.size() == 1 ? actual.front() == expected.front() :
				actual.size() >= expected.size() - 1 &&
				std::equal(expected.begin(), expected.end() - 1, actual.begin()));
		// Validate every clause before evaluating the full range, even when an
		// earlier clause already fails for this version.
		allMatch = allMatch && match;
		if (end == std::string::npos) break;
		start = end + 1;
		if (start == range.size()) throw std::runtime_error("Invalid provider constraint: " + range);
	}
	return allMatch;
}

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
	try { return !VersionParts(value).empty(); }
	catch (const std::runtime_error&) { return false; }
}

bool SafeDigest(const std::string& value)
{
	return value.size() == 64 && std::all_of(value.begin(), value.end(), [](char character)
	{
		return (character >= '0' && character <= '9') ||
		       (character >= 'a' && character <= 'f');
	});
}

bool SafeExportId(const std::string& id)
{
	if (id.empty() || !((id.front() >= 'a' && id.front() <= 'z') ||
	                    (id.front() >= 'A' && id.front() <= 'Z')))
		return false;
	return std::all_of(id.begin(), id.end(), [](char ch)
	{
		return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
		       (ch >= '0' && ch <= '9') || ch == '_';
	});
}

bool RegisteredType(const std::string& type)
{
	return std::binary_search(pluginResourceTypes.begin(), pluginResourceTypes.end(), type);
}

bool SafeExternalId(const std::string& id)
{
	const auto separator = id.find(':');
	return separator != std::string::npos && id.find(':', separator + 1) == std::string::npos &&
	       SafeNamespace(id.substr(0, separator)) && SafeExportId(id.substr(separator + 1));
}

std::string SafeLibrarySource(const Json& item)
{
	if (!item.is_object() || !item.contains("source") || !item.at("source").is_string())
		throw std::runtime_error("Invalid library source metadata.");
	const auto source = item.at("source").get<std::string>();
	if (source.empty() || source.front() == '/' || source.find('\\') != std::string::npos ||
	    source.find(':') != std::string::npos || !source.ends_with(".neurus.json"))
		throw std::runtime_error("Unsafe library source: " + source);
	std::size_t start = 0;
	while (start < source.size())
	{
		const auto end = source.find('/', start);
		const auto part = source.substr(start, end == std::string::npos ? end : end - start);
		const auto folded = FoldProvider(part);
		const auto stem = folded.substr(0, folded.find('.'));
		if (part.empty() || part == "." || part == ".." || part.back() == '.' ||
		    part.back() == ' ' || stem == "con" || stem == "prn" ||
		    stem == "aux" || stem == "nul" ||
		    (stem.size() == 4 && (stem.starts_with("com") || stem.starts_with("lpt")) &&
		     stem.back() >= '1' && stem.back() <= '9'))
			throw std::runtime_error("Unsafe library source: " + source);
		if (end == std::string::npos) break;
		start = end + 1;
	}
	return source;
}

PluginDescriptor ReadDescriptor(const Json& value)
{
	PluginDescriptor descriptor;
	descriptor.name = value.at("name").get<std::string>();
	descriptor.nameSpace = value.at("namespace").get<std::string>();
	descriptor.version = value.at("version").get<std::string>();
	descriptor.displayName = value.at("display_name").get<std::string>();
	descriptor.packageRoot = FromUtf8(value.at("package_root").get<std::string>());
	descriptor.pythonRoot = FromUtf8(value.at("python_root").get<std::string>());
	descriptor.configPath = FromUtf8(value.at("config_path").get<std::string>());
	if (value.contains("tests") && value["tests"].is_object() && !value["tests"].empty())
	{
		const auto& tests = value["tests"];
		descriptor.testsPath = FromUtf8(tests.value("path", "tests"));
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
	const auto providers = value.value("provider_dependencies", Json::object());
	if (!providers.is_object()) throw std::runtime_error("Invalid provider dependencies.");
	for (auto it = providers.begin(); it != providers.end(); ++it)
	{
		if (!SafeNamespace(it.key()) || FoldProvider(it.key()) == FoldProvider(descriptor.nameSpace) ||
		    !it.value().is_string())
			throw std::runtime_error("Invalid provider dependency: " + it.key());
		const auto constraint = it.value().get<std::string>();
		(void)MatchesVersion("0", constraint); // Validate syntax even if the provider is missing.
		for (const auto& [existing, ignored] : descriptor.providerDependencies)
			if (FoldProvider(existing) == FoldProvider(it.key()))
				throw std::runtime_error("Ambiguous provider dependency: " + it.key());
		descriptor.providerDependencies.emplace(it.key(), constraint);
	}
	if (descriptor.testsPath && (descriptor.testsRunner != "unittest" ||
	    (descriptor.testsMode != "unit" && descriptor.testsMode != "host")))
		throw std::runtime_error("Invalid plugin test runner or mode.");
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
	const Json libraries = value.value("libraries", Json::array());
	const Json exports = value.value("exports", Json::array());
	if (!libraries.is_array() || !exports.is_array())
		throw std::runtime_error("Invalid library index arrays.");
	std::set<std::string> sources;
	std::set<std::string> exactSources;
	for (const auto& item : libraries)
	{
		const auto source = SafeLibrarySource(item);
		if (!sources.insert(FoldProvider(source)).second)
			throw std::runtime_error("Duplicate library source: " + source);
		exactSources.insert(source);
		descriptor.libraries.push_back({FromUtf8(source)});
	}
	std::map<std::string, std::string> ids;
	for (const auto& item : exports)
	{
		if (!item.is_object() || !item.contains("id") || !item.at("id").is_string() ||
		    !item.contains("type") || !item.at("type").is_string() ||
		    !item.contains("uid") || !item.at("uid").is_number_integer())
			throw std::runtime_error("Invalid typed export metadata.");
		const auto source = SafeLibrarySource(item);
		if (!exactSources.contains(source))
			throw std::runtime_error("Export source is not a declared library: " + source);
		const auto id = item.at("id").get<std::string>();
		const auto prefix = descriptor.nameSpace + ":";
		if (!id.starts_with(prefix) || !SafeExportId(id.substr(prefix.size())))
			throw std::runtime_error("Invalid qualified export ID: " + id + " in " + source);
		const auto& uidField = item.at("uid");
		if (uidField.is_number_unsigned() && uidField.get<std::uint64_t>() >
		    static_cast<std::uint64_t>(std::numeric_limits<int>::max()))
			throw std::runtime_error("Invalid typed export UID: " + id + " in " + source);
		const auto uid = uidField.get<std::int64_t>();
		const auto type = item.at("type").get<std::string>();
		if (uid <= 0 || uid >= std::numeric_limits<int>::max())
			throw std::runtime_error("Invalid typed export: " + id + " in " + source);
		if (!RegisteredType(type))
			throw std::runtime_error("Export " + id + " has unregistered type " + type + " in " + source);
		const auto [it, inserted] = ids.emplace(FoldProvider(id), source);
		if (!inserted)
			throw std::runtime_error("Export " + id + " in " + source + " conflicts with " + it->second);
		descriptor.exports.push_back({id, static_cast<int>(uid), type, FromUtf8(source)});
	}
	return descriptor;
}

void VerifyLibraryIndex(PluginDescriptor& descriptor)
{
	for (auto& library : descriptor.libraries)
	{
		const auto source = Utf8Path(library.source);
		const auto path = PluginManager::ResolveAssetPath(descriptor.packageRoot, library.source);
		std::ifstream input(path, std::ios::binary);
		if (!input) throw std::runtime_error("Cannot open library: " + source);
		Document document;
		try { input >> document; }
		catch (const Json::exception& error)
		{
			throw std::runtime_error("Invalid library " + source + ": " + error.what());
		}
		if (!document.is_object() || !document.contains("project") ||
		    !document.at("project").is_object())
			throw std::runtime_error("Invalid project library: " + source);
		const auto& project = document.at("project");
		if (!project.contains("m_resources") || !project.at("m_resources").is_object() ||
		    !project.at("m_resources").contains("resources_") ||
		    !project.at("m_resources").at("resources_").is_array())
			throw std::runtime_error("Invalid resources in " + source);
		struct RecordMetadata { std::string type; bool external = false; };
		std::map<int, RecordMetadata> records;
		for (const auto& record : project.at("m_resources").at("resources_"))
		{
			if (!record.is_object() || !record.contains("key") || !record.at("key").is_number_integer() ||
			    !record.contains("type") || !record.at("type").is_string())
				throw std::runtime_error("Invalid resource metadata in " + source);
			const bool hasData = record.contains("data");
			const bool hasExternal = record.contains("external");
			if (hasData == hasExternal || record.size() != 3 ||
			    (hasData && !record.at("data").is_object()) ||
			    (hasExternal && (!record.at("external").is_string() ||
			                     !SafeExternalId(record.at("external").get<std::string>()))))
				throw std::runtime_error("Invalid local body or external ID in resource record in " + source);
			const auto& keyField = record.at("key");
			if (keyField.is_number_unsigned() && keyField.get<std::uint64_t>() >
			    static_cast<std::uint64_t>(std::numeric_limits<int>::max()))
				throw std::runtime_error("Invalid resource UID in " + source);
			const auto key = keyField.get<std::int64_t>();
			if (key <= 0 || key >= std::numeric_limits<int>::max() ||
			    !records.emplace(static_cast<int>(key),
			                     RecordMetadata{record.at("type").get<std::string>(), hasExternal}).second)
				throw std::runtime_error("Invalid resource UID in " + source);
			const auto& type = record.at("type").get_ref<const std::string&>();
			if (!RegisteredType(type))
				throw std::runtime_error("Unknown resource type " + type + " in " + source);
		}
		const auto& pool = project.at("m_resources");
		if (!pool.contains("next_uid") || !pool.at("next_uid").is_number_integer())
			throw std::runtime_error("Invalid resource pool next_uid in " + source);
		const auto& nextField = pool.at("next_uid");
		if (nextField.is_number_unsigned() && nextField.get<std::uint64_t>() >
		    static_cast<std::uint64_t>(std::numeric_limits<int>::max()))
			throw std::runtime_error("Invalid resource pool next_uid in " + source);
		const auto nextUid = nextField.get<std::int64_t>();
		if (nextUid <= (records.empty() ? 0 : records.rbegin()->first) ||
		    nextUid < 1 || nextUid > std::numeric_limits<int>::max())
			throw std::runtime_error("Invalid resource pool next_uid in " + source);
		Document documentExports = Document::array();
		if (project.contains("proj_exports"))
		{
			const auto& component = project.at("proj_exports");
			if (!component.is_object() || !component.contains("exports") || !component.at("exports").is_array())
				throw std::runtime_error("Invalid exports in " + source);
			documentExports = component.at("exports");
		}
		std::map<std::string, const Export*> indexed;
		for (const auto& item : descriptor.exports)
			if (item.source == library.source)
				indexed.emplace(FoldProvider(item.id.substr(descriptor.nameSpace.size() + 1)), &item);
		if (documentExports.size() != indexed.size())
			throw std::runtime_error("Stale export index in " + source);
		std::set<std::string> seenDocumentIds;
		for (const auto& item : documentExports)
		{
			if (!item.is_object() || item.size() != 3 || !item.contains("id") || !item.at("id").is_string() ||
			    !item.contains("uid") || !item.at("uid").is_number_integer() ||
			    !item.contains("type") || !item.at("type").is_string())
				throw std::runtime_error("Invalid export metadata in " + source);
			const auto id = item.at("id").get<std::string>();
			if (!SafeExportId(id) || !seenDocumentIds.insert(FoldProvider(id)).second)
				throw std::runtime_error("Duplicate or invalid export ID " + id + " in " + source);
			const auto found = indexed.find(FoldProvider(id));
			const auto& uidField = item.at("uid");
			if (uidField.is_number_unsigned() && uidField.get<std::uint64_t>() >
			    static_cast<std::uint64_t>(std::numeric_limits<int>::max()))
				throw std::runtime_error("Invalid export UID in " + source);
			const auto uid = uidField.get<std::int64_t>();
			const auto type = item.at("type").get<std::string>();
			if (!RegisteredType(type))
				throw std::runtime_error("Export " + id + " has unregistered type " + type + " in " + source);
			if (uid <= 0 || uid >= std::numeric_limits<int>::max() || found == indexed.end() ||
			    found->second->id != descriptor.nameSpace + ":" + id ||
			    found->second->uid != uid || found->second->type != type ||
			    records.find(static_cast<int>(uid)) == records.end() ||
			    records.at(static_cast<int>(uid)).type != type ||
			    records.at(static_cast<int>(uid)).external)
				throw std::runtime_error("Stale or mismatched export " + id + " in " + source);
		}
		library.document = std::make_shared<const Document>(std::move(document));
	}
}

Json Invoke(const PluginPaths& paths, const std::vector<std::string>& arguments)
{
	std::vector<std::string> args = {"-I", Utf8Path(paths.helperScript),
		"--store", Utf8Path(paths.storeRoot), "--environment", Utf8Path(paths.environmentRoot),
		"--cli", Utf8Path(paths.cliExecutable)};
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
	const std::string validationEnvironment = EnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV");
	if (!validationEnvironment.empty() && (overrideRoot.empty() ||
	    !FromUtf8(validationEnvironment).is_absolute() ||
	    !FromUtf8(overrideRoot).is_absolute()))
		throw std::invalid_argument("Staged plugin validation requires absolute NEURUS_PLUGIN_ROOT and NEURUS_PLUGIN_VALIDATION_ENV.");
	const auto executableDirectory = CurrentExecutablePath().parent_path();
	auto helper = executableDirectory / "res" / "plugin" / "host_installer.py";
	std::error_code error;
	if (!std::filesystem::is_regular_file(helper, error))
		helper = executableDirectory.parent_path() / "res" / "plugin" / "host_installer.py";
	return {overrideRoot.empty() ? NeurusConfigDirectory() / "plugins"
	                             : FromUtf8(overrideRoot),
	        NEURUS_PLUGIN_PYTHON_EXECUTABLE,
	        helper,
	        validationEnvironment.empty() ? FromUtf8(NEURUS_PLUGIN_ENVIRONMENT)
	                                      : FromUtf8(validationEnvironment),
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

void PluginManager::SetInterpreterActive(bool active)
{
	m_interpreterActive = active;
	if (!active)
	{
		m_loadedPythonRevisions.clear();
		m_restartRequired.clear();
	}
}

void PluginManager::MarkPythonPackageLoaded(const std::string& nameSpace, const std::string& digest)
{
	// Keep the first mounted revision as the interpreter's baseline: refreshes
	// cannot replace an already imported package in sys.modules.
	m_loadedPythonRevisions.try_emplace(nameSpace, digest);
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

std::pair<std::vector<std::pair<std::string, std::string>>,
          std::vector<std::pair<std::string, std::vector<std::string>>>>
PluginManager::ProviderPlan(const std::string& nameSpace) const
{
	using Roots = std::vector<std::pair<std::string, std::string>>;
	using Edges = std::vector<std::pair<std::string, std::vector<std::string>>>;
	Roots roots;
	Edges edges;
	std::unordered_set<std::string> visited, visiting;
	const auto visit = [&](const auto& self, const std::string& providerName) -> void
	{
		if (visited.contains(providerName)) return;
		if (!visiting.insert(providerName).second)
			throw std::runtime_error("Provider dependency cycle at " + providerName);
		const auto provider = Info(providerName);
		if (!provider || !provider->activeEnabled)
			throw std::runtime_error("Required provider " + providerName + " is not enabled");
		std::vector<std::string> direct;
		for (const auto& [dependency, constraint] : provider->providerDependencies)
		{
			(void)constraint;
			self(self, dependency);
			direct.push_back(dependency);
		}
		visiting.erase(providerName);
		visited.insert(providerName);
		edges.emplace_back(providerName, std::move(direct));
		if (providerName != nameSpace && std::filesystem::is_directory(provider->pythonRoot))
		{
			const auto hasPython = std::any_of(
				std::filesystem::recursive_directory_iterator(provider->pythonRoot),
				std::filesystem::recursive_directory_iterator(),
				[](const std::filesystem::directory_entry& item)
				{
				return item.is_regular_file() && item.path().extension() == ".py";
				});
			if (hasPython) roots.emplace_back(providerName, Utf8Path(provider->pythonRoot));
		}
	};
	visit(visit, nameSpace);
	return {std::move(roots), std::move(edges)};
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
	return Run({"install", Utf8Path(source)}, true);
}

LifecycleResult PluginManager::Update(const std::string& nameSpace,
	                                  const std::filesystem::path& source)
{
	return Run({"update", nameSpace, Utf8Path(source)}, true);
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
	return Run({"validate", Utf8Path(source), staticOnly ? "--static-only" : "--full"}, false);
}

LifecycleResult PluginManager::Schedule(const std::string& action,
	                                    const std::string& nameSpace,
	                                    const std::filesystem::path& source)
{
	return Run({"schedule", action, nameSpace, Utf8Path(source)}, true);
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
		m_snapshot.diagnostic = "Cannot open plugin registry: " + Utf8Path(registryPath);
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
				descriptor["package_root"] = Utf8Path(root);
				descriptor["python_root"] = Utf8Path(root / FromUtf8(manifest.at("python_root").get<std::string>()));
				descriptor["config_path"] = Utf8Path(m_paths.storeRoot / nameSpace / "config.jsonc");
				descriptor["generation"] = record.at("generation");
				descriptor["desired_enabled"] = record.at("enabled");
				descriptor["active_enabled"] = record.at("enabled");
				descriptor["pending_restart"] = record.value("pending_restart", false);
				descriptor["diagnostic"] = record.value("diagnostic", "");
				auto parsed = ReadDescriptor(descriptor);
				const auto identity = nameSpace + ":" + version + ":" + digest;
				const auto cached = m_librarySnapshots.find(identity);
				if (cached != m_librarySnapshots.end())
				{
					if (cached->second.first != manifest.dump())
						throw std::runtime_error("Installed library index changed without a new package revision.");
					parsed.libraries = cached->second.second;
				}
				else
				{
					VerifyLibraryIndex(parsed);
					m_librarySnapshots.emplace(identity,
					                        std::make_pair(manifest.dump(), parsed.libraries));
				}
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
				if (parsed.pendingRestart) parsed.activeEnabled = false;
				next.plugins.push_back(std::move(parsed));
			}
			catch (const std::exception& error)
			{
				PluginDescriptor unavailable;
				unavailable.nameSpace = it.key();
				if (it.value().is_object())
				{
					if (it.value().contains("enabled") && it.value().at("enabled").is_boolean())
						unavailable.desiredEnabled = it.value().at("enabled").get<bool>();
					if (it.value().contains("generation") && it.value().at("generation").is_number_unsigned())
						unavailable.generation = it.value().at("generation").get<std::uint64_t>();
				}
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
		if (m_interpreterActive && m_loadedPythonRevisions.contains(previous.nameSpace) &&
		    std::none_of(next.plugins.begin(), next.plugins.end(),
			[&previous](const PluginDescriptor& current)
			{
				return current.nameSpace == previous.nameSpace;
			}))
		{
			m_restartRequired.insert(previous.nameSpace);
		}
	}
	for (auto& descriptor : next.plugins)
	{
		const auto mounted = m_loadedPythonRevisions.find(descriptor.nameSpace);
		if (m_interpreterActive && mounted != m_loadedPythonRevisions.end() &&
		    mounted->second != descriptor.manifestDigest)
			m_restartRequired.insert(descriptor.nameSpace);
		if (m_restartRequired.contains(descriptor.nameSpace))
		{
			descriptor.pendingRestart = true;
			descriptor.activeEnabled = false;
		}
	}
	// Resolve the declared provider graph against this refresh's complete
	// snapshot. Do not infer references from parsed project bodies here.
	std::map<std::string, std::size_t> byProvider;
	for (std::size_t i = 0; i < next.plugins.size(); ++i)
		byProvider.emplace(next.plugins[i].nameSpace, i);
	std::vector<int> state(next.plugins.size());
	std::vector<std::size_t> order;
	std::function<void(std::size_t, std::string)> visit = [&](std::size_t index, std::string chain)
	{
		if (state[index] == 2) return;
		auto& descriptor = next.plugins[index];
		if (state[index] == 1)
		{
			descriptor.activeEnabled = false;
			descriptor.diagnostic = "Provider dependency cycle: " + chain + " -> " + descriptor.nameSpace;
			return;
		}
		state[index] = 1;
		const auto path = chain.empty() ? descriptor.nameSpace : chain + " -> " + descriptor.nameSpace;
		for (const auto& [provider, constraint] : descriptor.providerDependencies)
		{
			const auto found = byProvider.find(provider);
			if (found == byProvider.end())
			{
				descriptor.activeEnabled = false;
				descriptor.diagnostic = "Missing provider: " + path + " -> " + provider + " (" + constraint + ")";
				continue;
			}
			if (state[found->second] == 1)
			{
				descriptor.activeEnabled = false;
				descriptor.diagnostic = "Provider dependency cycle: " + path + " -> " + provider;
				continue;
			}
			visit(found->second, path);
			const auto& dependency = next.plugins[found->second];
			if (!dependency.activeEnabled)
			{
				descriptor.activeEnabled = false;
				if (dependency.pendingRestart) descriptor.pendingRestart = true;
				descriptor.diagnostic = "Inactive provider: " + path + " -> " + provider +
					" (" + dependency.diagnostic + ")";
			}
			else
			{
				try
				{
					if (!MatchesVersion(dependency.version, constraint))
					{
						descriptor.activeEnabled = false;
						descriptor.diagnostic = "Incompatible provider: " + path + " -> " + provider +
							" requires " + constraint + ", found " + dependency.version;
					}
				}
				catch (const std::exception& error)
				{
					descriptor.activeEnabled = false;
					descriptor.diagnostic = error.what();
				}
			}
		}
		state[index] = 2;
		order.push_back(index);
	};
	for (std::size_t i = 0; i < next.plugins.size(); ++i) visit(i, "");
	for (auto& descriptor : next.plugins)
		if (descriptor.desiredEnabled && !descriptor.activeEnabled && !descriptor.diagnostic.empty())
		{
			if (!next.diagnostic.empty()) next.diagnostic += "\n";
			next.diagnostic += descriptor.nameSpace + ": " + descriptor.diagnostic;
		}
	std::vector<PluginDescriptor> sorted;
	sorted.reserve(order.size());
	for (const auto index : order) sorted.push_back(std::move(next.plugins[index]));
	next.plugins = std::move(sorted);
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
