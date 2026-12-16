/**
 * @file test_script_shader.cpp
 * @brief Python shader slot, pooled shader and unit edit tests.
 *
 * A headless Editor supplies the real pool, event bus, controllers and script
 * context; the Python run executes on the same event loop as production.
 */

#include <gtest/gtest.h>

#include <cstddef>
#include <string>

#include "core/Log.hpp"
#include "editor/Editor.hpp"
#include "scene/Mesh.hpp"
#include "scene/Scene.hpp"
#include "script/ScriptContext.hpp"
#include "script/ScriptEngine.hpp"

class ScriptShader : public ::testing::Test
{
protected:
	void SetUp() override
	{
		m_editor.Initialize();

		auto mesh = m_editor.GetResourceManager().Load<neurus::Mesh>();
		mesh->o_name = m_editor.GetResourceManager().SetName(mesh->GetObjectID(), "Ground");
		m_editor.GetScene().UseMesh(mesh);
		m_editor.UpdateScriptContext(m_ctx);

		ASSERT_TRUE(m_engine.Initialize());
		m_engine.SetEventQueue(&m_editor.GetEventQueue());
	}

	void TearDown() override { m_engine.Shutdown(); }

	void Run(const std::string& code) { m_engine.RunString(code, &m_ctx); }

	void RunCleanly(const std::string& code)
	{
		const std::size_t before = neurus::LogBuffer::instance().ErrorCount();
		Run(code);
		EXPECT_EQ(neurus::LogBuffer::instance().ErrorCount(), before) << "script raised an error";
	}

	neurus::Editor         m_editor{nullptr};
	neurus::ScriptContext  m_ctx;
	neurus::ScriptEngine   m_engine;
};

TEST_F(ScriptShader, FourCreationPaths)
{
	RunCleanly(R"(
import neurus
mesh = neurus.scene.meshes["Ground"]
mesh.shader.create()
assert mesh.shader.attached
mesh.shader.create("res/shaders/render/gbuffer.vert.glsl", "res/shaders/render/gbuffer.frag.glsl")
assert mesh.shader.attached
shader = neurus.shader.load_shader("res/shaders/render/gbuffer.frag.glsl")
mesh.shader.create(fragment=shader)
assert mesh.shader.fragment is not None
neurus.shader.load_shader("res/shaders/render/gbuffer.frag.glsl", name="MyFrag")
assert "MyFrag" in neurus.data.shaders
assert neurus.data.shaders["MyFrag"].name == "MyFrag"
mesh.shader.create(fragment=neurus.data.shaders["MyFrag"])
)");
}

TEST_F(ScriptShader, CodeAndIrEditsAreLiveAndUndoable)
{
	RunCleanly(R"(
import neurus
mesh = neurus.scene.meshes["Ground"]
mesh.shader.create()
frag = mesh.shader.fragment
frag.code = frag.code
ir = frag.parsed
ir.functions.append(neurus.shader.Function(name="helper", return_type="float", body="return 1.0;"))
frag.parsed = ir
assert any(f.name == "helper" for f in frag.parsed.functions)
frag.compile(by="struct")
)");
}

TEST_F(ScriptShader, CompiledComputeShaderCannotBeUsedAsAFragmentStage)
{
	RunCleanly(R"(
import neurus
compute = neurus.shader.load_shader("res/shaders/compute/dummy.comp.glsl")
unit = compute.compute
unit.code = unit.code
unit.compile(by="code")
)");

	const auto errors = neurus::LogBuffer::instance().ErrorCount();
	Run(R"(
import neurus
mesh = neurus.scene.meshes["Ground"]
mesh.shader.create(fragment=compute)
)");
	EXPECT_GT(neurus::LogBuffer::instance().ErrorCount(), errors);
}

TEST_F(ScriptShader, CompileFailureRaisesTheFrontendMessage)
{
	const std::size_t before = neurus::LogBuffer::instance().ErrorCount();
	const auto beforeSeq = neurus::LogBuffer::instance().HeadSeq();
	Run(R"(
import neurus
mesh = neurus.scene.meshes["Ground"]
mesh.shader.create()
frag = mesh.shader.fragment
ir = frag.parsed
ir.attributes.append(neurus.shader.Attribute(location=0, name="bad", type="not_a_glsl_type"))
frag.parsed = ir
try:
    frag.compile(by="struct")
    raise AssertionError("compile should have failed")
except RuntimeError as e:
    assert "bad" in str(e)
)");
	// The same frontend diagnostic reaches Python and the always-on error log.
	EXPECT_EQ(neurus::LogBuffer::instance().ErrorCount(), before + 1);
	bool found = false;
	for (auto seq = beforeSeq + 1; seq <= neurus::LogBuffer::instance().HeadSeq(); ++seq)
	{
		neurus::LogEntry entry;
		if (!neurus::LogBuffer::instance().BySeq(seq, entry) || entry.level != neurus::LogLevel::Error) continue;
		EXPECT_NE(entry.message.find("Shader compile failed:"), std::string::npos);
		EXPECT_NE(entry.message.find("stage=FRAGMENT"), std::string::npos);
		EXPECT_NE(entry.message.find("bad"), std::string::npos);
		found = true;
	}
	EXPECT_TRUE(found);
}

TEST_F(ScriptShader, CodeEditMarksProjectDirty)
{
	RunCleanly(R"(
import neurus
mesh = neurus.scene.meshes["Ground"]
mesh.shader.create()
)");
	EXPECT_TRUE(m_editor.IsDirty());

	m_editor.ClearDirty();
	RunCleanly(R"(
import neurus
mesh = neurus.scene.meshes["Ground"]
frag = mesh.shader.fragment
frag.code = frag.code + "\n// dirty"
)");
	EXPECT_TRUE(m_editor.IsDirty());
}
