/**
 * @file NeuralManifest.hpp
 * @brief Typed neural pass port manifest parsed from the Python declaration JSON.
 *
 * A compiled neural shader carries its ordered port declarations alongside the
 * Python source. The manifest is the graph-facing contract: images use the
 * shared graph formats and usages, while cameras and buffers remain typed
 * inputs. Parsing and validation reject ambiguous or unsupported declarations
 * before they reach graph reconciliation or upload.
 */

#pragma once

#include "asset/data/render_graph/CPUPorts.hpp"

#include <cereal/cereal.hpp>
#include <cereal/types/string.hpp>
#include <cereal/types/variant.hpp>
#include <cereal/types/vector.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace neurus {

class ShaderData;

/// @brief Kind of one declared neural pass input (outputs are always images).
enum class NeuralPortKind
{
	Image,
	Camera,
	Buffer,
};

/// @brief One image/buffer shape dimension: a positive integer extent or a shared symbol.
using NeuralDimension = std::variant<std::int64_t, std::string>;

/// @brief One ordered neural port declaration.
struct NeuralPortSpec
{
	NeuralPortKind kind = NeuralPortKind::Image;
	std::string name;
	std::string type;          ///< Socket type: sampler2D/usampler2D, image2D, CameraUBO, StorageBuffer/UniformBuffer
	std::string modelDType;    ///< Model-facing dtype; for buffers the actual zero-copy layout dtype
	std::string storageDType;  ///< Graph image storage dtype; for buffers equal to modelDType
	std::vector<NeuralDimension> shape;
	GraphFormat format = GraphFormat::None;
	GraphUsage usage = GraphUsage::Logical;

	bool operator==(const NeuralPortSpec&) const = default;

	template<class Archive>
	void serialize(Archive& ar)
	{
		auto field = [&]<class Enum>(const char* key, Enum& value, Enum last) {
			auto raw = static_cast<std::uint32_t>(value);
			ar(cereal::make_nvp(key, raw));
			if constexpr (Archive::is_loading::value)
			{
				if (raw > static_cast<std::uint32_t>(last))
					throw cereal::Exception(std::string("Invalid neural port field: ") + key);
				value = static_cast<Enum>(raw);
			}
		};
		field("kind", kind, NeuralPortKind::Buffer);
		ar(cereal::make_nvp("name", name),
		   cereal::make_nvp("type", type),
		   cereal::make_nvp("modelDType", modelDType),
		   cereal::make_nvp("storageDType", storageDType),
		   cereal::make_nvp("shape", shape));
		field("format", format, GraphFormat::R32Sfloat);
		field("usage", usage, GraphUsage::DepthSampled);
	}
};

/// @brief Ordered inputs and outputs of one compiled neural pass.
struct NeuralManifest
{
	std::vector<NeuralPortSpec> inputs;
	std::vector<NeuralPortSpec> outputs;

	bool operator==(const NeuralManifest&) const = default;

	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::make_nvp("inputs", inputs),
		   cereal::make_nvp("outputs", outputs));
	}
};

/// @brief Published neural program: compiled Python source and its manifest.
struct NeuralProgram
{
	std::string source;
	NeuralManifest manifest;

	bool operator==(const NeuralProgram&) const = default;

	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::make_nvp("source", source),
		   cereal::make_nvp("manifest", manifest));
	}
};

/// @brief Parses and validates the manifest JSON emitted by Python `runtime.describe`.
/// @throws std::invalid_argument for malformed JSON or an invalid declaration.
NeuralManifest ParseNeuralManifest(std::string_view json);

/// @brief Serializes a manifest to the same ordered JSON schema Python emits.
std::string SerializeNeuralManifest(const NeuralManifest& manifest);

/// @brief Default identity neural pass: image -> outputImage, both rgba16f/float16.
NeuralManifest IdentityNeuralManifest();

/// @brief Returns the manifest of a compiled neural shader, or null when absent or not neural.
const NeuralManifest* CompiledNeuralManifest(const ShaderData& shader);
inline const NeuralManifest* CompiledNeuralManifest(const ShaderData* shader)
{
	return shader ? CompiledNeuralManifest(*shader) : nullptr;
}

/// @brief Builds the graph port contract from a compiled manifest, inputs then outputs.
CPUPorts NeuralPassPorts(const NeuralManifest& manifest);

/// @brief Parses a neural graph format name, or nullopt when unsupported.
std::optional<GraphFormat> ParseNeuralFormat(std::string_view name);
/// @brief Parses a neural graph usage name, or nullopt when unsupported.
std::optional<GraphUsage> ParseNeuralUsage(std::string_view name);
/// @brief Returns the manifest name of a format; empty for unsupported graph formats.
std::string_view NeuralFormatName(GraphFormat format);
/// @brief Returns the manifest name of a usage; empty for the logical usage.
std::string_view NeuralUsageName(GraphUsage usage);

/// @brief Static facts for one graph image format supported by neural ports.
struct NeuralFormatInfo
{
	std::uint32_t channels = 0;
	std::uint32_t bytesPerPixel = 0;
	std::string_view storageDType;
	std::string_view inputType;
	GraphUsage defaultUsage = GraphUsage::Logical;

	bool operator==(const NeuralFormatInfo&) const = default;
};

/// @brief Returns the format table entry, or nullopt for a non-image format.
std::optional<NeuralFormatInfo> QueryNeuralFormat(GraphFormat format);

} // namespace neurus
