#pragma once

#include "asset/data/shader/ShaderStage.hpp"
#include "asset/data/shader/ShaderUnit.hpp"
#include "asset/data/AssetPath.hpp"

#include <cereal/types/base_class.hpp>
#include <cereal/types/string.hpp>
#include <cereal/types/unordered_map.hpp>

#include "core/Serialize.hpp"
#include "core/UID.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

namespace neurus
{
class ResourceOutputArchive;

/**
 * @brief CPU-side shader bundle: a name and one ShaderUnit per stage.
 *
 * `ShaderData` is the UID-tagged document a script addresses. The CPU Shader module's
 * `RenderShader` (vertex + fragment), `ComputeShader` (compute), and
 * `NeuralShader` (Python source) are its concrete leaves. A `ShaderUnit` is a
 * stage inside a bundle and is never pooled on its own; the NEURAL unit keeps
 * Python source and its last published copy in `ShaderUnit::m_compiledCode`.
 *
 * @note Non-copyable, non-movable (UID semantics - held via shared_ptr).
 * @note Editable contents belong to the main thread. Render requests copy upload
 *       values; asynchronous consumers only read this resource's stable UID.
 */
class ShaderData : public UID
{
public:
	/**
	 * @brief Constructs a shader bundle with a human-readable name.
	 * @param name Human-readable name (for logging and the pool registry).
	 */
	explicit ShaderData(std::string name = "");
	virtual ~ShaderData() = default;

	// Non-copyable / non-movable (inherits UID semantics).
	ShaderData(const ShaderData&) = delete;
	ShaderData& operator=(const ShaderData&) = delete;
	ShaderData(ShaderData&&) = delete;
	ShaderData& operator=(ShaderData&&) = delete;

	/**
	 * @brief Returns the bundle's primary shader stage.
	 * @return VERTEX for a render shader, COMPUTE for a compute shader, or
	 *         NEURAL for a Python pass.
	 */
	virtual ShaderType GetType() const = 0;

	/**
	 * @brief Cereal serialization - identity plus the human-readable name.
	 *
	 * Concrete leaves forward this base, serialize their own source paths, then
	 * serialize the per-stage content.
	 *
	 * @tparam Archive Cereal archive type (input or output).
	 * @param ar Archive to serialize to/from.
	 */
	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::base_class<UID>(this), cereal::make_nvp("m_name", sh_name));
	}

	/// Discover include edges before the archive chooses any destination paths.
	void PrepareSourceExport(const ResourceOutputArchive& output, bool deferred = false) const;

	/// Resolve an explicitly named application shader, never search ancestor directories.
	static std::string ResolveSourcePath(const std::string& path);

	/**
	 * @brief Reads and expands shader source without modifying any stage or compiling it.
	 * @param path Source path to resolve and read.
	 * @param error Receives an open/read/empty-file failure; cleared on entry.
	 * @return Source text, or nullopt on failure. Failures log when no error sink is provided.
	 */
	static std::optional<std::string> ReadSource(const AssetPath& path, std::string* error = nullptr);

	/** @brief True when every required stage has compiled bytecode; editable source may be unfinished. */
	virtual bool IsValid() const;
	/// True for an owned semantic graph draft, even when it cannot yet produce SPIR-V.
	bool HasGraphDraft() const;

	/** @brief Returns true if the bundle has the given stage. */
	bool HasStage(ShaderType type) const;

	/**
	 * @brief Returns the stage's unit, or nullptr when the stage is absent.
	 *
	 * Unlike GetStage(), this never default-inserts a stage.
	 */
	ShaderUnit* FindStage(ShaderType type);
	const ShaderUnit* FindStage(ShaderType type) const;

	/** @brief Returns a mutable reference to a stage, default-inserting it. */
	ShaderUnit& GetStage(ShaderType type);
	/** @brief Const overload of GetStage; throws if the stage is absent. */
	const ShaderUnit& GetStage(ShaderType type) const;

	/**
	 * @brief Converts a ShaderType to its string representation.
	 * @param type The shader stage type.
	 * @return "VERTEX", "FRAGMENT", "COMPUTE" or "GEOMETRY".
	 */
	static std::string TypeToString(ShaderType type);

	/** @brief Returns the human-readable name. */
	const std::string& GetName() const { return sh_name; }

	/** @brief Sets the human-readable name (and the pool registry key, by caller). */
	void SetName(std::string name) { sh_name = std::move(name); }

	/** @brief Returns the last error message, if any. */
	const std::string& GetErrorMessage() const { return sh_errorMessage; }

	/** @brief Monotonic version; bumped on each successful compile. */
	int  GetVersion() const { return sh_version; }
	void BumpVersion() { sh_version++; }

protected:
	/** @brief Expands quoted includes relative to a stage source in any asset store. */
	static std::string ExpandSourceIncludes(const AssetPath& path, const std::string& source);

	std::string sh_name;          ///< Human-readable shader name
	std::string sh_errorMessage;  ///< Last error message
	int         sh_version = 0;   ///< Version counter for pipeline invalidation

	/** @brief Map of ShaderUnits, keyed by ShaderType. */
	std::unordered_map<ShaderType, ShaderUnit> sh_stages;

};

} // namespace neurus
