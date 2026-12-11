/**
 * @file ShaderData.cpp
 * @brief ShaderData stage access, source file IO and identity.
 */

#include "ShaderData.hpp"

#include "core/Log.hpp"

#include <filesystem>
#include <algorithm>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <stdexcept>

namespace neurus {
namespace
{
std::filesystem::path resolvedSourcePath(const AssetPath& path)
{
	if (path.IsBound()) return path.Resolve();
	return ShaderData::ResolveSourcePath(path.Path());
}

std::string expandSourceIncludes(const AssetPath& sourcePath, const std::string& code,
	std::set<std::filesystem::path>& active, int depth = 0)
{
	if (depth > 16) throw std::invalid_argument("Shader include depth exceeds 16");
	std::istringstream input(code);
	std::string line, result;
	while (std::getline(input, line))
	{
		const auto marker = line.find("#include");
		if (marker != std::string::npos && marker == line.find_first_not_of(" \t"))
		{
			const auto quote = line.find('"', marker + 8);
			const auto end = quote == std::string::npos ? quote : line.find('"', quote + 1);
			if (quote == std::string::npos || end == std::string::npos)
				throw std::invalid_argument("Shader includes require quoted local paths");
			const AssetPath include = sourcePath.Relative(line.substr(quote + 1, end - quote - 1));
			const auto resolved = resolvedSourcePath(include);
			if (!active.insert(resolved).second) throw std::invalid_argument("Shader include cycle");
			std::ifstream file(resolved);
			if (!file) throw std::runtime_error("Cannot read shader include: " + include.Path());
			const std::string contents{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
			result += expandSourceIncludes(include, contents, active, depth + 1);
			active.erase(resolved);
		}
		else result += line + '\n';
		if (result.size() > 1024 * 1024)
			throw std::invalid_argument("Expanded shader exceeds the 1 MiB source limit");
	}
	return result;
}
} // namespace

std::string ShaderData::ExpandSourceIncludes(const AssetPath& path, const std::string& source)
{
	if (source.find("#include") == std::string::npos) return source;
	std::set<std::filesystem::path> active;
	if (!path.empty()) active.insert(resolvedSourcePath(path));
	return expandSourceIncludes(path, source, active);
}

// --------------------------------------
// Constructor - initialises name only; sh_stages starts empty
// --------------------------------------

ShaderData::ShaderData(std::string name)
	: sh_name(std::move(name))
{
}

// --------------------------------------
// Stage accessors
// --------------------------------------

bool ShaderData::IsValid() const
{
	const auto ready = [this](ShaderType type)
	{
		const ShaderUnit* stage = FindStage(type);
		return stage && !stage->spv.empty();
	};
	if (GetType() == ShaderType::COMPUTE)
		return ready(ShaderType::COMPUTE);
	if (GetType() == ShaderType::VERTEX)
		return ready(ShaderType::VERTEX) && ready(ShaderType::FRAGMENT);
	return false;
}

bool ShaderData::HasGraphDraft() const
{
	return std::ranges::any_of(sh_stages, [](const auto& stage) {
		return stage.second.graphAuthored && stage.second.graph;
	});
}

bool ShaderData::HasStage(ShaderType type) const
{
	return sh_stages.count(type) > 0;
}

ShaderUnit* ShaderData::FindStage(ShaderType type)
{
	auto it = sh_stages.find(type);
	return it == sh_stages.end() ? nullptr : &it->second;
}

const ShaderUnit* ShaderData::FindStage(ShaderType type) const
{
	auto it = sh_stages.find(type);
	return it == sh_stages.end() ? nullptr : &it->second;
}

ShaderUnit& ShaderData::GetStage(ShaderType type)
{
	return sh_stages[type];
}

const ShaderUnit& ShaderData::GetStage(ShaderType type) const
{
	return sh_stages.at(type);
}

// --------------------------------------
// Type -> string conversion
// --------------------------------------

std::string ShaderData::TypeToString(ShaderType type)
{
	switch (type)
	{
	case ShaderType::VERTEX:   return "VERTEX";
	case ShaderType::FRAGMENT: return "FRAGMENT";
	case ShaderType::COMPUTE:  return "COMPUTE";
	case ShaderType::GEOMETRY: return "GEOMETRY";
	default:                   return "UNKNOWN";
	}
}

// --------------------------------------
// Source file IO
// --------------------------------------

std::string ShaderData::ResolveSourcePath(const std::string& path)
{
	// Keep the established shader search order: the configured source directory,
	// then ancestors, then the working directory. Absolute paths pass through.
	if (!path.empty()
		&& (path[0] == '/' || path[0] == '\\'
			|| (path.size() > 1 && path[1] == ':')))
	{
		return path;
	}

	std::string relative = path;
	constexpr const char* prefix = "res/shaders/";
	constexpr size_t prefixLength = 12;
	if (relative.size() > prefixLength && relative.compare(0, prefixLength, prefix) == 0)
		relative.erase(0, prefixLength);

	const std::string configured = std::string(NEURUS_SHADER_DIR) + relative;
	if (std::filesystem::exists(configured))
	{
		NEURUS_LOG("[ShaderData] Resolved '" << path << "' -> '" << configured << "'");
		return configured;
	}

	for (const char* ancestor : {"../../../", "../../", "../", ""})
	{
		const std::string candidate = std::string(ancestor) + path;
		if (std::filesystem::exists(candidate))
		{
			NEURUS_LOG("[ShaderData] Resolved '" << path << "' -> '" << candidate << "'");
			return candidate;
		}
	}

	NEURUS_LOG("[ShaderData] Could NOT resolve shader path '" << path << "'");
	return path;
}

std::optional<std::string> ShaderData::ReadSource(const AssetPath& path, std::string* error)
{
	if (error)
		error->clear();
	const auto resolved = resolvedSourcePath(path);
	const auto fail = [&path, &resolved, error](const char* reason) -> std::optional<std::string>
	{
		const std::string message = std::string(reason) + " '" + path.Path()
		                          + "' (resolved to '" + resolved.string() + "')";
		if (error)
			*error = message;
		else
			NEURUS_ERR("[ShaderData] " << message);
		return std::nullopt;
	};

	std::ifstream file(resolved);
	if (!file.is_open())
		return fail("cannot open file");
	std::string source((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	if (file.bad())
		return fail("cannot read file");
	if (source.empty())
		return fail("file is empty");
	if (source.size() > 1024 * 1024)
		throw std::invalid_argument("Shader exceeds the 1 MiB source limit");
	return ExpandSourceIncludes(path, source);
}

} // namespace neurus
