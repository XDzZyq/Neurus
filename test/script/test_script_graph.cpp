#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>

#include "asset/ResourceManager.hpp"
#include "asset/data/NeuralManifest.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "asset/data/render_graph/RenderGraphRecord.hpp"
#include "editor/Editor.hpp"
#include "editor/RenderManager.hpp"
#include "editor/events/ExportEvents.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/OperationEvents.hpp"
#include "editor/events/ScriptEvents.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "plugin/PluginManager.hpp"
#include "render_api/RenderRequestSink.hpp"
#include "render_api/RenderRequests.hpp"
#include "script/ScriptContext.hpp"
#include "script/ScriptEngine.hpp"
#include "script/proxies/ProxyBase.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "shader/NeuralShader.hpp"

namespace neurus {
namespace {

template <typename Event>
concept CanEmitCheckedEvent = requires(const script::ProxyBase& proxy, Event event)
{
	script::EmitCheckedEvent(proxy, event);
};

static_assert(CanEmitCheckedEvent<editor::intent::CreateRenderGraph>);
static_assert(!CanEmitCheckedEvent<editor::intent::Undo>);      // No error slot.
static_assert(!CanEmitCheckedEvent<editor::event::OperationRejected>); // Owns its error string.

class CountingSink final : public render::RenderRequestSink
{
public:
	void Post(render::RenderRequest&& request) override { posted.push_back(std::move(request)); }

	template<class T>
	int Count() const
	{
		int count = 0;
		for (const auto& request : posted)
			if (std::holds_alternative<T>(request)) ++count;
		return count;
	}

	const render::CompileRenderGraphRequest* LastGraphRequest() const
	{
		for (auto it = posted.rbegin(); it != posted.rend(); ++it)
			if (const auto* graph = std::get_if<render::CompileRenderGraphRequest>(&*it))
				return graph;
		return nullptr;
	}

	std::vector<render::RenderRequest> posted;
};

constexpr const char* kNeuralScriptDynamicManifest = R"({
	"inputs": [
		{"kind": "image", "name": "image", "type": "sampler2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"},
		{"kind": "image", "name": "mask", "type": "sampler2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"}
	],
	"outputs": [
		{"kind": "image", "name": "outputImage", "type": "image2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"},
		{"kind": "image", "name": "details", "type": "image2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"}
	]
})";

constexpr const char* kNeuralScriptIdentityManifest = R"({
	"inputs": [
		{"kind": "image", "name": "image", "type": "sampler2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"}
	],
	"outputs": [
		{"kind": "image", "name": "outputImage", "type": "image2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"}
	]
})";

class ScriptGraphTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		editor.Initialize();
		editor.NewScene();
		ASSERT_TRUE(engine.Initialize());
		engine.SetEventQueue(&editor.GetEventQueue());
		editor.UpdateScriptContext(context);
		ASSERT_TRUE(Run("import neurus\ng = neurus.render.graph"));
	}

	bool Run(const std::string& code) { return engine.RunStringChecked(code, &context); }

	CountingSink sink;
	Editor editor{&sink};
	ScriptEngine engine;
	ScriptContext context;
};

TEST_F(ScriptGraphTest, ConsoleQueueCommitsAndReportsRejectedGraphEdits)
{
	engine.Submit("g.create()\ng.connect(g.nodes['compose'].outputs['outputComposed'], g.outputs['color'])");
	engine.ExecutePending(context);
	ASSERT_EQ(engine.LastRunStatus(), ScriptRunStatus::Ok) << engine.LastRunMessage();
	const auto history = editor.GetHistory().undo.size();
	engine.Submit("g.disconnect(g.outputs['color'])");
	engine.ExecutePending(context);
	EXPECT_NE(engine.LastRunStatus(), ScriptRunStatus::Ok);
	EXPECT_NE(engine.LastRunMessage().find("color"), std::string::npos);
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
	EXPECT_TRUE(Run("assert g.outputs['color'].source.node == 'compose'")) << engine.LastRunMessage();
}

TEST_F(ScriptGraphTest, TemplateRequestsReachEditorCatalogResolution)
{
	EXPECT_FALSE(Run("g.add_template('Neurus:tint')"));
	EXPECT_NE(engine.LastRunMessage().find("Plugin catalog is not initialized"), std::string::npos);
	EXPECT_FALSE(Run("g.apply_template('Neurus:preview')"));
	EXPECT_NE(engine.LastRunMessage().find("Plugin catalog is not initialized"), std::string::npos);
	EXPECT_FALSE(editor.GetRenderManager().GraphData());
	EXPECT_TRUE(editor.GetHistory().undo.empty());
}

