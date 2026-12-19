/**
 * @file ShaderEvents.hpp
 * @brief Event structs for the shader editor pipeline (UI -> Editor -> ShaderController).
 *
 * User intentions capture their owner; concrete edits identify only a pooled shader. CPU edits compile
 * only on an explicit request. Synchronous mesh and pooled-unit contracts
 * remain available to scripts and other Editor handlers.
 */

#pragma once

#include <string>
#include <memory>
#include <cstddef>
#include <vector>
#include <variant>
#include <optional>

#include "asset/data/NeuralManifest.hpp"
#include "asset/data/shader/ShaderStruct.hpp"
#include "asset/data/shader/ShaderGraphData.hpp"
#include "editor/events/AssetEvents.hpp"
#include "editor/contexts/ShaderEditorView.hpp"

namespace neurus {

struct CPUGraphDiagnostic;
struct ShaderUnit;
enum class ShaderType;

/**
 * @brief Identifies which ShaderStruct container is being edited.
 *
 * Maps 1:1 to the public vectors in ShaderStruct.
 */
enum class ShaderSection : int
{
	Attributes    = 0,  ///< AB_list          (S_IO)          - vertex attributes
	PassOutputs   = 1,  ///< pass_list        (S_IO)          - render-pass outputs
	Inputs        = 2,  ///< input_list       (S_Uniform)     - shader-stage inputs
	Outputs       = 3,  ///< output_list      (S_Uniform)     - shader-stage outputs
	Uniforms      = 4,  ///< uniform_list     (S_Uniform)     - single-value uniforms
	StructDefs    = 5,  ///< struct_def_list  (S_StructDef)   - bare struct definitions
	Functions     = 6,  ///< func_list        (S_Func)        - user-defined functions
	PushConstants = 7,  ///< push_constants   (S_PushConstant)- push-constant members
	UniformBuffers = 8,
	StorageBuffers = 9,
	SpecializationConstants = 10,
	StageSettings = 11,
};

/// Semantic graph changes address stable nodes and sockets within one function.
enum class ShaderGraphEditKind {
	Add, Remove, Connect, Disconnect, SetParameter, SetDefault, Move, Resize,
	AddLoopZone, RemoveLoopZone, AddLoopSlot, RemoveLoopSlot
};

struct ShaderGraphEdit
{
	ShaderGraphEditKind kind = ShaderGraphEditKind::SetParameter;
	std::string function, node, sourceNode;
	std::string input, output, parameter, value, nodeKind;
	std::string region, loopId, slotId, slotName, slotType;
	float x = 0.0f, y = 0.0f;
	float width = 0.0f;
	bool moveLeft = false;
};

namespace editor::intent {

// User intentions: Editor resolves and validates the captured UI context.
struct CreateEditorShader { ShaderEditorTarget target; };
struct CreateEditorShaderGraph { ShaderEditorTarget target; };
struct SetEditorShaderCode { ShaderEditorTarget target; ShaderType stage; std::string code; };
struct EditEditorShaderGraph
{
	ShaderEditorTarget target;
	ShaderType stage;
	int revision = 0;
	ShaderGraphEdit edit;
};
struct SetEditorShaderField
{
	ShaderEditorTarget target;
	ShaderType stage;
	ShaderSection section;
	int fieldIndex = 0, subFieldIndex = -1;
	std::string field, value;
};
struct AddEditorShaderField
{
	ShaderEditorTarget target;
	ShaderType stage;
	ShaderSection section;
	int subFieldIndex = -1;
};
struct RemoveEditorShaderField
{
	ShaderEditorTarget target;
	ShaderType stage;
	ShaderSection section;
	int fieldIndex = 0, subFieldIndex = -1;
};
struct BeginEditorShaderEdit { ShaderEditorTarget target; ShaderType stage; };
struct EndEditorShaderEdit { ShaderEditorTarget target; ShaderType stage; };
struct CompileEditorShader { ShaderEditorTarget target; ShaderType stage; bool fromStructure = false; };
struct SetNeuralCode { ShaderEditorTarget target; std::string code; };
struct CompileNeuralCode { ShaderEditorTarget target; };

} // namespace editor::intent

namespace editor::event {

// Resolved editing actions identify pooled shaders, independently of their owners.
struct ShaderEditBeginRequested { int shaderUid; ShaderType stage; };
struct ShaderEditEndRequested { int shaderUid; ShaderType stage; };
/// Finish the active typing gesture before selection/history changes.
struct ShaderEditingFinishRequested {};
/// Forget interaction state when the project is replaced.
struct ShaderEditingCancelRequested {};
struct ShaderCompileRequested { int shaderUid; ShaderType stage; bool fromStructure = false; };
struct ShaderGraphCreateRequested { int shaderUid; };
struct ShaderGraphPresenceSetRequested
{
	int shaderUid;
	std::vector<ShaderType> stages;
	bool present;
};
struct ShaderGraphEditRequested
{
	int shaderUid;
	ShaderType stage;
	int revision;
	ShaderGraphEdit edit;
};
struct ShaderFieldAddRequested
{
	int shaderUid;
	ShaderType stage;
	ShaderSection section;
	int subFieldIndex = -1;
};

} // namespace editor::event

/// Exact editable property value, including the enum and spelling of a type.
using ShaderFieldValue = std::variant<std::string, ParaType, std::pair<ParaType, std::string>, int, uint32_t, float>;
using ShaderElement = std::variant<S_IO, S_Uniform, S_Func, S_PushConstant, S_StructDef, S_SpecConstant>;

namespace editor::event {

/// Concrete CPU changes, shared by forward editing and history; these never upload or compile.
struct ShaderCodeSetRequested { int shaderUid; ShaderType stage; std::string code; };
struct NeuralCodeSetRequested { int shaderUid; std::string code; };
struct NeuralCompileRequested
{
	int shaderUid = 0;
	/// Optional synchronous diagnostic slot for checked script dispatch.
	std::string* error = nullptr;
};
struct NeuralCompiledProgramSetRequested
{
	int shaderUid = 0;
	std::string code;
	NeuralManifest manifest;
};
/// Replays source generated by a graph edit without reimporting the graph.
struct ShaderGraphNodeSetRequested
{
	int shaderUid; ShaderType stage; std::string node;
	std::optional<ShaderGraphNodeValue> value;
	std::uint64_t nextId;
	bool authored;
};
struct ShaderGraphNodePositionSetRequested
{
	int shaderUid; ShaderType stage; std::string node;
	float x, y; bool positioned;
};
struct ShaderGraphNodeWidthSetRequested
{
	int shaderUid; ShaderType stage; std::string node;
	float width;
	float x, y;
	bool positioned;
};
struct ShaderGraphConnectionSetRequested
{
	int shaderUid; ShaderType stage; std::string node, input;
	ShaderGraphConnectionValue value;
	bool authored;
};
struct ShaderGraphRegionSetRequested
{
	int shaderUid; ShaderType stage; std::string function, region;
	std::optional<ShaderGraphRegion> value;
	std::size_t index;
	bool authored;
};
struct ShaderGraphLoopSetRequested
{
	int shaderUid; ShaderType stage; std::string loopId;
	std::optional<ShaderGraphLoop> value;
	std::size_t index;
	bool authored;
};
struct ShaderGraphLoopSlotSetRequested
{
	int shaderUid; ShaderType stage; std::string loopId, slotId;
	std::optional<ShaderGraphLoopSlot> value;
	std::size_t index;
	bool authored;
};
struct ShaderFieldRemoveRequested
{
	int shaderUid;
	ShaderType stage;
	ShaderSection section;
	int fieldIndex, subFieldIndex;
};
struct ShaderFieldSetRequested
{
	int shaderUid;
	ShaderType stage;
	ShaderSection section;
	int fieldIndex, subFieldIndex;
	std::string field;
	ShaderFieldValue value;
	std::optional<std::string> source;
};
struct ShaderElementSetRequested
{
	int shaderUid;
	ShaderType stage;
	ShaderSection section;
	int parentIndex; ///< -1 for a top-level list; otherwise the struct containing the member.
	int index;
	ShaderElement element;
	bool insert;
	std::optional<std::string> source;
};

} // namespace editor::event

namespace editor::intent {

/**
 * @brief Requests creation (or replacement) of a mesh's shader.
 *
 * Handled by the Editor (which owns the pool): each side is a source path or a
 * pooled ShaderData UID whose matching stage is copied; empty sides use the
 * default G-buffer pair. The new RenderShader is compiled before the old
 * reference is dropped, and one ShaderReplaceOp records the link.
 *
 * @p result is non-owning and valid only during the synchronous dispatch.
 */
struct CreateMeshShader
{
	int                 objectUid = 0;       ///< Target mesh UID.
	std::string         vertexPath;          ///< Vertex file; empty = default.
	std::string         fragmentPath;        ///< Fragment file; empty = default.
	int                 vertexSourceUid = 0;   ///< Pooled shader supplying the vertex stage (0 = use vertexPath).
	int                 fragmentSourceUid = 0; ///< Pooled shader supplying the fragment stage (0 = use fragmentPath).
	ShaderRequestResult* result = nullptr;   ///< Optional reply slot, borrowed.
};

/** @brief Drops a mesh's shader reference; the pooled shader stays for undo. */
struct RemoveMeshShader
{
	int objectUid = 0;  ///< Target mesh UID.
};

} // namespace editor::intent

namespace editor::event {

/**
 * @brief Links a pooled shader to a mesh as the document-side half of creation.
 *
 * The Editor imports/compiles the shader into the pool, then emits this event.
 * SceneController resolves both UIDs through the read-only pool, links the
 * mesh, and records one ShaderReplaceOp; it never writes the pool.
 */
struct ObjectShaderAddRequested
{
	int objectUid = 0;  ///< Target mesh UID.
	int shaderId = 0;   ///< Pooled RenderShader UID produced by the Editor.
};

/**
 * @brief Emitted when a shader compiled successfully (the compile RESULT).
 *
 * Carries the shader's object id. The Editor republishes graphs referencing
 * that shader and warms a mesh pipeline when a mesh uses the vertex shader.
 * Notification only; compilation history is recorded by the originating operation.
 */
struct ShaderCompiled
{
	int shaderObjectId = 0;
	/// True when the publisher has already queued the GPU upload.
	bool uploaded = false;
};

/// Assigns a pooled shader to a mesh; zero clears the assignment. Shared by edits and history.
struct ObjectShaderSetRequested
{
	int objectUid = 0;
	int shaderId = 0;
};

} // namespace editor::event

// ---------------------------------------------------------------------------
// Pooled shader stage edits
//
// The target UID identifies the shared ShaderData used by meshes and passes.
// ---------------------------------------------------------------------------

/** @brief Result of an explicit compile request, filled synchronously. */
struct ShaderCompileResult
{
	bool        ok = false;  ///< True when SPIR-V was produced.
	std::string error;       ///< Compiler message on failure.
};

namespace editor::intent {

/// Script-facing UID edit for a pooled neural shader.
struct SetNeuralShaderCode { int shaderUid = 0; std::string code; };
struct CompileNeuralShader
{
	int shaderUid = 0;
	/// Optional synchronous compile diagnostic slot.
	std::string* error = nullptr;
};

/** @brief Replaces one stage's GLSL code and records one undo op. */
struct SetShaderUnitCode
{
	int         shaderUid = 0;  ///< Pooled ShaderData UID.
	int         stage = 0;      ///< ShaderType as int.
	std::string code;           ///< New GLSL source text.
	std::string* error = nullptr; ///< Optional synchronous edit diagnostic.
};

/** @brief Replaces one stage's parsed IR and records one undo op. */
struct SetShaderUnitStruct
{
	int           shaderUid = 0;  ///< Pooled ShaderData UID.
	int           stage = 0;      ///< ShaderType as int.
	ShaderStruct  parsed;         ///< New IR for the stage.
	std::string* error = nullptr; ///< Optional synchronous edit diagnostic.
	std::string origin;          ///< Transient source location of this edit.
};

/**
 * @brief Compiles one stage of a pooled shader.
 *
 * unitType 0 parses `code` into the IR and regenerates it before compiling;
 * unitType 1 regenerates from the current IR. The reply slot is borrowed for
 * the synchronous dispatch.
 */
struct CompileShaderUnit
{
	int                 shaderUid = 0;  ///< Pooled ShaderData UID.
	int                 stage = 0;      ///< ShaderType as int.
	int                 unitType = 0;   ///< 0 = code path, 1 = struct path.
	ShaderCompileResult* result = nullptr;  ///< Optional reply slot, borrowed.
};

} // namespace editor::intent

namespace editor::event {

/** @brief Sets a stage's GLSL code, shared by forward editing and history. */
struct ShaderUnitCodeSetRequested
{
	int         shaderUid = 0;
	int         stage = 0;
	std::string code;
};

} // namespace editor::event

enum class PassShaderEditSource { Code, Structure, CompileCode };
struct ShaderStageTransition;

/// The transaction completes the final transition in place. Earlier transitions
/// keep the CPU sockets that subsequent topology operations addressed.
struct ShaderDraft
{
	PassShaderEditSource source;
	std::shared_ptr<ShaderStageTransition> transition;
	std::string origin;
	bool mergeable = true;
};

namespace editor::event {

struct ShaderDraftQueued { std::shared_ptr<ShaderDraft> draft; };

/// Compile the live draft for one stage. A changed result borrows the compiled stage.
struct PassShaderDraftCompileRequested
{
	int shaderUid;
	ShaderType stage;
	PassShaderEditSource source;
	const ShaderUnit& before;
	const ShaderUnit*& changed;
	bool& portsChanged;
	std::vector<CPUGraphDiagnostic>* diagnostics = nullptr;
};

/// Sets one live stage from a draft or a previously compiled value.
struct PassShaderStageSetRequested
{
	int shaderUid;
	ShaderType stage;
	const ShaderUnit& unit;
	bool portsChanged;
	bool artifactChanged = true;
};

/** @brief Sets a stage's parsed IR, shared by forward editing and history. */
struct ShaderUnitStructSetRequested
{
	int          shaderUid = 0;
	int          stage = 0;
	ShaderStruct parsed;
	/// Replay supplies the exact authored source paired with this IR snapshot.
	std::optional<std::string> source;
};

// ---------------------------------------------------------------------------
// Pooled shader asset loading
// ---------------------------------------------------------------------------
// editor::intent::ImportShader and its reply slot (ShaderRequestResult) live in
// AssetEvents.hpp: they are asset-pool events, not scene events.

} // namespace editor::event

} // namespace neurus
