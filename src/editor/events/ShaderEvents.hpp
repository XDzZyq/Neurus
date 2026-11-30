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
#include <vector>
#include <variant>

#include "asset/data/shader/ShaderStruct.hpp"
#include "editor/events/AssetEvents.hpp"
#include "editor/ShaderEditorView.hpp"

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
};

// User intentions: Editor resolves and validates the captured UI context.
struct ShaderEditorCreateRequested { ShaderEditorTarget target; };
struct ShaderEditorCodeEdited { ShaderEditorTarget target; ShaderType stage; std::string code; };
struct ShaderEditorStructEdited
{
	ShaderEditorTarget target;
	ShaderType stage;
	ShaderSection section;
	int fieldIndex = 0, subFieldIndex = -1;
	std::string field, value;
};
struct ShaderEditorFieldAdded
{
	ShaderEditorTarget target;
	ShaderType stage;
	ShaderSection section;
	int subFieldIndex = -1;
};
struct ShaderEditorEditBegin { ShaderEditorTarget target; ShaderType stage; };
struct ShaderEditorEditEnd { ShaderEditorTarget target; ShaderType stage; };
struct ShaderEditorCompileRequested { ShaderEditorTarget target; ShaderType stage; bool fromStructure = false; };

// Resolved editing actions identify pooled shaders, independently of their owners.
struct ShaderEditBegin { int shaderUid; ShaderType stage; };
struct ShaderEditEnd { int shaderUid; ShaderType stage; };
/// Finish the active typing gesture before selection/history changes.
struct ShaderEditingFinished {};
/// Forget interaction state when the project is replaced.
struct ShaderEditingCancelled {};
struct ShaderCompileRequested { int shaderUid; ShaderType stage; bool fromStructure = false; };
struct ShaderFieldAddRequested
{
	int shaderUid;
	ShaderType stage;
	ShaderSection section;
	int subFieldIndex = -1;
};

/// Exact editable property value, including the enum and spelling of a type.
using ShaderFieldValue = std::variant<std::string, ParaType, std::pair<ParaType, std::string>>;
using ShaderElement = std::variant<S_IO, S_Uniform, S_Func, S_PushConstant, S_StructDef>;

/// Concrete CPU changes, shared by forward editing and history; these never upload or compile.
struct ShaderCodeChanged { int shaderUid; ShaderType stage; std::string code; };
struct ShaderFieldChanged
{
	int shaderUid;
	ShaderType stage;
	ShaderSection section;
	int fieldIndex, subFieldIndex;
	std::string field;
	ShaderFieldValue value;
};
struct ShaderElementChanged
{
	int shaderUid;
	ShaderType stage;
	ShaderSection section;
	int parentIndex; ///< -1 for a top-level list; otherwise the struct containing the member.
	int index;
	ShaderElement element;
	bool insert;
};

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
struct ShaderCreateRequested
{
	int                 objectUid = 0;       ///< Target mesh UID.
	std::string         vertexPath;          ///< Vertex file; empty = default.
	std::string         fragmentPath;        ///< Fragment file; empty = default.
	int                 vertexSourceUid = 0;   ///< Pooled shader supplying the vertex stage (0 = use vertexPath).
	int                 fragmentSourceUid = 0; ///< Pooled shader supplying the fragment stage (0 = use fragmentPath).
	ShaderRequestResult* result = nullptr;   ///< Optional reply slot, borrowed.
};

/** @brief Drops a mesh's shader reference; the pooled shader stays for undo. */
struct ShaderRemoveRequested
{
	int objectUid = 0;  ///< Target mesh UID.
};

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
struct ObjectShaderChanged
{
	int objectUid = 0;
	int shaderId = 0;
};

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

/** @brief Replaces one stage's GLSL code and records one undo op. */
struct ShaderUnitCodeSet
{
	int         shaderUid = 0;  ///< Pooled ShaderData UID.
	int         stage = 0;      ///< ShaderType as int.
	std::string code;           ///< New GLSL source text.
	std::string* error = nullptr; ///< Optional synchronous edit diagnostic.
};

/** @brief Replaces one stage's parsed IR and records one undo op. */
struct ShaderUnitStructSet
{
	int           shaderUid = 0;  ///< Pooled ShaderData UID.
	int           stage = 0;      ///< ShaderType as int.
	ShaderStruct  parsed;         ///< New IR for the stage.
	std::string* error = nullptr; ///< Optional synchronous edit diagnostic.
};

/**
 * @brief Compiles one stage of a pooled shader.
 *
 * unitType 0 parses `code` into the IR and regenerates it before compiling;
 * unitType 1 regenerates from the current IR. The reply slot is borrowed for
 * the synchronous dispatch.
 */
struct ShaderUnitCompileRequested
{
	int                 shaderUid = 0;  ///< Pooled ShaderData UID.
	int                 stage = 0;      ///< ShaderType as int.
	int                 unitType = 0;   ///< 0 = code path, 1 = struct path.
	ShaderCompileResult* result = nullptr;  ///< Optional reply slot, borrowed.
};

/** @brief Sets a stage's GLSL code, shared by forward editing and history. */
struct ShaderUnitCodeChanged
{
	int         shaderUid = 0;
	int         stage = 0;
	std::string code;
};

enum class PassShaderEditSource { Code, Structure, CompileCode };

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
struct PassShaderStageChanged
{
	int shaderUid;
	ShaderType stage;
	const ShaderUnit& unit;
	bool portsChanged;
};

/** @brief Sets a stage's parsed IR, shared by forward editing and history. */
struct ShaderUnitStructChanged
{
	int          shaderUid = 0;
	int          stage = 0;
	ShaderStruct parsed;
};

// ---------------------------------------------------------------------------
// Pooled shader asset loading
// ---------------------------------------------------------------------------
// ShaderImportRequested and its reply slot (ShaderRequestResult) live in
// AssetEvents.hpp: they are asset-pool events, not scene events.

} // namespace neurus