TEST_F(ScriptGraphTest, PublicAssetExportsUseProxyIdentityRatherThanGraphNames)
{
	ASSERT_TRUE(Run(R"PY(
g.create()
node = g.add("CustomComputePass", id="original")
shader = node.create_shader()
neurus.assets.mark_export(node, "public_node")
neurus.assets.mark_export(shader, "public_shader")
assert node.uid != shader.uid
g.rename("original", "renamed")
assert node.name == "renamed"
)PY")) << engine.LastRunMessage();
	const auto& entries = editor.GetExportState().entries;
	ASSERT_EQ(entries.size(), 2u);
	EXPECT_EQ(entries[0].id, "public_node");
	EXPECT_EQ(entries[1].id, "public_shader");
	ASSERT_TRUE(Run("assert node.uid == g.nodes['renamed'].uid and shader.uid == g.nodes['renamed'].shader.uid"))
		<< engine.LastRunMessage();
	EXPECT_EQ(entries[0].uid, editor.GetRenderGraph().NodeUid(*editor.GetRenderGraph().FindNode("renamed")));
	EXPECT_EQ(entries[1].uid, editor.GetRenderGraph().FindNode("renamed")->data.Pass()->shader.id());

	ASSERT_TRUE(Run(R"PY(
replacement = g.add("CustomComputePass", id="replacement")
neurus.assets.retarget_export("public_node", replacement)
assert replacement.uid != node.uid
)PY")) << engine.LastRunMessage();
	ASSERT_EQ(entries.size(), 2u);
	EXPECT_EQ(entries[0].id, "public_node");
	EXPECT_EQ(entries[0].uid, editor.GetRenderGraph().NodeUid(*editor.GetRenderGraph().FindNode("replacement")));
	EXPECT_EQ(entries[1].uid, editor.GetRenderGraph().FindNode("renamed")->data.Pass()->shader.id());
	ASSERT_TRUE(Run("neurus.assets.unmark_export('public_shader')")) << engine.LastRunMessage();
	ASSERT_EQ(entries.size(), 1u);
	EXPECT_EQ(entries[0].id, "public_node");
	ASSERT_TRUE(Run("neurus.assets.unmark_export('public_node')")) << engine.LastRunMessage();
	EXPECT_TRUE(entries.empty());
}

TEST_F(ScriptGraphTest, PublicGraphExportRequiresPooledGraphAndUsesGraphIdentity)
{
	ASSERT_TRUE(editor.GetExportState().entries.empty()) << "NewScene must clear the previous document's exports";
	const auto initialHistory = editor.GetHistory().undo.size();
	EXPECT_FALSE(Run("neurus.assets.mark_export(neurus.render.graph, 'preview')"));
	EXPECT_TRUE(editor.GetExportState().entries.empty())
		<< "A rejected built-in graph export must not change the document";
	EXPECT_EQ(editor.GetHistory().undo.size(), initialHistory);
	ASSERT_TRUE(Run(R"PY(
g.create()
assert g.uid is not None
neurus.assets.mark_export(neurus.render.graph, "preview")
)PY")) << engine.LastRunMessage();
	const auto& entries = editor.GetExportState().entries;
	ASSERT_EQ(entries.size(), 1u);
	EXPECT_EQ(entries.front().id, "preview");
	ASSERT_TRUE(editor.GetRenderManager().GraphData());
	EXPECT_EQ(entries.front().uid, editor.GetRenderManager().GraphData()->GetObjectID());
	ASSERT_TRUE(Run("assert g.uid == neurus.render.graph.uid")) << engine.LastRunMessage();
}

TEST_F(ScriptGraphTest, PublicAssetEditsPropagateEditorErrorsWithoutPartialMutation)
{
	ASSERT_TRUE(Run("g.create()\nnode = g.add('CustomComputePass', id='resource')\n"
	                "neurus.assets.mark_export(node, 'public_resource')")) << engine.LastRunMessage();
	const auto& entries = editor.GetExportState().entries;
	ASSERT_EQ(entries.size(), 1u);
	const int uid = entries.front().uid;
	const auto history = editor.GetHistory().undo.size();

	EXPECT_FALSE(Run("neurus.assets.mark_export(node, 'PUBLIC_RESOURCE')"));
	EXPECT_NE(engine.LastRunMessage().find("Duplicate export ID"), std::string::npos)
		<< engine.LastRunMessage();
	EXPECT_FALSE(Run("neurus.assets.retarget_export('missing_resource', node)"));
	EXPECT_NE(engine.LastRunMessage().find("Missing export ID"), std::string::npos)
		<< engine.LastRunMessage();
	EXPECT_FALSE(Run("neurus.assets.unmark_export('missing_resource')"));
	EXPECT_NE(engine.LastRunMessage().find("Missing export ID"), std::string::npos)
		<< engine.LastRunMessage();
	ASSERT_EQ(entries.size(), 1u);
	EXPECT_EQ(entries.front().uid, uid);
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
}

TEST_F(ScriptGraphTest, AppendShaderQualifiedIdReportsEditorCatalogErrors)
{
	// No plugin catalog is attached to this Editor. Resolution must go through
	// the Editor rather than silently creating a shader or treating the ID as a path.
	const auto before = editor.GetResourceManager().Size();
	EXPECT_FALSE(Run("neurus.assets.append_shader('Example:compute')"));
	EXPECT_NE(engine.LastRunMessage().find("Plugin catalog is not initialized"), std::string::npos)
		<< engine.LastRunMessage();
	EXPECT_EQ(editor.GetResourceManager().Size(), before);
	EXPECT_TRUE(editor.GetHistory().undo.empty());
}

TEST(ScriptGraphAssets, AppendShaderUsesInstalledCatalogAndReturnsEditableProxy)
{
	namespace fs = std::filesystem;
	const auto root = fs::temp_directory_path() /
		("neurus_script_shader_export_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot
	{
		fs::path path;
		~RemoveRoot() { std::error_code ignored; fs::remove_all(path, ignored); }
	} cleanup{root};
	const auto fixture = fs::path(__FILE__).parent_path().parent_path() / "fixtures/plugin_templates";
	const std::string digest(64, 'a');
	const auto package = root / "Neurus" / "versions" / "1.0" / digest;
	for (const auto* path : {"passes/tint.neurus.json", "res/shaders/common.glsl", "res/shaders/tint.comp.glsl"})
	{
		fs::create_directories((package / path).parent_path());
		fs::copy_file(fixture / path, package / path);
	}
	const nlohmann::json manifest = {
		{"name", "Neurus"}, {"namespace", "Neurus"}, {"version", "1.0"},
		{"display_name", "Neurus"}, {"manifest_digest", digest}, {"python_root", "res/python"},
		{"dependencies", nlohmann::json::array()}, {"contributions", nlohmann::json::array()},
		{"libraries", nlohmann::json::array({{{"source", "passes/tint.neurus.json"}}})},
		{"exports", nlohmann::json::array({
			{{"id", "Neurus:tint_shader"}, {"uid", 1}, {"type", "neurus::ComputeShader"}, {"source", "passes/tint.neurus.json"}},
			{{"id", "Neurus:tint"}, {"uid", 9}, {"type", "neurus::RenderGraphNodeData"}, {"source", "passes/tint.neurus.json"}}
		})}
	};
	std::ofstream(package / "manifest.json") << manifest.dump();
	std::ofstream(root / "registry.json") << nlohmann::json{
		{"schema_version", 1}, {"generation", 5},
		{"plugins", {{"Neurus", {{"manifest", manifest}, {"generation", 5}, {"enabled", true}}}}}
	}.dump();
	plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	const auto catalog = plugins.Snapshot();
	ASSERT_EQ(catalog.plugins.size(), 1u);
	ASSERT_TRUE(catalog.plugins.front().activeEnabled) << catalog.plugins.front().diagnostic;
	Editor editor(nullptr, {}, &plugins);
	editor.Initialize();
	editor.NewScene();
	ScriptEngine engine;
	ScriptContext context;
	ASSERT_TRUE(engine.Initialize());
	engine.SetEventQueue(&editor.GetEventQueue());
	editor.UpdateScriptContext(context);
	const auto before = editor.GetResourceManager().Size();
	ASSERT_TRUE(engine.RunStringChecked(R"PY(
import neurus
first = neurus.assets.append_shader("Neurus:tint_shader")
second = neurus.assets.append_shader("Neurus:tint_shader")
assert first.uid != second.uid
assert first.compute is not None and "ApplyTint" in first.compute.code
assert first.compute.code == second.compute.code
assert neurus.data.shaders[first.uid].uid == first.uid
neurus.assets.mark_export(first, "public_tint")
)PY", &context)) << engine.LastRunMessage();
	ASSERT_EQ(editor.GetResourceManager().Size(), before + 2);
	ASSERT_EQ(editor.GetExportState().entries.size(), 1u);
	EXPECT_EQ(editor.GetExportState().entries.front().id, "public_tint");
	ASSERT_TRUE(engine.RunStringChecked("assert neurus.data.shaders[first.uid].compute.code == first.compute.code", &context))
		<< engine.LastRunMessage();
	EXPECT_FALSE(engine.RunStringChecked("neurus.assets.append_shader('Neurus:missing_shader')", &context));
	EXPECT_NE(engine.LastRunMessage().find("unavailable"), std::string::npos) << engine.LastRunMessage();
	EXPECT_EQ(editor.GetResourceManager().Size(), before + 2);
	// The append belongs to the same run as its edit. An exception must not
	// leave a history entry that replays an edit against a removed shader UID.
	int editedAppendUid = 0;
	fs::path failedAppendSource;
	bool observedFileBackedStage = false;
	editor.GetEventQueue().Subscribe<editor::event::ShaderCodeSetRequested>([&](const auto& event) {
		if (event.code.find("// discarded append edit") == std::string::npos) return;
		editedAppendUid = event.shaderUid;
		if (const auto shader = editor.GetResourceManager().Get<ShaderData>(event.shaderUid))
		{
			const auto& path = shader->GetStage(ShaderType::COMPUTE).path;
			observedFileBackedStage = !path.empty();
			if (observedFileBackedStage) failedAppendSource = path.Resolve();
		}
	});
	const auto beforeFailedAppend = editor.GetResourceManager().Size();
	const auto historyBeforeFailedAppend = editor.GetHistory().undo.size();
	EXPECT_FALSE(engine.RunStringChecked(R"PY(
discarded = neurus.assets.append_shader("Neurus:tint_shader")
discarded_uid = discarded.uid
discarded.compute.code += "\n// discarded append edit"
raise RuntimeError("discard appended shader and dependent edit")
)PY", &context));
	EXPECT_NE(engine.LastRunMessage().find("discard appended shader and dependent edit"), std::string::npos)
		<< engine.LastRunMessage();
	const auto failedAppendUidText = engine.EvalStringChecked("discarded_uid", &context);
	ASSERT_TRUE(failedAppendUidText.has_value()) << engine.LastRunMessage();
	const int failedAppendUid = std::stoi(*failedAppendUidText);
	EXPECT_GT(failedAppendUid, 0);
	EXPECT_EQ(editedAppendUid, failedAppendUid);
	EXPECT_FALSE(editor.GetResourceManager().Contains(failedAppendUid));
	EXPECT_EQ(editor.GetResourceManager().Size(), beforeFailedAppend);
	EXPECT_EQ(editor.GetHistory().undo.size(), historyBeforeFailedAppend);
	EXPECT_TRUE(fs::exists(package / "res/shaders/common.glsl"));
	EXPECT_TRUE(fs::exists(package / "res/shaders/tint.comp.glsl"));
	if (observedFileBackedStage)
	{
		ASSERT_FALSE(failedAppendSource.empty());
		const auto relativeToProvider = failedAppendSource.lexically_relative(package);
		const bool providerSource = !relativeToProvider.empty() && !relativeToProvider.is_absolute() &&
			*relativeToProvider.begin() != "..";
		if (providerSource)
			EXPECT_TRUE(fs::exists(failedAppendSource)) << failedAppendSource.string();
		else
			EXPECT_FALSE(fs::exists(failedAppendSource)) << failedAppendSource.string();
	}

	// Reference is opt-in: neither lookup nor a failed write may silently copy
	// the external shader into the editable local pool.
	ASSERT_TRUE(engine.RunStringChecked(R"PY(
referenced = neurus.assets.reference("Neurus:tint_shader")
assert isinstance(referenced, neurus.shader.Shader)
reference_uid = referenced.uid
reference_code = referenced.compute.code
assert "ApplyTint" in reference_code
assert neurus.data.shaders[reference_uid].uid == reference_uid
)PY", &context)) << engine.LastRunMessage();
	const auto referencedCount = editor.GetResourceManager().Size();
	const auto referencedHistory = editor.GetHistory().undo.size();
	EXPECT_FALSE(engine.RunStringChecked("referenced.compute.code = reference_code + '\\n// forbidden'", &context));
	EXPECT_NE(engine.LastRunMessage().find("read-only"), std::string::npos) << engine.LastRunMessage();
	EXPECT_EQ(editor.GetResourceManager().Size(), referencedCount);
	EXPECT_EQ(editor.GetHistory().undo.size(), referencedHistory);
	ASSERT_TRUE(engine.RunStringChecked(R"PY(
assert referenced.uid == reference_uid and referenced.compute.code == reference_code
assert neurus.data.shaders[reference_uid].compute.code == reference_code
)PY", &context)) << engine.LastRunMessage();

	ASSERT_TRUE(engine.RunStringChecked(R"PY(
local = neurus.assets.make_local(referenced)
assert isinstance(local, neurus.shader.Shader)
assert local.uid == reference_uid == referenced.uid
local.compute.code = reference_code + "\n// localized"
assert referenced.compute.code == local.compute.code
assert neurus.data.shaders[reference_uid].compute.code.endswith("// localized")
)PY", &context)) << engine.LastRunMessage();
	ASSERT_TRUE(engine.RunStringChecked(R"PY(
pending = neurus.assets.reference("Neurus:tint_shader")
pending_uid = pending.uid
pending_code = pending.compute.code
)PY", &context)) << engine.LastRunMessage();
	const auto beforeRollback = editor.GetResourceManager().Size();
	const auto historyBeforeRollback = editor.GetHistory().undo.size();
	const auto pendingUidText = engine.EvalStringChecked("pending_uid", &context);
	ASSERT_TRUE(pendingUidText.has_value()) << engine.LastRunMessage();
	const int pendingUid = std::stoi(*pendingUidText);
	EXPECT_EQ(editor.GetResourceManager().ExternalId(pendingUid), "Neurus:tint_shader");
	EXPECT_FALSE(engine.RunStringChecked(R"PY(
neurus.assets.make_local(pending)
neurus.assets.make_local(pending)
)PY", &context));
	EXPECT_NE(engine.LastRunMessage().find("Asset is not an external reference"), std::string::npos)
		<< engine.LastRunMessage();
	EXPECT_EQ(editor.GetResourceManager().Size(), beforeRollback);
	EXPECT_EQ(editor.GetHistory().undo.size(), historyBeforeRollback);
	EXPECT_EQ(editor.GetResourceManager().ExternalId(pendingUid), "Neurus:tint_shader");
	ASSERT_TRUE(engine.RunStringChecked(R"PY(
assert pending.uid == pending_uid and pending.compute.code == pending_code
assert local.uid == reference_uid and local.compute.code.endswith("// localized")
)PY", &context)) << engine.LastRunMessage();
	EXPECT_FALSE(engine.RunStringChecked("pending.compute.code = pending_code + '\\n// still forbidden'", &context));
	EXPECT_NE(engine.LastRunMessage().find("read-only"), std::string::npos) << engine.LastRunMessage();
	const auto compensatedOnlyHistory = editor.GetHistory().undo.size();
	EXPECT_FALSE(engine.RunStringChecked(R"PY(
neurus.assets.make_local(pending)
pending.compute.code = pending_code + "\n// compensated-only draft"
raise RuntimeError("discard compensated-only edits")
)PY", &context));
	EXPECT_NE(engine.LastRunMessage().find("discard compensated-only edits"), std::string::npos)
		<< engine.LastRunMessage();
	EXPECT_EQ(editor.GetHistory().undo.size(), compensatedOnlyHistory);
	EXPECT_EQ(editor.GetResourceManager().ExternalId(pendingUid), "Neurus:tint_shader");
	ASSERT_TRUE(engine.RunStringChecked("assert pending.compute.code == pending_code", &context))
		<< engine.LastRunMessage();

	// An unrelated ordinary local draft survives a Python exception. The draft
	// made possible only by same-scope localization must be compensated with it.
	const auto historyBeforeException = editor.GetHistory().undo.size();
	EXPECT_FALSE(engine.RunStringChecked(R"PY(
local.compute.code += "\n// unrelated draft before exception"
neurus.assets.make_local(pending)
pending.compute.code = pending_code + "\n// local draft before exception"
raise RuntimeError("failed after local shader edit")
)PY", &context));
	EXPECT_NE(engine.LastRunMessage().find("failed after local shader edit"), std::string::npos)
		<< engine.LastRunMessage();
	// The retained history entry contains only the unrelated ordinary draft.
	EXPECT_EQ(editor.GetHistory().undo.size(), historyBeforeException + 1);
	EXPECT_EQ(editor.GetResourceManager().ExternalId(pendingUid), "Neurus:tint_shader");
	ASSERT_TRUE(engine.RunStringChecked(R"PY(
assert pending.uid == pending_uid
assert pending.compute.code == pending_code
assert neurus.data.shaders[pending_uid].compute.code == pending_code
assert local.compute.code.endswith("// unrelated draft before exception")
)PY", &context)) << engine.LastRunMessage();
	EXPECT_FALSE(engine.RunStringChecked("pending.compute.code = pending_code + '\\n// unauthorized after exception'", &context));
	EXPECT_NE(engine.LastRunMessage().find("read-only"), std::string::npos) << engine.LastRunMessage();
	editor.GetOperations().Undo();
	EXPECT_EQ(editor.GetResourceManager().ExternalId(pendingUid), "Neurus:tint_shader");
	ASSERT_TRUE(engine.RunStringChecked(R"PY(
assert pending.uid == pending_uid and pending.compute.code == pending_code
assert neurus.data.shaders[pending_uid].compute.code == pending_code
assert local.compute.code.endswith("// localized")
)PY", &context)) << engine.LastRunMessage();
	EXPECT_FALSE(engine.RunStringChecked("pending.compute.code = pending_code + '\\n// unauthorized after undo'", &context));
	EXPECT_NE(engine.LastRunMessage().find("read-only"), std::string::npos) << engine.LastRunMessage();
	editor.GetOperations().Redo();
	EXPECT_EQ(editor.GetResourceManager().ExternalId(pendingUid), "Neurus:tint_shader");
	ASSERT_TRUE(engine.RunStringChecked(R"PY(
assert pending.compute.code == pending_code
assert local.compute.code.endswith("// unrelated draft before exception")
)PY", &context)) << engine.LastRunMessage();
	EXPECT_FALSE(engine.RunStringChecked("pending.compute.code = pending_code + '\\n// unauthorized after redo'", &context));
	EXPECT_NE(engine.LastRunMessage().find("read-only"), std::string::npos) << engine.LastRunMessage();
	// A structural edit after Make Local is also dependent on localization:
	// neither its compiled IR nor a history entry may survive the exception.
	const auto beforeStructuralFailure = editor.GetResourceManager().Size();
	const auto historyBeforeStructuralFailure = editor.GetHistory().undo.size();
	ASSERT_TRUE(engine.RunStringChecked("assert not any(f.name == 'discardedProbe' for f in pending.compute.parsed.functions)", &context))
		<< engine.LastRunMessage();
	EXPECT_FALSE(engine.RunStringChecked(R"PY(
neurus.assets.make_local(pending)
draft = pending.compute.parsed
draft.functions.append(neurus.shader.Function(name="discardedProbe", return_type="float", body="return 1.0;"))
pending.compute.parsed = draft
raise RuntimeError("discard localized structural edit")
)PY", &context));
	EXPECT_NE(engine.LastRunMessage().find("discard localized structural edit"), std::string::npos)
		<< engine.LastRunMessage();
	EXPECT_EQ(editor.GetResourceManager().Size(), beforeStructuralFailure);
	EXPECT_EQ(editor.GetHistory().undo.size(), historyBeforeStructuralFailure);
	EXPECT_EQ(editor.GetResourceManager().ExternalId(pendingUid), "Neurus:tint_shader");
	const auto restoredUid = engine.EvalStringChecked("pending.uid", &context);
	EXPECT_TRUE(restoredUid.has_value()) << engine.LastRunMessage();
	if (restoredUid)
		EXPECT_EQ(*restoredUid, std::to_string(pendingUid)) << "Shader proxy UID changed during rollback";
	const auto restoredCode = engine.EvalStringChecked("pending.compute.code", &context);
	const auto providerCode = engine.EvalStringChecked("pending_code", &context);
	EXPECT_TRUE(restoredCode.has_value()) << engine.LastRunMessage();
	EXPECT_TRUE(providerCode.has_value()) << engine.LastRunMessage();
	if (restoredCode && providerCode)
		EXPECT_EQ(*restoredCode, *providerCode)
			<< "Structural rollback must restore the exact authored source (repr): provider="
			<< *providerCode << "; restored=" << *restoredCode;
	EXPECT_TRUE(engine.RunStringChecked("assert not any(f.name == 'discardedProbe' for f in pending.compute.parsed.functions)", &context))
		<< "Shader IR retained the reverted function after structural rollback: " << engine.LastRunMessage();
	EXPECT_FALSE(engine.RunStringChecked("pending.compute.parsed = neurus.shader.ShaderStruct()", &context));
	EXPECT_NE(engine.LastRunMessage().find("read-only"), std::string::npos) << engine.LastRunMessage();

	const auto beforeSuccess = editor.GetHistory().undo.size();
	ASSERT_TRUE(engine.RunStringChecked(R"PY(
neurus.assets.make_local(pending)
pending.compute.code = pending_code + "\n// successful localized draft"
)PY", &context)) << engine.LastRunMessage();
	EXPECT_EQ(editor.GetHistory().undo.size(), beforeSuccess + 1);
	EXPECT_TRUE(editor.GetResourceManager().ExternalId(pendingUid).empty());
	ASSERT_TRUE(engine.RunStringChecked("assert pending.compute.code.endswith('// successful localized draft')", &context))
		<< engine.LastRunMessage();
	editor.GetOperations().Undo();
	EXPECT_EQ(editor.GetResourceManager().ExternalId(pendingUid), "Neurus:tint_shader");
	ASSERT_TRUE(engine.RunStringChecked("assert pending.compute.code == pending_code", &context))
		<< engine.LastRunMessage();
	editor.GetOperations().Redo();
	EXPECT_TRUE(editor.GetResourceManager().ExternalId(pendingUid).empty());
	ASSERT_TRUE(engine.RunStringChecked("assert pending.compute.code.endswith('// successful localized draft')", &context))
		<< engine.LastRunMessage();
}

TEST_F(ScriptGraphTest, BypassAndRestoreUsesSocketViewsAndOneUndoEntry)
{
	ASSERT_TRUE(Run(R"PY(
assert g.uid is None and len(g.nodes) == 11 and len(g.edges) == 26
assert g.nodes["camera"].category == "data" and g.nodes["camera"].shader is None
assert g.nodes["geometry"].category == "pass"
assert g.outputs["color"].source.node == "fxaa" and not g.validate()
g.create()
compose = g.nodes["compose"]
assert compose.kind == "ComposePass" and compose.shader is None
assert compose.inputs["gHDRColor"].source.node == "lighting"
assert compose.inputs["gEmissionColor"].source.node == "geometry"
assert compose.inputs["gEmissionStrength"].source.node == "geometry"
g.connect(compose.outputs["outputComposed"], g.outputs["color"])
assert g.outputs["color"].source.name == "outputComposed"
assert g.nodes["fxaa"].inputs["gInput"].source.node == "compose"
assert compose.output_tags["outputComposed"].format == compose.outputs["outputComposed"].tag.format
)PY")) << engine.LastRunMessage();
	ASSERT_EQ(editor.GetHistory().undo.size(), 1u);
	ASSERT_TRUE(Run(R"PY(
g.connect(g.nodes["fxaa"].outputs["outputFXAA"], g.outputs["color"])
)PY")) << engine.LastRunMessage();
	ASSERT_EQ(editor.GetHistory().undo.size(), 2u);
	editor.GetOperations().Undo();
	EXPECT_TRUE(Run("assert g.outputs['color'].source.node == 'compose'")) << engine.LastRunMessage();
}

TEST_F(ScriptGraphTest, InvalidFinalWiringAndScriptExceptionsDiscardGraphWrites)
{
	ASSERT_TRUE(Run("g.create()"));
	const auto uid = editor.GetRenderManager().GraphData()->GetObjectID();
	const auto history = editor.GetHistory().undo.size();
	EXPECT_FALSE(engine.EvalStringChecked("g.disconnect(g.outputs['color'])", &context, nullptr));
	EXPECT_NE(engine.LastRunMessage().find("color"), std::string::npos) << engine.LastRunMessage();
	EXPECT_FALSE(Run(R"PY(
g.connect(g.nodes["compose"].outputs["outputComposed"], g.outputs["color"])
raise RuntimeError("discard this graph edit")
)PY"));
	EXPECT_TRUE(Run("assert g.outputs['color'].source.node == 'fxaa'")) << engine.LastRunMessage();
	EXPECT_EQ(editor.GetRenderManager().GraphData()->GetObjectID(), uid);
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
}

TEST_F(ScriptGraphTest, RejectedRunStartSkipsPythonAndClosesOpenedScopes)
{
	bool reject = true;
	editor.GetEventQueue().Subscribe<editor::event::ScriptRunStarted>([&](const auto&) {
		if (reject)
			throw std::runtime_error("could not start graph edit");
	});
	EXPECT_FALSE(Run("g.create()"));
	EXPECT_EQ(engine.LastRunMessage(), "could not start graph edit");
	EXPECT_EQ(engine.LastRunStatus(), ScriptRunStatus::ScriptError);
	reject = false;
	EXPECT_TRUE(Run("assert g.uid is None and g.create().uid is not None")) << engine.LastRunMessage();
	EXPECT_EQ(editor.GetHistory().undo.size(), 1u);
}

TEST_F(ScriptGraphTest, FailedCreationRestoresImplicitGraphAndDropsCreatedShader)
{
	const auto baseline = editor.GetResourceManager().Size();
	EXPECT_FALSE(Run(R"PY(
g.create().nodes["compose"].create_shader()
raise RuntimeError("discard creation")
)PY"));
	EXPECT_TRUE(Run("assert g.uid is None and g.nodes['compose'].shader is None")) << engine.LastRunMessage();
	EXPECT_EQ(editor.GetResourceManager().Size(), baseline);
	EXPECT_TRUE(editor.GetHistory().undo.empty());
}

TEST_F(ScriptGraphTest, RejectedGraphMutationsAndStaleShaderWritesReportAtTheCall)
{
	ASSERT_TRUE(Run("g.create()"));
	EXPECT_FALSE(Run(R"PY(
stage = g.nodes["compose"].create_shader().compute
try:
    g.add("ComposePass", id="compose")
except RuntimeError as error:
    duplicate_error = str(error)
)PY"));
	EXPECT_TRUE(Run(R"PY(
assert "Duplicate" in duplicate_error and "compose" in duplicate_error
for operation in (lambda: setattr(stage, "code", "stale"),
                  lambda: setattr(stage, "parsed", neurus.shader.ShaderStruct()),
                  lambda: stage.compile()):
    try:
        operation()
    except RuntimeError as error:
        assert "shader stage not found" in str(error)
    else:
        raise AssertionError("a stale shader stage accepted an edit")
)PY")) << engine.LastRunMessage();
}

TEST_F(ScriptGraphTest, InvalidEditStopsAtCall)
{
	ASSERT_TRUE(Run(R"PY(
g.create()
compose = g.nodes["compose"]
stage = compose.create_shader().compute
original = stage.code
edge_count = len(g.edges)
)PY")) << engine.LastRunMessage();
	const auto history = editor.GetHistory().undo.size();
	// A caught rejection can still fail the enclosing transaction. Save the
	// state seen in the handler so rollback cannot hide a partial mutation.
	Run(R"PY(
link_rejected = False
try:
    g.connect(g.nodes["fxaa"].outputs["outputFXAA"], compose.inputs["gHDRColor"])
except RuntimeError:
    link_rejected = compose.inputs["gHDRColor"].source.node == "lighting" and len(g.edges) == edge_count
)PY");
	ASSERT_TRUE(Run("assert link_rejected and compose.inputs['gHDRColor'].source.node == 'lighting'"))
		<< engine.LastRunMessage();
	Run(R"PY(
syntax_rejected = False
try:
    stage.code = original + "\nvoid broken( {"
except RuntimeError:
    syntax_rejected = stage.code == original
)PY");
	ASSERT_TRUE(Run("assert syntax_rejected and stage.code == original")) << engine.LastRunMessage();
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
	EXPECT_TRUE(Run(R"PY(
g.disconnect(g.outputs["color"])
assert g.outputs["color"].source is None
g.connect(compose.outputs["outputComposed"], g.outputs["color"])
assert g.outputs["color"].source.node == "compose"
)PY")) << engine.LastRunMessage();
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);
}

TEST_F(ScriptGraphTest, BuiltInShaderCannotAddCameraInput)
{
	ASSERT_TRUE(Run(R"PY(
g.create()
compose = g.nodes["compose"]
stage = compose.create_shader().compute
original = stage.code
camera = "layout(set = 0, binding = 5) uniform CameraUBO { mat4 viewProj; mat4 view; } camera;\n"
extended = original.replace("void main", camera + "void main")
assert extended != original
)PY")) << engine.LastRunMessage();
	const auto history = editor.GetHistory().undo.size();
	EXPECT_FALSE(Run("stage.code = extended"));
	EXPECT_TRUE(Run(R"PY(
assert stage.code == original and "camera" not in compose.inputs
assert compose.inputs["gHDRColor"].source.node == "lighting"
assert g.nodes["geometry"].inputs["camera"].source.node == "camera"
)PY")) << engine.LastRunMessage();
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
}

TEST_F(ScriptGraphTest, RenamePreservesEdgesAndShaderAssignment)
{
	ASSERT_TRUE(Run(R"PY(
g.create()
s = g.nodes["compose"].create_shader()
other = g.add("ComposePass", id="other")
g.connect(g.nodes["lighting"].outputs["outputImage"], other.inputs["gHDRColor"])
for channel in ("gEmissionColor", "gEmissionStrength"):
    g.connect(g.nodes["geometry"].outputs[channel], other.inputs[channel])
other.shader = s
assert other.shader.uid == s.uid
renamed = g.rename("other", "postprocess")
g.connect(renamed.outputs["outputComposed"], g.outputs["color"])
assert g.outputs["color"].source.node == "postprocess"
assert any(edge.to_node == "postprocess" for edge in g.edges)
assert renamed.inputs["gEmissionColor"].source.node == "geometry"
assert renamed.inputs["gEmissionStrength"].source.node == "geometry"
renamed.shader = None
assert renamed.shader is None and g.nodes["compose"].shader.uid == s.uid
)PY")) << engine.LastRunMessage();
}

TEST_F(ScriptGraphTest, RemoveThenAddWithTheSameNameInvalidatesSavedNodeAndSocket)
{
	ASSERT_TRUE(Run(R"PY(
g.create()
old = g.nodes["fxaa"]
old_output = old.outputs["outputFXAA"]
g.remove("fxaa")
new_node = g.add("FXAAPass", id="fxaa")
g.connect(g.nodes["compose"].outputs["outputComposed"], new_node.inputs["gInput"])
g.connect(new_node.outputs["outputFXAA"], g.outputs["color"])
for read in (lambda: old.kind, lambda: old_output.name):
    try:
        read()
    except (KeyError, ValueError, RuntimeError):
        pass
    else:
        raise AssertionError("a removed graph handle resolved to the replacement")
)PY")) << engine.LastRunMessage();
}

TEST_F(ScriptGraphTest, StaleProxyCannotEditReplacement)
{
	ASSERT_TRUE(Run(R"PY(
g.create()
old = g.add("CustomComputePass", id="reused")
old_uid = old.uid
old_output = old.outputs["outputImage"]
g.remove("reused")
replacement = g.add("CustomComputePass", id="reused")
replacement_shader = replacement.create_shader()
replacement_shader_uid = replacement_shader.uid
replacement_tag = replacement.outputs["outputImage"].tag
replacement_tag_fields = (replacement_tag.format, replacement_tag.usage,
                          replacement_tag.extent, replacement_tag.layers)
)PY")) << engine.LastRunMessage();
	const auto history = editor.GetHistory().undo.size();
	// Neither a retained node nor one of its sockets may resolve by the reused
	// script name and write to the new resource.
	for (const char* edit : {
		"old.shader = None",
		"old_output.tag = neurus.render.OutputTag(neurus.render.GraphFormat.rgba8_unorm, neurus.render.GraphUsage.storage_sampled)"})
	{
		EXPECT_FALSE(Run(edit)) << edit;
		EXPECT_TRUE(Run(R"PY(
assert g.nodes["reused"].shader.uid == replacement_shader_uid
tag = g.nodes["reused"].outputs["outputImage"].tag
assert (tag.format, tag.usage, tag.extent, tag.layers) == replacement_tag_fields
)PY")) << engine.LastRunMessage();
		EXPECT_EQ(editor.GetHistory().undo.size(), history);
	}
	// Identity is independent of the graph-local name, even after reuse.
	EXPECT_TRUE(Run("assert old_uid != replacement.uid")) << engine.LastRunMessage();
}

TEST_F(ScriptGraphTest, RenameRetainsNodeAndSocketProxyIdentity)
{
	ASSERT_TRUE(Run(R"PY(
g.create()
node = g.nodes["compose"]
output = node.outputs["outputComposed"]
original_uid = node.uid
renamed = g.rename("compose", "postprocess")
assert renamed.uid == original_uid
assert node.uid == original_uid and node.name == "postprocess"
assert output.node == "postprocess"
assert g.nodes["postprocess"].uid == original_uid
assert g.nodes["fxaa"].inputs["gInput"].source.node == "postprocess"
g.connect(output, g.outputs["color"])
assert g.outputs["color"].source.node == "postprocess"
)PY")) << engine.LastRunMessage();
}

TEST_F(ScriptGraphTest, PooledShaderCodeDraftWaitsForExplicitCompile)
{
	const auto* editScript = R"PY(
g.create()
compose = g.nodes["compose"]
s = compose.create_shader()
assert s.uid == compose.create_shader().uid
original = s.compute.code
import re
red, count = re.subn(r"vec4\s*\(\s*composed\s*,\s*1(?:\.0*)?\s*\)",
                     "vec4(composed * vec3(1.0, 0.05, 0.05), 1.0)", original)
assert count == 1
neurus.data.shaders[s.uid].compute.code = red
assert s.compute.code == red
)PY";
	ASSERT_TRUE(Run(editScript)) << engine.LastRunMessage();
	const auto& shader = editor.GetRenderGraph().FindNode("compose")->data.Pass()->shader;
	EXPECT_TRUE(shader->GetStage(ShaderType::COMPUTE).compileDirty);
	ASSERT_TRUE(Run("s.compute.compile()")) << engine.LastRunMessage();
	EXPECT_FALSE(shader->GetStage(ShaderType::COMPUTE).compileDirty);
}

TEST_F(ScriptGraphTest, DeferredFailureNamesOrigin)
{
	ASSERT_TRUE(Run(R"PY(
g.create()
first = g.nodes["compose"].create_shader().compute
second = g.nodes["fxaa"].create_shader().compute
bad_source = first.code + "\nfloat probe() { return missingProbeValue; }"
)PY")) << engine.LastRunMessage();
	const auto history = editor.GetHistory().undo.size();
	// Use a named Python frame and inspect the exception itself, not the
	// traceback (which would name the compile call even without attribution).
	EXPECT_FALSE(Run(R"PY(
compile_error = ""
exec(compile(r'''first.code = first.code + "\n// superseded"
first.code = bad_source
second.code = second.code + "\n// unrelated"
try:
    first.compile()
except RuntimeError as error:
    compile_error = str(error)
''', 'edit_stages.py', 'exec'))
)PY"));
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);
	ASSERT_TRUE(Run(R"PY(
assert first.code == bad_source
assert "compose" in compile_error and "missingProbeValue" in compile_error, compile_error
assert "edit_stages.py:2" in compile_error, compile_error
assert "edit_stages.py:1" not in compile_error and "edit_stages.py:3" not in compile_error, compile_error
)PY")) << engine.LastRunMessage();
	EXPECT_FALSE(Run(R"PY(
retry_error = ""
try:
    first.compile()
except RuntimeError as error:
    retry_error = str(error)
)PY"));
	EXPECT_TRUE(Run(R"PY(
assert "missingProbeValue" in retry_error and "edit_stages.py" not in retry_error, retry_error
)PY")) << engine.LastRunMessage();
}

TEST_F(ScriptGraphTest, AutomaticStructureCompileReportsOriginAndRollsBackAtScopeEnd)
{
	ASSERT_TRUE(Run(R"PY(
g.create()
compose = g.nodes["compose"]
stage = compose.create_shader().compute
original = stage.code
finished_body = False
)PY")) << engine.LastRunMessage();
	const auto history = editor.GetHistory().undo.size();
	const auto shader = editor.GetRenderGraph().FindNode("compose")->data.Pass()->shader;
	const auto bytes = shader->GetStage(ShaderType::COMPUTE).spv;
	ASSERT_FALSE(Run(R"PY(
exec(compile('''ir = stage.parsed
ir.functions.append(neurus.shader.Function(name="probe", return_type="float", body="return missingStructureValue;"))
stage.parsed = ir
g.connect(compose.outputs["outputComposed"], g.outputs["color"])
finished_body = g.outputs["color"].source.node == "compose" and any(f.name == "probe" for f in stage.parsed.functions)
''', 'edit_structure.py', 'exec'))
)PY"));
	const auto message = engine.LastRunMessage();
	EXPECT_NE(message.find("edit_structure.py:3"), std::string::npos) << message;
	EXPECT_NE(message.find("missingStructureValue"), std::string::npos) << message;
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
	EXPECT_EQ(shader->GetStage(ShaderType::COMPUTE).spv, bytes);
	EXPECT_TRUE(Run(R"PY(
assert finished_body
assert g.outputs["color"].source.node == "fxaa"
assert stage.code == original and not any(f.name == "probe" for f in stage.parsed.functions)
	)PY")) << engine.LastRunMessage();
}

TEST(ScriptGraphBindings, ShaderStructFunctionsSurviveSequentialInterpreterLifetimes)
{
	// A new ScriptEngine starts a fresh embedded interpreter. Exercise the IR
	// bindings in both lifetimes, not just a repeated run in one interpreter.
	for (int lifetime = 0; lifetime < 3; ++lifetime)
	{
		Editor editor(nullptr);
		editor.Initialize();
		editor.NewScene();
		ScriptEngine engine;
		ScriptContext context;
		ASSERT_TRUE(engine.Initialize()) << "interpreter lifetime " << lifetime;
		engine.SetEventQueue(&editor.GetEventQueue());
		editor.UpdateScriptContext(context);
		ASSERT_TRUE(engine.RunStringChecked(R"PY(
import neurus
g = neurus.render.graph
g.create()
stage = g.nodes["compose"].create_shader().compute
ir = stage.parsed
function = neurus.shader.Function(name="probe", return_type="float", body="return 1.0;")
ir.functions.append(function)
assert any(f.name == "probe" and f.body == "return 1.0;" for f in ir.functions)
stage.parsed = ir
roundtrip = stage.parsed
assert any(f.name == "probe" and f.body == "return 1.0;" for f in roundtrip.functions)
)PY", &context)) << "interpreter lifetime " << lifetime << ": " << engine.LastRunMessage();
		engine.Shutdown();
	}
}

TEST_F(ScriptGraphTest, CustomComputeNodeUsesExistingGraphShaderAndHistoryContracts)
{
	ASSERT_TRUE(Run(R"PY(
g.create()
node = g.add("CustomComputePass", id="custom")
assert node.shader is None
assert list(node.inputs) == ["inputImage"]
assert list(node.outputs) == ["outputImage"]
assert not g.validate()
g.connect(g.nodes["fxaa"].outputs["outputFXAA"], node.inputs["inputImage"])
g.connect(node.outputs["outputImage"], g.outputs["color"])
shader = node.create_shader()
assert shader.uid == node.shader.uid
assert "texelFetch" in shader.compute.code
assert not g.validate()
)PY")) << engine.LastRunMessage();
	ASSERT_EQ(editor.GetHistory().undo.size(), 1u);
	editor.GetOperations().Undo();
	EXPECT_TRUE(Run("assert g.uid is None and len(g.nodes) == 11")) << engine.LastRunMessage();
	editor.GetOperations().Redo();
	EXPECT_TRUE(Run(R"PY(
assert g.outputs["color"].source.node == "custom"
assert g.nodes["custom"].shader.uid == shader.uid
assert not g.validate()
)PY")) << engine.LastRunMessage();
}

TEST_F(ScriptGraphTest, ActiveCustomInterfaceEditsCanBeWiredAndPublishedInOneScript)
{
	ASSERT_TRUE(Run(R"PY(
g.create()
node = g.add("CustomComputePass", id="custom")
g.connect(g.nodes["fxaa"].outputs["outputFXAA"], node.inputs["inputImage"])
g.connect(node.outputs["outputImage"], g.outputs["color"])
shader = node.create_shader()
original = shader.compute.code
)PY")) << engine.LastRunMessage();
	const auto history = editor.GetHistory().undo.size();
	ASSERT_TRUE(Run(R"PY(
shader.compute.code = original.replace("void main", "layout(binding = 2) uniform sampler2D extraInput;\nvoid main")
assert "extraInput" in node.inputs
assert node.inputs["inputImage"].source.node == "fxaa"
assert any(d.node == "custom" and d.port == "extraInput" for d in g.publish())
g.connect(g.nodes["compose"].outputs["outputComposed"], node.inputs["extraInput"])
shader.compute.compile()
assert not g.publish()
)PY")) << engine.LastRunMessage();
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);
	editor.GetOperations().Undo();
	ASSERT_TRUE(Run(R"PY(
assert shader.compute.code == original
assert list(node.inputs) == ["inputImage"]
assert node.inputs["inputImage"].source.node == "fxaa"
)PY")) << engine.LastRunMessage();
	editor.GetOperations().Redo();
	EXPECT_TRUE(Run("assert node.inputs['extraInput'].source.node == 'compose' and not g.publish()"))
		<< engine.LastRunMessage();
}

TEST_F(ScriptGraphTest, RejectedPublicationRetainsTheSourceAndSocketDraft)
{
	ASSERT_TRUE(Run(R"PY(
g.create()
node = g.add("CustomComputePass", id="custom")
g.connect(g.nodes["fxaa"].outputs["outputFXAA"], node.inputs["inputImage"])
g.connect(node.outputs["outputImage"], g.outputs["color"])
shader = node.create_shader()
original = shader.compute.code
)PY")) << engine.LastRunMessage();
	ASSERT_TRUE(Run(R"PY(
shader.compute.code = original.replace("void main", "layout(binding = 2) uniform sampler2D extraInput;\nvoid main")
diagnostics = g.publish()
assert diagnostics
assert "extraInput" in node.inputs
assert "extraInput" in shader.compute.code
)PY")) << engine.LastRunMessage();
	EXPECT_TRUE(Run("assert 'extraInput' in node.inputs and 'extraInput' in shader.compute.code"))
		<< engine.LastRunMessage();
	editor.GetOperations().Undo();
	EXPECT_TRUE(Run("assert shader.compute.code == original and list(node.inputs) == ['inputImage']"))
		<< engine.LastRunMessage();
}

TEST_F(ScriptGraphTest, FailedScriptRetainsSourceEditsMadeAfterAnIntermediateCompile)
{
	ASSERT_TRUE(Run(R"PY(
g.create()
node = g.add("CustomComputePass", id="custom")
g.connect(g.nodes["fxaa"].outputs["outputFXAA"], node.inputs["inputImage"])
g.connect(node.outputs["outputImage"], g.outputs["color"])
shader = node.create_shader()
original = shader.compute.code
)PY")) << engine.LastRunMessage();
	const auto& passShader = editor.GetRenderGraph().FindNode("custom")->data.Pass()->shader;
	const auto bytes = passShader->GetStage(ShaderType::COMPUTE).spv;
	const auto history = editor.GetHistory().undo.size();
	EXPECT_FALSE(Run(R"PY(
source_a = original.replace("void main", "layout(binding = 2) uniform sampler2D inputA;\nvoid main")
source_b = original.replace("void main", "layout(binding = 3) uniform sampler2D inputB;\nvoid main")
shader.compute.code = source_a
g.connect(g.nodes["compose"].outputs["outputComposed"], node.inputs["inputA"])
shader.compute.compile()
assert not g.publish()
shader.compute.code = source_b
raise RuntimeError("discard the intermediate graph publication")
)PY"));
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);
	EXPECT_EQ(passShader->GetStage(ShaderType::COMPUTE).spv, bytes);
	EXPECT_TRUE(passShader->GetStage(ShaderType::COMPUTE).compileDirty);
	ASSERT_TRUE(Run(R"PY(
assert shader.compute.code == source_b
assert set(node.inputs) == {"inputImage", "inputB"}
assert node.inputs["inputImage"].source.node == "fxaa"
assert node.inputs["inputB"].source is None
assert g.outputs["color"].source.node == "custom"
)PY")) << engine.LastRunMessage();
	editor.GetOperations().Undo();
	ASSERT_TRUE(Run("assert shader.compute.code == original and list(node.inputs) == ['inputImage']"))
		<< engine.LastRunMessage();
	editor.GetOperations().Redo();
	EXPECT_TRUE(Run("assert shader.compute.code == source_b and set(node.inputs) == {'inputImage', 'inputB'}"))
		<< engine.LastRunMessage();
	EXPECT_EQ(passShader->GetStage(ShaderType::COMPUTE).spv, bytes);
}

TEST_F(ScriptGraphTest, ScriptNeuralCompilePublishesDynamicPortsOnce)
{
	editor.SetNeuralManifestExtractor([](std::string_view) {
		return ParseNeuralManifest(kNeuralScriptDynamicManifest);
	});
	int shaderCompiled = 0;
	bool uploaded = false;
	editor.GetEventQueue().Subscribe<editor::event::ShaderCompiled>(
		[&](const editor::event::ShaderCompiled& event) {
			++shaderCompiled;
			uploaded = event.uploaded;
		});
	sink.posted.clear();
	const auto history = editor.GetHistory().undo.size();
	ASSERT_TRUE(Run(R"PY(
g.create()
neural = g.add("NeuralPass", id="neural")
shader = neural.shader
shader.code = "class NeuralPass:\n    pass # dynamic stub\n"
shader.compile()
assert "mask" in neural.inputs and "details" in neural.outputs
g.connect(g.nodes["compose"].outputs["outputComposed"], neural.inputs["image"])
g.connect(g.nodes["compose"].outputs["outputComposed"], neural.inputs["mask"])
g.connect(neural.outputs["outputImage"], g.outputs["color"])
diagnostics = g.publish()
assert not diagnostics, [d.message for d in diagnostics]
assert g.outputs["color"].source.node == "neural"
assert g.outputs["color"].source.name == "outputImage"
)PY")) << engine.LastRunMessage();

	const auto& graph = editor.GetRenderGraph();
	const auto* node = graph.FindNode("neural");
	ASSERT_NE(node, nullptr);
	const auto shader = editor.GetResourceManager().Get<NeuralShader>(node->data.Pass()->shader->GetObjectID());
	ASSERT_TRUE(shader);
	EXPECT_EQ(shader->GetCode(), "class NeuralPass:\n    pass # dynamic stub\n");
	EXPECT_EQ(shader->GetCompiledCode(), "class NeuralPass:\n    pass # dynamic stub\n");
	EXPECT_TRUE(shader->HasCompiledProgram());
	EXPECT_EQ(shader->GetManifest(), ParseNeuralManifest(kNeuralScriptDynamicManifest));
	EXPECT_FALSE(shader->IsCompileDirty());
	ASSERT_NE(node->FindInput("image"), nullptr);
	ASSERT_NE(node->FindInput("mask"), nullptr);
	ASSERT_NE(node->FindOutput("outputImage"), nullptr);
	ASSERT_NE(node->FindOutput("details"), nullptr);
	ASSERT_TRUE(node->FindInput("image")->IsConnected());
	ASSERT_TRUE(node->FindInput("mask")->IsConnected());
	EXPECT_EQ(graph.sceneOutputs.at("color").node, "neural");
	EXPECT_EQ(graph.sceneOutputs.at("color").port, "outputImage");
	EXPECT_TRUE(ValidateCPUGraph(graph, editor.GetRenderManager().Defaults()).empty());
	EXPECT_EQ(shaderCompiled, 1);
	EXPECT_TRUE(uploaded);
	EXPECT_EQ(sink.Count<render::UploadShaderRequest>(), 1);
	EXPECT_EQ(sink.Count<render::CompileRenderGraphRequest>(), 1);
	const auto* request = sink.LastGraphRequest();
	ASSERT_NE(request, nullptr);
	ASSERT_TRUE(request->graph);
	ASSERT_TRUE(request->shaders.contains("neural"));
	EXPECT_EQ(request->shaders.at("neural").uid, shader->GetObjectID());
	EXPECT_EQ(request->shaders.at("neural").version, shader->GetVersion());
	const auto* published = request->graph->FindNode("neural");
	ASSERT_NE(published, nullptr);
	EXPECT_NE(published->FindInput("mask"), nullptr);
	EXPECT_NE(published->FindOutput("details"), nullptr);
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);
}

TEST_F(ScriptGraphTest, ScriptNeuralCompileFailureRetainsPreviousPublication)
{
	editor.SetNeuralManifestExtractor([](std::string_view) {
		return ParseNeuralManifest(kNeuralScriptIdentityManifest);
	});
	ASSERT_TRUE(Run(R"PY(
g.create()
neural = g.add("NeuralPass", id="neural")
g.connect(g.nodes["compose"].outputs["outputComposed"], neural.inputs["image"])
g.connect(neural.outputs["outputImage"], g.outputs["color"])
shader = neural.shader
shader.code = "class NeuralPass:\n    pass # compiled\n"
shader.compile()
diagnostics = g.publish()
assert not diagnostics, [d.message for d in diagnostics]
)PY")) << engine.LastRunMessage();
	const auto* node = editor.GetRenderGraph().FindNode("neural");
	ASSERT_NE(node, nullptr);
	const auto shader = editor.GetResourceManager().Get<NeuralShader>(node->data.Pass()->shader->GetObjectID());
	ASSERT_TRUE(shader);
	const std::string compiledSource = shader->GetCompiledCode();
	const auto compiledManifest = shader->GetManifest();
	const auto recordBefore = project::ToRecord(editor.GetRenderGraph());
	sink.posted.clear();

	editor.SetNeuralManifestExtractor([](std::string_view) -> NeuralManifest {
		throw std::runtime_error("stub extractor failed: broken pass");
	});
	ASSERT_TRUE(Run(R"PY(
broken = "class NeuralPass:\n    pass # broken\n"
compile_error = ""
try:
    neural.shader.code = broken
    neural.shader.compile()
except RuntimeError as error:
    compile_error = str(error)
assert compile_error, "compile failure was not surfaced"
assert "stub extractor failed" in compile_error, compile_error
assert neural.shader.code == broken
diagnostics = g.publish()
assert diagnostics
assert any("uncompiled edits" in d.message for d in diagnostics), [d.message for d in diagnostics]
)PY")) << engine.LastRunMessage();
	EXPECT_EQ(shader->GetCompiledCode(), compiledSource);
	EXPECT_EQ(shader->GetManifest(), compiledManifest);
	EXPECT_EQ(shader->GetCode(), "class NeuralPass:\n    pass # broken\n");
	EXPECT_TRUE(shader->IsCompileDirty());
	EXPECT_NE(shader->GetErrorMessage().find("stub extractor failed"), std::string::npos);
	EXPECT_TRUE(sink.posted.empty());
	EXPECT_EQ(project::ToRecord(editor.GetRenderGraph()), recordBefore);
	const auto* unchanged = editor.GetRenderGraph().FindNode("neural");
	ASSERT_NE(unchanged, nullptr);
	ASSERT_NE(unchanged->FindInput("image"), nullptr);
	EXPECT_EQ(unchanged->inputs.size(), 1u);
	ASSERT_NE(unchanged->FindOutput("outputImage"), nullptr);
	EXPECT_EQ(unchanged->outputs.size(), 1u);
	ASSERT_TRUE(unchanged->FindInput("image")->IsConnected());
}

} // namespace
} // namespace neurus
