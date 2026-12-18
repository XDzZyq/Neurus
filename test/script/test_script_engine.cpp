#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "asset/AssetStore.hpp"
#include "asset/Project.hpp"
#include "asset/ResourceManager.hpp"
#include "asset/components/ExportComponent.hpp"
#include "asset/components/ResourceComponent.hpp"
#include "asset/data/MeshData.hpp"
#include "asset/registrations/DataRegistration.hpp"
#include "editor/Editor.hpp"
#include "editor/components/HistoryComponent.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "core/Log.hpp"
#include "plugin/PluginManager.hpp"
#include "scene/Mesh.hpp"
#include "script/PythonRuntime.hpp"
#include "script/ScriptContext.hpp"
#include "script/ScriptConsole.hpp"
#include "script/ScriptEngine.hpp"
#include "shader/RenderShader.hpp"

TEST(ScriptEngine, EvalReportsErrorsAndLogsTheNextResult)
{
	neurus::ScriptEngine engine;
	ASSERT_TRUE(engine.Initialize());
	const std::size_t before = neurus::LogBuffer::instance().ErrorCount();
	EXPECT_EQ(engine.EvalString("1 / 0"), "");
	EXPECT_GT(neurus::LogBuffer::instance().ErrorCount(), before);
	EXPECT_FALSE(engine.EvalStringChecked("1 / 0").has_value());
	EXPECT_EQ(engine.EvalStringChecked("6 * 7").value_or(""), "42");
	engine.Console().Clear();
	EXPECT_EQ(engine.EvalString("1 + 2"), "3");

	bool logged = false;
	for (std::size_t i = 0; i < engine.Console().Size(); ++i)
	{
		const neurus::ScriptLine line = engine.Console().At(i);
		if (line.kind == neurus::ScriptLineKind::Result && line.text.find('3') != std::string::npos)
			logged = true;
	}
	EXPECT_TRUE(logged);
	engine.Shutdown();
}

TEST(ScriptEngine, CheckedRunDistinguishesStderrFromARaise)
{
	neurus::ScriptEngine engine;
	ASSERT_TRUE(engine.Initialize());
	engine.Console().Clear();

	// stderr output alone is not a failed run: a script may log to it.
	EXPECT_TRUE(engine.RunStringChecked(
		"import sys; print('out'); print('err', file=sys.stderr)"));
	EXPECT_FALSE(engine.RunStringChecked("raise RuntimeError('boom')"));

	bool sawOutput = false;
	bool sawError = false;
	for (std::size_t i = 0; i < engine.Console().Size(); ++i)
	{
		const neurus::ScriptLine line = engine.Console().At(i);
		sawOutput = sawOutput
			|| (line.kind == neurus::ScriptLineKind::Output && line.text.find("out") != std::string::npos);
		sawError = sawError
			|| (line.kind == neurus::ScriptLineKind::Error && line.text.find("err") != std::string::npos);
	}
	EXPECT_TRUE(sawOutput);
	EXPECT_TRUE(sawError);
	engine.Shutdown();
}

TEST(ScriptEngine, ReportsPythonVersion)
{
	neurus::ScriptEngine engine;
	ASSERT_TRUE(engine.Initialize());
	EXPECT_TRUE(engine.IsReady());
	EXPECT_FALSE(engine.PythonVersion().empty());
	EXPECT_NO_THROW((void)engine.EnvironmentPath());
	engine.Shutdown();
	EXPECT_FALSE(engine.IsReady());
	EXPECT_TRUE(engine.PythonVersion().empty());
}

TEST(ScriptEngine, RunFileExecutesATempScript)
{
	neurus::ScriptEngine engine;
	ASSERT_TRUE(engine.Initialize());
	const auto path = std::filesystem::temp_directory_path() / "neurus_runfile_test.py";
	std::ofstream(path) << "import builtins\n"
	                       "builtins.__neurus_ran = True\n"
	                       "print('neurus runfile output')\n";

	engine.Console().Clear();
	const std::size_t errorsBefore = neurus::LogBuffer::instance().ErrorCount();
	EXPECT_NO_THROW(engine.RunFile(path.string()));
	// A raising run would have logged an error instead of executing cleanly.
	EXPECT_EQ(neurus::LogBuffer::instance().ErrorCount(), errorsBefore);

	// Prove the file ran: the flag it set is visible to a later snippet
	// (a failed `assert` raises, which RunString logs rather than throws).
	const std::size_t beforeFlagCheck = neurus::LogBuffer::instance().ErrorCount();
	EXPECT_NO_THROW(engine.RunString("import builtins; assert builtins.__neurus_ran"));
	EXPECT_EQ(neurus::LogBuffer::instance().ErrorCount(), beforeFlagCheck);

	// Prove its stdout was captured into the console buffer.
	bool captured = false;
	for (std::size_t i = 0; i < engine.Console().Size(); ++i)
	{
		const neurus::ScriptLine line = engine.Console().At(i);
		if (line.kind == neurus::ScriptLineKind::Output
		    && line.text.find("neurus runfile output") != std::string::npos)
		{
			captured = true;
		}
	}
	EXPECT_TRUE(captured);

	engine.Shutdown();
	std::filesystem::remove(path);
}

