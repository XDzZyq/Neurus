/** @file ShaderOperations.hpp
 * @brief Pooled shader source operations and mesh shader assignment history.
 */

#pragma once

#include <memory>
#include <string>
#include <utility>

#include "editor/events/ShaderEvents.hpp"
#include "editor/operations/Operation.hpp"
#include "asset/data/shader/ShaderStructSerialize.hpp"

namespace neurus {

/**
 * @brief Undoable replace of one shader unit's GLSL code (shader-keyed).
 *
 * Addresses the pooled ShaderData UID, so it works for a mesh shader and for a
 * standalone ComputeShader. Replays by dispatching ShaderUnitCodeRestored.
 */
class SetShaderUnitCodeOp : public Operation
{
public:
	SetShaderUnitCodeOp() = default;

	SetShaderUnitCodeOp(int shaderUid, int stage, std::string beforeCode,
	                    std::string afterCode)
		: m_shaderUid(shaderUid)
		, m_stage(stage)
		, m_before(std::move(beforeCode))
		, m_after(std::move(afterCode))
	{}

	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(ShaderUnitCodeRestored{ m_shaderUid, m_stage, m_after });
	}

	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SetShaderUnitCodeOp>(
			m_shaderUid, m_stage, m_after, m_before);
	}

	std::string Label() const override { return "Edit Shader Unit Code"; }

	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::make_nvp("shaderUid", m_shaderUid),
		   cereal::make_nvp("stage", m_stage),
		   cereal::make_nvp("beforeCode", m_before),
		   cereal::make_nvp("afterCode", m_after));
	}

private:
	int         m_shaderUid = 0;
	int         m_stage = 0;
	std::string m_before;
	std::string m_after;
};

/**
 * @brief Undoable replace of one shader unit's parsed IR (shader-keyed).
 *
 * Carries the whole ShaderStruct before and after. Replays by dispatching
 * ShaderUnitStructRestored, and inverts by swapping the endpoints.
 */
class SetShaderUnitStructOp : public Operation
{
public:
	SetShaderUnitStructOp() = default;

	SetShaderUnitStructOp(int shaderUid, int stage, ShaderStruct before,
	                      ShaderStruct after)
		: m_shaderUid(shaderUid)
		, m_stage(stage)
		, m_before(std::move(before))
		, m_after(std::move(after))
	{}

	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(ShaderUnitStructRestored{ m_shaderUid, m_stage, m_after });
	}

	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SetShaderUnitStructOp>(
			m_shaderUid, m_stage, m_after, m_before);
	}

	std::string Label() const override { return "Edit Shader Unit IR"; }

	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::make_nvp("shaderUid", m_shaderUid),
		   cereal::make_nvp("stage", m_stage),
		   cereal::make_nvp("before", m_before),
		   cereal::make_nvp("after", m_after));
	}

private:
	int          m_shaderUid = 0;
	int          m_stage = 0;
	ShaderStruct m_before;
	ShaderStruct m_after;
};

/**
 * @brief Undoable shader link toggle - create, replace or remove in one op.
 *
 * `oldShaderId` is unlinked (when non-zero) and `newShaderId` is linked (when
 * non-zero). Create is old=0, remove is new=0, replace is both; Inverse swaps
 * the ids, so a replacement is always one undo entry. The pooled shaders stay
 * alive either way.
 */
class ShaderReplaceOp : public Operation
{
public:
	ShaderReplaceOp() = default;

	ShaderReplaceOp(int uid, int oldShaderId, int newShaderId)
		: m_uid(uid)
		, m_oldShaderId(oldShaderId)
		, m_newShaderId(newShaderId)
	{}

	void Apply(OperationContext& ctx) override
	{
		if (m_oldShaderId != 0)
			ctx.events.Emit(ShaderUnlinkRestored{ m_uid });
		if (m_newShaderId != 0)
			ctx.events.Emit(ShaderLinkRestored{ m_uid, m_newShaderId });
	}

	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<ShaderReplaceOp>(m_uid, m_newShaderId, m_oldShaderId);
	}

	std::string Label() const override
	{
		if (m_oldShaderId == 0) return "Create Shader";
		if (m_newShaderId == 0) return "Remove Shader";
		return "Replace Shader";
	}

	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::make_nvp("uid", m_uid),
		   cereal::make_nvp("oldShaderId", m_oldShaderId),
		   cereal::make_nvp("newShaderId", m_newShaderId));
	}

private:
	int m_uid = 0;
	int m_oldShaderId = 0;
	int m_newShaderId = 0;
};

/**
 * @brief Undoable Create Shader - a pool-preserving membership toggle.
 *
 * Stores the target mesh UID + the pooled RenderShader UID + a direction flag.
 * Apply() dispatches a dedicated restore event so replay NEVER re-enters the
 * forward create handler (which would reload, re-parse, recompile and mint a NEW
 * pooled shader). The pooled shader is never removed - undo only drops the
 * mesh's reference, so redo relinks the SAME object.
 */
class ShaderLinkOp : public Operation
{
public:
	ShaderLinkOp() = default;

	/**
	 * @brief Constructs a link/unlink toggle over a mesh's pooled shader.
	 * @param uid Target mesh UID.
	 * @param shaderId Pooled RenderShader UID to link (unlink ignores it).
	 * @param add true = link (redo), false = unlink (undo).
	 */
	ShaderLinkOp(int uid, int shaderId, bool add)
		: m_uid(uid)
		, m_shaderId(shaderId)
		, m_add(add)
	{}

	void Apply(OperationContext& ctx) override
	{
		// Replayed events carry the mesh UID + pooled shader UID; the Editor
		// resolves them and no-ops stale ids.
		if (m_add)
			ctx.events.Emit(ShaderLinkRestored{ m_uid, m_shaderId });
		else
			ctx.events.Emit(ShaderUnlinkRestored{ m_uid });
	}

	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<ShaderLinkOp>(m_uid, m_shaderId, !m_add);
	}

	std::string Label() const override
	{
		return m_add ? "Create Shader" : "Remove Shader";
	}

	/** @brief Serializes {uid, shaderId, add}. */
	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::make_nvp("uid", m_uid),
		   cereal::make_nvp("shaderId", m_shaderId),
		   cereal::make_nvp("add", m_add));
	}

private:
	int  m_uid = 0;      ///< Target mesh UID (serialized).
	int  m_shaderId = 0; ///< Pooled RenderShader UID to link/unlink (serialized).
	bool m_add = false;  ///< true = link; false = unlink (serialized).
};

} // namespace neurus