TEST(ScriptEngine, CapturesErrorTracebackInConsole)
{
	neurus::ScriptEngine engine;
	ASSERT_TRUE(engine.Initialize());
	engine.Console().Clear();
	const auto before = neurus::LogBuffer::instance().ErrorCount();
	EXPECT_NO_THROW(engine.RunString("raise ValueError('neurus boom')"));

	bool found = false;
	for (std::size_t i = 0; i < engine.Console().Size(); ++i)
	{
		const neurus::ScriptLine line = engine.Console().At(i);
		if (line.kind == neurus::ScriptLineKind::Error
		    && line.text.find("neurus boom") != std::string::npos)
		{
			found = true;
		}
	}
	EXPECT_TRUE(found);
	EXPECT_GT(neurus::LogBuffer::instance().ErrorCount(), before);
	EXPECT_EQ(engine.EvalString("2 + 2"), "4");
	engine.Shutdown();
}

TEST(ScriptEngine, RunsQueuedScriptsOnExecutePending)
{
	neurus::ScriptEngine engine;
	ASSERT_TRUE(engine.Initialize());

	// Two snippets queued in order; the second builds on the first, so a run
	// out of order or a skipped entry fails the assertion after the drain.
	engine.Submit("import builtins\nbuiltins.__neurus_q = 1");
	engine.Submit("import builtins\nbuiltins.__neurus_q = builtins.__neurus_q + 41");

	engine.ExecutePending(neurus::ScriptContext{});

	const std::size_t before = neurus::LogBuffer::instance().ErrorCount();
	engine.RunString("import builtins\nassert builtins.__neurus_q == 42");
	EXPECT_EQ(neurus::LogBuffer::instance().ErrorCount(), before)
		<< "queued scripts did not run in order";

	engine.Shutdown();
}

TEST(ScriptConsoleBuffer, TruncatesHugeLines)
{
	neurus::ScriptConsoleBuffer buffer;
	buffer.Append(neurus::ScriptLineKind::Output,
	              std::string(neurus::kScriptConsoleMaxLine + 100, 'x'));

	ASSERT_EQ(buffer.Size(), 1u);
	const neurus::ScriptLine line = buffer.At(0);
	EXPECT_LT(line.text.size(), neurus::kScriptConsoleMaxLine + 32);
	EXPECT_NE(line.text.find("[truncated]"), std::string::npos);
}

TEST(ScriptConsoleBuffer, RingDropsOldestAndAssignsSeq)
{
	neurus::ScriptConsoleBuffer buffer;
	for (int i = 0; i < 5; ++i)
	{
		buffer.Append(neurus::ScriptLineKind::Input, std::to_string(i));
	}
	EXPECT_EQ(buffer.Size(), 5u);
	EXPECT_EQ(buffer.At(0).text, "0");
	EXPECT_LT(buffer.At(0).seq, buffer.At(4).seq);

	// Overflow: push past capacity and confirm the oldest lines are dropped.
	for (std::size_t i = 5; i < neurus::kScriptConsoleCapacity + 10; ++i)
	{
		buffer.Append(neurus::ScriptLineKind::Output, std::to_string(i));
	}
	EXPECT_EQ(buffer.Size(), neurus::kScriptConsoleCapacity);
	EXPECT_EQ(buffer.At(0).text, "10");  // 0..9 evicted
	EXPECT_EQ(buffer.At(neurus::kScriptConsoleCapacity - 1).text,
	          std::to_string(neurus::kScriptConsoleCapacity + 9));

	// Clear() empties the buffer and the ring restarts cleanly afterwards.
	buffer.Clear();
	EXPECT_EQ(buffer.Size(), 0u);

	for (int i = 0; i < 3; ++i)
	{
		buffer.Append(neurus::ScriptLineKind::Input, std::to_string(i));
	}
	EXPECT_EQ(buffer.Size(), 3u);
	buffer.Clear();
	EXPECT_EQ(buffer.Size(), 0u);

	// A post-Clear append is visible at logical index 0.
	buffer.Append(neurus::ScriptLineKind::Output, "after clear");
	EXPECT_EQ(buffer.Size(), 1u);
	EXPECT_EQ(buffer.At(0).text, "after clear");
}

TEST(ScriptEngine, AppendsIndependentMeshDataWithProviderFreeHistoryReplay)
{
	namespace fs = std::filesystem;
	const auto root = fs::temp_directory_path() /
		("neurus_generic_mesh_append_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { fs::path path; ~RemoveRoot() { std::error_code ignored; fs::remove_all(path, ignored); } } cleanup{root};
	const auto package = root / "store/Neurus/versions/1.0" / std::string(64, 'a');
	fs::create_directories(package / "meshes");
	fs::copy_file(fs::path(__FILE__).parent_path().parent_path().parent_path() / "res/obj/plane.obj",
		package / "meshes/plane.obj");
	const auto sources = fs::path(__FILE__).parent_path().parent_path().parent_path() / "res/shaders/render";
	fs::create_directories(package / "shaders");
	for (const char* name : {"gbuffer.vert.glsl", "gbuffer.frag.glsl"})
		fs::copy_file(sources / name, package / "shaders" / name);
	{
		neurus::ResourceManager resources;
		const auto geometry = resources.Load<neurus::MeshData>(
			neurus::AssetStore::Open(package).Bind("meshes/plane.obj"));
		ASSERT_TRUE(geometry);
		neurus::ShaderUnit vertex{neurus::AssetStore::Open(package).Bind("shaders/gbuffer.vert.glsl"), {}, {}};
		neurus::ShaderUnit fragment{neurus::AssetStore::Open(package).Bind("shaders/gbuffer.frag.glsl"), {}, {}};
		const auto shader = resources.Load<neurus::RenderShader>("OrdinaryShader", std::move(vertex), std::move(fragment));
		ASSERT_TRUE(shader->ParseAndGenerate());
		ASSERT_TRUE(shader->CompileToSpv());
		const auto mesh = resources.Load<neurus::Mesh>(geometry);
		mesh->SetObjShader(shader);
		ASSERT_EQ(mesh->o_shader.id(), shader->GetObjectID());
		neurus::project::ExportComponent exports(resources);
		exports.Mark(geometry->GetObjectID(), "geometry");
		exports.Mark(mesh->GetObjectID(), "mesh");
		neurus::project::Project document;
		document.Register<neurus::project::ResourceComponent>(resources);
		document.Register<neurus::project::ExportComponent>(exports);
		document.Save((package / "library.neurus.json").string());
		const auto manifest = nlohmann::json{
			{"name", "Neurus"}, {"namespace", "Neurus"}, {"version", "1.0"},
			{"display_name", "Neurus"}, {"manifest_digest", std::string(64, 'a')},
			{"python_root", "res/python"}, {"dependencies", nlohmann::json::array()},
			{"contributions", nlohmann::json::array()},
			{"libraries", nlohmann::json::array({{{"source", "library.neurus.json"}}})},
			{"exports", nlohmann::json::array(
				{{{"id", "Neurus:geometry"}, {"uid", geometry->GetObjectID()},
				  {"type", "neurus::MeshData"}, {"source", "library.neurus.json"}},
				 {{"id", "Neurus:mesh"}, {"uid", mesh->GetObjectID()},
				  {"type", "neurus::Mesh"}, {"source", "library.neurus.json"}}})}};
		std::ofstream(package / "manifest.json") << manifest.dump();
		std::ofstream(root / "store/registry.json") << nlohmann::json{
			{"schema_version", 1}, {"generation", 5},
			{"plugins", {{"Neurus", {{"manifest", manifest}, {"generation", 5}, {"enabled", true}}}}}
		}.dump();
	}
	neurus::plugin::PluginManager plugins({root / "store", {}, {}, root / "environment", {}});
	ASSERT_TRUE(plugins.Info("Neurus"));
	ASSERT_TRUE(plugins.Info("Neurus")->activeEnabled) << plugins.Info("Neurus")->diagnostic;
	neurus::Editor editor(nullptr, {}, &plugins);
	editor.Initialize();
	editor.NewScene();
	neurus::ScriptEngine engine;
	neurus::ScriptContext context;
	ASSERT_TRUE(engine.Initialize());
	engine.SetEventQueue(&editor.GetEventQueue());
	editor.UpdateScriptContext(context);
	const auto before = editor.GetResourceManager().Size();
	ASSERT_TRUE(engine.RunStringChecked(R"PY(
import neurus
first = neurus.assets.append("Neurus:geometry")
first_uid = first.uid
assert first.type == "neurus::MeshData"
)PY", &context)) << engine.LastRunMessage();
	ASSERT_TRUE(engine.RunStringChecked(R"PY(
second = neurus.assets.append("Neurus:geometry")
second_uid = second.uid
assert second.type == "neurus::MeshData"
assert second_uid != first_uid
)PY", &context)) << engine.LastRunMessage();
	ASSERT_TRUE(engine.RunStringChecked("neurus.assets.mark_export(first, 'public_geometry')", &context))
		<< engine.LastRunMessage();
	const auto firstText = engine.EvalStringChecked("first_uid", &context);
	const auto secondText = engine.EvalStringChecked("second_uid", &context);
	ASSERT_TRUE(firstText && secondText) << engine.LastRunMessage();
	const int firstUid = std::stoi(*firstText), secondUid = std::stoi(*secondText);
	ASSERT_GT(firstUid, 0);
	ASSERT_GT(secondUid, 0);
	ASSERT_NE(firstUid, secondUid);
	ASSERT_TRUE(editor.GetResourceManager().Get<neurus::MeshData>(firstUid));
	ASSERT_TRUE(editor.GetResourceManager().Get<neurus::MeshData>(secondUid));
	EXPECT_EQ(editor.GetResourceManager().RegisteredTypeName(firstUid), "neurus::MeshData");
	EXPECT_EQ(editor.GetResourceManager().RegisteredTypeName(secondUid), "neurus::MeshData");
	EXPECT_EQ(editor.GetResourceManager().Size(), before + 2);
	EXPECT_TRUE(editor.GetResourceManager().ExternalId(firstUid).empty());
	EXPECT_TRUE(editor.GetResourceManager().ExternalId(secondUid).empty());
	ASSERT_EQ(editor.GetExportState().entries.size(), 1u);
	EXPECT_EQ(editor.GetExportState().entries.front().uid, firstUid);
	EXPECT_EQ(editor.GetExportState().entries.front().type, "neurus::MeshData");
	editor.GetOperations().Undo(); // Unmark the export, then remove the second append.
	EXPECT_TRUE(editor.GetExportState().entries.empty());
	editor.GetOperations().Undo();
	EXPECT_TRUE(editor.GetResourceManager().Contains(firstUid));
	EXPECT_FALSE(editor.GetResourceManager().Contains(secondUid));
	editor.GetOperations().Redo();
	ASSERT_TRUE(editor.GetResourceManager().Get<neurus::MeshData>(secondUid));
	editor.GetOperations().Redo();
	ASSERT_EQ(editor.GetExportState().entries.size(), 1u);
	const auto saved = root / "destination.neurus.json";
	{
		neurus::project::Project project;
		project.Register<neurus::project::ResourceComponent>(editor.GetResourceManager());
		project.Register<neurus::project::ExportComponent>(editor.GetResourceManager(), editor.GetExportState());
		project.Register<neurus::project::HistoryComponent>(editor.GetOperations());
		project.Save(saved.string());
	}
	ASSERT_TRUE(engine.RunStringChecked(R"PY(
referenced = neurus.assets.reference("Neurus:geometry")
reference_uid = referenced.uid
assert referenced.type == "neurus::MeshData"
assert reference_uid not in (first_uid, second_uid)
neurus.assets.make_local(referenced)
assert referenced.uid == reference_uid
assert referenced.type == "neurus::MeshData"
)PY", &context)) << engine.LastRunMessage();
	const auto referencedText = engine.EvalStringChecked("reference_uid", &context);
	ASSERT_TRUE(referencedText) << engine.LastRunMessage();
	const int referencedUid = std::stoi(*referencedText);
	ASSERT_TRUE(editor.GetResourceManager().Get<neurus::MeshData>(referencedUid));
	EXPECT_TRUE(editor.GetResourceManager().ExternalId(referencedUid).empty());
	ASSERT_TRUE(engine.RunStringChecked("neurus.assets.retarget_export('public_geometry', referenced)", &context))
		<< engine.LastRunMessage();
	ASSERT_EQ(editor.GetExportState().entries.size(), 1u);
	EXPECT_EQ(editor.GetExportState().entries.front().uid, referencedUid);
	// An ordinary mesh export carries shader and geometry dependencies. Its
	// read-only reference must not allocate either on a rejected shader edit.
	ASSERT_TRUE(engine.RunStringChecked(R"PY(
referenced_mesh = neurus.assets.reference("Neurus:mesh")
referenced_mesh_uid = referenced_mesh.uid
assert referenced_mesh.type == "neurus::Mesh"
)PY", &context)) << engine.LastRunMessage();
	const auto meshUidText = engine.EvalStringChecked("referenced_mesh_uid", &context);
	ASSERT_TRUE(meshUidText) << engine.LastRunMessage();
	const int meshUid = std::stoi(*meshUidText);
	const auto referencedMesh = editor.GetResourceManager().Get<neurus::Mesh>(meshUid);
	ASSERT_TRUE(referencedMesh);
	ASSERT_GT(referencedMesh->o_shader.id(), 0);
	const int referenceShaderUid = referencedMesh->o_shader.id();
	const int referenceGeometryUid = referencedMesh->o_mesh.id();
	const auto historyBeforeRejected = editor.GetHistory().undo.size();
	const auto unrelatedLocal = editor.GetResourceManager().Load<neurus::Mesh>();
	const int unrelatedUid = unrelatedLocal->GetObjectID();
	const auto beforeTransientLink = editor.GetResourceManager().Size();
	EXPECT_THROW(editor.GetEventQueue().Emit(neurus::editor::event::ObjectShaderSetRequested{
		unrelatedUid, referenceShaderUid}), std::invalid_argument);
	EXPECT_EQ(unrelatedLocal->o_shader.id(), 0);
	EXPECT_EQ(editor.GetResourceManager().Size(), beforeTransientLink);
	EXPECT_EQ(editor.GetHistory().undo.size(), historyBeforeRejected);
	// Both the unlink and shader replacement paths must reject a reference
	// before they change links, register shaders, or record history.
	EXPECT_FALSE(engine.RunStringChecked(
		"neurus.data.meshes[referenced_mesh_uid].shader.remove()", &context));
	EXPECT_NE(engine.LastRunMessage().find("read-only"), std::string::npos) << engine.LastRunMessage();
	EXPECT_EQ(referencedMesh->o_shader.id(), referenceShaderUid);
	EXPECT_EQ(editor.GetResourceManager().Size(), beforeTransientLink);
	EXPECT_EQ(editor.GetHistory().undo.size(), historyBeforeRejected);
	EXPECT_FALSE(engine.RunStringChecked(R"PY(
import neurus
neurus.data.meshes[referenced_mesh_uid].shader.create()
)PY", &context));
	EXPECT_NE(engine.LastRunMessage().find("read-only"), std::string::npos) << engine.LastRunMessage();
	EXPECT_EQ(referencedMesh->o_shader.id(), referenceShaderUid);
	EXPECT_EQ(editor.GetResourceManager().Size(), beforeTransientLink);
	EXPECT_EQ(editor.GetHistory().undo.size(), historyBeforeRejected);
	ASSERT_TRUE(engine.RunStringChecked("neurus.assets.make_local(referenced_mesh)", &context))
		<< engine.LastRunMessage();
	EXPECT_TRUE(editor.GetResourceManager().ExternalId(meshUid).empty());
	EXPECT_TRUE(editor.GetResourceManager().ExternalId(referenceShaderUid).empty());
	EXPECT_TRUE(editor.GetResourceManager().ExternalId(referenceGeometryUid).empty());
	ASSERT_TRUE(engine.RunStringChecked("neurus.data.meshes[referenced_mesh_uid].shader.remove()", &context))
		<< engine.LastRunMessage();
	EXPECT_EQ(referencedMesh->o_shader.id(), 0);
	ASSERT_TRUE(engine.RunStringChecked("neurus.data.meshes[referenced_mesh_uid].shader.create()", &context))
		<< engine.LastRunMessage();
	EXPECT_GT(referencedMesh->o_shader.id(), 0);
	// An appended mesh is not a scene object: its shader link is nevertheless
	// an ordinary pooled dependency. A failed script must compensate both the
	// append and its later unlink, without disturbing earlier undo/redo entries.
	const auto stableShaderUid = referencedMesh->o_shader.id();
	const auto sizeBeforeFailedScope = editor.GetResourceManager().Size();
	const auto historyBeforeFailedScope = editor.GetHistory().undo.size();
	const auto redoBeforeFailedScope = editor.GetHistory().redo.size();
	EXPECT_FALSE(engine.RunStringChecked(R"PY(
discarded_mesh = neurus.assets.append("Neurus:mesh")
discarded_mesh_uid = discarded_mesh.uid
neurus.data.meshes[discarded_mesh_uid].shader.remove()
raise RuntimeError("discard mesh and dependent shader unlink")
)PY", &context));
	EXPECT_NE(engine.LastRunMessage().find("discard mesh and dependent shader unlink"), std::string::npos)
		<< engine.LastRunMessage();
	const auto discardedText = engine.EvalStringChecked("discarded_mesh_uid", &context);
	ASSERT_TRUE(discardedText) << engine.LastRunMessage();
	const int discardedUid = std::stoi(*discardedText);
	EXPECT_FALSE(editor.GetResourceManager().Contains(discardedUid));
	EXPECT_EQ(editor.GetResourceManager().Size(), sizeBeforeFailedScope);
	EXPECT_EQ(editor.GetHistory().undo.size(), historyBeforeFailedScope);
	EXPECT_EQ(editor.GetHistory().redo.size(), redoBeforeFailedScope);
	EXPECT_EQ(referencedMesh->o_shader.id(), stableShaderUid);
	EXPECT_TRUE(fs::exists(package / "meshes/plane.obj"));
	EXPECT_TRUE(fs::exists(package / "shaders/gbuffer.vert.glsl"));
	EXPECT_TRUE(fs::exists(package / "shaders/gbuffer.frag.glsl"));
	// A scene-membership operation is intentionally not involved: the mesh
	// was appended to the resource pool only, never added to the scene.
	editor.GetOperations().Undo();
	EXPECT_EQ(referencedMesh->o_shader.id(), 0);
	editor.GetOperations().Redo();
	EXPECT_EQ(referencedMesh->o_shader.id(), stableShaderUid);
	engine.Shutdown();
	fs::remove_all(root / "store");
	neurus::Editor reopened(nullptr);
	reopened.Initialize();
	reopened.BeginLoad();
	{
		neurus::project::Project project;
		project.Register<neurus::project::ResourceComponent>(reopened.GetResourceManager());
		project.Register<neurus::project::ExportComponent>(reopened.GetResourceManager(), reopened.GetExportState());
		project.Register<neurus::project::HistoryComponent>(reopened.GetOperations());
		project.Load(saved.string());
	}
	reopened.FinishLoad();
	ASSERT_TRUE(reopened.GetResourceManager().Get<neurus::MeshData>(firstUid));
	ASSERT_TRUE(reopened.GetResourceManager().Get<neurus::MeshData>(secondUid));
	ASSERT_EQ(reopened.GetExportState().entries.size(), 1u);
	EXPECT_EQ(reopened.GetExportState().entries.front().uid, firstUid);
	reopened.GetOperations().Undo();
	EXPECT_TRUE(reopened.GetExportState().entries.empty());
	reopened.GetOperations().Undo();
	EXPECT_TRUE(reopened.GetResourceManager().Contains(firstUid));
	EXPECT_FALSE(reopened.GetResourceManager().Contains(secondUid));
	reopened.GetOperations().Redo();
	EXPECT_TRUE(reopened.GetResourceManager().Get<neurus::MeshData>(secondUid));
	reopened.GetOperations().Redo();
	ASSERT_EQ(reopened.GetExportState().entries.size(), 1u);
	EXPECT_EQ(reopened.GetExportState().entries.front().uid, firstUid);
}

namespace
{
struct CapsuleToken
{
	CapsuleToken(int tokenValue, int* counter)
		: value(tokenValue)
		, destroyCount(counter)
	{
	}

	int value = 0;
	int* destroyCount = nullptr;
};

void DestroyCapsuleToken(void* managedTensor)
{
	if (managedTensor == nullptr)
		return;
	auto* token = static_cast<CapsuleToken*>(managedTensor);
	++*token->destroyCount;
	delete token;
}
}  // namespace

TEST(ScriptEngine, CallWithDLPackTransfersCapsuleOwnership)
{
	neurus::ScriptEngine engine;
	ASSERT_TRUE(engine.Initialize());
	ASSERT_TRUE(engine.RunStringChecked(R"PY(
import sys
import types

_module = types.ModuleType("neurus_test_capsule")
_module.retained = []

def inspect_args(text, capsule):
    return f"{text}|{type(capsule).__name__}|{capsule}"

def retain(text, capsule):
    _module.retained.append(capsule)
    return f"retained|{text}"

def raise_after_capsule(text, capsule):
    if type(capsule).__name__ != "PyCapsule" or not text:
        raise TypeError("missing capsule argument")
    raise RuntimeError("capsule boom")

_module.inspect_args = inspect_args
_module.retain = retain
_module.raise_after_capsule = raise_after_capsule
sys.modules["neurus_test_capsule"] = _module
)PY")) << engine.LastRunMessage();

	// String args precede capsules, and an unconsumed capsule destroys its tensor once.
	int destroyed = 0;
	const std::array<std::string, 1> stringArgs{"prefix"};
	auto orderingToken = std::make_unique<CapsuleToken>(1, &destroyed);
	const std::array<neurus::script::PythonDLPackArgument, 1> orderingCapsules{{
		{orderingToken.release(), DestroyCapsuleToken},
	}};
	const std::string inspected = engine.Runtime().CallWithDLPack(
		"neurus_test_capsule", "inspect_args", stringArgs, orderingCapsules);
	EXPECT_EQ(inspected.rfind("prefix|PyCapsule|", 0), 0u) << inspected;
	EXPECT_NE(inspected.find("\"dltensor\""), std::string::npos) << inspected;
	EXPECT_EQ(destroyed, 1);

	// A capsule retained by Python stays alive until Python releases it.
	destroyed = 0;
	auto retainedToken = std::make_unique<CapsuleToken>(2, &destroyed);
	const std::array<neurus::script::PythonDLPackArgument, 1> retainedCapsules{{
		{retainedToken.release(), DestroyCapsuleToken},
	}};
	const std::string retained = engine.Runtime().CallWithDLPack(
		"neurus_test_capsule", "retain", stringArgs, retainedCapsules);
	EXPECT_EQ(retained, "retained|prefix");
	EXPECT_EQ(destroyed, 0);
	ASSERT_TRUE(engine.RunStringChecked(
		"import sys\nsys.modules['neurus_test_capsule'].retained.clear()"))
		<< engine.LastRunMessage();
	EXPECT_EQ(destroyed, 1);

	// A Python exception still destroys the unconsumed capsule exactly once.
	destroyed = 0;
	auto failingToken = std::make_unique<CapsuleToken>(3, &destroyed);
	const std::array<neurus::script::PythonDLPackArgument, 1> failingCapsules{{
		{failingToken.release(), DestroyCapsuleToken},
	}};
	try
	{
		(void)engine.Runtime().CallWithDLPack(
			"neurus_test_capsule", "raise_after_capsule", stringArgs, failingCapsules);
		FAIL() << "expected the Python raise to propagate";
	}
	catch (const std::runtime_error& error)
	{
		EXPECT_NE(std::string(error.what()).find("capsule boom"), std::string::npos)
			<< error.what();
	}
	EXPECT_EQ(destroyed, 1);

	// An incomplete managedTensor/destroy pair is rejected before calling Python.
	destroyed = 0;
	CapsuleToken localToken(4, &destroyed);
	const std::array<neurus::script::PythonDLPackArgument, 1> missingDestroy{{
		{&localToken, nullptr},
	}};
	EXPECT_THROW(engine.Runtime().CallWithDLPack(
		"neurus_test_capsule", "inspect_args", stringArgs, missingDestroy),
		std::invalid_argument);
	const std::array<neurus::script::PythonDLPackArgument, 1> missingTensor{{
		{nullptr, DestroyCapsuleToken},
	}};
	EXPECT_THROW(engine.Runtime().CallWithDLPack(
		"neurus_test_capsule", "inspect_args", stringArgs, missingTensor),
		std::invalid_argument);
	EXPECT_EQ(destroyed, 0);

	engine.Shutdown();
}
